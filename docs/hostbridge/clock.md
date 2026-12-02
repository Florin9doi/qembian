# Host-bridge service `clock` (built 2026-11-30; "As built" at the end)

Status: **built** (hack H-clock-hostbridge). The proposal below is kept as written; where the build differs, "As
built" says so. Service: `tools/hostbridge/services/clock.py` (replaces hostbridged's old built-in test clock). Guest:
our `clocknitzplugin.dll` (`src/adaptation/hbclock`, ECom 0x200159a7 / 0x200159a5, in ROFS3 shadowing the XIP
original). Contract served: src/recovered/clocknitzplugin/README.md "Interface our replacement must implement".

Why a plug-in and not the kernel: the kernel reads its RTC (host clock on hosted, H-rtc on QEMU) only at boot;
Symbian then runs its own tick clock and keeps the UTC offset itself. The plug-in path (clockserver ->
`User::SetUTCTime` + `RTz::SetTimeZoneL`) is the one the 808 uses for network time, so NTP corrections and zone
changes on Linux arrive the way NITZ did, and Settings > Date and time > Automatic time update keeps its meaning.

## Ops (little-endian)

| op | request | reply / notify payload | notes |
|---|---|---|---|
| 1 | - | `u64 realtime_ns` (CLOCK_REALTIME), `u64 monotonic_ns`, `i32 utc_offset_s` (incl. DST), `i32 dst_s`, `u32 flags`, `u8 tz_name_len`, `tz_name` (Olson, e.g. "Europe/Berlin", <= 64) | keeps op 1's first three fields (backwards compatible with the test op); flags bit 0 = time synchronised (NTP: `adjtimex` not `TIME_ERROR`), bit 1 = zone known |
| 2 | `u32 min_interval_ms` | NOTIFY op 1 payload | today: periodic. Proposed: notify only on a **change**: a clock step (timerfd `TFD_TIMER_CANCEL_ON_SET`), a zone/DST change (watch /etc/localtime, or the next DST transition), sync state change; plus one at once. `min_interval_ms` rate-limits |
| 3 | - | - | stop notifications |
| 4 | `u64 utc_ns` | status | set the host clock (Settings, manual time). Real mode: refuse with KErrNotSupported unless the profile allows it (Linux owns time via NTP); the guest then keeps its own offset as today. Fake mode: records it |

Errors: unknown op KErrNotSupported (-5); short payload KErrArgument (-6). No daemon: KErrNotReady (the plug-in
stays silent, the phone keeps its boot clock).

## Guest mapping (plug-in)

- On construction: `Open("clock")`, op 1 once, op 2 (e.g. 1000 ms floor) for changes.
- Each reply/notify with flags bit 0: keep `utc = realtime_ns` converted to a TTime (ns/1000 + 0x00dcddb30f2f8000
  for 1970) [I: constant to check against TTime(_L("19700000:"))], `zone = (utc_offset_s - dst_s) / 60`,
  `dst = dst_s / 60`, then `iObserver->NotifyTimeChangeL(*this)`; `GetTimeInformationL` answers from the copy
  (attr 0 TDateTime of utc, attr 2 zone, attr 1 dst).
