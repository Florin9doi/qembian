// Hosted EKA2: the fake modem on the hosted board. The modem itself is the core shared with the QEMU
// device (src/qemu-syborg/hw/arm/syborg_modem_core.c: ISI protocol, reply table, SIM, SMS, power); this
// file is its host: the two register windows at KHwBaseModem (port 0, interrupt 15) and +0x2000 (port 1,
// interrupt 16) on the board's I/O bus, interrupts, timers (a host thread), the log, packet data to a Linux
// TUN (HOST_NET_TUN). No sound device yet.
// Locking: the core is used by nanothreads (register accesses) and by the timer thread. A nanothread
// takes the kernel lock first (no EKA2 reschedule while it holds the modem: a preempted holder would
// leave the next nanothread spinning on a unicore kernel), then the host spinlock; the timer thread
// takes the spinlock only. Original work for qembian.

#include "../include/hosted_layout.h"
#include <kernel/kern_priv.h>
extern "C" {
#define SYBMODEM_HOSTED
#include "syborg_modem_core.h"
}

extern TInt HostedIoAttach(TUint32 aBase, TUint32 aSize, TUint32 (*aRead)(TAny*, TUint32),
                           void (*aWrite)(TAny*, TUint32, TUint32), TAny* aCtx);
extern void HostedRaiseIrq(TInt aIrq);
extern void HostedLowerIrq(TInt aIrq);

static const TUint32 KModemIo = HOSTED_IO_BASE + 0x19 * 0x1000;	// KHwBaseModem (syborg.h)
static const TInt KModemIrq[MODEM_PORTS] = { 15, 16 };			// EIntModem0/1

static SyborgModemState Modem;
enum { ENetTx, ENetTxDropped, ENetRx, ENetRxDropped, ENetRxHeld, ENetStats };
static volatile TInt ModemLock;
static TBool ModemReady;

struct SybModemTimer
	{
	void (*iFn)(void*);
	void* iArg;
	TUint64 iDue;		// ns, monotonic
	TBool iArmed;
	};
static SybModemTimer Timers[MODEM_LATE + 2];
static volatile TInt TimerSeq;
static volatile TInt TimerThreadTid;

static void Acquire() { while (__atomic_exchange_n(&ModemLock, 1, __ATOMIC_ACQUIRE)) hsys(SYS_sched_yield); }
static void Release() { __atomic_store_n(&ModemLock, 0, __ATOMIC_RELEASE); }

