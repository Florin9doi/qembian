# linuxtsy: which CustomAPI IPCs the 808's userland uses (registry task linuxtsy-customapi-scope)

Scope: Nokia 808 PureView RM-807, firmware 113.010.1508 / 04.01+C00.01. Static only (import index
`build/roms/nokia-808-rm807/.../imports.json`, Ghidra programs `CUSTOMAPI.DLL.elf`, `salanguageservice.dll.elf`,
`NETWORKHANDLING.DLL.elf`, `WIMSERVER.EXE.elf` in /ui808). Input: `src/recovered/nokiatsy/ipc-routes.tsv`
(router +0x14c = the CustomAPI handler, 39 IPCs).

## 1. Method

1. **Ordinal -> IPC** [verified]: every export of the 808's `CUSTOMAPI.DLL` (XIP 0x816d4af0, 132 named exports
   `CUSTOMAPI_ordN`) was decompiled and the IPC constant passed to `RTelSubSessionBase::Get/Set/Blank/SetAndGet`
   read out. The 808's ordinals match the EPL `customapiU.def` one for one (e.g. ord 32 ClearCallBlackList =
   1000018, ord 89 GetSystemNetworkModes = 1000065, ord 61 ReadSimFile = 1000006, ord 126 GetCellInfo = 1000022).
2. **Importers** [verified]: 45 modules import `customapi.dll`; per module, the ordinals it imports -> IPCs.
   An import means the code *can* call it; "boot / normal use" below is from the module's role [inferred].
3. ReadSimFile callers decompiled to see which SIM files they read (ICCID question).

## 2. Per IPC of the CustomAPI handler (router +0x14c)

Class: **N** = needed (called at boot or in basic phone use; answer properly), **S** = stub is enough (called, but a
fixed reply / KErrNone / KErrNotSupported keeps the client happy), **U** = unused (no importer in the ROM).
Callers [verified by import index]; class and source [inferred].

