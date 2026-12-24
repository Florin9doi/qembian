# Nokia 6630 (RM-1): the modem's secure record storage (ISI resource 0x41), and why DRM clients hung

Static reading of `eka1/rm1/core/ROM.bin` (Ghidra) and runs, 2026-12-24. [V] = read in the code or seen in a run, [I] = inferred.
Model: `src/qemu-ngage/hw/arm/ngage_secstore.h` (the message formats are in its header comment), switched on by `secstore 41`
in the reply table. Same servers and the same protocol on the 6680, N70, N72 and N90 [V runs].

## The hang

1. UNIPERTAR.EXE is the DRM rights server ("Unipertar"). It starts at boot, and before it registers its server it asks the Wallet
   for the 32-byte key of its rights database (0x50B91D48, active object 0x50B920BC) [V].
2. WalletServer passes that to Walletsecurestorage.dll, which sends `41 08 {02 00 00000001 FFFFFFFF}` (list all records of type 2)
   to the modem from object 0x6B (0x0C on the N70, N72, N90) and waits with no timeout [V]. Our modem did not answer.
3. So UNIPERTAR stayed in its constructor: process and thread there, no server. DRMCOMMON.DLL's connect (0x50BA7618) gets
   KErrNotFound and tries 10 times, 1.5 s apart: **15 s for each DRM client**, the client's thread blocked [V]. Seen as an empty Menu
   or Profiles, and a tone list that took ~20 s.

It had nothing to do with the secure environment (SecEnv, the OMAP's secure ROM: rm1-secenv.md): that one is still absent and
UNIPERTAR does not use it at start-up.

## What the phone does now [V log]

- First start: list -> none; it makes a random key and sends `41 04` (create "DRM entry", a 72-byte encrypted body); the server registers.
- Next starts: list -> one; `41 06` (read); the server registers.
- An error instead of an empty list is no good: UNIPERTAR leaves, is started again (5 times seen) and never registers.
- DRMHELPERSERVER needs "Unipertar" too. It runs now, so the patches H-*-drmhelper (DRMHelper.dll not starting it) are gone.

The records are kept in `FLASH.secstore`, next to the phone's flash file: the rights database on the phone's flash is encrypted with that key. A
new flash starts with an empty store.

## Open doubts

- [inferred] List item bytes 8..9 are the category: the parser reads only the id, the name's length and the name.
- [inferred] Status values other than 00 and 05 (`KErrNotFound`): 03 is used for any failure, the parser makes it KErrGeneral.
- [doubt] The wallet code and PIN session (`00`, `02`, `14`, `16`, `18`), store information (`0E`), `10` and find (`12`) are not
  modelled: they get the ISI common message F0, which the DLL turns into KErrGeneral. The Wallet application is not tested.
- [doubt] Playing or installing protected content is not tested; only the servers' start and their clients' connect are.
