# The 808 as a real phone on the Pixel 3a: services plan (2026-11-29)

Owner's priority from 2026-11-29: make the hosted 808 on the Pixel 3a (pmOS sdm670 kernel) a phone you can use.
Working today: boot, GPU/compositing (glserver --kms), touch (multitouch from evdev). Missing: everything else.
Lowest-hanging first. ROM parts may be replaced; full compatibility with the original ROM binaries is not a goal.
Code recovery (docs/recovered.md) serves this plan: recover only what a service needs.

## Direction (owner, 2026-11-29): replace Symbian's adaptation layer, not fake hardware

Symbian splits hardware-independent middleware (kept: all userland talks to it) from a per-device adaptation layer
(meant to be replaced per hardware). We recover each Nokia adaptation module fully (the exact reference for what the
middleware expects: requests, completion/cancel semantics, errors, ordering; docs/recovered.md), write our own module
with the same plug-in interface talking to Linux, and swap it in. ISI and the fake modem go away for those services.

| area | middleware (kept) | adaptation to recover and replace | Linux side |
|---|---|---|---|
| cellular | ETel server + ETel/ETelMM API + the TSY's top half (PHONETSY.TSY, COMMONTSY.DLL: all ETel objects) | the TSY's bottom half: licenseetsy.dll factory + nokiatsy.dll message router (26 ISI handlers), SAT via simatktsy (docs/research/nokiatsy-808-slices.md) | ModemManager / QMI (qrtr), call audio q6voice |
| packet data | ESock, packet-service API, IP interface | the TSY's packet part + data path | MM bearer, rmnet/ipa (or TUN until then) |
| LTE/4G (new) | ETelMM API: no LTE network mode in the S^3 SDK | our TSY reports LTE: an appended enum value + the status-pane indicator | MM access technology |
| battery, charger, startup, accessories | SSM / SysAp | SA services (sastartupservice, saaccessoryservice, battery/charging; ISI today) | power_supply |
| lights, vibra, power | HWRM server | HWRM plug-ins / salightsservice (LightDrv), haptics ISI plug-in | sysfs backlight, KMS DPMS, evdev FF |
| sensors | sensor framework | SSY plug-ins | IIO: accelerometer, magnetometer, ambient light, proximity, barometer (pmOS wiki: working) |
| audio | MMF / DevSound | audio adaptation (RAPIDO DSP today) | ALSA |
| camera | ECam | ECam plug-in (VideoCore today) | libcamera (camss) |
| Wi-Fi | WLAN engine (wlmserver), connection settings, WLAN UI, IP interface | WLAN driver pair wlanldd.ldd (165 KB, 802.11 MAC) + wlanpdd.pdd (395 KB chip driver) | wpa_supplicant (ath10k) for scan/join/keys, a tap device for Ethernet frames |
| Bluetooth | Symbian BT host stack (protocol module, L2CAP/RFCOMM, BT server, profiles) | HCI transport h4plushciv2_hctl.dll + vendor init (contract hctl-bc02-transport known) | raw HCI to btqca through an HCI user channel (BlueZ must not own the controller) |

Underneath: one generic **host-bridge** (a small LDD + a hosted device model; per service a request/reply channel;
QEMU answers the same channel with fakes for tests) that every replacement plug-in uses. Core built 2026-11-29 (docs/hosted-eka2/host-bridge.md "As built": device, hostbridge.ldd/.dll, hostbridged). Order: host-bridge first,
then the smallest adaptations (lights/vibra, battery/charging), then the TSY in slices (registration + SIM, SMS,
packet data, voice), Wi-Fi, audio, Bluetooth, camera.

Done 2026-11-29 on the 808: lights, vibra and haptics through our HWRM plug-ins over the host bridge (src/adaptation/hwrmbridge, docs/hostbridge/light.md, haptics.md; H-hwrm-hostbridge; ROM variant `hwrm-isi` keeps the stopgaps). Owner check on the Pixel: Settings > Display > Brightness moves the backlight; the screen dims after the backlight time-out and goes dark (panel off) at the lock time-out, Menu key wakes; taps buzz; hostbridge.log shows `light:` / `haptics:` lines.

