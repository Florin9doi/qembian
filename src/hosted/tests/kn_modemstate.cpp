// kn_modemstate: the host's SIM and radio on the hosted board (H-modemstate, docs/hostbridge/modemstate.md): the
// modemstate file (HOST_MODEMSTATE, written by the hostbridge `modemstate` service) read by hmodem.cpp and turned into
// the fake modem's start-up answers on the SA server's channel 35 (UICC 8C 03 card status, 53 00 security state, MTC
// 15 02 / 15 16) and indications (8C 05 card, 8C 0B PIN); no file = the board config's virtual SIM (as before); the
// phone's offline request (15 01 {0A}) written to FILE.phone.
#include <kernel/kern_priv.h>
#include "modemio.h"

extern TInt HostedModemStateFile(const char* aPath, TBool aThread);
extern TBool HostedModemStatePoll();
extern TInt HostedModemRadioRequests();

static void Put(const char* aPath, const char* aText)
	{
	TInt fd = hsys(SYS_openat, -100, aPath, 0x41 | 0x200, 0644);	// O_WRONLY|O_CREAT|O_TRUNC
	hsys(SYS_write, fd, aText, strlen(aText));
	hsys(SYS_close, fd);
	}

static TInt Get(const char* aPath, char* aOut, TInt aMax)
	{
	TInt fd = hsys(SYS_openat, -100, aPath, 0, 0);
	if (fd < 0)
		return -1;
	TInt n = hsys(SYS_read, fd, aOut, aMax - 1);
	hsys(SYS_close, fd);
	aOut[n > 0 ? n : 0] = 0;
	return n;
	}

// the next delivered ISI frame (log frames skipped): its length or -1
static TInt Next(TUint8* aOut)
	{
	TUint32 k, c;
	TInt n;
	while ((n = Frame(aOut, k, c)) >= 0)
		if (k == RX_DELIVER)
			return n;
	return -1;
	}

// send RES ID {a, b} with tid 0x33 on aCh
static void Ask(TUint32 aCh, TUint8 aRes, TUint8 aId, TUint8 aA, TUint8 aB)
	{
	TUint8 req[12] = { 0x00, 0x00, 0x00, aRes, 0x06, 0x00, (TUint8)(aCh & 0xff), 0x00, 0x33, aId, aA, aB };
	Send(aCh, TX_SEND, req, sizeof req);
	}

// the card status the 8C 04 answer carries (sub-block 0001 [sb+7]), or -1
static TInt CardStatus(TUint32 aCh)
	{
	Ask(aCh, 0x8c, 0x03, 0xc5, 0x00);
	TUint8 m[2048];
	TInt n = Next(m);
	return n >= 24 && m[3] == 0x8c && m[9] == 0x04 ? m[23] : -1;
	}

