// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// A PN544 NFC controller as the Nokia 808's HAL (nfchalpn544.dll) sees it through NfcDrv.LDD: a byte stream in each
// direction plus the chip's control lines. Switched on, it never sees a tag or a peer. No kernel dependencies: the
// stand-in driver (nfcdrv.cpp) and the host test (tests/nfc_pn544_test.py) both use it. The includer provides
// memcpy, memmove and memset.
//
// Modes (control lines [V log 2026-11-28, meaning I]: line 1 = power, 2 on / 1 off; line 2 = download request):
// - HCI over LLC, the normal mode: frames LEN HEADER PAYLOAD CRC16, CRC-B (init 0xffff, inverted) [V: the reset
//   frame 05 f9 04 00 c3 e5]. U-frame RSET -> UA; I-frames carry HCP packets (ETSI TS 102 622), answered with
//   ANY_OK (+ data) in our own I-frame, which acknowledges the host's.
// - Firmware download, when powered on with line 2 at 2: commands CMD LEN(16 BE) DATA, no CRC, answered STATUS
//   LEN(16) DATA; RESET (01) is not answered (the host sends its next command at once) [V log].
// Chip state that outlives power cycles and driver opens (the HAL reopens the driver and checks what it left):
// memory (download WRITE/READ and the system management gate's register write 3f / read 3e, one byte map), HCI
// registers set with ANY_SET_PARAMETER (the admin gate's register 01 is the HAL's session identity, a CRC of its
// configuration + "NOKNFC": a chip that returns it is one the HAL configured before), and the pipes.
#ifndef PN544_H
#define PN544_H

namespace Pn544 {

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;

const int KMaxFrame = 64;			// one LLC frame's payload
const int KMaxWrite = 512;			// one write from the host (download frames carry configuration data)
const int KRxBuf = 1024;			// bytes waiting for the host
const int KLowBytes = 0x20000;		// flat memory: the HAL writes below 0x1b000 (0x01a1e0 seen)
const int KHighBytes = 256;			// memory bytes written above that
const int KRegs = 64;

// HCI numbers the model uses (ETSI TS 102 622; PN544 proprietary where marked)
enum
	{
	KPipeLinkMgmt = 0x00, KPipeAdmin = 0x01, KGateLinkMgmt = 0xff,	// pseudo gate: the link management pipe
	KHcpCmd = 0, KHcpEvt = 1, KHcpRsp = 2,
	KAnySetParameter = 0x01, KAnyGetParameter = 0x02,
	KAdmCreatePipe = 0x10, KAdmClearAllPipe = 0x14,
	KAnyOk = 0x00,
	KGateSysMgmt = 0x90,			// PN544 system management gate
	KNxpReadRegister = 0x3e,		// ADDR(24) -> one byte
	KNxpWriteRegister = 0x3f,		// ADDR(24) VALUE
	KDlReset = 0x01, KDlRead = 0x07, KDlWrite = 0x08, KDlCheckIntegrity = 0x0b
	};

// what the chip keeps
struct SChip
	{
	u8 iLow[KLowBytes];				// the HAL writes ~60 KB of configuration and patches at every patching
	u32 iHighAddr[KHighBytes];
	u8 iHighVal[KHighBytes];
	int iHighCount;
	struct SReg { u8 iGate, iReg, iLen, iVal[29]; } iReg[KRegs];
	int iRegCount;
	u8 iPipeGate[128];				// the gate behind each pipe id
	int iNextPipe;					// 0: not initialised yet
	};

inline u16 CrcB(const u8* aP, int aLen)
	{
	u16 c = 0xffff;
	for (int i = 0; i < aLen; ++i)
		{
		u8 b = (u8)(aP[i] ^ (c & 0xff));
		b = (u8)(b ^ (b << 4));
		c = (u16)((c >> 8) ^ ((u16)b << 8) ^ ((u16)b << 3) ^ (b >> 4));
		}
	return (u16)~c;
	}

// CRC-16/MCRF4XX (poly 0x1021 reflected, init 0xffff, no final xor) and JAMCRC (CRC-32 reflected, init ~0, no
// final xor): the chip's CHECK_INTEGRITY sums [V nfchalpn544 2026-11-28: checked against the image's stored tails]
inline u16 Crc16Mcrf(const u8* aP, int aLen)
	{
	u16 c = 0xffff;
	for (int i = 0; i < aLen; ++i)
		{
		c ^= aP[i];
		for (int k = 0; k < 8; ++k)
			c = (u16)(c & 1 ? (c >> 1) ^ 0x8408 : c >> 1);
		}
	return c;
	}

inline u32 JamCrc(const u8* aP, int aLen)
	{
	u32 c = 0xffffffffu;
	for (int i = 0; i < aLen; ++i)
		{
		c ^= aP[i];
		for (int k = 0; k < 8; ++k)
			c = c & 1 ? (c >> 1) ^ 0xedb88320u : c >> 1;
		}
	return c;
	}

// CHECK_INTEGRITY (parameter ff, "complete"): 16 bytes = four sections, each STATUS (0 = good) + its sum, little-
// endian [V nfchalpn544 FUN_0002aeb6 0x2af70..0x2b012]. The HAL compares the patch table, patch code and flash code
// sums with the tails of those sections in its embedded firmware image (its 0x8200, 0x18800 and 0x800000
// sections); the config page sum (payload 1-2) is not checked. The first two are what the HAL wrote over the wire,
// summed here from the chip's memory; the flash code is never written (the chip's factory flash): its sum is the
// one the 808's HAL image (firmware 113.010.1508) expects.
const u32 KPatchTableAddr = 0x8200, KPatchTableLen = 256;		// CRC16 over the first 254 bytes
const u32 KPatchCodeAddr = 0x18800, KPatchCodeLen = 10240;		// JAMCRC over all but the last 4
const u32 KFlashCodeCrc = 0xc9c5f4aau;

typedef void (*TLog)(const char* aFmt, ...);

class TChip
	{
public:
	enum TMode { ELlc, EDownload };