- Zone by name: if clockserver's resolver gives no zone offline (MCC "9999", open), map `tz_name` to a Symbian
  numeric zone id (tzserver's localised zone list or a table in the plug-in) and call `RTz::SetTimeZoneL` before
  notifying.
- Gate on cenrep 0x101f876c key 1 like the original; the image's defaults must turn automatic time on.

## Daemon (real mode on the Pixel)

`time.time_ns()`, `time.monotonic_ns()`, offset/DST from `time.localtime()` (`tm_gmtoff`, `tm_isdst`), the zone
name from the /etc/localtime link; changes via `timerfd_create(CLOCK_REALTIME)` with `TFD_TIMER_CANCEL_ON_SET`
(ECANCELED on any clock step) and an inotify on /etc/localtime. Fake mode (PC, sydb sessions): a settable fake clock
(`sydb hostbridge` command to step it or change the zone) so the path is testable in QEMU.

## Tests (to write with the implementation)

tests/hostbridge_test.py: op 1 layout, op 2 notifies on a fake clock step and zone change and not otherwise, op 4
refused in real mode. Guest: a sydb session with the fake daemon: step the fake clock +1 h -> the 808's clock moves
(sydb ui status pane), change the zone -> local time and zone change, daemon down -> no change, no hang.

## As built (2026-11-30)

**Service** (`tools/hostbridge/services/clock.py`). Ops as proposed, with these differences:
- *TIME name* = the zone as the 808's tz database names it: the host's Olson name through `SYMBIAN_ZONE` (renamed and
  post-2011 zones to a 2011 zone of the same time: Europe/Kyiv -> Europe/Kiev, Europe/Astrakhan -> Europe/Samara,
  UTC -> Etc/UTC, ...; posix/ and right/ prefixes dropped). The mapping lives on the host (guest = forwarding only).
- *Subscribed from the open*: the open sends TIME once (after the open reply) and starts change detection with a
  1000 ms floor; op 2 only changes the floor (and sends one at once); op 3 stops. So a channel the LDD re-opens after
  a daemon restart (HOSTUP) gets the time without the guest asking.
- *Change detection* by polling (0.5 s fake, 1 s real): zone name, offset, DST or flags differ, or the wall clock
  moved by more than 1 s against CLOCK_MONOTONIC (a step; NTP slews do not count). Changes inside the floor are
  deferred, not dropped. timerfd/inotify left for later (Python has timerfd only from 3.13).
- *Real mode*: zone from `$TZ` (a name) or the /etc/localtime link, offsets of that zone through `zoneinfo`
  (no name: libc's `tm_gmtoff`, DST 1 h if `tm_isdst`, flag bit 1 clear); synchronised = `adjtimex() != TIME_ERROR`.
  op 4 answers KErrNotSupported.
- *Fake mode*: `HOSTBRIDGE_CLOCK_FILE`, else `<socket dir>/clock.json` = `{"offset_ns", "zone", "synced"}` (missing:
  offset 0, the PC's zone, synchronised); op 4 moves `offset_ns`. `sydb clock [show | step S | set ISO | zone NAME |
  sync on|off | reset]` writes it.

**Plug-in** (`src/adaptation/hbclock/src/hbclock.cpp`, mapping in `inc/hbclockmap.h`, plain C++ tested on the host):
open `clock` in its NewL, one active object on Notify; on a TIME with flag bit 0 (synchronised) and a time after 2000:
if the name changed, `RTz::SetTimeZoneL(CTzId::NewL(name))` (TRAPped), then `iObserver->NotifyTimeChangeL(*this)`.
`GetTimeInformationL`: attr 0 = the UTC TDateTime from `realtime_ns` (own civil-from-days, no TTime epoch constant),
attr 2 / 1 = **-1 / -1 once the zone was set by name** (clockserver's offset-only resolver cannot override it),
otherwise `(offset - dst) / 60` and `dst / 60` as the NITZ plug-in. `GetDataIfAvailableL` repeats the last TIME.
Not linked: clocktimesourceinterface.dll (its base class re-declared with the same layout; the destructor is
`REComSession::DestroyedImplementation`), hostbridge.dll (inline channel).

**Answer to the task's question [V]**: offline (MCC "9999") clocktimezoneresolver ord1 (FUN_816ff55e) takes the
offset-only path FUN_816ff508 -> FUN_816fee48: all zones of its MCC resource whose *standard* offset
(`CTzRules::InitialStdTimeOffset` now) equals the reported one, duplicates removed; a zone only when exactly one is
left, else none. Most offsets (+60 min: dozens of zones) give none, so the plug-in must set the zone by name.
`RTz::SetTimeZoneL` with a name id works on the 808 (returned 0 for Asia/Tokyo, Europe/Berlin, America/New_York, and
the Clock app showed the city).

**Gating [V, binaries + the seed's persisted cenrep]**: clockserver (FUN_816fc34e -> FUN_816fc2f8) lists and creates
the time-source plug-ins at its start when **0x101f8876 key 1** (its automatic-time switch, written by
ActivateProtocol / DeActivate; image default 1) is non-zero, and sets the time (FUN_816fcb8e) only when **0x101f8762
key 3** is non-zero: that is KCRUidStartup / KStartupFirstBoot (Startup sets it after the first boot; 1 on the seed),
not an "automatic time" key. **0x101f876c key 1** is KCRUidCoreApplicationUIs / network connection allowed (0 in
the Offline profile): the NITZ plug-in read NITZ only then; ours ignores it (Linux time is valid offline). Nothing is
patched in the image: the defaults already turn the path on. The 808 seed had 0x101f8876 key 1 = 0 (persisted on
C:), so an existing phone needs Settings > Date and time > Automatic time update switched on once.

**Verified in QEMU** (session build/sydb-clock, 2026-11-30; build/evidence/clock-hostbridge/): fake zone Europe/Berlin
at boot -> home screen 02:18 (UTC 01:18); `sydb clock step 3600` -> 03:18, Clock app "GMT +1:00 Germany";
`sydb clock zone America/New_York` -> 21:18, 29.11, "GMT -5:00 USA"; `sydb hostbridge stop` + step -> no change,
UI and clockserver alive; `sydb hostbridge start` -> 23:18 (re-open after HOSTUP). clockserver keeps the plug-in and
its channel open while it runs.

**Open**: zones whose rules changed after the 808's tz database (about 2011) show the old offset (e.g.
Europe/Moscow): send the host's rules (CTzUserData) or update the database; timerfd/inotify instead of polling;
Settings' manual time through op 4 (refused on the phone for now); the owner's Pixel check (phone-services.md).

## Bug 2026-12-01: `clock` never opened on the Pixel (task clock-not-opened-on-pixel)

The owner's Pixel showed 19:16 while Linux said 08:46 UTC; hostbridged listed the `clock` service but no channel
"clock" was ever opened (sensors, wlan did open).

- **Cause [V: seed image + QEMU]**: the 808 seed (build/seeds/nokia-808-rm807, our first boot of 2026-11-12) had
  clockserver's persisted repository `C:\private\10202be9\persists\101f8876.cre` with **key 1 = 0** (the settings array:
  key 0 = 1, key 1 = 0, key 2 = 540, key 3 the alarm tone; the ROM's `101f8876.txt` has key 1 = 1, the rest equal).
  clockserver creates the time-source plug-ins only when key 1 is set ("Gating" above), so our clocknitzplugin.dll was
  never loaded: no `HBCLOCK:` line at all in a QEMU session from that seed (2026-12-01, build/sydb-rot), and the home
  screen showed the seed's clock (19:23 at 09:5x CET). The bundle's seed is a copy of that seed, so the Pixel's drives
  had it too.
- **Not the cause [V: code]**: the daemon starting after the kernel. A channel opened while there is no daemon is kept
  by hostbridge.ldd (the open answers KErrNone, the device's KErrNotReady is swallowed) and opened again at HOSTUP
  (src/standins/hostbridge/hostbridge.cpp), and the service sends TIME on every open. On QEMU this re-open was seen
  (daemon stop/start, "Verified in QEMU" above); on the hosted kernel the same LDD runs over hhostbridge's HOSTUP
  [inferred: not traced on the Pixel].
- **Who wrote key 1 = 0** [doubt]: the persisted file appeared between the pre-wizard seed (no file) and the seed, so
  something in our first-boot run switched automatic time off (Startup's date/time query when no network time came,
  or the setup wizard) [inferred: not traced]. A factory-fresh phone (`sydb start --fresh`, a Pixel without drives that
  goes through the wizard) may end up the same way [doubt].
- **Fix**: the profile's `[[board.seed_resets]]` (docs/devices.md "Seed resets") removes that file from copies of the
  seed: tools/hosted/device-bundle.py does it on the bundle's seed, and `tools/device.py seed-reset nokia-808-rm807
  --dir build/seeds/nokia-808-rm807` did it once on the seed itself (QEMU `--seed` sessions, hosted tests). Without
  the file the ROM default (key 1 = 1) applies. Nothing in the image or in Nokia code is patched.
  [V: QEMU session from the reset seed, ROM hybrid-sensors-hostbridge.img: `HBCLOCK: open clock 0`, TIME, zone
  Europe/Podgorica set, home screen 10:09 = the PC's local time; build/evidence/clock-not-opened/]
- **Owner's Pixel after redeploying**: the phone's own drives (kept outside the bundle) still have key 1 = 0. Either
  `./run.sh reset-drives` (back to the bundle's seed: loses the phone's settings) or Settings > Date and time >
  Automatic time update on, once. Then the daemon log shows `open "clock"`, and the 808 shows Linux's time.
- Regression test: `tests/clock_not_opened_on_pixel_test.py` (the profile declares the reset, seed_reset removes only
  the declared file, the bundle applies it, the local seed has no key 1 = 0).
