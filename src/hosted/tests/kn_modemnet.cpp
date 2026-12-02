// kn_modemnet: the fake modem's packet data on the hosted board (hmodem.cpp, docs/hostbridge/net.md (c1)) with a
// SOCK_DGRAM socketpair standing in for the Linux TUN (IFF_NO_PI: one bare IP datagram per read/write). The guest's
// side is driven through the I/O bus as the ISC stand-ins do: a DATAPORT channel and a control channel, PN_PIPE
// PIPE_CREATE (pep1 = the data channel) and GPDS CONTEXT_ACTIVATE make the core's data channel; then
// - guest -> TUN: the 14-byte Ethernet header stripped, the datagram as sent; IPv6 from the guest never reaches it
// - TUN -> guest: the header prepended (the core takes it as IPv4 for the phone), the IP datagram in an RX_DATA frame;
//   IPv6 and runts from the TUN dropped and counted
// - backpressure: 80 datagrams while the guest reads nothing: the core takes 60 (its queue limit), the reader holds
//   the next (no frame lost, none dropped by modem_push), the guest's reads flush it; all 80 arrive in order
// - a second attach or none (-1) refused; a datagram before the context is dropped by the core
// - HOST_SMS_FIFO: TPDU lines in, bad ones refused, writers may come and go
#include "modemio.h"

static TInt Recv(TInt aFd, TUint8* aBuf, TInt aMax, TInt aMs)	// one datagram from the TUN's other end
	{
	for (TInt t = 0; t <= aMs; ++t)
		{
		TInt n = hsys(SYS_recvfrom, aFd, aBuf, aMax, 0x40 /* MSG_DONTWAIT */, 0, 0);
		if (n != -11)
			return n;
		hsleep_us(1000);
		}
	return -11;
	}

static TBool Held() { return HostedModemNetHeld(); }
static TBool RxDropped2() { return NetStat(ENetRxDropped) >= 2; }