	TChip(SChip& aMem, TLog aLog) : iMem(aMem), iLog(aLog), iMode(ELlc), iRxLen(0), iTxLen(0), iNs(0), iNr(0)
		{
		memset(iLine, 0, sizeof(iLine));
		if (!iMem.iNextPipe)
			Factory();
		}

	// DoControl(5, line, &value)
	void SetLine(u32 aLine, u32 aValue)
		{
		if (aLine >= 4)
			return;
		bool wasOn = iLine[1] == 2;
		iLine[aLine] = aValue;
		if (aLine == 1 && aValue == 2 && !wasOn)
			PowerOn();
		}

	// bytes from the host; the stream may split or join frames
	void Write(const u8* aP, int aLen)
		{
		for (int i = 0; i < aLen; ++i)
			{
			if (iTxLen < KMaxWrite)
				iTx[iTxLen++] = aP[i];
			if (iMode == EDownload)
				{
				int need = iTxLen >= 3 ? 3 + (iTx[1] << 8 | iTx[2]) : 3;
				if (need > KMaxWrite)
					{
					iLog("SYBNFC: download frame of %d bytes, dropped", need);
					iTxLen = 0;
					}
				else if (iTxLen == need)
					{
					Download(iTx, iTxLen);
					iTxLen = 0;
					}
				}
			else if (iTxLen == iTx[0] + 1)
				{
				Frame(iTx, iTxLen);
				iTxLen = 0;
				}
			else if (iTx[0] == 0)
				{
				iLog("SYBNFC: frame length 0, dropped");
				iTxLen = 0;
				}
			}
		}

	// bytes for the host
	int RxLen() const { return iRxLen; }
	const u8* Rx() const { return iRx; }
	void Consume(int aN)
		{
		memmove(iRx, iRx + aN, iRxLen - aN);
		iRxLen -= aN;
		}
	TMode Mode() const { return iMode; }

	u8 Peek(u32 aAddr) const
		{
		if (aAddr < (u32)KLowBytes)
			return iMem.iLow[aAddr];
		for (int i = 0; i < iMem.iHighCount; ++i)
			if (iMem.iHighAddr[i] == aAddr)
				return iMem.iHighVal[i];
		return 0;
		}

	void Poke(u32 aAddr, u8 aValue)
		{
		if (aAddr < (u32)KLowBytes)
			{
			iMem.iLow[aAddr] = aValue;
			return;
			}
		for (int i = 0; i < iMem.iHighCount; ++i)
			if (iMem.iHighAddr[i] == aAddr)
				{
				iMem.iHighVal[i] = aValue;
				return;
				}
		if (iMem.iHighCount < KHighBytes)
			{
			iMem.iHighAddr[iMem.iHighCount] = aAddr;
			iMem.iHighVal[iMem.iHighCount++] = aValue;
			}
		}

private:
	// the chip as it leaves the factory: static pipes; patched (the HAL's patch marker: it writes these 16 bytes at
	// 0x9fd0 when it patches and reads 0x9fd0 first at every start)
	void Factory()
		{
		iMem.iNextPipe = 0x02;
		iMem.iPipeGate[KPipeLinkMgmt] = KGateLinkMgmt;
		static const u8 KPatched[16] = {0x5a, 0x96, 0,0,0,0,0,0,0,0,0,0,0,0, 0x96, 0x5a};
		memcpy(iMem.iLow + 0x9fd0, KPatched, sizeof(KPatched));
		}

