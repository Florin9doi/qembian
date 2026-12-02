# 808 modules that talk ISI directly (not through the TSY): inventory and verdicts

Task `isi-direct-clients-inventory` (objective pixel-phone), 2026-11-30. Firmware nokia-808-rm807
RM-807/113.010.1508/04.01+C00.01. Static only, no phone or QEMU run for this note.

Tags: **[V]** seen, either in the import index, in a static scan of the code, or in the `ISCPEER:` lines of earlier
808 sydb session logs (`build/sydb-{hwrmbridge,powerbridge,808t,808m,808p,res808*,pixelid,recov*,vibra,light}/serial.log`:
which thread opened which channel, and the (resource, msg id) of each frame sent). **[I]** inferred. Resource names
come from `platform/isi/names.txt`. Names marked "ref" are naming references only.

How it was found (repeatable):
- Users of iscapi.dll come from `imports.json` (`tools/import_index.py`): **29 modules**. One of them is nokiatsy.dll
  (the TSY), so **28 direct clients** remain [V].
- `python3 tools/recovered/prep.py --no-import MODULE` made an ELF of each module (build/recovered/<m>/). A small
  Thumb pre-pass looked at three things: the BL call sites of `isimessage` ord9 `TIsiSend::Set8bit(offset, value)`
  with constant `MOVS r1/r2` (offset 3 = resource, offset 9 = msg id), `STRB #imm,[Rn,#3/#9]` for raw-built frames,
  and the channel constant before `RIscApi::Open` (iscapi ord21/ord34). Constants that a module computes are
  invisible to this scan, so a missing id here is not proof that the module never sends it.
- The live logs fill in clients that build their ids from variables.

## Table

Ch = ISC/IAD channel the module opens. Resources: 08 SECURITY, 0B AUDIO?, 15 MTC, 17 EM, 19 time/RTC, 1B PHONE_INFO,
1C accessory/HW?, 23 PERMANENT_DATA, 31 GPDS, 35 self-test?, 3A LIGHT, 8C UICC, 8E AT modem?, 90 location?,
C8 MODEM_NETWORK, D7 USB phonet?, D9 PIPE, DB NAMESERVICE, E6 FM radio?, F3 audio DSP?.

