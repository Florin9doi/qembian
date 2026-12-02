# Bluetooth inside Symbian: the 808's own stack over the host bridge (task pixel-bt-hci-transport)

Status: built 2026-12-01 (hack H-bt-hostbridge), in the ROM variants `bt-hostbridge` (QEMU test) and `pixel`; the
default ROM keeps the original HCTL (which cannot load: no BC02 driver) and H-bt-ondemand. QEMU-verified [V,
build/evidence/bt-hctl/]: Settings > Bluetooth switches on (the 808's own init script runs to the end), *#2820# shows
the BD address 02:51:4d:00:00:02 (the fake modem's, written by the initialisor), a device search lists the fake
"qembian headset" with its headset icon, a stopped daemon turns Bluetooth off instead of hanging and a power-on
without a daemon fails cleanly. Not verified: the hosted kernel, the Pixel's controller (real mode), pairing and any
profile [doubt: owner check, row below].

## The 808's Bluetooth stack, top to bottom [V: src/recovered/ READMEs]

```
btui.exe / btengsrv.exe (BT engine: power, visibility, pairing UI)                kept
bt_v2.prt in the ESock Bluetooth worker (c32exe ESock_Bt): L2CAP, RFCOMM, SDP, AVDTP  kept
"!HCISrv" HCI server, power control                                                kept
h4plushciv2_corehci.dll: Nokia's CoreHCI (ECom 0x1027407a / 0x102736de)           kept
   h4plushciv2_initialisor.dll (0x1027407d): ISI 1B 17 BD address from the modem, an embedded TI WiLink
   init script (312 vendor commands), page/inquiry scan activity, TI FC06 write BD address        kept
   h4plushciv2_qdp.dll                                                              kept
-------------------------------------------------------------------------- replaced here
h4plushciv2_hctl.dll (ECom 0x102056b9 / 0x102056be): H4+ over the BC02 UART
BC02.LDD + bc02_uart1.pdd (TI chip on a UART with Nokia's H4+ baud handshake)       not in our ROM
```

## The seam (decision, with evidence)

Replaced: the HCTL only. Our `h4plushciv2_hctl.dll` (src/adaptation/hbbt) has the original's name, dll uid and
implementation uid; it shadows the XIP original from ROFS3 and the firmware's ECom registration is kept. Why there:
- The HCTL boundary is small and fully recovered (src/recovered/h4plushciv2_hctl, hctl_base, the CoreHCI slice):
  four interfaces, H4 framing, one frame at a time, power on/off with a state observer.
- CoreHCI and the initialisor stay the phone's own. CoreHCI needs four HCTL interfaces (0x102736E9 HCI,
  0x1027407F hard reset, 0x102797AB power, 0x102797AC Nokia's H4+ vendor interface; it panics "CoreHCI" 0 without
  three of them) [V corehci slice].
- The initialisor needs only commands and events plus the chip bytes of the vendor interface (first byte high nibble
  3 = TI, else post-reset fails KErrNotSupported) [V initialisor slice]. Its 313 vendor commands (OGF 0x3F) are the
  TI chip's: the `bt` service answers each with Command Complete status 0 and never forwards one, so the same stack
  runs on a scripted controller (QEMU) and on the Pixel's Qualcomm controller, which Linux (btqca) has already
  loaded with its own firmware.
- Rejected: BC02 LDD/PDD stand-ins (the H4+ handshake, baud switching and the TI script would all have to be faked
  below the HCTL for nothing); a replacement CoreHCI (16 KB, the power control and HCI server live there).

## Our pieces

| piece | where | what |
|---|---|---|
| HCTL | src/adaptation/hbbt/src/hbhctl.cpp (`h4plushciv2_hctl.dll`, build.sh) | the four interfaces; writes forwarded as H4 packets (TX, one at a time: channels closed while a frame is out, as the original); one RECV kept outstanding, its batch demuxed to the event / ACL / SCO observers (hbbtmap.h); power on = OPEN, off = CLOSE; chip bytes 0x30 / 0x00 [inferred: any 0x3X]; type-8 vendor frames refused (KErrNotSupported) |
| hctl_base import library | src/adaptation/hbbt/imports/hctl_base.def | ordinals 15 (constructor) and 17 (destructor), as the original imports; capabilities = hctl_base's (0x1e5b6) |
| service `bt` | tools/hostbridge/services/bt.py, _btfake.py | fake: a scripted BR/EDR controller (2.1 + EDR features, inquiry in all three result modes, remote names, connections refused); real: the HCI user channel |
| ROM | `[[rom.rofs_add]] hack = "H-bt-hostbridge"`; variants `bt-hostbridge`, `pixel` also omit H-bt-ondemand | the ESock Bluetooth worker starts at boot again (on demand, btengsrv's StartProtocol got KErrBadName and it died -28 [V IPC trace, build/evidence/bt-hctl/baseline-btengsrv-ipc.txt]) |
| tool fix | tools/device.py `rom_file_edits` | a variant's omit_patches now leaves out `[[rom.file_edits]]` of that hack (test FileEditsHonourOmit) |

## Service protocol (`bt`, little-endian)

| op | payload | reply |
|---|---|---|
| 1 OPEN | - | `u8 flags (bit 0 real), bdaddr[6]` (HCI order). Powers the controller up (real: binds the user channel and sends HCI_Reset itself, its Command Complete not passed on: CoreHCI never sends one). KErrNotFound / KErrInUse (BlueZ has it) / KErrPermissionDenied |
| 2 TX | one H4 packet (type 1/2/3 + HCI packet) | KErrNone; KErrArgument (length field wrong, unknown type); KErrNotReady before OPEN; KErrDisconnected after DOWN. Vendor commands (OGF 0x3F) answered here |
| 3 CLOSE | - | KErrNone; real mode releases the user channel |
| 4 INFO | - | `u8 flags, bdaddr[6], u16 vendor commands answered, u16 unknown commands (fake)` |
| 5 RECV | - | `u16 count, {u16 len, H4 packet}*` <= 8192, as soon as one waits (pulled, as `net`); one outstanding |
| NOTIFY 0x11 DOWN | `i32 reason` | the controller went away; the pending RECV completes KErrDisconnected |

HCTL rules: RECV/TX answered with anything but KErrNone/KErrCancel/KErrArgument = controller lost: channels closed,
McsoProcessPowerChange(KErrNone, fatal, off) (with an error code the stack kept believing it was on [V]).

Fake controller: `HOSTBRIDGE_BT_ADDR` (default 02:51:4d:00:00:02 = the fake modem's fallback, so *#2820# and
Read_BD_ADDR agree), `HOSTBRIDGE_BT_DEVICES` ("aa:bb:cc:dd:ee:ff=Name[=cod hex];...", default one "qembian headset",
CoD 0x240404; empty = nobody around). Unknown commands answer status 0x01 and are counted (INFO) and logged.
Commands the 808 sends at power-on [V hostbridge.log]: 0C1C 0C1E (initialisor), 1003 1009 1001 1005 0C31 0C16 0C26 0C1B
0C46 0C42 0C56 1002 0C33 0C58 0C13 0C1A 0C24 0C01 0C45 0C52; search: 0401, 0419.

## Pixel (real mode): what the owner does [inferred until checked on the phone]

run.sh runs the daemon as root (CAP_NET_ADMIN for the user channel); the controller is the host profile's `bt_if`
(hci0, `HOST_BT_IF`; `HOSTBRIDGE_BT_DEV=N` overrides). The user channel is exclusive: BlueZ must let go first.
```
sudo rc-service bluetooth stop        # bluetoothd (pmOS: OpenRC; systemd: systemctl stop bluetooth)
sudo btmgmt --index 0 power off       # or: sudo hciconfig hci0 down  (the user channel refuses an "up" device: EBUSY)
sudo ./run.sh                          # Settings > Bluetooth on in the 808
```
Afterwards `sudo rc-service bluetooth start` gives the controller back to Linux. If OPEN fails, hostbridge.log says
why (`hci0 user channel: [Errno 16] Device or resource busy` = BlueZ still has it). [doubt] Whether hci_qca reloads
the WCN3990 firmware when the user channel opens the device (HCI_QUIRK_NON_PERSISTENT_SETUP) and whether the
controller's public address is configured (else Linux marks it unconfigured and the 808 shows 00:..:00 from
Read_BD_ADDR while *#2820# shows the host identity's).

Owner check (phone-services.md row 18): Settings > Bluetooth on, search finds a nearby device, pair, send a file.

## Open

- [doubt] Pairing and profiles are untested: the fake refuses connections (page timeout); SCO over the user channel
  (the WCN3990 may route SCO over PCM, not HCI) is unknown.
- [doubt] After a lost controller (daemon stopped while on) the next power-on initialised the controller but btui
  showed "off" until toggled once more (QEMU 2026-12-01); a race of btengsrv starting from the first tap gave one
  power on/off pair 150 ms apart (btui's set-power answered -1 after an HCISrv -17) [V seen once, not reproduced].
- [inferred] The chip bytes' second value (0) is unused by the initialisor slice.
- FM radio (the TI chip's FM core, type-8 frames, H-fmradio-none) stays out.