	// power on: the mode comes from the download request line; whatever was in flight is gone
	void PowerOn()
		{
		iMode = iLine[2] == 2 ? EDownload : ELlc;
		iRxLen = iTxLen = 0;
		iNs = iNr = 0;
		iLog("SYBNFC: power on, %s mode", iMode == EDownload ? "firmware download" : "HCI (LLC)");
		}

	void Queue(const u8* aP, int aLen)
		{
		if (iRxLen + aLen > KRxBuf)
			{
			iLog("SYBNFC: reply dropped (%d bytes)", aLen);
			return;
			}
		memcpy(iRx + iRxLen, aP, aLen);
		iRxLen += aLen;
		}

	void LogBytes(const char* aWhat, const u8* aP, int aLen)
		{
		char h[3 * 40 + 4];
		int n = 0;
		static const char KHex[] = "0123456789abcdef";
		for (int i = 0; i < aLen && i < 40; ++i)
			{
			h[n++] = KHex[aP[i] >> 4];
			h[n++] = KHex[aP[i] & 15];
			h[n++] = ' ';
			}
		if (aLen > 40)
			h[n++] = '.', h[n++] = '.';
		h[n] = 0;
		iLog("SYBNFC: %s %d: %s", aWhat, aLen, h);
		}

	// one download command: CMD LEN(16 BE) DATA -> STATUS 00 (ok) LEN(16) DATA
	void Download(const u8* aP, int aLen)
		{
		LogBytes("download", aP, aLen);
		u8 r[3 + KMaxFrame];
		int n = 0;
		u32 addr = aLen >= 6 ? (u32)(aP[3] << 16 | aP[4] << 8 | aP[5]) : 0;
		int cnt = aLen >= 8 ? (aP[6] << 8 | aP[7]) : 0;
		if (aP[0] == KDlReset)
			return;
		if (aP[0] == KDlWrite)
			{
			for (int i = 0; i < cnt && 8 + i < aLen; ++i)
				Poke(addr + i, aP[8 + i]);
			}
		else if (aP[0] == KDlRead)
			{
			for (; n < cnt && n < KMaxFrame; ++n)
				r[3 + n] = Peek(addr + n);
			}
		else if (aP[0] == KDlCheckIntegrity)
			{
			u16 table = Crc16Mcrf(iMem.iLow + KPatchTableAddr, KPatchTableLen - 2);
			u32 code = JamCrc(iMem.iLow + KPatchCodeAddr, KPatchCodeLen - 4);
			u8* p = r + 3;
			memset(p, 0, 16);						// statuses at 0, 3, 6, 11: good; config page sum: unchecked
			p[4] = (u8)table; p[5] = (u8)(table >> 8);
			for (int i = 0; i < 4; ++i)
				{
				p[7 + i] = (u8)(KFlashCodeCrc >> (8 * i));
				p[12 + i] = (u8)(code >> (8 * i));
				}
			n = 16;
			iLog("SYBNFC: integrity: patch table %04x, patch code %08x, flash code %08x", table, code, KFlashCodeCrc);
			}
		r[0] = 0x00;
		r[1] = (u8)(n >> 8);
		r[2] = (u8)n;
		Queue(r, 3 + n);
		}

	void SendFrame(u8 aHeader, const u8* aPayload, int aLen)
		{
		u8 f[KMaxFrame + 4];
		if (aLen > KMaxFrame)
			{
			iLog("SYBNFC: reply of %d bytes dropped", aLen);
			return;
			}
		f[0] = (u8)(aLen + 3);		// header + payload + CRC
		f[1] = aHeader;
		if (aLen)
			memcpy(f + 2, aPayload, aLen);
		u16 c = CrcB(f, aLen + 2);
		f[aLen + 2] = (u8)c;
		f[aLen + 3] = (u8)(c >> 8);
		Queue(f, aLen + 4);
		}

	void SendHcp(u8 aPipe, u8 aType, u8 aInstr, const u8* aData, int aLen)
		{
		u8 p[KMaxFrame];
		p[0] = (u8)(0x80 | aPipe);					// CB = 1: not chained
		p[1] = (u8)((aType << 6) | aInstr);
		if (aLen)
			memcpy(p + 2, aData, aLen);
		SendFrame((u8)(0x80 | (iNs << 3) | iNr), p, aLen + 2);		// I-frame, acknowledging the host's
		iNs = (iNs + 1) & 7;
		}

	SChip::SReg* Reg(u8 aGate, u8 aReg, bool aCreate)
		{
		for (int i = 0; i < iMem.iRegCount; ++i)
			if (iMem.iReg[i].iGate == aGate && iMem.iReg[i].iReg == aReg)
				return &iMem.iReg[i];
		if (!aCreate || iMem.iRegCount == KRegs)
			return 0;
		SChip::SReg* g = &iMem.iReg[iMem.iRegCount++];
		g->iGate = aGate;
		g->iReg = aReg;
		g->iLen = 0;
		return g;
		}

