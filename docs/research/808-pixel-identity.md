# Nokia 808 identifying itself as a Google Pixel 3a ("sargo")

Research note, 2026-11-28. Firmware RM-807 113.010.1508 (04.01 + C00.01), profile `nokia-808-rm807`
(and its `~res15` / `~res30` variants). [V] = seen in the ROM, code or log; [I] = inferred.

## Short answer

Every "808 PureView" / "RM-807" the phone shows comes from **text files in the ROFS**, not from the modem,
HAL or a stand-in [V: no occurrence in the ISI reply tables, the modem core or `src/standins/`; the core
ROM (XIP) has no "808 PureView" or "RM-807" string at all]. So all of it can be changed with
`[[rom.rofs_replace]]` entries using `local =` files in the profile. No code patch is needed.

## Where each string lives

| File (ROFS) | Image | Content now [V] | Read by [V] |
|---|---|---|---|
| `resource/versions/sw.txt` | 1 | `113.010.1508\n2012-10-15\nRM-807\n(c) Nokia` (UTF-16LE with BOM, the `\n` is a literal backslash-n) | `SysUtil::GetSWVersion` (sysutil.dll ord 9). sysutil also publishes it as a P&S property at start-up (`SetVersionPropertiesL`, together with langsw.txt, lang.txt and purpose.txt). |
| `resource/versions/langsw.txt` | 2 | `113.010.1508.04.01\n2012-10-15\nRM-807\n(c) Nokia` | `SysUtil::GetLangSWVersion` (ord 11) |
| `resource/versions/product.txt` | 1 | `Manufacturer=Nokia` / `Model=808 PureView` / `Product=RM-807` / `Revision=01` (CRLF lines) | `sysversioninfo.dll` (its ord 3 opens product.txt [V]; the product info call [I]) |
| `resource/versions/deviceattributes.ini` | 1 | `[Device]` `0x10286358 = Nokia`, `0x10286359 = 808 PureView`, `0x1028635A = RM-807`, `0x1028635B = 01`, plus `[UI]`/`[OS]` | `SysUtil::GetDeviceTypeInfoL` -> `CDeviceTypeInformation::GetManufacturerName / GetModelName / GetModelCode / GetRevisionID` (UIDs 0x10286358..5B) |
| `Private/100069cc/DefaultBTReg.ini` | 1 | `DeviceName = Nokia 808 PureView` (ASCII) | Bluetooth default local name [I: 0x100069CC is the BT server] |
| `private/10202be9/101fe1db.txt` | 2 | CenRep keys `0x10001 "Nokia"`, `0x10002 "808 PureView"` | unknown owner [I] |
| `private/10202be9/10282fcc.txt` | 2 | CenRep keys `0x0` and `0x1` = `"808 PureView"` (owner 0x102827A1) | unknown, probably a device name for a sharing service (UPnP/DLNA) [I] |
| `Private/101F7C87/SuiteConf.xml` | 1 | `<Phone Model="RM-807" ...>`, `DEV = RM-807.ico` | PC Suite/sync settings [I]; leave it alone |
| `system/install/productid.sis` | 1 and 2 | product name in the stub SIS | software installer's product id [I]; **do not touch** (SIS dependencies match on product UIDs, and the stub is signed) |

`model.txt` contains only `S60`, which is the platform, not the phone [V].

## Who shows what

The table in [V] comes from the module import tables (`imports.json`) and the ROFS string search.

* **`*#0000#` (phone app).** `PHONEENGINE.DLL` imports only `SysUtil::GetSWVersion` [V], so the version
  screen shows sw.txt: version, date, **type (line 3: RM-807)** and "(c) Nokia" [I: the usual S60 handler].
  The Belle screen may also show language and customer lines (langsw.txt / customersw.txt) and the model
  name [I]. I could not get the screen up in the isolated session: on the dialer, taps on `*` and `#` did
  not reach the number field, and then the screen saver came on. Check this on the first test boot.
* **About app** (`about.exe`), **Ovi Store** (`wsovi.dll`), **SW update** (`iaupdateengine.dll`,
  `iaupdatedaemon.exe`, `fotaserver.exe`), **browser user agent** (`WEBUTILS.dll`), **Java**
  (`javautils.dll`), **DM/sync** (`nsmldmdevdetailadapter.dll`, `nsmldmsync.exe`, `omupdateengine.dll`),
  **PC Suite** (`sconcsc.dll`) and **MTP** (`mtpdevicedp.dll`) import `sysversioninfo.dll` (product.txt)
  and/or `SysUtil::GetSWVersion` (sw.txt) [V imports]. Which field each of them displays is [I].
* `CDeviceTypeInformation` (deviceattributes.ini) is read by `COMMONTSY.DLL`, `usbsvr.exe`,
  `avmediaserver.exe` (model name and manufacturer), `pluggeddisplayengine.dll` (model code and
  manufacturer) and `btmanserver.exe` (default device name) [V imports]. In practice that is the USB
  product string, the UPnP/DLNA name, the HDMI name, the BT name, and the +CGMM/+CGMI AT answers [I].
* `mc_useragent.exe` holds a UTF-16 path to a versions file [V]; it probably builds its user agent from
  sw.txt and product.txt [I].
* The `*#06#` screen shows only the IMEI, which comes from the modem. Nothing there names the model [I].