| module | ch | asks the modem (resource: msgs) | what for | real data on the Pixel? | verdict |
|---|---|---|---|---|---|
| einfoserver.exe (EInfoServer) | 11 [V] | 1B: 0B, 15 [V log]; serves 62 (PN_EPOC_INFO) to the modem, 62:01 sent [V log]; Set8bit res {1B, 62} [V scan] | answers the modem's or a flasher's "EPOC info" queries (APE SW version, flash chip: H-custom-flash-list); 1B 15 = product info read [I, ref naming], 1B 0B unknown info read [I] | no. It sends no IMEI request (no 1B 00 in the scan or the logs) [V] and serves no app [I] | **leave on fakes** (1B 15 has no reply today: harmless [V log]) |
| drmbb5keystorage.dll | 45 [V scan] | 08 (SECURITY): 35 [V scan, raw-built frame] | OMA DRM 2 device key from the "Crypto PA" (PA_DRM/PA_CRYPT), DeviceCert.der, DevicePrivateKey.der [V strings] | Nokia's per-device keys cannot be real anywhere | **leave on fakes**: DRM-protected content stays unplayable, as now |
| vinstaller.exe (variant installer) | 59 [V scan] | 1B: 0D, 2B [V scan]; also ETel GetHomeNetwork [V imports] | first boot: picks the operator/country variant (ppbit.xml, `vanilla\`) from the product code and the SIM home network [I] | SIM home network: yes, through ETel (our TSY) [I]; product code: stays the 808's own | **leave on fakes**; consistent once linuxtsy answers GetHomeNetwork |
| ObcManagerId.exe, !ObcManager.exe, oviplugin.dll | 10 / 59 / 10 [V scan] | 08: 55 [V scan] | On-Board Credentials: chip id -> SHA1 identity, "Nokia VID" check, "dummy challenge" [V strings] | no (a TEE we do not have) | **leave on fakes** / not needed |
| sospmmhandler.exe | ? (id from a variable) | serves the modem's PMM read/write requests from the NAND PMM partition [V strings] | modem permanent memory kept on APE NAND | no (no ISI modem on the Pixel) | **not needed**; panics with -5 "No PMM partition" without harm (docs/roadmap.md) [V] |
| saiscservice.dll (saserver.exe SystemAdaptation) | 35 [V log] | carrier for the SA services: 15:02/03 MTC state, 8C:03 UICC card status (+ind 8C 05/0B/26), 19:0A/19:19 time, 35:00/02 self-test, 1B:29/2E PP, 1C:38, 17:08/0A EM (ind 17 21; em-battery variant only), 8C:03 [V log] | start-up (RF state, SIM present/security check, self-test), modem time, accessory, battery | **yes**: radio state, SIM present/PIN, time | **feed the fake modem from the host bridge (stopgap)**, then replace the sastartupservice ISI part (task pixel-sa-modem-state); battery is already replaced (power) |
| lightsaiscservice.dll (lightsaserver.exe) | 52 [V scan+log] | 3A: 20, 24, 37; subscribes 08 10, 09 EF, 17 21, 1C 37/42, 3E 48 [V log] | SALightsService LightDrv over ISI | brightness is replaced by the HWRM plug-ins over the bridge | **already replaced** (5a8dbac); the 3A traffic is still sent in the default ROM [V log hwrmbridge] and the fake-core echo answers it: leave as is |
| hapticsadaptation.dll | 12 [V log] | 1C: 9E [V scan+log] | touch feedback | yes, done | **already replaced** over the bridge (ROM variant hwrm-isi keeps it) |
| poweradaptation.dll | (variable) | 17 [V scan] | HWRM power state / battery | yes, done | **already replaced** (our power plug-in over the bridge, 0a2415a) |
| Aamm.dll (audio accessory/mode manager in the MMF audio server) | 36 [V log, shared with the audio DSP threads] | 0B: 00, 14, 19, 66; F3: 30..3F (RAPIDO DSP); subscribes 0B 6D, 1C 37 [V log] | audio routing, accessory audio mode, DSP | audio: yes | **replace with the audio adaptation** (existing task pixel-audio-out) |
| radioadaptationserver.exe (FM radio) | 43 [V scan] | E6: 0D?, 38?; 1C; 23: 02/04 (tunings) [V scan, msg pairing I] | FM radio receiver/transmitter, RDS | no FM receiver driven on sargo [I] | **leave on fakes** (the FM radio app finds no station) |
| gpscost5control.dll, nokialcsprotocolmodule_srv.exe | 51 (+68) / 51 [V scan+log] | 90: 03, subscribes 90 05/06/09/0B/10/13/14/21 [V log]; gps also C8, 35, 58 [V scan] | GPS (cellular-assisted positioning in the modem), LCS protocol (SUPL/control plane) | yes, if location is wanted | **replace later** (a positioning plug-in over Linux GNSS/ModemManager location; task pixel-location); fakes until then (90 03 has no reply today [V log]) |
| locationconfigurationcontroller.exe | 53 [V scan+log] | 1B: 29 (PP read) [V log] | which location features the product profile enables | no | **leave on fakes** |
| alsssy.dll, prxssy.dll, diprossy.dll, ptapi_dipro.dll (sensor SSYs) | 25 [V scan] | 23: 02, 04 (permanent-data reads) [V scan] | sensor calibration (ambient light, proximity, display/proximity) [I] | sensors stay fakes on sargo (phone-services.md #8) | **leave on fakes** |
| wlanhwinit.dll | 56 [V scan; wlmserverexe in log] | 1B: 23 (WLAN MAC), 23: 04 (tuning) [V scan+log] | the WLAN MAC address and chip tuning ("Mac Addr to use" [V strings]) | **yes, MAC** (the Linux interface's own) | **part of the WLAN driver replacement** (pixel-wlan-driver); stopgap: 1B 23 answers the host's MAC (task pixel-radio-addresses) |
| h4plushciv2_initialisor.dll | (variable) | 1B: 17 [V scan] (local BD address, CLocalBDAddrHandler [V strings]) | BT chip init + local BD address | **yes, BD address** (the Linux controller's) | **part of the BT transport replacement** (pixel-bt-hci-transport); stopgap: 1B 17 answers the host's BD address (pixel-radio-addresses) |
| bcatoisc.dll | sync open (ord34) [V] | pipe data (DataSend/DataReceive) [V imports] | packet-data IP path over ISC pipes (BCA under the IP NIF) | yes (internet) | **replace** with the packet-data path (pixel-internet-tun, nokiatsy slice c) |
| dataport.csy | (variable) | D9 pipes + data channels [I] | CSD/AT data port (dial-up, fax) | no | **not needed** / fakes |
| modematcontroller.exe | 63 [V log] | DB: 01; 8E: 00..0C; D9: 60 [V scan+log] | AT command pipe to the modem (USB DUN, "NO CARRIER") | no | **not needed** |
| usbpnserver.exe | 44 [V scan] | D7 [V scan] | USB Phonet link (PC Suite, Phoenix over USB) | no | **not needed** |
| mc_isiserver.exe | 55 [V scan+log] | DB name add only (SendNameAddReqL) [V strings+log] | serves a resource to the modem (VersionHistory.bin, profiles) [I] | no | **not needed** |
| umaiscgateway.dll | 9 [V scan] | DB + pipe data, UMA messages [V scan/strings] | UMA/GAN (calls over Wi-Fi) | no | **not needed** |

Ch 46 `c32exe.exe::C32_Default` (DB 05/07 name add/remove [V log]) belongs to dataport.csy or bcatoisc.dll loaded in
c32 [I]. Ch 7 is the TSY.

## Identity consistency (IMEI, IMSI, SIM state, radio state, time)

- **IMEI has one source today:** the fake modem core answers `1B 00` (INFO_SERIAL_NUMBER_READ) from the device
  config `modem.imei` (`src/qemu-syborg/hw/arm/syborg_modem_core.c`, H-imei). The family default is
  `490154203237518` (platform/families/bb5-s60.toml), a documentation example. Only the TSY sends `1B 00`. No direct
  client asks for the IMEI, the serial or the IMSI over ISI [V scan + logs, with the caveat above]. ETel's
  GetPhoneId, `*#06#` and the apps all get it through the TSY.
  On the Pixel, linuxtsy will answer GetPhoneId from ModemManager (the real IMEI). Nothing else then reads `1B 00`.
  The fake core's `modem.imei` should still be set from the same host value, so that the hwrm-isi/stock variants and
  any client we missed agree (task pixel-identity-source).
- **IMSI / SIM:** the TSY reads EF_IMSI through UICC (`sim.imsi` config). The only direct client that looks at the SIM
  is the SA start-up service on ch 35 (UICC 8C 03 card status + UICC indications, resource 53 security state). If
  linuxtsy reports a real SIM from ModemManager while SAServer still sees the fake core's card (present or absent,
  PIN state), the two disagree: wrong "insert SIM" or PIN query, or the offline state at start-up [I]. So ch 35's SIM
  answers must follow ModemManager's SIM state (task pixel-sa-modem-state). vinstaller gets the home network through
  ETel, so it agrees automatically.