	// one HCP packet from the host (unchained)
	void Hcp(const u8* aP, int aLen)
		{
		if (aLen < 2)
			return;
		u8 pipe = (u8)(aP[0] & 0x7f);
		int type = aP[1] >> 6, instr = aP[1] & 0x3f;
		const u8* d = aP + 2;
		int dl = aLen - 2;
		u8 gate = iMem.iPipeGate[pipe];
		iLog("SYBNFC: hcp pipe %02x (gate %02x) %s %02x, %d data bytes", pipe, gate,
			 type == KHcpCmd ? "cmd" : type == KHcpEvt ? "evt" : "rsp", instr, dl);
		if (type != KHcpCmd)
			return;									// events and responses need no answer
		u8 r[32];
		int rl = 0;
		if (pipe == KPipeAdmin && instr == KAdmCreatePipe && dl >= 3)
			{
			// source gate, destination host, destination gate -> source host, the same three, pipe id
			u8 id = (u8)iMem.iNextPipe;
			iMem.iNextPipe = iMem.iNextPipe < 0x6f ? iMem.iNextPipe + 1 : 0x02;
			iMem.iPipeGate[id] = d[2];
			r[0] = 0x01; r[1] = d[0]; r[2] = d[1]; r[3] = d[2]; r[4] = id;
			rl = 5;
			iLog("SYBNFC: pipe %02x created: gate %02x -> host %02x gate %02x", id, d[0], d[1], d[2]);
			}
		else if (pipe == KPipeAdmin && instr == KAdmClearAllPipe)
			{
			memset(iMem.iPipeGate, 0, sizeof(iMem.iPipeGate));
			iMem.iPipeGate[KPipeLinkMgmt] = KGateLinkMgmt;
			iMem.iNextPipe = 0x02;
			}
		else if (gate == KGateSysMgmt && (instr == KNxpReadRegister || instr == KNxpWriteRegister) && dl >= 3)
			{
			u32 addr = (u32)(d[0] << 16 | d[1] << 8 | d[2]);
			if (instr == KNxpWriteRegister && dl >= 4)
				Poke(addr, d[3]);
			else
				{
				r[0] = Peek(addr);
				rl = 1;
				iLog("SYBNFC: read register %06x = %02x", addr, r[0]);
				}
			}
		else if (instr == KAnySetParameter && dl >= 1)
			{
			SChip::SReg* g = Reg(gate, d[0], true);
			if (g)
				{
				g->iLen = (u8)(dl - 1 < (int)sizeof(g->iVal) ? dl - 1 : (int)sizeof(g->iVal));
				memcpy(g->iVal, d + 1, g->iLen);
				}
			}
		else if (instr == KAnyGetParameter && dl >= 1)
			{
			SChip::SReg* g = Reg(gate, d[0], false);
			if (g)
				{
				rl = g->iLen;
				memcpy(r, g->iVal, rl);
				}
			else
				{
				r[0] = 0;							// registers never set read as one zero byte
				rl = 1;
				}
			iLog("SYBNFC: get gate %02x reg %02x: %d bytes", gate, d[0], rl);
			}
		SendHcp(pipe, KHcpRsp, KAnyOk, r, rl);
		}

	// one whole LLC frame from the host: aP[0] = LEN
	void Frame(const u8* aP, int aLen)
		{
		LogBytes("host -> chip", aP, aLen);
		if (aLen < 4)
			return;
		u16 c = CrcB(aP, aLen - 2);
		if (aP[aLen - 2] != (u8)c || aP[aLen - 1] != (u8)(c >> 8))
			{
			iLog("SYBNFC: bad CRC, frame dropped");
			return;
			}
		u8 hdr = aP[1];
		if ((hdr & 0xe0) == 0xe0)						// U-frame
			{
			if ((hdr & 0x1f) == 0x19)					// RSET: link reset, answer UA
				{
				iNs = iNr = 0;
				SendFrame(0xe6, 0, 0);
				}
			}
		else if ((hdr & 0xc0) == 0x80)					// I-frame: N(S) in bits 5..3, N(R) in 2..0
			{
			int ns = (hdr >> 3) & 7;
			if (ns != iNr)
				iLog("SYBNFC: I-frame N(S) %d, expected %d", ns, iNr);
			iNr = (ns + 1) & 7;
			Hcp(aP + 2, aLen - 4);
			}
		// S-frames (RR/RNR/REJ/SREJ) from the host acknowledge ours: nothing to answer
		}

private:
	SChip& iMem;
	TLog iLog;
	TMode iMode;
	u32 iLine[4];
	u8 iRx[KRxBuf];
	int iRxLen;
	u8 iTx[KMaxWrite];
	int iTxLen;
	int iNs;			// N(S) of the next I-frame we send
	int iNr;			// the N(S) we expect next from the host
	};

}

#endif