extern "C" void* sybmodem_host_alloc_zero(size_t n)
	{
	TAny* m = hmmap(0, (n + 0xfff) & ~0xfffu, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	return HMAP_FAILED(m) ? NULL : m;		// anonymous memory reads as zeros
	}

// ---- the host side of the core
static void HostSetIrq(void*, int aPort, int aLevel)
	{
	if (aLevel)
		HostedRaiseIrq(KModemIrq[aPort]);
	else
		HostedLowerIrq(KModemIrq[aPort]);
	}

static void HostTimerMod(void*, SybModemTimer* aT, int aMs)
	{
	aT->iDue = hnow_ns() + (TUint64)(aMs > 0 ? aMs : 0) * 1000000u;
	aT->iArmed = ETrue;
	__atomic_add_fetch(&TimerSeq, 1, __ATOMIC_SEQ_CST);
	hpfutex_wake(&TimerSeq, 1);
	}

static void HostTimerDel(void*, SybModemTimer* aT)
	{
	aT->iArmed = EFalse;
	}

static void HostGuestError(void*, const char* aText)
	{
	hprintf("HOSTED: %s", aText);
	}

static void HostPower(void*, int aWhat)
	{
	// switch off = the phone's own end (exit 0); a reset is what start-up does when it fails (sysstatemgr
	// gives up), so it ends the process with an error. Bug 2026-11-12: it exited 0 and kn_efile reported
	// PASS for an 808 boot whose window server had died. Regression: kn_modem (reset exit code).
	hprintf("HOSTED: the modem %s the phone\n", aWhat == 1 ? "switches off" : "resets");
	hexit(aWhat == 1 ? 0 : 3);
	}

// tests: the modem's power request as the core makes it (1 = switch off, else reset); does not return
void HostedModemPower(TInt aWhat) { HostPower(NULL, aWhat); }

// ---- packet data: the core's Ethernet frames <-> a Linux TUN (IFF_TUN|IFF_NO_PI: bare IP datagrams), docs/hostbridge/
// net.md (c1). The core sends IPv4 to slirp's gateway MAC and answers ARP for the phone's address itself, so ARP never
// reaches Linux: TX drops every non-IPv4 frame (the core's ARP replies included) and writes frame+14; RX prepends the
// header the core expects (to its data MAC, from the gateway MAC, 08 00). HOST_NET_TUN = an interface name (opened
// through /dev/net/tun; run.sh creates it, with NAT) or "fd:N" (an inherited descriptor; tests: one end of a
// socketpair). One reader thread; a datagram the core cannot take (queue near full, or receive 0 for a fragment
// batch) is held until the core's net_flush (the guest read the queue down), as QEMU's queue does for slirp.
static volatile TInt NetFd = -1;
static TUint8 NetRx[14 + 2048];		// the reader's datagram, after its Ethernet header
static TInt NetRxLen;				// frame length of the held datagram (under the modem lock)
static volatile TInt NetHeld;		// futex word: 1 while the reader waits for room
static volatile TInt NetThreadTid;
static TUint32 NetStat[ENetStats];	// tx, tx dropped (not IPv4), rx, rx dropped (not IPv4), rx held (times)
static const TUint8 KNetRxHeader[14] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x99,	// the core's data_mac
	                                     0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,	// gw_mac
	                                     0x08, 0x00 };

static bool HostNetPresent(void*) { return NetFd >= 0; }

static void HostNetSend(void*, const uint8_t* aFrame, size_t aLen)
	{
	if (NetFd < 0)
		return;
	if (aLen < 14 + 20 || aFrame[12] != 0x08 || aFrame[13] != 0x00 || (aFrame[14] >> 4) != 4)
		{
		++NetStat[ENetTxDropped];		// ARP replies for slirp, anything not IPv4
		return;
		}
	TInt r = hsys(SYS_write, NetFd, aFrame + 14, aLen - 14);
	if (r < 0 && NetStat[ENetTx] < 4)
		hprintf("HMODEM net: write to the TUN failed (%d)\n", r);
	++NetStat[ENetTx];
	}

// under the modem lock: hand the held datagram to the core; NetHeld stays 1 while it has no room
static void NetDeliver()
	{
	if (!sybmodem_net_can_receive(&Modem) || sybmodem_net_receive(&Modem, NetRx, NetRxLen) == 0)
		{
		if (!NetHeld)
			++NetStat[ENetRxHeld];
		NetHeld = 1;
		return;
		}
	++NetStat[ENetRx];
	__atomic_store_n(&NetHeld, 0, __ATOMIC_RELEASE);
	hpfutex_wake(&NetHeld, 1);
	}

static void HostNetFlush(void*)		// the core, under the modem lock: room again
	{
	if (NetHeld)
		NetDeliver();
	}

static int NetThread(void*)
	{
	hsys(SYS_prctl, 15 /* PR_SET_NAME */, "h-modemnet");
	for (;;)
		{
		TInt n = hsys(SYS_read, NetFd, NetRx + 14, sizeof NetRx - 14);
		if (n == -4 /* EINTR */ || n == -11 /* EAGAIN */)
			continue;
		if (n <= 0)
			{
			hprintf("HMODEM net: the TUN is gone (read %d): no more packet data in\n", n);
			return 0;
			}
		if (n < 20 || (NetRx[14] >> 4) != 4)
			{
			++NetStat[ENetRxDropped];	// IPv6 (the context is IPv4) and runts
			continue;
			}
		memcpy(NetRx, KNetRxHeader, 14);
		Acquire();
		NetRxLen = 14 + n;
		NetDeliver();
		Release();
		while (__atomic_load_n(&NetHeld, __ATOMIC_ACQUIRE))
			hpfutex_wait(&NetHeld, 1);
		}
	}