- **Radio state:** SAServer drives the RF state through MTC (15 02/03, power off). Airplane/offline in Symbian has to
  reach ModemManager, and MM's state has to come back as the MTC state the core reports (pixel-sa-modem-state) [I].
- **Time:** 19 0A / 19 19 on ch 35 (modem RTC, `rtc_request` in the core) are the existing pixel-clock task.
- **Product data** (1B 29/2E PP, 1B 15 product info, 1B 0D/2B variant): these stay the 808's own constant fake
  values. They are not identity.
- **MAC / BD address:** wlanhwinit (1B 23) and the BT initialisor (1B 17) take their addresses from the modem. Once
  the WLAN/BT paths go to Linux, these should be the Linux interfaces' real addresses (pixel-radio-addresses), or come
  from our replacement drivers.

## Follow-ups registered (docs/registry/contracts.toml)

- `pixel-sa-modem-state`: ch 35 MTC/UICC/security answers fed from the host bridge (ModemManager SIM and radio state),
  then the sastartupservice ISI part replaced.
- `pixel-identity-source`: one host source for IMEI (and the IMSI for the fakes) shared by linuxtsy and the fake
  core's `modem.imei` / `sim.imsi`.
- `pixel-radio-addresses`: 1B 23 (WLAN MAC) and 1B 17 (BD address) answered from the host's interfaces, until the
  WLAN and BT replacements own them.
- `pixel-location`: GPS/LCS (resource 90 on ch 51/68) replaced by a positioning plug-in over Linux GNSS/MM location.

Already covered elsewhere: Aamm -> pixel-audio-out, bcatoisc -> pixel-internet-tun / nokiatsy-slice-c,
lights/haptics/power -> done over the bridge.
