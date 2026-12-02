# Host-bridge service `modemstate`: SIM and radio state (task pixel-sa-modem-state)

The 808's SA server (saserver.exe, sastartupservice through saiscservice) reads the SIM and radio state at start-up
over ISI channel 35, straight from the modem, not through ETel. On the Pixel the TSY (linuxtsy) will report
ModemManager's SIM; channel 35 must say the same, or the phone shows "Insert SIM card", asks no PIN or a wrong one,
or starts in the wrong state. This service carries ModemManager's SIM/radio state to the fake modem core (QEMU and
hosted), which answers channel 35 from it. Hack entry: docs/hacks.md H-modemstate (interim: until the ISI part of
sastartupservice is replaced, plan below).

## 1. What decides the state at start-up [V: 808 in QEMU, isolated sessions, 2026-12-01; IPC/ISI trace in serial.log]

Channel 35 (saserver.exe::SystemAdaptation) subscribes to `8C 05`, `8C 0B`, `8C 26` (UICC card / PIN / application
indications), `17 21`, `1C 37`, `1C 42`, `3E 48`. **It does not subscribe to MTC `15 C0`.** Its start-up sequence:

| t (s) | request on ch 35 | answer | decides |
|---|---|---|---|
| 4 | `15 02` MTC_STATE_QUERY | `65 {state, state}` + `15 C0` | nothing visible: with RF_INACTIVE (0A) the boot is the same, only the self-test phase is shorter |
| 4.7 | `19 0A` RTC | time (pixel-clock) | |
| 20 | `35 02 / 35 00` self-test | OK | |
| 25..41 | `8C 03 {C5}` UICC card status | `04`, sub-block 0001 `[sb+7]`: **21 ready / 24 → present; 01, 12, 22, 23 → no card; 20 → wait for an indication; other → asked again** (sastartupservice 0x80f32b02 [V code]) | SIM present / absent |
| after 04 | `8C 05 {C4}` CARD_IND (ready) | | |
| PIN | `8C 0B {81, key}` PIN_IND required (to the TSY's channel) | the TSY raises EPin1Required → the PIN query | PIN-locked |
| after PIN | `8C 0B {84}` PIN_IND verified (ch 35 subscribed) | SAServer then sends `53 00` | |
| | `53 00` security state | `53 01 {00, 00}` ([10] stored at state +0x20 [V]; meaning of other values not needed [I]) | security check passed |
| | `15 01 {01}` MTC_STATE_REQ NORMAL — only when Symbian goes online | `64` | RF on |

KPSUidStartup (0x101F8766): KPSSimStatus (0x31) 101 usable / 102 readable (card seen, PIN pending) / 104 not
present; KPSGlobalSystemState (0x41) 104 → 109 NormalRfOn or 110 NormalRfOff.

Seen per case:
- **SIM absent** (table answer status 23): 31 = 104, 41 = 104 → 110; 53 00 is never sent.
- **SIM present**: `04 {.. 21}`, `05 {C4}`, `53 00 → 01 {00}`: 31 = 101; then the stored offline setting decides
  (query "Offline mode was being used. Use offline mode again?").
- **PIN-locked**: `04 {.. 21}`, `05 {C4}`, `0B {81}` → "PIN code:" query; the TSY's `8C 09 11` with sub-block
  `0008 len 0C {key 00, 02, 04, digits}`; wrong → `0A {11, 01}` + sub-block 0020 SW `63 C2` → "Code error"; right →
  `0A {11, 00}` + `0B {84}` → `53 00` → 31 = 101 → `15 01 {01}` → 41 = 109.
- **SIM removed while running**: `8C 05 {C8}` → 31 = 104, global note "Insert SIM card".
- **Airplane / offline**: decided by Symbian's own stored setting (CoreApplicationUIs network-connection-allowed),
  not by the modem: with the modem reporting RF_INACTIVE at boot the 808 still went online (`15 01 {01}`, 109).
  Going online sends `15 01 {01}`; **starting offline sends no MTC request at all** (41 = 110 with nothing on any
  channel). A runtime switch to offline sends `15 01 {0A}` [I: the real N8's `01 {0A}` → `65 {0A 0A}`, not driven
  here: the 808's power menu did not open in the session].

So: SIM present/absent/PIN come from the UICC card status, the card and PIN indications and the TSY's PIN check;
the radio state goes the other way (Symbian → modem), and only when Symbian goes online or changes at runtime.

## 2. The service and the hook (as built)

```
ModemManager (real) / sydb modemstate (fake)
      |  tools/hostbridge/services/modemstate.py
      v
  <dir>/modemstate  "sim=absent|present|pin|puk  airplane=0|1  pin=  puk="   (no file = no host state)
      |  read every 0.5 s (QEMU syborg_modem.c, property syborg-modem.modemstate) / 1 s (hosted hmodem.cpp, HOST_MODEMSTATE)
      v
  fake modem core (syborg_modem_core.c): hook radio_state -> 8C 03 / 8C 09 / 53 00 / 15 02 / 15 16 answers,
      sybmodem_radio_changed -> 8C 05 {C8 removed | C4 ready}, 8C 0B {84} (PIN given on the host side)
      |  hook radio_request on 15 01 {0A | 01}
      v
  <dir>/modemstate.phone  "airplane=N"  -> the service's start(): fake: into the state file; real: ModemManager Enable
```

- **No file** (every session that was never stepped, and the Pixel without ModemManager): the board config's virtual
  SIM (`[sim] present`) and the reset MTC state stand: the behaviour before this service.
- **sim**: `absent` overrides `sim.present=1` (every SIM answer is the no-card one); `present` turns on the virtual
  SIM without `[sim]` (its IMSI/network defaults); `pin` / `puk`: PIN1 enabled (PIN_INFO `40`, tries), PIN_IND 81/82
  after the card status, UICC_PIN_REQ 11 verify / 12 unblock checked against `pin` (default 1234) / `puk` (default
  12345678), three wrong PINs block (`69 83`, PIN_IND 82). Network registration is answered as for a ready SIM even
  before the PIN [I: a real modem would not register yet].
- **airplane**: the MTC state reported by `15 02` / `15 16` / `15 C0` before the phone asked for one (RF_INACTIVE
  0A when 1); after the phone's own `15 01` its request stands. The phone's `15 01 {0A/01}` goes to the host
  (`modemstate.phone`), so the Linux radio follows Symbian's offline mode.
- **Guest clients** (none yet; for linuxtsy and the sastartupservice replacement): op 1 GET `{i8 sim, i8 airplane,
  u16 0}`, NOTIFY op 2 on change, op 3 AIRPLANE `{u8}`, op 4 VERIFY_PIN (fake only). Contract in the module's docstring.
- **Real mode**: every 2 s ModemManager over `busctl --json` (first modem's Sim, UnlockRequired, State,
  StateFailedReason, PowerState) → the state file; `modemstate.phone` → `Modem.Enable(false/true)`. Untested on the
  Pixel (todo: check against mmcli on the device; `Sim.SendPin` for op 4).

Commands: `sydb modemstate [sim=absent|present|pin|puk] [airplane=0|1] [pin=CODE] [puk=CODE] | off` (prints the state
and the phone's last request); the daemon's log has `modemstate:` lines, serial.log `ISCPEER: ... SIM: UICC ...` and
`host modemstate: sim N airplane N` lines.

Tests: `tests/modem_unit_test.py` HostModemState (core: every flow above, runtime changes, parsing, harness flag
regression), `tests/hostbridge_test.py` ModemStateService + `Daemon.test_modemstate_phone_request_without_channel`
(module `start` hook of hostbridged), `src/hosted/tests/kn_modemstate.cpp` (hosted board: file → answers,
indications, PIN, airplane, FILE.phone, file removed).

## 3. Plan: replace sastartupservice's ISI part

sastartupservice.dll (SA server plug-in, uid3 of the 808 module list; 299 functions, ~13 KB) translates SSM
start-up adaptation commands into ISI on channel 35 and ISI indications into SSM events (`saserver` ord5 messages
0x10005 with event ids 100/0x65/0x66/0x67). Replacing it removes channel 35's SIM/MTC traffic and this hack:

1. **Recover the contract** (docs/recovered.md flow, slice around the message dispatcher (around 0x80f30d94, the 0x8c/0x10004/0x10019 switch) and the SIM state
   object 0x80f30e84..0x80f30f36): the SSM commands it serves (self-test, SIM present/usable/changed/owned, security
   state, RF on/off, set state, language, alarm/charging start-up reason) with their completion values and the events
   it raises on card/PIN indications (C1/C8 removed → 0x66/0x67 [V 0x80f320fa]). Also the non-SIM ISI it sends
   (`1B 29 / 1B 2E` product data, `19 0A / 19 19` RTC, `35 00 / 35 02` self-test, `1C 38`): keep them answered by
   constants in the replacement.
2. **Write ours** (`src/adaptation/hbstartup`, same DLL name/uids/ECom registration, isolated from EPL): SIM status from
   the `modemstate` service (GET + NOTIFY: absent → ESimNotPresent and the removed events, pin/puk → readable until
   verified, present → usable); security state from the same (PIN verified = linuxtsy's VerifySecurityCode result, so
   the PIN is asked once, by ETel); RF state requests → op 3 AIRPLANE (and so ModemManager); self-test OK; time from
   the `clock` service. Swap it in like the HWRM plug-ins (`[[rom.rofs_add]]` if XIP, else ROFS replace).
3. **Agree with linuxtsy**: both read the same ModemManager object; linuxtsy's `Modem.UnlockRequired` drives
   EPin1Required, ours the start-up SIM state; one PIN entry (ETel) unlocks both through ModemManager.
4. **Then remove** the channel-35 parts of the fake core's host state (keep the core's virtual SIM for QEMU sessions
   without the plug-in) and H-modemstate; the `modemstate` service stays as the source.

## Open doubts

- The meaning of `53 01 [10]` values other than 00 (stored at state +0x20) [doubt: only 00 was seen].
- Whether the 808 sends `15 01 {0A}` on a runtime switch to offline [doubt: inferred from the real N8's `01 {0A}` ->
  `65 {0A 0A}`; not driven here, the 808's power menu did not open in the session].
- The real modem's MTC state at reset: the core starts NORMAL; starting offline sends no request, so a real modem
  probably boots RF-inactive [inferred] [doubt: check on the N8/808 CMT emulation].