Stopgaps (2026-11-29, to be replaced by the above): the lightldd stand-in on a syborg light device (#1 below) and the
fake-modem hooks for vibra and battery (#2, #3) give working brightness, vibration and battery soon; marked in
docs/hacks.md as interim.

## State at the end of 2026-11-29 (start here in a new session)

Done (committed; QEMU-verified, NOT yet checked on the Pixel):
- host-bridge core (ba46223): device in QEMU + hosted board, hostbridge.ldd / RHostBridge, tools/hostbridge/hostbridged.py
  (started by sydb sessions and by the bundle's run.sh, needs python3 on the phone); hosted suite 31/31.
- battery over the host-bridge (0a2415a): our HWRM power-state plug-in swapped in place of emadaptation (blob at
  0x80360000), daemon service tools/hostbridge/services/power.py (power_supply); default on the 808; the old fake-modem
  path is ROM variant `em-battery`.
- backlight + screen off (46ffbc9, stopgap H-light-sa: lightldd stand-in -> syborg light device -> sysfs + glserver DPMS).
- vibra (5f78868, stopgap H-vibra-hook: fake-modem 1C 9E / 1C 67 -> evdev FF_RUMBLE).
- lights/vibra/haptics over the host-bridge (5a8dbac): our lightsadaptation/vibraadaptation/hapticsadaptation DLLs in ROFS3
  (profile key [[rom.rofs_add]]) shadow the stock XIP plug-ins; daemon services light.py (sysfs backlight + glserver panel
  power via GLCHAN) and haptics.py (evdev FF); default on the 808; the stock plug-ins + stopgaps are ROM variant `hwrm-isi`.
  The backlight/vibra stopgaps (46ffbc9, 5f78868) remain only in that variant and on other phones.
- the Pixel bundle builds with all of it (device-bundle.py --rom nokia-808-rm807 --host google-sargo, checked 2026-11-29);
  deploy with tools/hosted/pixel/deploy.sh (section "Deploy and manual test checklist").
- recovered adaptation contracts: lights/vibra/haptics plug-ins, battery set, nokiatsy slice a (src/recovered/, docs/recovered.md).

Owner checks on the Pixel: the sections below (#1, #2/#3) and docs/hostbridge/power.md; build the bundle with
`python3 tools/hosted/device-bundle.py --rom nokia-808-rm807 --host google-sargo`, then on the phone `sudo ./run.sh build-gl`
and `sudo KMS=1 ./run.sh`. First fix the [inferred] paths in platform/hosts/google-sargo.toml (`ls /sys/class/power_supply`).

Night 2026-11-30 (unattended, static research; nothing deployed): contracts recovered for
- clock: clocknitzplugin.dll is the seam (clockserver's only time source); build task clock-hostbridge-plugin.
- audio: rawhwdevice (PCM) and, for every format, aamdaif.dll's link factory (compressed audio is decoded on the ARM,
  so all audio reaches the link as PCM); volume = audiostreamcontrolplugin (policy plug-in, per-stream gains + ramp);
  route via ADS (follow-up audio-route-ads); build tasks pixel-audio-hwdevice / audio-aamdaif-replacement,
  hostbridge-pcm-ring.
- internet: the fake modem already carries packet data; hosted net hooks are empty -> pixel-internet-tun-hosted
  (~150 lines host C++); later our BCA (bcatoisc recovered) over a host-bridge `net` service (hb-bca-net).
- cellular: nokiatsy slices a (merged), b (SMS), the 7 needed CustomAPI IPCs; ISI direct clients inventoried
  (identity only via the TSY; SAServer ch 35 must follow the real SIM: pixel-sa-modem-state); slice c (packet data)
  in progress at the end of the night.
Audio 2026-12-01 (pixel-audio-hwdevice, done): our aamdaif.dll (ROM blob) routes the audio engine's mixed output and
capture to the host-bridge `audio` service (docs/hostbridge/audio.md); QEMU-verified play (WAV, AAC, ringtone preview)
and record; in the Pixel bundle via ROM variant `pixel` (host profile [bundle] rom_variant); QEMU default ROM unchanged.
Next (registry objective pixel-phone; `python3 tools/registry.py tasks --ready`): the build tasks above, keys/lock/power
menu, then linuxtsy slice a over ModemManager when the owner opens cellular.

State 2026-11-30 keys/lock/power menu (task pixel-keys-lock; QEMU-verified, NOT yet checked on the Pixel): the 808's
power-key path works (it was never missing: the smoke test's "Power, OK on the first item" did not fit the 808's touch
menu; profile now `switch_off = "hold"`). Pixel buttons are mapped by evdev name from the host profile
(platform/hosts/google-sargo.toml [[buttons]] -> bundle gl/buttons.txt -> glserver --buttons, buttons.h); tap = lock,
hold = power menu (one Device2 press: a held key switched the 808 off after ~1.5 s, fixed), Vol +/- = volume bar.
Owner checks: rows 10, 10b, 10c below (rebuild the bundle and `sudo ./run.sh build-gl`).

State 2026-11-30 clock (task clock-hostbridge-plugin, H-clock-hostbridge; QEMU-verified, NOT yet checked on the Pixel): our
clocknitzplugin.dll (src/adaptation/hbclock, ROFS3) takes Linux's UTC time and zone from the host bridge's `clock`
service (docs/hostbridge/clock.md); it sets the zone by its Olson name (clockserver finds none from an offset offline),
clockserver sets the time. Changes on Linux (NTP step, zone, DST) arrive within ~1 s. Default on the 808; the NITZ
path is ROM variant `clock-nitz`. Needs Settings > Date and time > Automatic time update on (off on phones made from the
seed). Owner check: row 12.

State 2026-11-30 internet (task pixel-internet-tun-hosted, net.md (c1); VM-verified, NOT yet checked on the Pixel): the
hosted fake modem's packet data goes to a Linux TUN `sym0` with NAT (run.sh makes and removes it; host profile
`net_*`; `NET=0` off); with it the phone has the virtual SIM (network "qembian"). The access point comes from the
operator settings SMS: `sudo ./run.sh provision` while the phone runs, then Messaging > the message > Options > Save.
Tests kn_modemnet / kn_modemtun (a real TUN in the VM); QEMU 808 still loads example.com over slirp. Owner check: row 11.

State 2026-12-01 identity (tasks pixel-identity-source, pixel-radio-addresses; QEMU-verified, NOT yet checked on the
Pixel): run.sh runs tools/hosted/host_identity.py (IMEI/IMSI from ModemManager `mmcli`, WLAN MAC / BD address of the
profile's `wlan_if` / `bt_if`) and passes HOST_IMEI/IMSI/WLAN_MAC/BT_ADDR to the kernel; hmodem.cpp puts them first in
the fake core's config, so *#06#, ETel and stock ISI clients (1B 23 wlanhwinit, 1B 17 BT initialisor) see the Pixel's
values; missing ones stay the profile's (H-host-identity, H-radio-addr). linuxtsy will take the same values from
`host_identity.identity()` in the bridge daemon. Fixed: *#06# showed 14 digits (sub-block length). Owner check: row 13.

State 2026-12-01 SIM/radio (task pixel-sa-modem-state, docs/hostbridge/modemstate.md; QEMU-verified, ModemManager side
NOT checked on the Pixel): SAServer's channel 35 decides SIM present/absent from UICC 8C 03 + 8C 05, PIN from 8C 0B and
the TSY's PIN check, then 53 00; offline is Symbian's own setting (15 01 {01} only when going online) [V trace]. The
hostbridge `modemstate` service (ModemManager over busctl on the phone; `sydb modemstate sim=absent|present|pin
airplane=0|1` in QEMU) writes `modemstate`, which the fake core answers channel 35 from (H-modemstate); the phone's
offline/online requests go back to ModemManager. No file = as before. Plan to replace sastartupservice's ISI part in
modemstate.md 3. Owner check on the Pixel: `cat $RUN/modemstate` matches `mmcli -m 0` (SIM, lock, power state).

State 2026-12-01 location (task pixel-location-build, H-location-hostbridge; QEMU-verified with the fake source, in the
808's default ROM, so in the next Pixel bundle; ModemManager side NOT checked; old path ROM variant `location-npe`): lbsroot + lbsgpslocmanager run
on the QEMU 808 and load agpsnpeintegmodule.dll [V serial log]; the stock NPE (locationengineserver) dies "ME_DRV failed".
Our agpsnpeintegmodule.dll (src/adaptation/hblocation, ROFS3) gets fixes from the host bridge's `location` service
(docs/hostbridge/location.md "As built"): `sydb location set|replay|off` in QEMU, ModemManager Location (GPS raw + NMEA)
over busctl on the phone. loctest.exe gets the fix through the default proxy (AGPS PSY) and the GPS PSY 0x101fe98a, and
1 s tracking along an NMEA replay (also across hostbridged restarts and a skewed GNSS clock). Owner check: row 14.

State 2026-12-01 sensors (task pixel-sensors-build, H-sensors-hostbridge; QEMU-verified with the fake service, in the
Pixel's ROM variant `pixel`, NOT in the default ROM; iio-sensor-proxy side NOT checked on the phone): our accssy /
magnetometer_ssy / prxssy / alsssy (src/adaptation/hbsensors, ROFS3) feed the 808's sensor server from the host bridge's
`sensors` service (docs/hostbridge/sensors.md "As built"): `sydb sensors set orientation right-up` turns the QEMU home
screen to landscape through the stock context-framework rule; proximity, light, magnetometer and XYZ reach clients
(senstest.exe). On the phone: iio-sensor-proxy claims over D-Bus, re-claimed after a proxy restart. Owner check: row 16.

State 2026-12-01 packet-data BCA (task hb-bca-net, net.md "(a) as built", H-net-hostbridge; QEMU-verified with the fake
daemon, opt-in ROM variant `net-hostbridge`, NOT in the default ROM or the Pixel bundle): our bcatoisc.dll carries rawip's
datagrams over the host bridge's `net` service (pulled RECV batches, TX, re-open after a daemon restart); nokiatsy + the
fake modem still activate the context. Ping and DNS through it in a QEMU session. Still open: real TUN mode end to end,
run.sh handing the TUN to the daemon, DOWN in the guest. Owner check: row 15 (after linuxtsy).

State 2026-12-01 Wi-Fi (task pixel-wlan-driver, docs/hostbridge/wlan.md, H-wlan-hostbridge; QEMU-verified with fake APs, NOT
yet on the Pixel): the 808's own WLAN engine, Wi-Fi app and eapol run over our LDD "wlan" (the 808's channel contract,
recovered: src/recovered/wlanldd, wlmserversrv, wlannif) and the host-bridge `wlan` service; the scan list, the WPA2 key
query, handshake and browsing work in QEMU; in the default ROM, hence in `pixel`. Real mode = NetworkManager's scan list
and saved passphrases + a TUN with NAT: run.sh makes it (syw0, 10.0.4.0/24, beside packet data's sym0; task
wlan-pixel-bundle, built 2026-12-01, not run on the Pixel yet; WLAN=0 ./run.sh: none).

State 2026-12-01 Bluetooth (task pixel-bt-hci-transport, docs/hostbridge/bt.md, H-bt-hostbridge; QEMU-verified with the
scripted controller, NOT yet on the Pixel): the 808's own stack (bt_v2.prt, Nokia's CoreHCI, the initialisor with its TI
script) runs over our HCTL (h4plushciv2_hctl.dll, recovered contract: src/recovered/h4plushciv2_hctl) and the host-bridge
`bt` service, which answers the chip's vendor commands itself; Bluetooth on, *#2820# and a device search work in QEMU
(variants `bt-hostbridge` and `pixel`). Real mode = the HCI user channel on hci0: BlueZ must release the controller
first (bt.md "Pixel"). Pairing and profiles: owner check row 18.

State 2026-12-01 camera (tasks pixel-camera, pixel-camera-device; docs/hostbridge/camera.md, H-camera-hostbridge; in the
`pixel` variant since pixel-camera-device; QEMU-verified with the fake source, NOT yet on the Pixel): our cameraplugin.dll (src/adaptation/hbcamera; the 808's ECam
plug-in identity, contract recovered whole in src/recovered/cameraplugin) over the host-bridge `camera` service: the
808's own camera app shows the viewfinder (a GCE background surface, 320x240 at 15 fps in message mode, no ring needed)
and its photo lands as a JPEG in E:\DCIM and Photos (ROM variant `camera-hostbridge`). Real mode = libcamera through
GStreamer's libcamerasrc (untested; install.sh adds the packages); without a usable libcamera the service reports no
camera and the 808's camera app shows its own "error opening Camera" screen instead of dying (QEMU-verified: no camera,
libcamera tools missing, daemon not up at boot, camera back later). Owner check rows 19 and 19b.

State 2026-12-01 idle screen (docs/research/808-idle-screen.md "As built", H-idle-band; QEMU + unit-tested, NOT yet
checked on the Pixel): at idle the 808's big-clock screensaver uses Belle's partial display mode (DisplayDriver ctl 7/8/9,
now programmed by the d_display stand-in: profile `partial_belle = 1`), then switches the display light off. The board
passes the band to the GL server (GLCHAN_W_PARTIAL); host profile `panel = "oled"` (google-sargo) keeps the panel on at
`idle_brightness` % (default 5) showing only the band, the key strip black and inert; `panel = "lcd"` (the default) and
no partial mode: DPMS off as before. Leaving partial mode or the light coming back: the full screen.

## Deploy and manual test checklist (Pixel 3a)

Deploy (phone on USB, pmOS, ssh key ~/.ssh/pixel3a; first time on a phone: tools/hosted/pixel/install.sh there):
```
tools/hosted/pixel/deploy.sh --check     # what the phone has (python3, rsync, power_supply names, haptics FF)
tools/hosted/pixel/deploy.sh             # build the 808 bundle (--host google-sargo), sync, build-gl, restart, wait
```
The phone's drives stay (`/var/lib/qembian/nokia-808-rm807`); logs: `/run/qembian/{phone,gl,hostbridge}.log`.
If `--check` shows other power_supply names than platform/hosts/google-sargo.toml, fix the toml (or rely on power.py's
search of /sys/class/power_supply) and deploy again.

### Manual test checklist

| # | check | expected | if not |
|---|---|---|---|
| 1 | boots to the 808 home screen | home screen on the panel, touch works | gl.log / phone.log (deaths) |
| 2 | Settings > Display > Brightness: min, default, max | panel dims/brightens (`cat /sys/class/backlight/ae94000.dsi.0/brightness`) | hostbridge.log `light:` lines (the slider sends a sensor sensitivity 1..100 used as the level) |
| 3 | leave untouched (Settings > Themes > Screen saver > **None**) | dims at the backlight time-out (a touch relights it), goes dark at the lock time-out (`glserver: kms: panel off` in gl.log); the **Menu key** wakes it (a touch does not, as on the real 808) | gl.log (DPMS), hostbridge.log `light:` |
| 3b | idle: big clock stays lit, buttons dark (stock screen saver; leave untouched ~2.5 min) | the dim big clock band stays on the panel, everything else black, the Call/Menu/End strip black and touches on it do nothing; the band moves a little each minute; the Menu key restores the full screen and the strip | gl.log `glserver: panel idle (partial band only)` / `panel lit`; phone.log `SYBSTUB: DisplayDriver partial display (Belle)`; hostbridge.log `light: op=off ... panel=idle`; `panel dark` instead = the host profile is not `panel = "oled"` (run.sh's glserver line: `--panel oled`) |
| 4 | tap keys / UI with touch feedback on | short vibration pulses | hostbridge.log `haptics:`; the daemon needs read-write on the `drv2624:haptics` event device; `/proc/bus/input/devices` FF bits |
| 5 | Settings > Profiles > vibra on, incoming alert / profile vibra test | vibration while the alert runs | same |
| 6 | battery icon at boot | bars follow the real capacity (1 + capacity*6/100 of 7) | hostbridge.log `power:` lines; power_supply names |
| 7 | plug USB charger | "Charging" note, no "Battery low"; icon animates | hostbridge.log; `cat /sys/class/power_supply/*/online` |
| 8 | unplug | "unplug charger" note | |
| 9 | (if the battery is full) | "Charging complete" | |
| 10 | power key short press (tap) | keys and screen lock (the 808's lock slider, EStdKeyDeviceF; the screen goes dark); a second tap unlocks | gl.log `glserver: input: 3 buttons from .../buttons.txt` and the `/dev/input/eventN "pm8941_pwrkey" buttons` lines; a `no evdev device named` line = the profile's name is wrong (`/proc/bus/input/devices`) |
| 10b | power key held (0.7 s or longer, any length) | the 808's power menu (offline, power save, lock phone, Switch off): never a switch-off by holding; Switch off from the menu | as 10; logind must ignore the key (install.sh) |
| 10c | Volume + / - in the Music player (or a call) | the volume bar at the top moves up / down; nothing on the home screen (as on the 808) | as 10: `"gpio-keys" buttons` (Vol+), `"pm8941_resin" buttons` (Vol-) |
| 10d | Settings > Profiles > ringtone preview (bundle built with --host google-sargo: ROM variant `pixel`) | the speaker plays the ringtone | hostbridge.log `audio:` lines (`op=open`, `op=close secs=`); an `open ... failed` line: ALSA card/PCM (`cat /proc/asound/cards`, HOST_ALSA_PCM), UCM speaker routing (docs/hostbridge/audio.md) |
| 12 | Settings > Date and time: Automatic time update **on** (once); then the clock in the status pane and Clock app; then on Linux `sudo timedatectl set-timezone Asia/Tokyo` (and back) | the 808 shows Linux's time and its zone city (Clock app: "GMT +x:00", city); after the zone change the time and city follow within ~2 s | hostbridge.log (`open "clock"`), phone.log `HBCLOCK:` lines (`TIME ... zone NAME`, `SetTimeZoneL 0`); a `SetTimeZoneL -1` = a zone name the 808 does not know (add it to SYMBIAN_ZONE in tools/hostbridge/services/clock.py); no `HBCLOCK: open` = the switch is off (clockserver did not load the plug-in) |
| 11 | 808 browser opens a page on the Pixel (Wi-Fi up on Linux): `sudo ./run.sh provision` once, Messaging > Configuration message > Yes > Options > Save; then Web > http://example.com/ | "qembian" network, the page loads; run.sh prints `qembian: packet data on sym0 (... DNS x.x.x.x, NAT nft)` | phone.log `HMODEM net:` / `GPDS:` lines (context active, data out/in); `ip -s link show sym0` counters; `nft list table ip qembian`; DNS: `NET_DNS=1.1.1.1 ./run.sh` if resolv.conf has only a local stub; `NET=0` to start without it |
| 13 | dialer: `*#06#` (and `cat /run/qembian/identity.log`) | the Pixel's own 15-digit IMEI (`mmcli -m any -K \| grep imei`); identity.log names imei/imsi/wlan_mac/bt_addr or `(profile)` | identity.log says `imei (profile)`: ModemManager has no modem (`mmcli -L`); `IDENTITY=0 ./run.sh` = profile values; WLAN/BT addresses show only once those paths run (not yet) |
| 14 | Linux: `mmcli -m any --location-status` shows gps-raw/gps-nmea available; outdoors, open Maps (or `loctest.exe`) | Maps shows the Pixel's GNSS fix (blue dot where you are) | hostbridge.log `location: START`, `location: FIX` lines; `location: no ModemManager modem with a Location interface` = MM without GNSS (qrtr/QMI LOC): fallbacks in location.md; phone.log `HBLOC:` lines |
| 15 | (with linuxtsy, ROM variant net-hostbridge, run.sh giving the daemon `HOSTBRIDGE_NET_TUN=sym0`) 808 browser opens a page | page loads; hostbridge.log `net: open "100Int_<n>"`, phone.log `HBBCA: link up` and tx/rx lines | phone.log `HBBCA: OPEN failed` (no daemon / no TUN: hostbridge.log `net: TUN`), `RECV -18: opening again` repeating (daemon down) |
| 16 | rotate the Pixel (home screen, then e.g. Photos): the 808 UI turns; turn back: portrait. (proximity: cover the top of the phone in a call: the screen goes dark, uncover: lit) | landscape on right-up (top of the phone to the left), portrait back; hostbridge.log `sensors: op=subscribe accel`, phone.log `HBSSY acc: orientation 4` / `1` | hostbridge.log `sensors: no system bus` / `iio-sensor-proxy not reachable` (`systemctl status iio-sensor-proxy`, `monitor-sensor`); `ClaimAccelerometer: ...` errors (pmaports issue 3702); no `HBSSY` lines = ROM without the variant (bundle needs `--host google-sargo`) |
| 17 | (run.sh prints `qembian: Wi-Fi data on syw0 (10.0.4.1/24, phone 10.0.4.15, DNS ..., NAT nft)` at start; `ip addr show syw0` while it runs) Settings > Connectivity > WLAN (or the Wi-Fi app): the list shows the networks around the Pixel; pick the one Linux is on, type its password, then Web > a page over that WLAN access point; then once with a wrong password | the networks of `nmcli dev wifi list` (2.4 GHz only: the 808 has no 5 GHz); "Connected"; the page loads; a wrong password: the 808's own error (it asks for the key again) | hostbridge.log `wlan:` lines: `TUN syw0 open` (else `real mode without HOSTBRIDGE_WLAN_TUN` = WLAN=0 or run.sh's `Wi-Fi data set-up failed`), `scan: N networks`, `CONNECT`, `EAPOL to/from`, `4-way handshake done`; a failed join ends in `4-way handshake failed: ...`: `message 2 with a wrong MIC` = the password, `no EAPOL frame from the station at all` = not the password (MAC/driver: the `EAPOL to <MAC>` lines must name the Pixel's own wlan0 MAC, `ip link show wlan0`, which run.sh gives the kernel and the daemon as HOST_WLAN_MAC), `no passphrase on the host` = NetworkManager has none for that SSID (`HOSTBRIDGE_WLAN_PSK_FILE`); phone.log `SYBWLAN:` lines |
| 18 | (BlueZ released: `sudo rc-service bluetooth stop; sudo btmgmt --index 0 power off`, then run.sh) Settings > Bluetooth on (answer Yes to the offline question), visibility "shown to all", Paired devices > search; pair with a nearby phone or headset, then send a file (Gallery > Share > Bluetooth) | Bluetooth "On"; *#2820# = the Pixel's address; the search lists the devices around; pairing asks for / shows a PIN; the file arrives | hostbridge.log `bt: hci0 user channel: [Errno 16]` = BlueZ still has it; `[Errno 1]` = no root; `bt: open (real, ...)` then `bt: command ...` lines = the controller talks; phone.log `HBBT:` lines (power on, OPEN, tx/rx) |
| 19 | (bundle built with --host google-sargo: ROM variant `pixel` has H-camera-hostbridge; `sudo sh install.sh` once more for the camera packages: libcamera-tools, libcamera-gstreamer, gstreamer-tools, gst-plugins-base, py3-pillow; Linux check first: `cam --list` names the cameras) camera app (camera key held, or Menu > Camera): viewfinder from the Pixel's rear camera, take a photo; open Photos | the viewfinder moves with the scene; the photo appears in Photos and in E:\DCIM\100NOKIA | hostbridge.log `camera: backend libcamera`, `libcamera cameras: ...` (else `libcamera not usable: <what is missing>`), `camera: reserved 0`, `viewfinder 320x240`, `still ...: N bytes`; `camera: gst: ...` lines and `no frames (exit N)` = libcamerasrc did not stream (black viewfinder); phone.log `HBCAM:` lines (reserve, VF_START, frame counts, capture) |
| 19b | (only if 19 fails on libcamera, or before installing the packages) open the camera app | the 808's own "error opening Camera" screen (warning sign); no crash, the app can be left and opened again; with `{"backend": "fake"}` in /run/qembian/camera.json (next to hostbridge.sock; restart run.sh) the viewfinder shows colour bars and a photo works (the guest path without libcamera) | phone.log `HBCAM: Reserve: no camera on the host (INFO -1): -44`; no `cameraapp.exe ... Panic KERN-EXEC 3`; hostbridge.log `libcamera not usable: ...` names the missing tool or package |

Report back with the table rows that failed and the three logs.

## The bridge, in one picture

```
 Symbian side (unchanged per service)          hosted board (src/hosted/variant)          Linux on the Pixel
 ───────────────────────────────────           ─────────────────────────────────          ────────────────────
 phone servers / plug-ins (HWRM, SSM, TSY, ...)
   │ ISI (fake modem core) or our LDD/PDD
   ▼
 syborg device registers  ── HostedIoRead/Write ──►  device model  ── epoll/sysfs/ioctl ──►  power_supply, backlight,
                         ◄── HostedRaiseIrq ──────                                         evdev FF, ALSA, QMI, TUN
```

- Every service = (a) the Symbian contract it must satisfy (ISI messages from the fake modem core, or our stand-in
  LDD/PDD on a syborg device), (b) one host model in src/hosted/variant backed by a Linux interface, (c) a fake of
  the same model in QEMU, so the driver path is testable on the PC (sydb sessions) before it reaches the phone.
- Host paths come from a host profile, never hard-coded: a `[host]` table in the device bundle (sargo: backlight
  `ae94000.dsi.0`, haptics = the evdev device named `drv2624:haptics`, power_supply names, ALSA card/PCM), so another
  Linux phone is a new profile, not new code.
- One epoll thread in the hosted board for all Linux sources (evdev touch already works this way).

## Services, in order

**Order from 2026-12-01 (owner):** Wi-Fi inside Symbian (#12) next, then Bluetooth (#10), then camera (#11). Cellular
(#9): reverse engineering and preparation only (nokiatsy slice e, then simatktsy); linuxtsy waits until the owner
wants SIM testing.

| # | service | Symbian contract (what exists) | Linux source (sargo) | work | size |
|---|---|---|---|---|---|
| 1 | backlight, screen off/on | **done on QEMU + hosted (2026-11-29), phone check open**: SALightsService LightDrv requests (docs/research/808-salights-lightdrv.md) -> lightldd stand-in (`api = "sa"`) -> syborg light device (KHwBaseSensor + 0x800); screen off = display light 0 (no d_display call) | /sys/class/backlight/ae94000.dsi.0 (max 1023) [verified]; screen off = KMS DPMS in glserver | `hlight.cpp` writes HOST_BACKLIGHT/brightness; GLCHAN_W_PANEL -> glserver DPMS (steps below) | small |
| 2 | vibra | HWRM haptics -> ISI 1C 9E (touch feedback: op 04/05 IVT effects; op 1C/1E sweeps), HWRM vibra -> savibraservice -> ISI 1C 67 (docs/research/haptics-isi-808.md, em-battery-808.md 4) | evdev FF_RUMBLE on `drv2624:haptics` [verified device] | **done 2026-11-29 (interim, H-vibra-hook)**: modem-core decode -> host hook `vibra`; hosted `hhw.cpp` uploads/plays one FF_RUMBLE effect; QEMU: `sydb vibra`, serial `ISCPEER: vibra on ...` [V: 808 QEMU taps]; on-device check below | small |
| 3 | battery level, charger state | EM server 0x17: 17 0A/08 queries + indication 17 21 read by saemservice (contract: docs/research/em-battery-808.md) | power_supply (qcom_fg battery, smbx usb) [inferred names] | **done 2026-11-29 (interim, H-em-host)**: host hook `power_supply`; hosted polls sysfs every 2 s, QEMU `sydb battery`; bars, charging note, "charging complete" note follow [V: 808 QEMU]; on-device check below | small-medium |
| 4 | keys and lock | hboard keys (power, volume) | pm8941 pwrkey, resin (vol-), gpio-keys (vol+) [verified] | **done 2026-11-30 (pixel-keys-lock)**: buttons by evdev name from the host profile ([[buttons]], glserver --buttons); tap = lock (EStdKeyDeviceF), held 0.7 s = one EStdKeyDevice2 press = power menu, Vol +/- = EStdKeyInc/DecVolume (volume bar in Music) [V: 808 QEMU, same scan codes and timing]; Pixel check rows 10-10c | small |
| 5 | clock | modem time (RAPUYAMA time kept) / RTC | Linux system time (NTP over Wi-Fi), rtc_pm8xxx | modem-core time replies from the host clock | small |
| 6 | internet | packet data over the fake modem (N8 packet-data notes) | Linux owns Wi-Fi (ath10k) and later cellular data; a TUN device + NAT | fake GPRS context whose packets go to TUN: every Symbian app gets a network | medium |
| 7 | audio out | hsnd sound sink (hosted) behind our audio stand-ins | ALSA card (q6asm, cs35l36 amp) [inferred]; UCM routing on sargo is partial in mainline | hsnd -> ALSA PCM; routing via the profile | medium |
| 8 | sensors | accelerometer/proximity/ALS stand-ins (QEMU syborg-sensor) | IIO: accelerometer, magnetometer, ambient light, proximity, barometer work on sargo (pmOS wiki, owner 2026-12-01; the earlier "none on mainline" was a wrong guess) | **built 2026-12-01** (H-sensors-hostbridge, variant `pixel`): our four SSYs over the host-bridge `sensors` service (iio-sensor-proxy on D-Bus), QEMU-verified, phone check row 16 | medium |
| 9 | cellular: SMS, then voice | TSY speaks ISI to the fake modem core | modem via QMI (qrtr; ModemManager/libqmi), call audio via q6voice | ISI<->QMI in the modem core: network/SIM/SMS first, voice later | large |
| 10 | Bluetooth | BT stack over HCI (BC02 HCTL, docs/research/hctl-bc02-808.md) | Linux HCI (btqca) via an HCI user channel | **built 2026-12-01** (H-bt-hostbridge, variants `bt-hostbridge` and `pixel`): our HCTL under the 808's CoreHCI and initialisor over the host-bridge `bt` service (docs/hostbridge/bt.md); QEMU-verified with a scripted controller (on, *#2820#, search); phone check row 18 | large |
| 11 | camera | VideoCore camera stack (omitted) | camss + libcamera (imx363/imx355) | **built 2026-12-01** (H-camera-hostbridge, variants `camera-hostbridge` and `pixel`): our ECam plug-in over the host-bridge `camera` service (docs/hostbridge/camera.md); QEMU-verified with a test pattern (viewfinder, photo in Photos) and the no-camera path (error screen, no crash); phone check rows 19, 19b | large |
| 12 | Wi-Fi inside Symbian | WLAN LDD/PDD (omitted) | NetworkManager / wpa_supplicant (scan list, saved passphrases) + a TUN with NAT | **built 2026-12-01** (H-wlan-hostbridge, default ROM, so also `pixel`): our LDD "wlan" + empty "wlan.phys" PDD under the 808's own engine, Wi-Fi app and eapol, over the host-bridge `wlan` service (docs/hostbridge/wlan.md); QEMU-verified with fake APs (scan, WPA2 join, browser); on the phone run.sh makes the data path's TUN (syw0, NAT; task wlan-pixel-bundle 2026-12-01, not run on the Pixel yet); phone check row 17 | large |

Each row gets a registry task (objective `pixel-phone`); RE only where the Symbian contract is not known yet
(#3 EM messages, #6 packet-data context path, #9 the ISI services the TSY needs).

## First steps

1. Host profile `[host]` + the epoll source helper in the hosted board (tests in src/hosted/tests).
2. Backlight + DPMS (#1), vibra (#2), battery (#3) together: all three are small and verifiable on the phone in one
   session (brightness slider, vibration on keypress/notification, battery icon follows the charger).
3. Keys/lock (#4) and clock (#5) checks in the same session.

Phone access for tests: docs/hosted-eka2/pixel-3a.md (USB network, ssh; the owner plugs the phone in).

## On-device check for #2 (vibra) and #3 (battery, charger)

808 battery since 2026-11-29: the default ROM reads it through the host bridge (`power` service, docs/hostbridge/power.md;
H-power-hostbridge): look in `$RUN/hostbridge.log` for the `power:` lines instead of the `HHW: power supply` ones. The
steps below are the EM path (ROM variant `em-battery`, H-em-host).

Code: `src/qemu-syborg/hw/arm/syborg_modem_core.c` (decode, EM replies, indication 17 21; host hooks `vibra` and
`power_supply` in `SybModemHost`), `src/hosted/variant/hhw.cpp` (Linux side), `hmodem.cpp` (wiring). The kernel process
needs `HOST_HAPTICS`, `HOST_BATTERY`, `HOST_CHARGER` in its environment: build the bundle with
`python3 tools/hosted/device-bundle.py --rom nokia-808-rm807 --host google-sargo` (docs/hosted-eka2/pixel-3a.md).

1. Before starting the phone, check the [inferred] paths of `platform/hosts/google-sargo.toml` on the Pixel:
   `ls /sys/class/power_supply/` (battery and USB charger names), `cat /sys/class/power_supply/*/capacity`,
   `cat /sys/class/power_supply/*/status`, `cat /sys/class/power_supply/*/online`. Fix the profile if the names differ
   (the code reads `<battery>/capacity`, `<battery>/status`, `<charger>/online`; a missing file is logged once as
   `HHW: <path> missing: keeping the default` and the 808 keeps 7/7 bars, no charger).
2. Vibra device: `cat /proc/bus/input/devices` must list `N: Name="drv2624:haptics"` with `B: FF=` bits; the kernel
   process must be able to open its `/dev/input/eventN` read-write (group `input`, or run as root). Its log line is
   `HHW: vibra: /dev/input/eventN ("drv2624:haptics")`; `no evdev device named ...` = not found or not writable.
3. Start the 808. Log lines to look for: `HHW: power supply: battery ..., charger ...` and
   `HHW: power supply: capacity N%, charger 0/1, status S` (one at start, one per change).
4. Vibra: unlock and tap icons / the Menu key area: each tap is a ~30 ms full-strength pulse (touch feedback, haptics
   op 05; serial `ISCPEER: vibra on magnitude 10000 ms 30 (1c 9e op 05)`). Also try Settings > Profiles > (profile)
   > Vibrating alert on, then a ringing alarm or an incoming-call test if available: HWRM vibra arrives as 1C 67
   (start with intensity, stop) and plays until its stop (capped at 30 s).
5. Battery: the status-bar icon shows `1 + capacity*6/100` bars of 7 (the battery at 20% -> 2 bars, "save energy"
   note at the low end). Plug the USB charger: within 2 s the "Charging" note and the charging icon; unplug: the
   "unplug charger to save energy" note. At 100% with status `Full` the 808 shows "Charging complete".
6. If the icon does not follow: `HHW:` lines (paths), then the serial `ISCPEER: ch 35 EM indication: ...` lines (the
   modem sent it) and the 808's P&S `0x10205041` keys 1 (bars), 2, 3 (charging status: 0 none, 1 charging, 4 complete).

## Service #1 on the phone: what to check (owner, 2026-11-29)

Done and tested on the PC: the 808's brightness setting and its backlight time-out reach the light device (QEMU:
`syborg-light: target 0 level N` / `panel off` in the session's qemu.err; hosted: kn_light, and the hosted 808 boot logs
`HOSTED: light: display level 153`). Not yet seen on the Pixel: the sysfs write and DPMS. Steps:

1. Build the bundle with the host profile and copy it as usual (docs/hosted-eka2/pixel-3a.md):
   `python3 tools/hosted/device-bundle.py --rom nokia-808-rm807 --host google-sargo`
2. On the phone: `sudo ./run.sh build-gl` (glserver changed: panel power), then `sudo KMS=1 ./run.sh`.
3. `grep 'HOSTED: light' /tmp/qembian/phone.log`: expect `host backlight /sys/class/backlight/ae94000.dsi.0,
   max_brightness 1023`, then at the home screen `display level 153 -> .../brightness = 614/1023`;
   `cat /sys/class/backlight/ae94000.dsi.0/brightness` should say 614.
4. Settings > Phone > Display > Brightness: drag to minimum and maximum: the panel gets dimmer/brighter; the log shows
   levels 77 (= 309/1023) and 255 (= 1023). (Minimum and maximum are the 808's own values 6 and 20; if 255 is too
   bright or 77 too dim, change `full` in the 808's `[[standins]] lightldd` config: no code change.)
5. Leave the phone untouched for ~45 s (backlight time-out 30 s): dims (levels 128, 64), then `panel off` in
   phone.log and `glserver: kms: panel off` in /tmp/qembian/gl.log; the panel goes dark. Touch the screen or press a
   key: `panel on`, the picture comes back. If the panel stays black after "on", or DPMS fails ("glserver: kms:
   DPMS" with an error, or "no DPMS property"), run with backlight only: the off is then just brightness 0 - report
   gl.log.