// HOST_NET_TUN's descriptor: "fd:N" as given, else the TUN interface of that name (made by run.sh); -1 when unusable
static TInt NetOpen(const char* aSpec)
	{
	if (aSpec[0] == 'f' && aSpec[1] == 'd' && aSpec[2] == ':')
		{
		TInt fd = 0;
		for (const char* p = aSpec + 3; *p >= '0' && *p <= '9'; ++p)
			fd = fd * 10 + (*p - '0');
		return fd;
		}
	TInt len = strlen(aSpec);
	if (!len || len >= 16)
		{
		hprintf("HMODEM net: bad TUN name '%s'\n", aSpec);
		return -1;
		}
	TInt fd = hsys(SYS_openat, -100, "/dev/net/tun", 2 /* O_RDWR */ | 0x80000 /* O_CLOEXEC */, 0);
	if (fd < 0)
		{
		hprintf("HMODEM net: /dev/net/tun: %d\n", fd);
		return -1;
		}
	TUint8 ifr[40];					// struct ifreq: name[16], short flags
	memset(ifr, 0, sizeof ifr);
	memcpy(ifr, aSpec, len);
	*(TUint16*)(ifr + 16) = 0x0001 /* IFF_TUN */ | 0x1000 /* IFF_NO_PI */;
	TInt r = hsys(SYS_ioctl, fd, 0x400454ca /* TUNSETIFF */, ifr);
	if (r < 0)
		{
		hprintf("HMODEM net: TUNSETIFF %s: %d (run.sh makes the interface; NET=0 skips it)\n", aSpec, r);
		hsys(SYS_close, fd);
		return -1;
		}
	return fd;
	}