int main(int, char**)
	{
	HCHECK(HostedBoardInit(NULL, NULL) == KErrNone, "board");
	HCHECK(HostedModemAttach("sim.present=1;sim.ip=10.0.2.15;sim.dns=10.0.2.3", NULL) == KErrNone, "modem, virtual SIM");
	Wr(KIntEnable, 1);

	TUint32 data = 1 << 8 | 3, ctl = 2 << 8 | 7;		// DATAPORT channel 3, control channel 7
	TUint8 pkt[2048], m[2048];
	TInt sv[2] = { -1, -1 };
	HCHECK(hsys(SYS_socketpair, 1 /* AF_UNIX */, 2 /* SOCK_DGRAM */, 0, sv) == 0, "socketpair (the TUN stand-in)");
	HCHECK(HostedModemNetAttach(-1) == KErrArgument, "no descriptor refused");
	HCHECK(HostedModemNetAttach(sv[0]) == KErrNone, "packet data on the socketpair");
	HCHECK(HostedModemNetAttach(sv[0]) == KErrAlreadyExists, "a second attach is refused");

	// RX before the context is active: the core drops it (no data channel)
	TInt n = Udp(pkt, 40, 0xdead, ETrue);
	HCHECK(hsys(SYS_write, sv[1], pkt, n) == n, "a datagram before the context");
	TBool (*rx1)() = []() -> TBool { return NetStat(ENetRx) >= 1; };
	HCHECK(WaitFor(rx1, 2000), "the reader handed it over");
	HCHECK(Rd(KRxCount) == 0, "no context yet: dropped by the core, nothing queued");

	ActivateContext(data, ctl);
	Drain();

	// guest -> TUN: the Ethernet header stripped
	n = Udp(pkt, 61, 1, EFalse);
	Send(data, TX_DATA, pkt, n);
	TInt got = Recv(sv[1], m, sizeof m, 2000);
	HCHECK(got == n && !memcmp(m, pkt, n), "guest -> TUN: the 61-byte datagram as sent, no Ethernet header (%d)", got);
	HCHECK(NetStat(ENetTx) == 1, "one sent");
	// guest IPv6: the core sends nothing to the host
	pkt[0] = 0x60;
	Send(data, TX_DATA, pkt, 48);
	HCHECK(Recv(sv[1], m, sizeof m, 50) == -11, "guest IPv6 never reaches the TUN");
	HCHECK(NetStat(ENetTx) == 1 && NetStat(ENetTxDropped) == 0, "IPv6 dropped by the core before the hook");
	// a 1400-byte datagram (sim.mtu)
	n = Udp(pkt, 1400, 2, EFalse);
	Send(data, TX_DATA, pkt, n);
	got = Recv(sv[1], m, sizeof m, 2000);
	HCHECK(got == 1400 && !memcmp(m, pkt, n), "a 1400-byte datagram whole (%d)", got);

	// TUN -> guest: the header prepended, the datagram in an RX_DATA frame on the data channel
	n = Udp(pkt, 77, 3, ETrue);
	HCHECK(hsys(SYS_write, sv[1], pkt, n) == n, "TUN write");
	TUint32 rch = 0;
	got = DataFrame(m, rch, 2000);
	HCHECK(got == n && rch == data && !memcmp(m, pkt, n), "TUN -> guest: 77 bytes on channel %x (%d)", rch, got);
	// TUN IPv6 and a runt: dropped by the reader
	pkt[0] = 0x60;
	hsys(SYS_write, sv[1], pkt, 60);
	hsys(SYS_write, sv[1], pkt, 10);
	HCHECK(WaitFor(RxDropped2, 2000), "IPv6 and a 10-byte runt dropped (%u)", NetStat(ENetRxDropped));
	HCHECK(DataFrame(m, rch, 20) < 0, "nothing reached the guest");

	// a datagram over sim.mtu without DF: fragmented by the core (two frames)
	n = Udp(pkt, 1500, 4, ETrue);
	hsys(SYS_write, sv[1], pkt, n);
	TInt f1 = DataFrame(m, rch, 2000);
	TInt f2 = DataFrame(m, rch, 2000);
	HCHECK(f1 > 0 && f1 <= 1400 && f2 > 0 && f1 + f2 - 20 == 1500, "1500 bytes from the TUN as two fragments (%d + %d)", f1, f2);

	// backpressure: the guest reads nothing while 80 datagrams come
	Drain();
	TUint32 rx0 = NetStat(ENetRx), held0 = NetStat(ENetRxHeld);
	TInt written = 0;
	for (TUint32 i = 0; i < 80; ++i)
		{
		n = Udp(pkt, 40, 100 + i, ETrue);
		written += hsys(SYS_write, sv[1], pkt, n) == n;
		}
	HCHECK(written == 80, "80 datagrams written (%d)", written);
	HCHECK(WaitFor(Held, 2000), "the reader holds a datagram when the queue is full");
	TUint32 queued = Rd(KRxCount);
	HCHECK(queued >= 56 && queued < 64, "the core's queue stops short of full (%u; can_receive: < 60)", queued);
	HCHECK(NetStat(ENetRxHeld) == held0 + 1, "held once");
	hsleep_us(20000);
	HCHECK(Rd(KRxCount) == queued && Held(), "still held, nothing pushed over the limit");
	TUint32 next = 100;
	TBool order = ETrue;
	for (TInt i = 0; i < 80; ++i)
		{
		got = DataFrame(m, rch, 2000);
		if (got != 40)
			{
			order = EFalse;
			break;
			}
		TUint32 seq = (TUint32)m[28] << 24 | m[29] << 16 | m[30] << 8 | m[31];
		if (seq != next++)
			order = EFalse;
		}
	HCHECK(order && next == 180, "all 80 delivered in order after the guest read the queue down (last %u)", next - 1);
	HCHECK(NetStat(ENetRx) == rx0 + 80 && !Held(), "80 handed over, none held");
	HCHECK(DataFrame(m, rch, 20) < 0, "no more");

	// HOST_SMS_FIFO (run.sh provision: the operator's settings message): one TPDU in hex per line; blank lines ignored,
	// CRLF taken, bad hex / odd length / over-long lines refused, good ones kept for the phone (reception not on here)
	extern TInt HostedModemSmsFifo(const char* aPath);
	extern TInt HostedModemSmsFifoCount(TBool aRefused);
	const char* fifo = "/tmp/kn_modemnet.sms";
	hsys(SYS_unlinkat, -100, fifo, 0);
	HCHECK(hsys(SYS_mknodat, -100, fifo, 0x1000 /* S_IFIFO */ | 0600, 0) == 0, "a FIFO");
	HCHECK(HostedModemSmsFifo("/tmp/no-such-fifo") == KErrNotFound, "a missing FIFO is refused (logged)");
	HCHECK(HostedModemSmsFifo(fifo) == KErrNone, "incoming SMS from the FIFO");
	HCHECK(HostedModemSmsFifo(fifo) == KErrAlreadyExists, "once");
	TInt w = hsys(SYS_openat, -100, fifo, 1 /* O_WRONLY */, 0);
	char lines[700];
	TInt o = 0;
	const char* parts[] = { "0400\n", "\n", "zz\n", "123\n", "0400\r\n" };
	for (TInt i = 0; i < 5; ++i)
		{
		memcpy(lines + o, parts[i], strlen(parts[i]));
		o += strlen(parts[i]);
		}
	hsys(SYS_write, w, lines, o);
	memset(lines, 'a', 600);
	lines[600] = '\n';
	hsys(SYS_write, w, lines, 601);
	hsys(SYS_close, w);		// a writer leaving: no end of file for the reader (opened read-write)
	TBool (*smsDone)() = []() -> TBool { return HostedModemSmsFifoCount(EFalse) + HostedModemSmsFifoCount(ETrue) >= 5; };
	HCHECK(WaitFor(smsDone, 2000), "five lines handled");
	HCHECK(HostedModemSmsFifoCount(EFalse) == 2 && HostedModemSmsFifoCount(ETrue) == 3,
	       "two TPDUs in (one with CRLF), three refused (hex, odd, over-long): %d/%d", HostedModemSmsFifoCount(EFalse),
	       HostedModemSmsFifoCount(ETrue));
	w = hsys(SYS_openat, -100, fifo, 1, 0);
	hsys(SYS_write, w, "0400\n", 5);
	TBool (*sms3)() = []() -> TBool { return HostedModemSmsFifoCount(EFalse) == 3; };
	HCHECK(WaitFor(sms3, 2000), "a second writer is read too");
	hsys(SYS_close, w);

	// the TUN goes away: the reader ends, the phone keeps running
	hsys(SYS_close, sv[1]);
	n = Udp(pkt, 40, 5, EFalse);
	Send(data, TX_DATA, pkt, n);	// write to a socket without peer: an error, logged, not fatal
	htest_note("stats: tx %u, tx dropped %u, rx %u, rx dropped %u, held %u", NetStat(ENetTx), NetStat(ENetTxDropped),
	           NetStat(ENetRx), NetStat(ENetRxDropped), NetStat(ENetRxHeld));
	return htest_done();
	}
