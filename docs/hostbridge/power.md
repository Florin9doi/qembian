# Host-bridge service `power`: battery and charger (2026-11-29)

Serves our HWRM power state plug-in `src/adaptation/hbpowerstate` (808: in place of emadaptation.dll, hack
H-power-hostbridge; the old SA/EM path is ROM variant `em-battery`). Symbian contract: src/recovered/emadaptation/README.md
"Interface our replacement must implement". Daemon side: `tools/hostbridge/services/power.py`. Marks: [V] verified,
[I] inferred / our choice.

## Messages (payload little-endian)

| type | op | payload | when |
|---|---|---|---|
| REQUEST | 1 `get` | - -> `{i32 level, i32 battery_status, i32 charging_status}` | the plug-in's construction [V] |
| NOTIFY | 2 `changed` | the same three | once after the channel opens (also a re-open at HOSTUP), then when any value differs from the last one sent on that channel [V] |
| REQUEST | other | KErrNotSupported | |

Values (-1 = unknown): level 1..7 bars; battery status 0 ok, 1 low, 2 empty; charging status -1 error, 0 not connected,
1 charging, 2 connected not charging, 4 complete (3 and 5 are never produced).

## Plug-in rules (KPSUidHWRMPowerState 0x10205041) [V: host test of inc/powerrules.h, 808 session]

key 3 only on change, key 2 on every reading with a known value, key 1 only on change; order 3, 2, 1; caches start at -1
(nothing before a value is known); no callback from construction (values arrive in RunL).

## Mapping from Linux power_supply [I: our choices]

| value | from |
|---|---|
| level | `1 + (capacity*6 + 50)/100`, capacity clamped 0..100; no/garbage capacity -> -1 |
| battery status | charger online -> 0 (a plugged charger is never "low": the H-em-host bug); else `capacity_level` Critical 2 / Low 1 / Normal-High-Full 0; else capacity <= 5 % -> 2, <= 15 % -> 1, else 0 (thresholds [I]: the 808's EM decides from its voltage model) |
| charging | charger `online` 0 -> 0; online: battery `health` not Good/Unknown -> -1, `status` Charging 1, Full 4, Not charging 2, Discharging 2, other 1; no charger node: `status` Charging/Full/Not charging = online, Discharging = offline, else -1 |

## Sources

- real (`--mode real`, the Pixel bundle's run.sh): `HOST_BATTERY` / `HOST_CHARGER` (power_supply directories, the host
  profile's `battery` / `charger`, passed to the daemon by run.sh), else the first `/sys/class/power_supply/*` of type
  Battery and the first other one with `online` (USB preferred); polled every 2 s (sysfs gives no inotify events).
- fake (QEMU sessions, tests): files in `HOSTBRIDGE_POWER_DIR`, else `<socket dir>/power_supply/{battery,charger}`
  (a sydb session: `<session>/power_supply`), created at 100 %, Discharging, charger offline; polled every 0.5 s.
  `sydb battery CAPACITY [charger|nocharger] [charging|discharging|notcharging|full] | off` writes it (and the fake
  modem's EM value, for the em-battery variant).

## Checks

`tests/hostbridge_power_test.py` (mapping at 0/5/15/16/100 %, charger on/off, statuses, missing files, garbage, notify
rules, the plug-in's publication rules compiled for the host). 808 session (QEMU), 2026-11-29, evidence in
build/evidence/power-hostbridge-2026-11-29/: icon 7 -> 3 bars at 30 %; 10 % + charger: "Charging", no "Battery low";
50 % -> 12 % unplugged: "Battery low"; 100 % Full: "Charging complete"; after `sydb hostbridge restart` the next change
arrives. Observed: unplugging at 10 % (charging 1 -> 0 and status 0 -> 1 in one update) showed the "unplug the charger"
note but no "Battery low" note [I: SysAp's choice; a later low reading re-triggers it].

On the phone (owner): with the bundle built from this ROM, `hostbridge.log` shows `power: battery ..., charger ...`
(the paths found) and one `power: level L, battery status S, charging C` line per change; the status bar follows the
Pixel's battery, plugging USB gives "Charging", unplugging the "unplug charger" note.