## Proposed change (configuration only)

Add the files under `models/nokia-808-rm807/pixel/`, all UTF-16LE with a BOM, in the same style as the
originals:

`sw.txt` (keep the version and date; the 113.010.1508 string is the firmware identity, see below):
```
113.010.1508\n2012-10-15\nsargo\n(c) Google
```
`langsw.txt`:
```
113.010.1508.04.01\n2012-10-15\nsargo\n(c) Google
```
`product.txt` (CRLF):
```
Manufacturer=Google
Model=Pixel 3a
Product=sargo
Revision=01
```
`deviceattributes.ini`: a copy of the original with these four `[Device]` lines changed:
```
0x10286358 = Google
0x10286359 = Pixel 3a
0x1028635A = sargo
0x1028635B = 01
```
`DefaultBTReg.ini`: a copy of the original with `DeviceName = Google Pixel 3a` (ASCII, keep the other lines).

Profile lines. Put them in `models/nokia-808-rm807/model.toml`, or in a new `~pixel` firmware overlay if
the stock 808 should keep its own name:
```toml
[[rom.rofs_replace]]
image = 1
path = "resource/versions/sw.txt"
local = "pixel/sw.txt"
hack = "H-808-pixel-id"

[[rom.rofs_replace]]
image = 2
path = "resource/versions/langsw.txt"
local = "pixel/langsw.txt"
hack = "H-808-pixel-id"

[[rom.rofs_replace]]
image = 1
path = "resource/versions/product.txt"
local = "pixel/product.txt"
hack = "H-808-pixel-id"

[[rom.rofs_replace]]
image = 1
path = "resource/versions/deviceattributes.ini"
local = "pixel/deviceattributes.ini"
hack = "H-808-pixel-id"

[[rom.rofs_replace]]
image = 1
path = "Private/100069cc/DefaultBTReg.ini"
local = "pixel/DefaultBTReg.ini"
hack = "H-808-pixel-id"
```
Optional, for the two CenRep text files in ROFS2 (only if these names show up somewhere): give
`private/10202be9/101fe1db.txt` key 0x10001 the value `"Google"` and key 0x10002 the value `"Pixel 3a"`,
and give `private/10202be9/10282fcc.txt` keys 0x0 and 0x1 the value `"Pixel 3a"`. Use `rofs_replace`
with copies of the files, or `rofs_patches` (the strings get shorter, so they would need padding:
prefer `rofs_replace`).

Notes:
* `~res15` and `~res30` repeat the model's `rofs_replace` list: a list of unnamed tables replaces the
  parent's [V comment in both firmware.toml files]. So add the entries to **each** of those overlays
  too, or the 3x Pixel build will keep "808".
* `[firmware.identity]` and `tools/device.py identify` match the **extracted** firmware's sw.txt
  (`type_code`, version) [V: device.py lines ~343, 432]. The replacement happens only in the composed
  ROM, so it should not break `device.py build` [I]. Do not change `[device] model` / `type_code` in
  model.toml: they are the profile's own labels and are used for identification.
* Lines already published to P&S or held in CenRep: sysutil sets the version properties again at each
  boot from the files [I]. The CenRep values (101fe1db / 10282fcc) can be cached on C:
  (`private/10202be9/persists/*.cre`) in an existing phone, so a seed or instance made before the
  change keeps the old values until that cache is deleted or `--fresh` is used [I]. The BT name, once
  saved by the user or the BT server, is also on C: [I].

## Length limits

* sw.txt / langsw.txt: `KSysUtilVersionTextLength = 64` characters for the **whole file**
  [V `bafl/sysutil.h`]. `113.010.1508\n2012-10-15\nsargo\n(c) Google` is 40 characters (the `\n`
  is two characters each), which fits.
* deviceattributes.ini values: `CDeviceTypeInformation::KMaxAttributeLength = 64` [V `sysutil.h`].
* product.txt fields: the `TProductVersion` buffers in sysversioninfo are short (S60 header: about 50
  characters each) [I]. "Pixel 3a" and "sargo" are far below that.
* None of the replacements needs to keep the same length: `rofs_replace` appends the file and repoints
  the entry (docs/devices.md) [V].

## Side effects to expect (only what the imports show)

* Ovi Store / `iaupdate` / FOTA / DM (`nsmldm*`, `omupdateengine`) send the type and model to Nokia
  servers. Those servers are gone anyway, and "sargo" will not match any catalog [I].
* Java (`javautils.dll`) and the Web runtime (`WidgetEngine.dll`) see the new strings, for example in
  `microedition.platform` and the user agent [I]. Some 808-only apps or games may check the model and
  refuse "Pixel 3a" [I: no such check was looked for].
* COMMONTSY (AT +CGMM), USB (`usbsvr`), MTP and PC Suite report Google / Pixel 3a / sargo [I].
* The camera, NFC and other hardware drivers did not show up among the readers of these files or APIs
  [V: neither the importers of the device-type API nor those of sysversioninfo]. So no tuning keyed on
  "808" is expected from them.

## Code patch (not needed)

None. Every visible string has a file source. A DLL patch would only be needed if some app had
"808 PureView" or "RM-807" compiled in, and no such literal was found in the core ROM. ROFS DLLs are
compressed, so they were not searched; a remaining "808" seen after the file change would point there.