| IPC | name | 808 callers (customapi ordinal) | when | class | ModemManager / QMI source (or stub) |
|---|---|---|---|---|---|
| 1000034 | ECustomGetOperatorNameIPC | NETWORKHANDLING (15), BTMonoCmdHandler (15) | boot + every registration change (idle operator name via phone app's NetworkHandling); BT HFP AT+COPS | **N** | `Modem3gpp.OperatorName` (+ NITZ/PLMN name: QMI NAS Get PLMN Name / Get Operator Name Data); reply TOperatorNameInfo {type, name} |
| 1000033 | ECustomGetNetworkProviderNameIPC | NETWORKHANDLING (37), SettingsUtility (81), setwizutility (81) | boot (SPN display rule), settings wizard | **N** | `Sim.OperatorName` (EF_SPN); QMI UIM Read Transparent 6F46 |
| 1000056 | ECustomCheckEmergencyNumberIPC | DOSENPOLICY (78), nfcutils (78) | every dial / emergency check (DOS policy) | **N** | local list (112, 911, 08, 000, 110, 118, 119, 999) + `Modem.Voice.EmergencyNumbers` / EF_ECC; QMI VOICE/NAS emergency list |
| 1000067 | ECustomGetCurrentSystemNetworkModesIPC | phonesettings (90), gsnetworkplugin (91) | Settings > Network mode view; phonesettings at boot [inferred] | **N** | `Modem.CurrentModes`; QMI NAS Get System Selection Preference |
| 1000066 | ECustomSetSystemNetworkModeIPC | phonesettings (87), modematplugin (87) | user changes network mode; AT from PC | **N** | `Modem.SetCurrentModes`; QMI NAS Set System Selection Preference |
| 1000036 | ECustomResetNetServerIPC | phonesettings (14) | after mode change / reset | S | KErrNone (no-op) |
| 1000065 | ECustomGetSystemNetworkModesIPC | eaptools (89) | WLAN EAP only | S | `Modem.SupportedModes` (or fixed GSM+UMTS+LTE mask) |
| 1000032 | ECustomNetWakeupIPC | sysap (54) | SysAp, user activity while in no-service power save (NSPS) | S | KErrNone (no-op; modem does its own scanning) |
| 1000019 | ECustomReadHSxPAStatusIPC | sysap (119), gspdatahsdpaplugin (119) | SysAp boot (HSPA indicator/setting), packet-data settings | **N** (cheap) | fixed "enabled" (QMI has no switch; MM none) |
| 1000020 | ECustomWriteHSxPAStatusIPC | gspdatahsdpaplugin (120) | user toggles HSDPA setting | S | accept, KErrNone |
| 1000029 | ECustomGetCipheringInfoIPC | csplugin (19) | each call (ciphering indicator) | S | fixed {indicator off, ciphered = true}; no MM/QMI equivalent |
| 1000018 | ECustomClearCallBlackListIPC | cfmwcallservice (75), PhoneAnimDll (32) | after calls / auto-redial blacklist | S | KErrNone |
| 1000006 | ECustomReadSimFileIPC | salanguageservice (61), NETWORKHANDLING (61), WIMSERVER (61) | boot: salanguageservice reads 3F00/7FFF/6F05 (USIM EF_LI) [verified at one call site] and the GSM EF_LP / EF_PL variants [inferred]; NETWORKHANDLING reads only 6F80..6F87 (Viag/O2 home zone files) [verified]; WIMSERVER reads caller-given PKCS#15 paths [inferred] | **N** (for EF_LI/LP/PL at boot; KErrNotFound acceptable) | QMI UIM Read Transparent (path from the request); MM has no generic file read -> serve EF_LI/PL from QMI, else KErrNotFound |
| 1000003 | ECustomStartSimCbTopicBrowsingIPC | cbsserver (41) | cbsserver start-up (SIM CB topics) | S | KErrNotFound (no SIM topics) |
| 1000005 | ECustomDeleteSimCbTopicIPC | cbsserver (18) | user deletes a SIM topic | S | KErrNotSupported |
| 1000022 | ECustomGetCellInfoIPC | lbt, ltcellidmovdet, eposomasuplprotocolhandler1 (126) | location triggers / SUPL, not at boot | optional | `Modem.GetCellInfo()` (MM >= 1.20) or `Modem.Location` 3GPP LAC/CI; QMI NAS Get Cell Location Info; KErrNotSupported is safe |
| 1000007 | ECustomGetSimAuthenticationDataIPC | eapsim, eapaka, gbauicc2 (110) | WLAN EAP-SIM/AKA, GBA | optional | QMI UIM Authenticate (no MM API); KErrNotSupported |
| 1000075 | ECustomGetServiceTableSupportbyApplicationIPC | gbauicc2 (146) | GBA | optional | QMI UIM Read EF_UST; KErrNotSupported |
| 1000044 | ECustomSendAPDUReqIPC | SWIMREADER, javasatsa (4) | WIM / Java SATSA | optional | QMI UIM Send APDU / logical channel; KErrNotSupported |
| 1000011 | ECustomSetAlsBlockedIPC | sssettings (64) | only if ALS supported (ECustomCheckAlsPpSupportIPC, handler +0x1c4, answers "not supported") | S/U | KErrNotSupported |
| 1000012 | ECustomGetAlsBlockedIPC | sssettings (63) | same | S/U | KErrNotSupported |
| 1000024 | ECustomSimLockActivateIPC | SecUi (68) | SIM-lock UI only | U in practice | KErrNotSupported |
| 1000026 | EReadViagHomeZoneParamsIPC | NETWORKHANDLING (82) | Viag (O2 DE) home zone SIM only | S | KErrNotSupported |
| 1000027 | EReadViagHomeZoneCacheIPC | NETWORKHANDLING (36, 80) | same | S | KErrNotSupported |
| 1000028 | EWriteViagHomeZoneCacheIPC | NETWORKHANDLING (83) | same | S | KErrNotSupported |
| 1000068 | EWriteViagHomeZoneUHZIUESettingsIPC | NETWORKHANDLING (114) | same | S | KErrNotSupported |
| 1000046 | ECustomPowerSimOnIPC | btsap (104) | BT SIM Access Profile only | U in practice | KErrNotSupported |
| 1000047 | ECustomPowerSimOffIPC | btsap (105) | BT SAP | U | KErrNotSupported |
| 1000048 | ECustomSimWarmResetIPC | btsap (93) | BT SAP | U | KErrNotSupported |
| 1000049 | ECustomGetATRIPC | btsap (103) | BT SAP | U | KErrNotSupported |
| 1000050 | ECustomSendAPDUReqV2IPC | btsap (92) | BT SAP | U | KErrNotSupported |
| 1000051 | ECustomGetSimCardReaderStatusIPC | btsap (102) | BT SAP | U | KErrNotSupported |
| 1000052 | ECustomNotifySimCardStatusIPC | btsap (94) | BT SAP | U | never complete |
| 1000002 | ECustomCancelUssdSessionIPC | none (ords 24, 70 not imported) | - | **U** | KErrNotSupported |
| 1000017 | ECustomTerminateCallIPC | none (ords 13, 65) | - | **U** | KErrNotSupported |
| 1000073 | ECustomGetBandSelectionIPC | none (ords 132, 133) | - | **U** | KErrNotSupported |
| 1000074 | ECustomSetBandSelectionIPC | none (ords 130, 131) | - | **U** | KErrNotSupported |
| 1000371 | ECustomSecurityDeliverCodeIPC | no customapi export; sent by COMMONTSY itself [inferred] (security-code delivery during PIN/lock flows) | rare | S | KErrNone |
| 22032 | EMobilePhoneIMSAuthenticate | etelmm ord 766 `RMobilePhone::ImsAuthenticate`: sipdigest.dll only | IMS/SIP digest AKA | optional | QMI UIM Authenticate (ISIM); KErrNotSupported |

Notes:
- `PhoneServer.exe` and `SATENGINE.DLL` import only Open/Close (no handler IPC) [verified]. `sastartupservice`, `SecUi`,
  `autolock` import GetActivePin (1000059), which is not in the router (CTSY answers it) [verified by routes].
- Other routers' CustomAPI IPCs used at boot by SysAp: ECustomCheckAlsPpSupportIPC (+0x1c4), ECustomGetIccCallForwardingStatusIPC
  (+0xd4) [verified imports]; not part of this handler.
- Notifications the userland waits for (no router entry; completed from indications) [verified imports]: NotifyNSPSStatus
  1000031 (sysap), NotifyCipheringInfoChange 1000030 (csplugin), NotifySsNetworkEvent 1000042 (csplugin), NotifyDtmfEvent
  1000009 (csplugin, tmsserver), NotifyNetworkConnectionFailure 1000038 (NETWORKHANDLING), NotifyAlsBlockedChanged
  1000016 (sssettings), NotifyPndCacheReady 1000040 / GetPndCacheStatus 1000041 / Get3GPBInfo 1000064 (VPbkSimStoreImpl,
  phonebook cache), GetEGprsInfo / NotifyEGprsInfoChange 1000063 / 1000062 and TGprsInformation (connmon), SsRequestComplete
  1000001 (sendsscmd), NotifyRemoteAlertingToneStatusChange 1000076 (csplugin). Leaving them pending is safe [inferred], except
  the phonebook cache pair, which belongs to slice e (phonebook).

## 3. The needed set

**Needed (real answers):** GetOperatorName 1000034, GetNetworkProviderName 1000033, CheckEmergencyNumber 1000056,
GetCurrentSystemNetworkModes 1000067, SetSystemNetworkMode 1000066, ReadSimFile 1000006 (EF_LI/LP/PL at boot, else
KErrNotFound), ReadHSxPAStatus 1000019 (fixed "enabled").
**Stubs (fixed reply):** ResetNetServer, NetWakeup, WriteHSxPA, GetCipheringInfo, ClearCallBlackList, StartSimCbTopicBrowsing
(KErrNotFound), GetSystemNetworkModes, SecurityDeliverCode, the four Viag IPCs, ALS get/set (KErrNotSupported).
**Optional (KErrNotSupported now, real later):** GetCellInfo (location), SIM authentication + service table + IMSAuthenticate
(EAP/GBA/IMS), APDU (WIM/SATSA).
**Unused:** CancelUssdSession, TerminateCall, Get/SetBandSelection; the seven BT SAP IPCs and SimLockActivate are unused unless
BT SAP / SIM-lock UI is exercised.

## 4. ICCID

Nothing in the 808's userland asks for the ICCID through the TSY [verified]:
- `RMobilePhone::GetIccIdentity` (etelmm ordinal 788) has no importer in the ROM.
- No ReadSimFile caller reads EF_ICCID 2FE2: NETWORKHANDLING builds 6F80..6F87 (Viag), salanguageservice 3F00/7FFF/6F05
  (EF_LI) and the language files; WIMSERVER passes PKCS#15 paths (no 2FE2 constant in it or the others by byte search
  [inferred for WIMSERVER]).
- nokiatsy itself never reads 2FE2 (src/recovered/nokiatsy/README.md "UICC handler").
- The only ICCID-dependent behaviour is the modem's SIM_IND 49 / 4A "ICC equal / not equal to last time" that the SIM server
  sends (docs/research/isi-external-references.md); SAServer treats both as usable. A linuxtsy that needs "SIM changed"
  compares `Sim.SimIdentifier` (QMI UIM Get Card Status / Read Transparent 3F00/2FE2) with a stored value [inferred].

## 5. Follow-up

Registry task `nokiatsy-slice-customapi-needed`: recover the +0x14c handler's ExtFuncL/Complete for the seven needed IPCs
(and the reply values of the stubs) so linuxtsy packs the same CMmDataPackage completions as nokiatsy (operator-name type
priority, emergency list source, network-mode bit mapping, ReadSimFile path/offset/size layout).