// packet data through aFd (a TUN, or a test's socketpair end); after HostedModemAttach. Once.
TInt HostedModemNetAttach(TInt aFd)
	{
	if (aFd < 0)
		return KErrArgument;
	if (NetFd >= 0)
		return KErrAlreadyExists;
	NetFd = aFd;
	TAny* stack = hmmap(0, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (HMAP_FAILED(stack) || hthread(&NetThread, NULL, stack, 0x10000, &NetThreadTid) < 0)
		{
		NetFd = -1;
		return KErrNoMemory;
		}
	hprintf("HMODEM net: packet data on fd %d\n", aFd);
	return KErrNone;
	}

void HostedModemNetStats(TUint32* aOut)		// tests: ENetStats counters
	{
	for (TInt i = 0; i < ENetStats; ++i)
		aOut[i] = __atomic_load_n(&NetStat[i], __ATOMIC_RELAXED);
	}

TBool HostedModemNetHeld() { return __atomic_load_n(&NetHeld, __ATOMIC_ACQUIRE) != 0; }	// tests
static bool HostSndRingWritten(void*, int, uint32_t, uint64_t*) { return false; }
static uint32_t HostSndPending(void*, int, uint64_t) { return 0; }
static uint32_t HostSndRingSize(void*, int) { return 0; }
static void HostSndBeep(void*, uint32_t, uint32_t, uint32_t) {}
// host UTC for the RTC status reply (19 0A date/time sub-block); the phone's own RTC offset (hvariant.cpp) is not
// applied, as QEMU's modem does not apply syborg-rtc's
static int64_t HostWallSeconds(void*)
	{
	struct { TInt32 s, ns; } ts;
	hsys(SYS_clock_gettime, 0 /* CLOCK_REALTIME */, &ts);
	return (int64_t)(TUint32)ts.s;
	}

// phone services (hhw.cpp): vibra on the Linux phone's force-feedback device; battery/charger from its power supply,
// kept here under the modem lock (the poll thread hands changes over through HostedModemSetPower)
extern void HostedHwVibra(const SybModemVibra* aV);
extern TInt HostedHwInit(const char* aBattery, const char* aCharger, const char* aHaptics, TBool aThread);
static SybModemPower Power;
static TBool PowerSet;

static void HostVibra(void*, const SybModemVibra* aV) { HostedHwVibra(aV); }
static bool HostPowerSupply(void*, SybModemPower* aOut)
	{
	if (PowerSet)
		*aOut = Power;
	return PowerSet;
	}

// the host's SIM/radio (H-modemstate): HOST_MODEMSTATE's file, kept here under the modem lock (HostedModemStatePoll)
static SybModemRadio Radio;
static TBool RadioSet;
static char RadioPath[256];
static bool HostRadioState(void*, SybModemRadio* aOut)
	{
	if (RadioSet)
		*aOut = Radio;
	return RadioSet;
	}
static void HostRadioRequest(void*, int aAirplane);

static const SybModemHost ModemHost =
	{
	HostSetIrq, HostTimerMod, HostTimerDel, HostGuestError, HostPower,
	HostNetPresent, HostNetSend, HostNetFlush,
	HostSndRingWritten, HostSndPending, HostSndRingSize, HostSndBeep, HostWallSeconds,
	NULL /* link_send */, NULL /* ape_flash */, HostVibra, HostPowerSupply, HostRadioState, HostRadioRequest
	};

// ---- timers: one host thread fires them in due order (under the modem lock)
static int TimerThread(void*)
	{
	hsys(SYS_prctl, 15 /* PR_SET_NAME */, "h-modemtimer");	// its name in the Linux view (lxtop)
	for (;;)
		{
		TInt seq = __atomic_load_n(&TimerSeq, __ATOMIC_SEQ_CST);
		Acquire();
		TUint64 now = hnow_ns(), next = 0;
		for (TInt i = 0; i < (TInt)(sizeof(Timers) / sizeof(Timers[0])); ++i)
			{
			SybModemTimer& t = Timers[i];
			if (!t.iArmed)
				continue;
			if (t.iDue <= now)
				{
				t.iArmed = EFalse;
				t.iFn(t.iArg);		// may re-arm itself
				now = hnow_ns();
				}
			if (t.iArmed && (!next || t.iDue < next))
				next = t.iDue;
			}
		Release();
		TUint32 us = 1000000;
		if (next)
			{
			TUint64 d = next > now ? (next - now) / 1000 + 1 : 0;
			us = d > 1000000 ? 1000000 : (TUint32)d;
			}
		if (us)
			hpfutex_wait_us(&TimerSeq, seq, us);
		}
	}

// ---- the register windows
// A nanothread holds the device lock with interrupts disabled: an interrupt suspends the running nanothread,
// and an ISR that reads this device would then spin for ever on the lock it holds. Bug 2026-11-12: ehwa's
// sound ISR reads the status register; start-up deadlocked at the start-up tone (kn_efile hang dump).
// ISRs and the host helper threads (timers, pump) only take the spinlock.
static TInt Enter()
	{
	TInt irq = -1;
	if (LxSelf() && LxSelf()->iNThread && NKern::CurrentContext() != NKern::EInterrupt)
		irq = NKern::DisableAllInterrupts();
	Acquire();
	return irq;
	}

static void Leave(TInt aIrq)
	{
	Release();
	if (aIrq >= 0)
		NKern::RestoreInterrupts(aIrq);
	}

static TBool TraceFrames;		// htest --env MODEM_TRACE=1: each frame as the guest picks it up

static TUint32 ModemRead(TAny* aPort, TUint32 aOff)
	{
	TInt irq = Enter();
	TUint32 v = sybmodem_read(&Modem, (TUint)aPort, aOff, 4);
	if (TraceFrames && aOff == 0x18 && Modem.port[(TUint)aPort].count)
		{
		const ModemFrame& f = Modem.port[(TUint)aPort].fifo[Modem.port[(TUint)aPort].head];
		char line[200];
		TInt o = hsnprintf(line, sizeof line, "HMODEM rx ch %x len %u:", f.channel, f.len);
		for (TUint32 i = 0; i < f.len && i < 40 && o < 180; ++i)
			o += hsnprintf(line + o, sizeof line - o, " %02x", f.data[i]);
		hprintf("%s\n", line);
		}
	Leave(irq);
	return v;
	}

static void ModemWrite(TAny* aPort, TUint32 aOff, TUint32 aValue)
	{
	TInt irq = Enter();
	sybmodem_write(&Modem, (TUint)aPort, aOff, aValue, 4);
	Leave(irq);
	}

TInt HostedModemSmsFifo(const char* aPath);
TInt HostedModemStateFile(const char* aPath, TBool aThread);

// the Linux phone's identity (run.sh: tools/hosted/host_identity.py, ModemManager and the interfaces' addresses):
// HOST_IMEI / HOST_IMSI / HOST_WLAN_MAC / HOST_BT_ADDR put first in the board config (the core takes the first key that
// matches), so *#06#, ETel and stock ISI clients see the host's values; unset: the profile's. H-host-identity
static const char* HostIdentityConfig(const char* aConfig)
	{
	static const char* const KEnv[][2] = { { "HOST_IMEI", "modem.imei" }, { "HOST_IMSI", "sim.imsi" },
		{ "HOST_WLAN_MAC", "modem.wlan_mac" }, { "HOST_BT_ADDR", "modem.bt_addr" },
		// the grace before the modem cuts power or resets after the phone asked (tests: a slow boot, e.g. translated on
		// a TCG VM, reaches kn_efile's checks before the first-boot reset; hosted-arm64 P3a)
		{ "HOST_POWER_OFF_MS", "modem.power_off_ms" } };
	TInt n = strlen(aConfig ? aConfig : "") + 1;
	for (TUint i = 0; i < sizeof(KEnv) / sizeof(KEnv[0]); ++i)
		if (const char* v = hgetenv(KEnv[i][0]))
			n += strlen(KEnv[i][1]) + strlen(v) + 2;
	char* c = (char*)sybmodem_host_alloc_zero(n);
	if (!c)
		return aConfig;
	TInt o = 0;
	for (TUint i = 0; i < sizeof(KEnv) / sizeof(KEnv[0]); ++i)
		if (const char* v = hgetenv(KEnv[i][0]))
			if (v[0])
				o += hsnprintf(c + o, n - o, "%s=%s;", KEnv[i][1], v);
	hsnprintf(c + o, n - o, "%s", aConfig ? aConfig : "");
	return c;
	}

// the modem on the board: config = the board config string (modem.*, sim.*), replies = the reply table
// tools/device.py generates (gen/isi-replies.tab), or NULL for built-in replies only. Before boot.
TInt HostedModemAttach(const char* aConfig, const char* aReplies)
	{
	if (ModemReady)
		return KErrAlreadyExists;
	// packet data to Linux (HOST_NET_TUN, run.sh): the virtual SIM carries it (nokiatsy -> GPDS in the core), so the
	// SIM is put in, with the phone's address and resolver from run.sh; first in the string: the core takes the first
	// key that matches
	aConfig = HostIdentityConfig(aConfig);
	const char* tun = hgetenv("HOST_NET_TUN");
	if (tun && tun[0])
		{
		const char* ip = hgetenv("HOST_NET_PHONE");
		const char* dns = hgetenv("HOST_NET_DNS");
		TInt n = strlen(aConfig ? aConfig : "") + 128;
		char* c = (char*)sybmodem_host_alloc_zero(n);
		if (!c)
			return KErrNoMemory;
		TInt o = hsnprintf(c, n, "sim.present=1;");
		if (ip && ip[0])
			o += hsnprintf(c + o, n - o, "sim.ip=%s;", ip);
		if (dns && dns[0])
			o += hsnprintf(c + o, n - o, "sim.dns=%s;", dns);
		hsnprintf(c + o, n - o, "%s", aConfig ? aConfig : "");
		aConfig = c;
		}
	sybmodem_init(&Modem, &ModemHost, NULL, aConfig ? aConfig : "");
	TraceFrames = hgetenv_hex("MODEM_TRACE", 0) != 0;
	hprintf("HMODEM config: %s\n", aConfig ? aConfig : "(none)");
	TInt n = 0;
	for (TInt i = 0; i < MODEM_LATE; ++i, ++n)
		{
		Timers[n].iFn = &sybmodem_late_fire;
		Timers[n].iArg = &Modem.late[i];
		Modem.late[i].timer = &Timers[n];
		}
	Timers[n].iFn = &sybmodem_power_fire; Timers[n].iArg = &Modem; Modem.power_timer = &Timers[n++];
	Timers[n].iFn = &sybmodem_sms_fire; Timers[n].iArg = &Modem; Modem.sms_timer = &Timers[n++];
	if (aReplies && aReplies[0])
		{
		TInt fd = hsys(SYS_openat, -100, aReplies, 0, 0);
		if (fd < 0)
			return KErrNotFound;
		TInt size = (TInt)hlseek(fd, 0, 2 /* SEEK_END */);
		hlseek(fd, 0, 0);
		char* text = (char*)sybmodem_host_alloc_zero(size + 1);
		TInt got = 0;
		while (text && got < size)
			{
			TInt r = hsys(SYS_read, fd, text + got, size - got);
			if (r <= 0)
				break;
			got += r;
			}
		hsys(SYS_close, fd);
		if (!text || got != size)
			return KErrCorrupt;
		if (sybmodem_load_replies(&Modem, text) < 0)
			return KErrNoMemory;
		}
	sybmodem_reset(&Modem);
	for (TInt p = 0; p < MODEM_PORTS; ++p)
		if (TInt r = HostedIoAttach(KModemIo + p * MODEM_WINDOW, MODEM_WINDOW, &ModemRead, &ModemWrite, (TAny*)p))
			return r;
	TAny* stack = hmmap(0, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (HMAP_FAILED(stack) || hthread(&TimerThread, NULL, stack, 0x10000, &TimerThreadTid) < 0)
		return KErrNoMemory;
	ModemReady = ETrue;
	if (tun && tun[0])
		{
		TInt fd = NetOpen(tun);		// a TUN that cannot be opened: the phone runs without packet data
		if (fd >= 0 && HostedModemNetAttach(fd) != KErrNone)
			hsys(SYS_close, fd);
		}
	if (const char* fifo = hgetenv("HOST_SMS_FIFO"))
		if (fifo[0])
			HostedModemSmsFifo(fifo);		// missing: logged, the phone runs without it
	if (const char* ms = hgetenv("HOST_MODEMSTATE"))
		if (ms[0])
			HostedModemStateFile(ms, ETrue);	// no file yet: no host state until the service writes one
	// the Linux phone's hardware (host profile HOST_*; none in the test VM): logged once and skipped when missing
	const char* bat = hgetenv("HOST_BATTERY");
	const char* chg = hgetenv("HOST_CHARGER");
	const char* hap = hgetenv("HOST_HAPTICS");
	if (bat || chg || hap)
		return HostedHwInit(bat, chg, hap, ETrue);
	return KErrNone;
	}

// the host's power supply changed (hhw.cpp poll thread, tests: host threads, not nanothreads): the core sends the
// EM indication when the phone's bars or charger state differ
void HostedModemSetPower(const SybModemPower* aPower)
	{
	Acquire();
	Power = *aPower;
	PowerSet = ETrue;
	if (ModemReady)
		sybmodem_power_changed(&Modem);
	Release();
	}

TInt HostedModemReplies()		// tests
	{
	return Modem.nreplies;
	}

const char* HostedModemSms(const char* aHex)		// an incoming SMS (tests, HOST_SMS_FIFO)
	{
	TInt irq = Enter();
	const char* r = sybmodem_sms(&Modem, aHex);
	Leave(irq);
	return r;
	}

// HOST_SMS_FIFO: incoming SMS from Linux, one SMS-DELIVER TPDU in hex per line (run.sh `provision` writes the operator's
// settings message there: the Internet access point the browser needs; sydb sms-provision on QEMU). A host thread
// (no nanothread context: the modem spinlock only, as HostedModemSetPower). The FIFO is opened read-write, so writers
// coming and going never give it an end of file.
static volatile TInt SmsThreadTid;
static TInt SmsFd = -1;
static volatile TInt SmsCount[2];		// lines delivered (or held for the phone), lines refused

static void SmsLine(char* aLine)
	{
	TInt n = strlen(aLine);
	while (n && (aLine[n - 1] == '\r' || aLine[n - 1] == ' ' || aLine[n - 1] == '\t'))
		aLine[--n] = 0;
	if (!n)
		return;
	Acquire();
	const char* r = sybmodem_sms(&Modem, aLine);
	Release();
	__atomic_add_fetch(&SmsCount[r ? 1 : 0], 1, __ATOMIC_SEQ_CST);
	hprintf("HMODEM sms: %u-byte TPDU %s%s\n", n / 2, r ? "refused: " : "in", r ? r : "");
	}

static int SmsThread(void*)
	{
	hsys(SYS_prctl, 15 /* PR_SET_NAME */, "h-modemsms");
	char line[512];
	TInt len = 0;
	TBool over = EFalse;		// the line did not fit: refused whole
	for (;;)
		{
		char buf[256];
		TInt n = hsys(SYS_read, SmsFd, buf, sizeof buf);
		if (n == -4 /* EINTR */)
			continue;
		if (n <= 0)
			return 0;
		for (TInt i = 0; i < n; ++i)
			{
			if (buf[i] == '\n')
				{
				line[len] = 0;
				if (over)
					{
					__atomic_add_fetch(&SmsCount[1], 1, __ATOMIC_SEQ_CST);
					hprintf("HMODEM sms: a line over %u characters refused\n", (TUint)sizeof line - 1);
					}
				else
					SmsLine(line);
				len = 0;
				over = EFalse;
				}
			else if (len < (TInt)sizeof line - 1)
				line[len++] = buf[i];
			else
				over = ETrue;
			}
		}
	}

// after HostedModemAttach; aPath: a FIFO (or any readable file). Once.
TInt HostedModemSmsFifo(const char* aPath)
	{
	if (SmsFd >= 0)
		return KErrAlreadyExists;
	TInt fd = hsys(SYS_openat, -100, aPath, 2 /* O_RDWR */ | 0x80000 /* O_CLOEXEC */, 0);
	if (fd < 0)
		{
		hprintf("HMODEM sms: %s: %d\n", aPath, fd);
		return KErrNotFound;
		}
	SmsFd = fd;
	TAny* stack = hmmap(0, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (HMAP_FAILED(stack) || hthread(&SmsThread, NULL, stack, 0x10000, &SmsThreadTid) < 0)
		return KErrNoMemory;
	hprintf("HMODEM sms: incoming SMS from %s\n", aPath);
	return KErrNone;
	}

TInt HostedModemSmsFifoCount(TBool aRefused) { return __atomic_load_n(&SmsCount[aRefused ? 1 : 0], __ATOMIC_SEQ_CST); }	// tests

// ---- the host's SIM and radio (H-modemstate, docs/hostbridge/modemstate.md): HOST_MODEMSTATE = the modemstate file
// (run.sh: $RUN/modemstate, written by the hostbridge `modemstate` service from ModemManager), "key=value" lines parsed
// by the core (sybmodem_radio_parse). A host thread reads it every second; a change goes to the core under the modem
// spinlock (as HostedModemSetPower), which tells the phone (UICC card / PIN indications). No file: no host state, the
// board config's virtual SIM stands. The phone's offline/online requests (MTC 15 01) go to FILE.phone ("airplane=N").
static char RadioText[256];
static TInt RadioLen = -1;
static volatile TInt RadioThreadTid;
static volatile TInt RadioSeq;
static volatile TInt RadioRequests;

static void HostRadioRequest(void*, int aAirplane)
	{
	__atomic_add_fetch(&RadioRequests, 1, __ATOMIC_SEQ_CST);
	if (!RadioPath[0])
		return;
	char path[272], tmp[280], text[16];
	hsnprintf(path, sizeof path, "%s.phone", RadioPath);
	hsnprintf(tmp, sizeof tmp, "%s.phone.tmp", RadioPath);
	TInt n = hsnprintf(text, sizeof text, "airplane=%d\n", aAirplane ? 1 : 0);
	TInt fd = hsys(SYS_openat, -100, tmp, 1 /* O_WRONLY */ | 0x40 /* O_CREAT */ | 0x200 /* O_TRUNC */ | 0x80000, 0644);
	if (fd < 0)
		{
		hprintf("HMODEM modemstate: %s: %d\n", tmp, fd);
		return;
		}
	hsys(SYS_write, fd, text, n);
	hsys(SYS_close, fd);
	// renameat2 (flags 0), not renameat: Android 14+ allows renameat to apps only as a compatibility entry
	// (docs/hosted-eka2/android/seccomp-audit.md)
	hsys(SYS_renameat2, -100, tmp, -100, path, 0);
	hprintf("HMODEM modemstate: the phone asks for airplane %d\n", aAirplane ? 1 : 0);
	}

// one poll: ETrue if the file changed (tests call it directly; the thread every second)
TBool HostedModemStatePoll()
	{
	if (!RadioPath[0])
		return EFalse;
	char buf[sizeof RadioText];
	TInt n = -1;
	TInt fd = hsys(SYS_openat, -100, RadioPath, 0 /* O_RDONLY */ | 0x80000, 0);
	if (fd >= 0)
		{
		n = 0;
		for (TInt r; n < (TInt)sizeof buf && (r = hsys(SYS_read, fd, buf + n, sizeof buf - n)) > 0; n += r)
			;
		hsys(SYS_close, fd);
		}
	if (n == RadioLen && (n <= 0 || !memcmp(buf, RadioText, n)))
		return EFalse;
	SybModemRadio r;
	TBool set = n > 0 && sybmodem_radio_parse(buf, n, &r);
	Acquire();
	RadioLen = n;
	if (n > 0)
		memcpy(RadioText, buf, n);
	RadioSet = set;
	if (set)
		Radio = r;
	if (ModemReady)
		sybmodem_radio_changed(&Modem);
	Release();
	hprintf("HMODEM modemstate: sim %d airplane %d\n", set ? r.sim : -1, set ? r.airplane : -1);
	return ETrue;
	}

static int RadioThread(void*)
	{
	hsys(SYS_prctl, 15 /* PR_SET_NAME */, "h-modemstate");
	for (;;)
		{
		TInt seq = __atomic_load_n(&RadioSeq, __ATOMIC_SEQ_CST);
		HostedModemStatePoll();
		hpfutex_wait_us(&RadioSeq, seq, 1000000);
		}
	}

// aPath: the modemstate file (need not exist yet); read once now, then every second when aThread (tests poll by hand)
TInt HostedModemStateFile(const char* aPath, TBool aThread)
	{
	TInt i = 0;
	for (; aPath[i] && i < (TInt)sizeof RadioPath - 1; ++i)
		RadioPath[i] = aPath[i];
	RadioPath[i] = 0;
	RadioLen = -1;
	HostedModemStatePoll();
	hprintf("HMODEM modemstate: %s\n", RadioPath);
	if (aThread && !RadioThreadTid)
		{
		TAny* stack = hmmap(0, 0x8000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (HMAP_FAILED(stack) || hthread(&RadioThread, NULL, stack, 0x8000, &RadioThreadTid) < 0)
			return KErrNoMemory;
		}
	return KErrNone;
	}

TInt HostedModemRadioRequests() { return __atomic_load_n(&RadioRequests, __ATOMIC_SEQ_CST); }	// tests