int main(int, char**)
	{
	Put("/tmp/kn_modemstate.tab", "8C 03 04 12 C5 00 00 00 00 01 00 01 00 08 00 00 00 23\n");	// the 808's no-card line
	hsys(SYS_unlinkat, -100, "/tmp/kn_ms", 0);
	hsys(SYS_unlinkat, -100, "/tmp/kn_ms.phone", 0);
	HCHECK(HostedBoardInit(NULL, NULL) == KErrNone, "board");
	HCHECK(HostedModemAttach("sim.present=1", "/tmp/kn_modemstate.tab") == KErrNone, "modem (virtual SIM in)");
	HCHECK(HostedModemStateFile("/tmp/kn_ms", EFalse) == KErrNone, "modemstate file (not there yet)");
	const TUint32 ch = 1 << 8 | 35;
	Send(ch, TX_OPEN, NULL, 0);
	const TUint8 subs[6] = { 0x8c, 0x05, 0x8c, 0x0b, 0x8c, 0x26 };	// SAServer's UICC subscriptions [V log]
	Send(ch, 2, subs, sizeof subs);
	Drain();

	// no file: the board config stands (SIM ready, NORMAL)
	HCHECK(CardStatus(ch) == 0x21, "no modemstate file: the virtual SIM's card is ready (21)");
	Drain();
	TUint8 m[2048];
	Ask(ch, 0x15, 0x02, 0x00, 0x00);
	TInt n = Next(m);
	HCHECK(n >= 12 && m[9] == 0x65 && m[10] == 0x01, "no file: MTC state NORMAL (%02x)", n >= 12 ? m[10] : 0);
	Drain();

	// SIM taken out on the host: CARD_IND C8 to the subscriber, then the no-card answer
	Put("/tmp/kn_ms", "sim=absent\nairplane=0\n");
	HCHECK(HostedModemStatePoll(), "poll sees the new file");
	n = Next(m);
	HCHECK(n == 16 && m[3] == 0x8c && m[9] == 0x05 && m[10] == 0xc8, "sim=absent: CARD_IND {C8} (%d %02x)", n,
	       n > 10 ? m[10] : 0);
	HCHECK(!HostedModemStatePoll(), "unchanged file: no change");
	HCHECK(CardStatus(ch) == 0x23, "sim=absent: card status 23 (no card, from the table)");
	Ask(ch, 0x53, 0x00, 0x00, 0x00);
	HCHECK(Next(m) < 0, "sim=absent: 53 00 unanswered (as the no-card phone)");

	// put back in: CARD_IND C4
	Put("/tmp/kn_ms", "sim=present\n");
	HostedModemStatePoll();
	n = Next(m);
	HCHECK(n == 16 && m[9] == 0x05 && m[10] == 0xc4, "sim=present again: CARD_IND {C4}");
	Drain();

	// PIN: PIN_INFO enabled, a wrong and a right code (UICC_PIN_REQ 11, sub-block 08 {key, 02, len, digits})
	Put("/tmp/kn_ms", "sim=pin\npin=2468\n");
	HostedModemStatePoll();
	Drain();
	Ask(ch, 0x8c, 0x09, 0x17, 0x00);
	n = Next(m);
	HCHECK(n >= 24 && m[9] == 0x0a && m[20] == 0x40 && m[21] == 3, "sim=pin: PIN_INFO enabled (40), 3 tries");
	TUint8 v[28] = { 0x00, 0x00, 0x00, 0x8c, 22, 0x00, 35, 0x00, 0x34, 0x09, 0x11, 0x01, 0x00, 0x00, 0x00, 0x01,
		0x08, 0x0c, 0x01, 0x02, 0x04, '1', '2', '3', '4', 0x00, 0x00, 0x00 };
	Send(ch, TX_SEND, v, sizeof v);
	n = Next(m);
	HCHECK(n >= 24 && m[9] == 0x0a && m[11] == 0x01 && m[22] == 0x63 && m[23] == 0xc2, "wrong PIN: 63 C2");
	v[21] = '2'; v[22] = '4'; v[23] = '6'; v[24] = '8';
	Send(ch, TX_SEND, v, sizeof v);
	n = Next(m);
	HCHECK(n >= 12 && m[9] == 0x0a && m[11] == 0x00, "right PIN: OK");
	n = Next(m);
	HCHECK(n == 16 && m[9] == 0x0b && m[10] == 0x84, "right PIN: PIN_IND {84 verified}");

	// airplane: the 15 02 answer before the phone asked; the phone's own request goes to FILE.phone
	Put("/tmp/kn_ms", "sim=present\nairplane=1\n");
	HostedModemStatePoll();
	Drain();
	Ask(ch, 0x15, 0x02, 0x00, 0x00);
	n = Next(m);
	HCHECK(n >= 12 && m[9] == 0x65 && m[10] == 0x0a, "airplane=1: MTC state RF_INACTIVE (%02x)", n >= 12 ? m[10] : 0);
	Drain();
	Ask(ch, 0x15, 0x16, 0x00, 0x00);
	n = Next(m);
	HCHECK(n >= 12 && m[9] == 0x79 && m[11] == 0, "airplane=1: RF status off");
	Drain();
	Ask(ch, 0x15, 0x01, 0x01, 0x00);
	n = Next(m);
	char t[64];
	HCHECK(n >= 10 && m[9] == 0x64 && HostedModemRadioRequests() == 1 && Get("/tmp/kn_ms.phone", t, sizeof t) > 0
	       && !memcmp(t, "airplane=0", 10), "phone asks NORMAL: 64 and FILE.phone airplane=0 (%s)", t);

	// file removed: back to the board config
	hsys(SYS_unlinkat, -100, "/tmp/kn_ms", 0);
	HCHECK(HostedModemStatePoll(), "file gone: a change");
	Drain();
	HCHECK(CardStatus(ch) == 0x21, "file gone: the virtual SIM again");
	return htest_done();
	}
