// kn_modemtun: the fake modem's packet data through a real Linux TUN, as run.sh gives it on the Pixel (docs/hostbridge/
// net.md (c1)): the test re-executes itself with HOST_NET_TUN=qtun0, HOST_NET_PHONE, HOST_NET_DNS in its environment
// (the bundle's kernel process environment), so HostedModemAttach opens /dev/net/tun with a 32-bit TUNSETIFF on the
// arm64 kernel and puts the virtual SIM in with the phone's address and resolver. The child gives the interface
// 10.0.2.2/24 itself (run.sh's `ip addr add`), then:
// - the context activation reports the address and resolver from the environment (CONTEXT_ACTIVATE_IND 0A)
// - a UDP datagram Linux sends to 10.0.2.15 reaches the guest as one RX_DATA frame (src 10.0.2.2, payload intact)
// - a UDP datagram the guest sends to 10.0.2.2:6000 reaches a Linux socket bound there (Linux's IP stack took it)
// Skips when the VM kernel has no TUN (CONFIG_TUN, src/hosted/linux/hosted.config).
#include "modemio.h"


static void SockAddr(TUint8* aOut, TUint8 a, TUint8 b, TUint8 c, TUint8 d, TUint16 aPort)	// sockaddr_in
	{
	memset(aOut, 0, 16);
	aOut[0] = 2;		// AF_INET
	aOut[2] = aPort >> 8; aOut[3] = aPort & 0xff;
	aOut[4] = a; aOut[5] = b; aOut[6] = c; aOut[7] = d;
	}

static TInt IfIoctl(TInt aSock, TUint32 aReq, const char* aName, const TUint8* aAddr, TUint16 aFlags)
	{
	TUint8 ifr[40];
	memset(ifr, 0, sizeof ifr);
	memcpy(ifr, aName, strlen(aName));
	if (aAddr)
		memcpy(ifr + 16, aAddr, 16);
	else
		*(TUint16*)(ifr + 16) = aFlags;
	return hsys(SYS_ioctl, aSock, aReq, ifr);
	}

static TInt Child()
	{
	HCHECK(HostedBoardInit(NULL, NULL) == KErrNone, "board");
	HCHECK(HostedModemAttach(NULL, NULL) == KErrNone, "modem attached with HOST_NET_TUN in the environment");
	HCHECK(HostedModemNetAttach(0) == KErrAlreadyExists, "the TUN was opened by the attach (packet data present)");
	Wr(KIntEnable, 1);

	// run.sh's `ip addr add 10.0.2.2/24 dev qtun0; ip link set qtun0 up`
	TInt s = hsys(SYS_socket, 2 /* AF_INET */, 2 /* SOCK_DGRAM */, 0);
	HCHECK(s >= 0, "an AF_INET socket (%d)", s);
	TUint8 sa[16];
	SockAddr(sa, 10, 0, 2, 2, 0);
	HCHECK(IfIoctl(s, 0x8916 /* SIOCSIFADDR */, "qtun0", sa, 0) == 0, "address 10.0.2.2");
	SockAddr(sa, 255, 255, 255, 0, 0);
	HCHECK(IfIoctl(s, 0x891c /* SIOCSIFNETMASK */, "qtun0", sa, 0) == 0, "netmask /24");
	HCHECK(IfIoctl(s, 0x8914 /* SIOCSIFFLAGS */, "qtun0", NULL, 0x1 /* IFF_UP */) == 0, "up");

	TUint32 data = 1 << 8 | 3, ctl = 2 << 8 | 7;
	ActivateContext(data, ctl);
	TUint8 m[2048], pkt[2048];
	TUint32 kind, ch;
	TBool ind = EFalse;
	for (TInt n; (n = Frame(m, kind, ch)) >= 0; )
		if (kind == RX_DELIVER && n >= 36 && m[3] == 0x31 && m[9] == 0x0a)
			{
			// {cid, nsb 3, 04 08 00 04 ip, 0D 08 00 04 dns, 0E ...}
			const TUint8 ip[4] = { 10, 0, 2, 15 }, dns[4] = { 10, 0, 2, 9 };
			ind = !memcmp(m + 16, ip, 4) && !memcmp(m + 24, dns, 4);
			}
	HCHECK(ind, "CONTEXT_ACTIVATE_IND: phone 10.0.2.15, DNS 10.0.2.9 (HOST_NET_PHONE / HOST_NET_DNS)");

	// Linux -> phone
	SockAddr(sa, 10, 0, 2, 15, 5000);
	const char* hello = "hello from linux";
	HCHECK(hsys(SYS_sendto, s, hello, 16, 0, sa, 16) == 16, "sendto 10.0.2.15:5000");
	TInt got = DataFrame(m, ch, 3000);
	HCHECK(got == 20 + 8 + 16 && ch == data && m[9] == 17 && m[12] == 10 && m[15] == 2 && m[19] == 15 &&
	       !memcmp(m + 28, hello, 16), "the guest got Linux's datagram from 10.0.2.2 on its data channel (%d)", got);

	// phone -> Linux
	TInt r = hsys(SYS_socket, 2, 2, 0);
	SockAddr(sa, 10, 0, 2, 2, 6000);
	HCHECK(hsys(SYS_bind, r, sa, 16) == 0, "a Linux socket on 10.0.2.2:6000");
	TInt n = Udp(pkt, 20 + 8 + 12, 0x51ed, EFalse, 6000);
	memcpy(pkt + 32, "from phone", 8);
	Send(data, TX_DATA, pkt, n);
	TUint8 rx[64];
	got = -11;
	for (TInt t = 0; t < 3000 && got == -11; ++t)
		{
		got = hsys(SYS_recvfrom, r, rx, sizeof rx, 0x40 /* MSG_DONTWAIT */, 0, 0);
		if (got == -11)
			hsleep_us(1000);
		}
	HCHECK(got == 12 && rx[0] == 0 && rx[1] == 0 && rx[2] == 0x51 && rx[3] == 0xed && !memcmp(rx + 4, "from pho", 8),
	       "Linux received the guest's datagram through the TUN (%d)", got);
	htest_note("stats: tx %u, rx %u, rx dropped %u", NetStat(ENetTx), NetStat(ENetRx), NetStat(ENetRxDropped));
	return htest_done();
	}

int main(int argc, char** argv)
	{
	if (argc > 1 && !strcmp(argv[1], "child"))
		return Child();
	TInt fd = hsys(SYS_openat, -100, "/dev/net/tun", 2, 0);
	if (fd < 0)
		{
		htest_note("no /dev/net/tun (%d): skipped (CONFIG_TUN in src/hosted/linux/hosted.config)", fd);
		return htest_done();
		}
	hsys(SYS_close, fd);
	TInt pid = hfork();
	if (pid == 0)
		{
		const char* args[] = { "kn_modemtun", "child", NULL };
		const char* env[] = { "HOST_NET_TUN=qtun0", "HOST_NET_PHONE=10.0.2.15", "HOST_NET_DNS=10.0.2.9", NULL };
		hexecve("/proc/self/exe", args, env);
		hexit(99);
		}
	TInt code = hwait(pid);
	HCHECK(code == 0, "the child (the kernel process with HOST_NET_* set) passed (exit %d)", code);
	return htest_done();
	}
