# nokiatsy.dll (808, Belle FP2 113.010.1508): structure and recovery slices for linuxtsy

Task `nokiatsy-recovery-plan` (objective pixel-phone). Static work only: Ghidra program `nokiatsy.dll.elf`
(/ui808, XIP at 0x80f3b0e8, code 0x49c6c = 295 KB, 2122 functions after analysis) and `licenseetsy.dll.elf`;
raw decompilation in `build/recovered/nokiatsy/raw/` (dump.py covered 1532 functions, 238 KB; the rest are
Thumb thunks/vtable-only functions Ghidra had not created). Claims: [verified] = read in the binary (address
given), [inferred] = best guess. EPL (os.cellularsrv common_tsy, ctsydispatchlayer) was peeked at for names only.

## 1. The finding that changes the plan: the TSY is already split, nokiatsy is only the bottom half

```
ETel server ── PHONETSY.TSY (2.6 KB, the ETel plug-in; imports COMMONTSY ord1,3,4,5,6)      [verified imports.json]
                 └─ COMMONTSY.DLL (242 KB): every ETel object (phone, line, call, SMS messaging, stores,
                    packet service/context/QoS, CustomAPI), IPC dispatch, request queue, cancel, timeouts
                    └─ licenseetsy.dll (860 B, uid3 0x2000bee4): the LTSY factory                   [verified]
                         ├─ nokiatsy.dll ord3 = message-router NewL(MmMessageManagerCallback&)      [verified]
                         └─ simatktsy.dll ord1 (82 KB, SAT TSY), given the router                    [verified]
                              simatktsy imports nokiatsy ord1/ord2 = router+0x10 / +0x14 (ISI sender/receiver) [verified]
```

- licenseetsy.dll `ord1` (0x80f994f6) allocates a 12-byte CBase and returns its interface at +4 (vtable
  0x80f99734, 4 slots): slot0 0x80f9953e returns 1 (interface version 1 = `MLtsyFactoryV1`), slot1 Release
  (deletes), slot2 0x80f9958e `GetMessageRouter(callback)` = TRAP(nokiatsy ord3(callback)), cached at +4, returns
  router+4; slot3 0x80f995cc `GetSatMessagingService` = simatktsy ord1(router) [verified]. No V2 audio-control
  or V3 capability slots [verified: 4 slots].
- nokiatsy has exactly 3 exports [verified]: ord3 0x80f3bb24 -> 0x80f73cce router NewL (500-byte object, vtables
  0x80f803b4 primary and 0x80f803e8 = the `MMessageRouter` interface at +4, whose one slot 0x80f71da1 is
  `ExtFuncL(TInt aIpc, const CMmDataPackage*)`); ord1 0x80f3c58a / ord2 0x80f3c58e return router+0x10 / +0x14.
- So the ETel phone/line/call/packet *objects* are not in nokiatsy: they are COMMONTSY's. nokiatsy sees a flat
  stream of `ExtFuncL(ipc, package)` requests and answers through the callback's `Complete(ipc, package, error)`
  [verified for the entry; completion path inferred from the callback argument and EPL naming].

**Consequence for linuxtsy (smaller seam than "the whole TSY"):** keep PHONETSY.TSY + COMMONTSY.DLL (ETel
semantics, queues, cancel, notifications stay Nokia's own) and replace only the LTSY: our own `licenseetsy.dll`
(860 B, same 4-slot factory) returning a linuxtsy router whose `ExtFuncL` forwards (ipc, package) over the
host-bridge, and whose completions call the CTSY callback. nokiatsy's recovery then only has to deliver, per IPC,
the `CMmDataPackage` contents CTSY packs on the way down and what CTSY expects in `Complete` on the way up (the
contract), not ETel object code. COMMONTSY itself needs no recovery for this [inferred: CTSY unpacking is
the counterpart to verify when a completion misbehaves]. LTE: CTSY passes network-mode/access-technology values
through; an appended `TMobilePhoneNetworkMode` value goes up through the same `Complete` [inferred].
SAT: simatktsy.dll talks ISI directly through nokiatsy's sender/receiver; linuxtsy must either provide an
equivalent sender object at router+0x10/+0x14 or replace simatktsy too (slice e) [verified dependency].
(Recovered: section 3.6; ord1/ord2 return the pointers stored there, not their addresses.)

## 2. nokiatsy internals

### 2.1 Router (0x80f73cce NewL -> 0x80f73cac ConstructL), layered by inheritance [verified]

| level | ConstructL | creates (router field) | IPC routing override |
|---|---|---|---|
| root | 0x80f3bd2a | opens ISC channel 7 (`iscapi` ord21, the RIscApi open; WaitForRequest), callback at +0xc, ISI sender +0x10 (0x80f3ce4e), ISI receiver +0x14 (0x80f3cf9c, 0x4000 buffer), then 19 message handlers (table 2.2) | 0x80f3bfd2: the big IPC -> handler map (155 cases) |
| 2 | 0x80f3cdac | +0x1d8 (0x80f4c4d4), +0x1dc (0x80f6d900), +0x1e0 (0x80f4d15c) | 0x80f3cd4e: 0x1e85b7/0x1e85bc -> +0x1d8; 0x1e85c6/c8/ca/cd/cf/d1 -> +0x1dc; 0xf4388/0xf43bf -> +0x1e0; else root |
| 3 | 0x80f71da4 | +0x1e4 (0x80f71eb6), +0x1e8 (0x80f73248) | 0x80f71d60: 0xf426d/0xf43be -> +0x1e8 (+0x20 interface); else level 2 |
| 4 | 0x80f73cac | +0x1ec (0x80f73e18), +0x1f0 (0x80f7404e) | (vtable slot, not read) |

`ExtFuncL` = route(ipc) -> handler interface -> handler's own `ExtFuncL(ipc, package)` (a switch per handler).
IPC ranges seen: ETelMM 20000+, packet 40000+, SAT 60000+, CustomAPI 1000000+, CTSY-private 1000300+ and
2000300+ (Nokia values beyond EPL's list, e.g. 2000328, are unnamed) [verified values; names from SDK etelmmcs.h,
et_clsvr.h and EPL pcktcs.h / MmTsy_IPCdefs.h / RMmCustomAPI.h enums].

### 2.2 Message handlers (router field, NewL, object size, ExtFuncL slot, IPCs, ISI sends)

IPC sets come from each handler's ExtFuncL switch (walk over its vtables); ISI sends from `Send(res, tid, msg)`
calls through the sender's vtable (+0xc) in the handler's call graph. Sizes are bytes of handler-own functions
found in the dump (lower bounds: ~28% of functions are missing from the dump). [verified] unless marked.

| field | NewL | role | ExtFuncL | IPCs (ETel/Custom/CTSY names) | ISI sends (res/msg) | bytes |
|---|---|---|---|---|---|---|
| +0xac | 0x80f44c90 | **network** | 0x80f45e58 | GetNetworkRegistrationStatus, GetHomeNetwork, GetCipheringIndicatorStatus, SetNetworkSelectionSetting, SelectNetwork, GetDetectedNetworksV2Phase1, AuthorizationInfoPhase1 (+ 31506, 33502 unnamed) | (net 0x0A/0xC8 [inferred]) | >=3.0K |
| +0x5c | 0x80f3d43a | **SIM/ICC info** | 0x80f3e164 | GetSubscriberId, GetServiceProviderName, GetPhoneId, GetServiceTable, GetCustomerServiceProfile, APN list (Enumerate/Get/Append/Delete, ControlListServiceStatus), EMmTsySimRefreshDoneIPC, EMmTsyPhoneGetPin1DisableSupportedIPC | (UICC 0x8C / SIM 0x09 [inferred]) | >=1.4K |
| +0x188 | 0x80f3f226 | **security / PIN** | 0x80f3f41e | GetLockInfo, SetLockSetting, GetSecurityCodeInfo, VerifySecurityCode, ChangeSecurityCode, AbortSecurityCode, GetFdnStatus, SetFdnSetting, GetCurrentActiveUSimApplication, EMmTsySimGetICCType, EMmTsySecurityGetSimActivePinStateIPC, ECustomIsBlocked/CheckSecurityCode(+Cancel)/SimLockDeActivate | 0x08/0a,57,61,63,67; 0x53/f0 | >=6.5K |
| +0x174 | 0x80f5c310 | **SMS** | 0x80f5d8ca | SendMessage(+NoFdnCheck), EMmTsySmsSendSatMessage, AckSmsStored, NackSmsStored, ResumeSmsReception, GetMessageStoreInfo, GetSmspListPhase1, StoreSmspList, SetMoSmsBearer, SMS store (PhoneStore GetInfo/Read/ReadAllPhase1/Write/Delete/DeleteAll), ECustomSetSimMessageStatusReadIPC | (SMS 0x02, SIM store 0x09 [inferred]) | >=2.3K |
| +0x110 | 0x80f658da | **packet service** | 0x80f66dd6 | EPacketAttach, Detach, GetAttachMode, SetAttachMode, GetNtwkRegStatus, NotifyStatusChange, NotifyContextAdded, RejectActivationRequest, ECustomSetAlwaysOnMode | (GPDS 0x31 [inferred]) | ? |
| +0x124 | 0x80f670c2 | **packet context** | ? | EPacketContextActivate is routed here (0x80f3bfd2: ipc 0xa029 -> +0x124) | (GPDS 0x31 [inferred]) | ? |
| +0x70 | 0x80f4975a | **call** | 0x80f4c08c | Dial(ISV/NoFdnCheck), AnswerISV, Hold, Resume, Swap, Transfer, GoOneToOne, ActivateCCBS, ReceiveUUI, GetALSLine, ClearBlacklist, MMInitialise | 0xC9/44; 0x31/3a; 0xD9/02,04,06 (pipe: CSD data call [inferred]) | >=14.4K |
| +0x84 | 0x80f4c76c | conference call | 0x80f4c90e | ConferenceCall Create/AddCall/Swap/HangUp | 0xC9/11 | >=0.5K |
| +0x98 | 0x80f4125a | DTMF | 0x80f4152e | Start/Stop DTMFTone, SendDTMFTones, ContinueDTMFStringSending | 0xC9/19 | >=1.5K |
| +0xd4 | 0x80f419e0 | supplementary services | 0x80f42936 | CF/CB/CW status + set, GetIdentityServiceStatus, SendNetworkServiceRequest(+NoFdnCheck), ICC MWIS get/set, ECustom ICC call-forwarding | 0x06/25 | >=8.6K |
| +0xc0 | 0x80f600ee | USSD | 0x80f602da | UssdMessaging SendMessage(+NoFdnCheck), SendRelease | 0x06/04 | >=1.5K |
| +0xe8 | 0x80f4e240 | phonebook / ON store | 0x80f4e57e | EMmTsyPhoneBookStore* (Init, Cache, Write, DeleteAll, CacheCancel), EMmTsyONStore*, GetMailboxNumbers | ? | >=2.6K |
| +0xfc | 0x80f57456 | EN store | ? | EMmTsyENStoreRead/GetInfo/ReadAllPhase1 | ? | >=1.5K |
| +0x1e8 | 0x80f73248 | lifetimer | 0x80f7333e | ECustomGetLifeTimeIPC, EMmTsyUpdateLifeTimeIPC | ? | small |
| +0x98.. others: +0x138, +0x14c (object 0x38c4 bytes), +0x160, +0x19c, +0x1b0 (0xe9c), +0x1c4, +0x1d8, +0x1dc, +0x1e0, +0x1e4, +0x1ec, +0x1f0 | | not identified: no IPC switch with named constants (indication-only receivers, or range arithmetic) [inferred]; +0x1d8/+0x1dc/+0x1e0 take the level-2 Custom/CTSY-private IPCs listed in 2.1 | | | | |

### 2.3 Shared infrastructure [verified unless marked]
- ISC channel 7 opened by the root ConstructL through iscapi.dll (ords 5,7,9,21,23,25,26,29,31 imported);
  ISI message building/parsing through isimessage.dll (19 ords; big-endian get/set, N8 research
  docs/research/n8-sim-present-mock.md).
- ISI sender (router+0x10): one virtual Send(res, tid, msg, data) at vtable +0xc used by every handler.
- ISI receiver (router+0x14): 0x4000-byte receive buffer; handlers register (resource, msg) pairs with it and get
  `ReceiveMessageL` [inferred from the N8 layout, same design].
- 16 helper functions (~3 KB) are shared by 3+ handlers (data-package unpack, error mapping) [verified count].

## 3. Slices (slice.py roots, rough size, IPC set, ISI behind it, ModemManager/QMI counterpart)

Common to every slice: router + routing (0x80f73cce, 0x80f73cac, 0x80f3bd2a, 0x80f3bfd2, 0x80f3cd4e,
0x80f71d60) and the sender/receiver (0x80f3ce4e, 0x80f3cf9c) as the boundary (`--stop` on handler NewLs of
other slices). Depth 3, `--max 400` per slice unless noted. For the linuxtsy contract, what matters per IPC is
the request package layout and the completion package + error; the ISI side is only the reference for semantics.

| slice | roots (NewL + ExtFuncL) | size | ETel IPC set | ISI | ModemManager / QMI |
|---|---|---|---|---|---|
| **a** registration + SIM | net 0x80f44c90/0x80f45e58; SIM info 0x80f3d43a/0x80f3e164; security 0x80f3f226/0x80f3f41e; + router/infra; + unidentified +0x14c, +0x1b0 if reached [inferred] | ~45-60 KB (handlers ~15 KB seen + router/infra + missing functions) | GetNetworkRegistrationStatus (+notify via completions), GetHomeNetwork, current network/signal/NITZ completions, GetDetectedNetworks, SelectNetwork, SetNetworkSelectionSetting; GetSubscriberId, GetServiceProviderName, GetPhoneId, GetServiceTable, CSP; GetLockInfo, VerifySecurityCode, GetSecurityCodeInfo, SimGetICCType, ActivePinState, boot-time CTSY-private IPCs | 0x0A/0xC8 net, 0x8C UICC, 0x09 SIM, 0x08 security | Modem.State/Enable, Modem3gpp.RegistrationState/OperatorCode/OperatorName/Register/Scan, Modem.SignalQuality / Modem.Signal, Sim.Imsi/OperatorName/SimIdentifier, Modem.UnlockRequired + Sim.SendPin/SendPuk/ChangePin/EnablePin, Modem.Imei |
| **b** SMS | SMS 0x80f5c310/0x80f5d8ca | ~25-35 KB | SendMessage(+NoFdnCheck, SAT), Ack/NackSmsStored, ResumeSmsReception, incoming-SMS completion, SMSP list, MO bearer, SMS store get-info/read/write/delete | 0x02 SMS, 0x09 SIM store | Modem.Messaging Create/List/Delete + Added signal, Sms.Send/Store, Sms.PduType/Data/Number/State |
| **c** packet data | service 0x80f658da/0x80f66dd6; context 0x80f670c2; +0x138/+0x160 if they are QoS/context helpers [inferred] | ~30-40 KB | EPacketAttach/Detach, attach mode, GetNtwkRegStatus, NotifyStatusChange, ContextAdded; EPacketContextActivate/Deactivate/SetConfig/GetConfig/Delete, QoS profile, connection speed, ECustomSetAlwaysOnMode | 0x31 GPDS, 0xD9 pipe (data path) | Modem.Simple.Connect/Disconnect or Modem.CreateBearer + Bearer.Connect/Disconnect, Bearer.Interface/Ip4Config/Ip6Config, Modem3gpp.PacketServiceState; data path = rmnet netdev (TUN on our side) instead of ISC pipe/dataport |
| **d** voice | call 0x80f4975a/0x80f4c08c; conference 0x80f4c76c; DTMF 0x80f4125a | ~35-45 KB (call handler is the largest: >=14 KB) | Dial, Answer, HangUp, Hold, Resume, Swap, Transfer, GoOneToOne, call-status completions, conference ops, DTMF start/stop/send, ALS line, CCBS | 0xC9 modem call (+0x01 call), pipe for CSD | Modem.Voice CreateCall/ListCalls/HangupAll/Transfer/HoldAndAccept + CallAdded, Call.Start/Accept/Hangup/SendDtmf/State/StateChanged; audio via q6voice |
| **e** SS + SAT | SS 0x80f419e0/0x80f42936; USSD 0x80f600ee/0x80f602da; phonebook 0x80f4e240/0x80f4e57e; EN store 0x80f57456; SAT = simatktsy.dll (82 KB, own module) | ~35 KB + simatktsy | CF/CB/CW get/set, identity services, SendNetworkServiceRequest, USSD send/release, phonebook/ON/EN store, MWIS; SAT proactive commands | 0x06 SS, 0x09/0x8C SIM files, SAT over UICC | Modem3gpp.Ussd Initiate/Respond/Cancel; phonebook via direct QMI PBM (MM has no phonebook API) [inferred]; CF/CB/CW via QMI VOICE supplementary services (no MM D-Bus API) [inferred]; SAT has no MM API [inferred]: keep last |

### 3.1 Slice a: done (2026-11-29, merged 2026-11-30), the per-IPC contract

Recovered whole in src/recovered/nokiatsy/ (488 functions incl. those created during recovery, 0 todo; one header
inc/nokiatsy.h) and licenseetsy whole (src/recovered/licenseetsy/). **The one per-IPC table (request package, ISI
exchange, completion package and errors, indications, ModemManager counterpart, identity sources) is
src/recovered/nokiatsy/README.md "The contract linuxtsy needs"**; ipc-routes.tsv gives the router's handler for
every one of the 194 routed IPCs. Summary [verified unless marked]:

- Seam: CTSY -> `MMessageRouter::ExtFuncL(ipc, CMmDataPackage*)` (router+4); unrouted or unswitched IPCs return
  KErrNotSupported synchronously; answers via `MmMessageManagerCallback::Complete(ipc, package, error)` (slot 1).
  CMmDataPackage = {vtable, iPtr1, iPtr2}; packages carry pointers valid only during Complete.
- Network (+0xac), 9 request IPCs: 20054 GetNetworkRegistrationStatus (C8 36 + C8 00 -> 01; completes empty after the
  notifications), 20034 ciphering indicator (EF_AD byte 3), 22004 GetHomeNetwork (EF_AD MNC length + EF_IMSI ->
  TMobilePhoneNetworkInfoV5), 23020 SetNetworkSelectionSetting (C8 1C), 31008/31506 detected networks (C8 03/05 ->
  CMobilePhoneNetworkListV2), 33002/33502 SelectNetwork (C8 07/09; package TBool + TMobilePhoneNetworkManualSelection
  **plus a Nokia TMobilePhoneNetworkAccess at +0x28**), 22030 IMS authorization (ISIM EF_IMPI/DOMAIN/IMPU, else
  derived from EF_IMSI + EF_AD per TS 23.003; CTSY gets `CImsAuthorizationInfoV5**`).
- Network indications -> 20092 registration (+network status), 22023 selection setting, 26001 current network
  (NetworkInfoV5 + LocationAreaV1), 20097 signal (bars 0..7 from thresholds 1/16/33/49/66/83/99 %, dBm), 20086 mode
  (GSM 2 / WCDMA 6), 22022 NITZ, 20093 + 21007 ciphering.
- SIM info (+0x5c): 22012 GetPhoneId = IMEI over PN_PHONE_INFO 1B 00 {41} (failure KErrNotFound -1); 22017
  GetSubscriberId asks the UICC handler (application ready -> cached EF_IMSI -> BCD to ASCII TBuf8<15>; not ready:
  empty + 0xefbeffee at once); 22016 SPN (EF_SPN + EF_SPDI; unavailable -1 = KErrNotFound); 20058 service table; 20038
  CSP; APN control list (6 IPCs, EF_ACL/EF_EST; one at a time, second -> KErrInUse -14); SIM refresh
  (1000366/1000368 requests, 1000367 completion with the file mask).
- Security (+0x188): lock-code object (PN_SECURITY 08) first, then the smart-card object (UICC_PIN_REQ 8C 09 services
  11..17); verify/change/lock/lock info/code info/FDN/ICC type/active PIN/IsBlocked/CheckSecurityCode; packed errors
  0xec50ffeb wrong code, 0xeeb5ffea blocked; 20095 NotifySecurityEvent from UICC_PIN_IND (81 required, 82 blocked,
  84 verified); boot 1000359 SIM status ready (router side effect: starts the net operator-name reads and SMS) and
  1000360 security ready.

| item | 808 behaviour | ModemManager |
|---|---|---|
| operator name | net helper (0x80f47e82): table/ONS -> iDisplayTag; EONS (EF_OPL 6FC6 match on PLMN+LAC -> EF_PNN 6FC5 record, TLV 43/45) -> iLongName/iShortName; else NITZ (NET 43, same MCC/MNC) -> long/short; China Mobile UTRAN " 3G"; ECustomGetOperatorName {type 0 NITZ full, 1 short, 4/5 table, 5 ONS, 6 country+MNC, 7 digits, 8 EONS} then 26001 [verified; mode word of router +0x1c4 inferred] | `Modem3gpp.OperatorName` (EONS > NITZ > ONS/table), `OperatorCode` |
| SPN | only 22016 GetServiceProviderName; never mixed into 26001 by nokiatsy [verified absence in the helper] | `Sim.OperatorName` |
| built-in table | 0x80f7b4f8, 224 MCC records {MCC, country, count, networks{MNC, Latin, UCS-2}}; UCS-2 names only for Chinese UI languages [verified] | (MM: mobile-broadband-provider-info) |
| UICC_APPL_CMD_REQ | 0x0c, services 21/22/23/24/25/26, sub-blocks 1F/12/13/0D/0F/14 (16-bit id and length), tid owner table (0..0x8e), held until start-up complete except 6FB7/6F05/2F05/2F00 [verified] | (MM: AT+CRSM/CSIM) |
| UICC handler own reads | EF_IMSI (tra 0x0b, 9 bytes, cached +0x4d8, valid when 9 bytes and byte 0 < 9; fanned out to the phone 0x80f3f11a and security 0x80f3f8ba handlers), 6F38 service table (tra 0x32, cached +0x268; UST 1 bit / SST 2 bits per service), 6F16 (tra 0x4e) [verified] | `Sim.Imsi`; service table: QMI UIM read 6F38 |
| APDU / CAT | UICC 0x15 (0x51 send / 0x53 control), UICC 0x12 (0x45 envelope, 0x44 terminal response) [ids verified, names inferred] | QMI UIM Send APDU / CAT |
| phone lock code | `CPhoneSecurity`: PN_SECURITY 0x57/58 change, 0x5f/60 enable, 0x61/62 disable, 0x63/64 verify (tid says why), 0x67/68 state, 0x0a/0b/0c ICC lock; ELockPhoneToICC in CenRep 0x1000a84a key 1, code history keys 4..8; resource 0x53 stores the code (COMMON version query picks message 0x04 or 0x20) [verified] | none: emulate locally in linuxtsy |
| error words | `(extended << 16) \| (core & 0xffff)`; one table (0x80f6fe60) maps (resource, cause type, cause) for SMS 0x02, SS 0x06, 0x16, lock store 0x53, net 0xc8, call 0xc9; anything else KErrGeneral [verified] | — |
| EF_ICCID | never read (no 2FE2 anywhere) [verified by search] | `Sim.SimIdentifier` |

- Surprises: the 808 runs the TD-SCDMA build (src_tdscdma); the router map has 194 IPCs (not 155): the CustomAPI
  handler +0x14c takes 39 of them (operator name, cell info, RAT/band modes, HSxPA, ReadSimFile, APDU, SIM power),
  which linuxtsy needs next to slice a; three IPCs are routed but never handled (20055, 22013, 1000361 -> -5).
  nokiatsy never reads EF_ICCID; own number comes from the ON store (slice e). The EF_CFIS refresh goes to the SS
  handler (+0xd4) and the EF_EST refresh to the phonebook store (+0xe8).

### 3.2 Slice b (SMS): done and merged (2026-11-30)

108 functions (15.9 KB, below the 25-35 KB estimate) in src/recovered/nokiatsy/src/sms*.cpp, types in inc/nokiatsy.h,
per-IPC contract with the ModemManager counterpart in its README.md. PN_SMS 02/03 send (tid tells SendMessage /
NoFdn / SAT), 30/31 MO bearer, 3b/3c ack / nack, 41/42 reception control, 43 incoming; 45/47 resource confirmation
(the SMS handler confirms only when no SAT-side receiver is registered with the PhoNet receiver). Class-2 SMS are
written to EF_SMS before CTSY hears of them; the SIM store is served from a cache of EF_SMS. The SAT send result
goes to simatktsy's CTsySatMessagingBase::CompleteSendSmsMessage (slot 19), not to CTSY. TSmsMsg (0x13c) is CTSY's
own struct.

### 3.3 Slice customapi (CMmCustomMessHandler, router +0x14c): done and merged (2026-11-30)

32 functions (src/customapi.cpp) for the seven IPCs linuxtsy needs (1000034 operator name, completed by the net
handler's name helper; 1000033 CPHS ONS 6F14; 1000056 emergency check over c9/28; 1000065-67 RAT modes over
PN_GSS 0x32, caps 1/2/4 <-> RAT 1/2/3; 1000006 ReadSimFile; 1000019 HSxPA) and the stub set's real replies; the
rest of the 0x38c4-byte handler is declared as boundary. Contract per IPC in the module README.md.

### 3.4 Slice d (voice): done and merged (2026-12-01)

140 functions, 18.9 KB, which is below the 35-45 KB estimate. The code is in src/recovered/nokiatsy/src/{dtmf, call_d0..d3, terminatecalls, conferencecall, calldataport}.cpp, with the types in inc/nokiatsy.h. The per-IPC contract, with the ModemManager Voice/Call counterpart, is in **src/recovered/nokiatsy/README-slice-d.md**. Summary [verified unless marked]:

- **Handlers.** call +0x70 (0xf18 bytes), conference +0x84, DTMF +0x98, terminate-calls +0x1d8 (2000311/2000316 -> RELEASE tid 0xab/0xaa, completions 2000312/2000317). The call handler's CSD data port (+0x8f0, C32 `DATAPORT`) serves Loan/RecoverDataPort and PN_CSD 0x16 data calls.
- **Requests** go out as one PN_CALL 0xc9 message, tid 1. ExtFuncL 0x80f4c08c returns the send result; any IPC without a case (including 21003 Deflect) returns -5. Package: CCallDataPackage {+0x10 call id, +0x14 service}, iPtr1/iPtr2 payload.
  - Dial 80 / 21004 ISV / 27001 NoFdnCheck: CREATE_REQ 01 with sub-blocks 07 mode, 47 CLIR, 03 number, 05/06 pre/post-address, 48 UUS, 40.
  - 27000 emergency: an optional GPDS 3a stop first, then CREATE 01 with mode 0.
  - Answer 78 / 21001: 07.
  - HangUp 67: 09 with cause sb 08 {1,3} (or {1,4} for -8072, {3,0x58} for -4344), plus sb 18.
  - Hold / Resume / Swap / GoOneToOne / Transfer: CONTROL 11 with sb 09 op 1/2/3/5/0xa1.
  - ALS: get 1f / set 21 with property 0xa6.
- **Requests complete only on failure** (CREATE/ANSWER/RELEASE/CONTROL responses carrying a cause sb 08 -> IsiCauseToEpocError(0xc9,...)). Success is reported through **CALL_STATUS_IND 0f**:
  - status map 00 Idle, 01 Dialling, 04 Connecting, 05/06 Ringing, 07 Answering, 08 Connected, 09/0a Disconnecting(WithInband), 0c Hold;
  - completion order: 20010 (remote terminated), 71 NotifyIncomingCall + 32000 UUI for a new ringing call (info from COMING_IND 03), 1000014 [name inferred], 24006 GetMobileCallInfo, 20013 NotifyMobileCallStatusChange (+ the error on Idle), 14 for data calls.
  - Remote events come from GSM notification a0 as 20010 / 20071.
- **Conference** (tid 2): create / add 11 op 4, swap op 3, hang-up 09 [10] 0x10. Success is 20021 NotifyConferenceEvent (2 built, 4 swapped, 5 split). A swap failure never completes with an error (binary quirk).
- **DTMF** (tid 3, [10] 0x80):
  - requests: 17 with sb 0f (one tone) or sb 10 (string, cut at 'w'); stop 19;
  - completions: 21026 from STATUS_IND 1b / SEND_RESP 18, 21023 NotifyStopInDTMFString with the tail after 'w', 20078 start/stop events, 1000009 from TONE_IND 1c, 21028 on STOP_RESP 1a carrying sb 10.
- **ModemManager.** `Voice.CreateCall` + `Call.Start` / `Accept` / `Hangup` / `Hold` / `SendDtmf`, `Voice.HoldAndAccept` / `HangupAll` / `Transfer`, `Call.JoinMultiparty`. The `Call.State` changes become the 71 / 24006 / 20013 sequence above. CSD has no MM API (answer -5).
- **Correction to slice a.** The 808's `TOwnedTimer` (vtable 0x80f7fb68) is the call handler's emergency-call timer (RunL 0x80f49516 -> 0x80f49498).

### 3.5 Slice e (SS, USSD, phonebook / ON / EN stores): done and merged (2026-12-01)

About 550 functions (75 KB + the 0.8 KB EF_PBR gap), well above the ~35 KB estimate: the phonebook family alone is 60 KB (one operation class per request kind, ICC and USIM variants, EF_PBR parsing, EXT1 bookkeeping). Code in src/recovered/nokiatsy/src/{ss_s0..s2, ussd, phonebook_p0..p9, phonebook_pbr}.cpp, types in inc/nokiatsy.h, **per-IPC contract with the ModemManager counterpart in src/recovered/nokiatsy/README-slice-e.md**. Summary [verified unless marked]:

- **SAT split out**: simatktsy.dll talks ISI itself; registry task `simatktsy-sat`.
- **SS** (+0xd4, PN_SS 0x06): every request is SS_SERVICE_REQ 00 (op 1..6, basic service, 22.030 SS code BE, sbs 00 number / 03 passwords / 47), tid per IPC 1..10; answers 01 / 02 / 03 / 05. Get CF/CB/CW complete with CMobilePhoneCF/CB/CWList (deleted after Complete); sets complete the notify (20072 / 20070 / 20074) then the set IPC; 20044 identity services; 33003 / 28000 SS strings (non-SS strings go out as USSD). ICC MWI (EF_MWIS / CPHS VMWF -> 22005 / 23011 / 22018) and CF flags (EF_CFIS / CPHS CFF -> 1000071 / 1000072 / 1000379). ConstructL sends PN_SS 0x25 (answer 0x26). Unknown IPCs return **-6**, not -5.
- **USSD** (+0xc0 / +0xc4, tid 5): 28001 / 28002 -> PN_SS 04 (type 2 request / 1 reply / 4 ack, sb 0x32); 27006 -> 04 type 5; MT 06 -> 29003 ReceiveMessage, type 5 also 20111 NotifyNetworkRelease. MM: Modem3gpp.Ussd Initiate / Respond / Cancel.
- **Cell broadcast tail** (+0x164): PN_SMS 34 / 35 / 36, 1000356 GSM page, 1000357 WCDMA pages.
- **Phonebook** (+0xe8): one operation object per request, tid 0x58 + slot (20 slots); UICC_APPL_CMD services 21..26 (26 = SEARCH RECORD APDU). Names S7 ADN, S8 FDN, S9 SDN, S10 BDN, S12 VMBX, S23 MBDN, S24 MSISDN (ON store). 1000316 Init -> storage-info block (808 layout has an extra word at +0x50); 1000315 Cache -> CArrayPtrFlat<CPhoneBookStoreEntry>*; 1000300 Read; 1000302 Write -> {location, max number length}; 1000306 / 1000308 Delete; ON store 1000336..1000344, 1000375..1000378; 24012 mailbox numbers from EF_MBI. USIM: EF_PBR type 1/2/3 files, IAP links, EXT1 chains, CC / PSC / PUID / UID kept in sync. The router +0x1b0 object frees unused EXT1 records after a cache. MM has no phonebook API.
- **EN store** (+0xfc / +0x100): EF_ECC 6FB7; 1000320 read, 1000324 count, 1000332 read all.
- **Correction to section 2**: 1000328 / 1000383 (router level 2, +0x1e0) are a PN_CALL 0x25 handler, not the EN store.

### 3.6 SAT (simatktsy.dll, own module): done (2026-12-01, task simatktsy-sat)

The whole module (82 KB, 903 functions, 14 chunks) recovered in src/recovered/simatktsy/; **per-IPC table, wire formats and the minimal "no SAT" answers in src/recovered/simatktsy/README.md**. Summary [verified unless marked]:

- **Seam**: CTSY calls simatktsy ord1 `CTsySatMessaging::NewL(router)` (= CTsySatMessagingBase; RSat IPCs 60000+ via ExtFunc). nokiatsy ord1 / ord2 return the router's sender / receiver **pointers** (`ldr r0,[r0,#0x10/#0x14]`; nokiatsy's messagerouter.cpp corrected). CSatMessHandler registers as the PhoNet receiver's SAT receiver (slot +0x18) and talks ISI itself (UICC 0x8C, SMS, SS, MODEM_CALL, GPDS, MODEM_NETWORK, PHONE_INFO, GSS).
- **UICC CAT**: UICC_CAT_REQ 0x12 with service 0x44 terminal response (sb 0x1D), 0x45 envelope (sb 0x21), 0x41 / 0x42 enable / disable, 0x46 polling interval (default 25 s), 0x47 refresh, 0x48 (IPC 67000) [doubt]; proactive commands arrive as UICC_CAT_IND 0x14 [10] 0x91; answers UICC_CAT_RESP 0x13.
- **Start-up**: ord1 sends PN_SMS 0x34, PHONE_INFO serial reads (IMEI / IMEI-SV), MODEM_NETWORK 0x40, PHONE_INFO 0x29, PN_SS 0x25, UICC_CARD_REQ 0xC5 and waits for none of them. 63001 UsatClientReadyIndication sends CAT enable + polling and completes KErrNone at once; every Notify*PCmd stays pending. With no SIM toolkit linuxtsy must only answer the framework calls (ReqModeL / slots / register), 63001 KErrNone and keep the notifications pending. The CAT enable/disable choice follows the global system state P&S 0x101f8766 / 0x41 (0x6d = enable).
- **Interplay with nokiatsy**: 66000 SEND SMS -> nokiatsy 1000362 -> slot 19; SEND SS -> nokiatsy 61012 (sb 0x47 on the next SS request); call control by SIM answers the modem's MODEM_CALL / SS / GPDS resource requests itself (envelope D4); MO-SMS control on PN_SMS 0x4b -> 0x49; SMS-PP download PN_SMS 0x44 -> envelope D1 -> PN_SMS 0x3b (fallback nokiatsy 25007).
- **ModemManager**: no STK API (every SAT row "none"); a future SAT path needs the modem's own STK channel (QMI CAT / AT+STGI) for four primitives: proactive command, terminal response, envelope, enable / polling [inferred].

## 4. Open points
- Identify the 12 handlers without a named IPC switch (+0x138, +0x14c, +0x160, +0x19c, +0x1b0, +0x1c4,
  +0x1d8..+0x1f0): probably indication receivers (cell info, NITZ, signal, radio state, ISI name service,
  call-state/HSCSD) [inferred]; their `ReceiveMessageL` registrations will say. Slice a should include whichever
  receive 0x0A/0xC8 indications (signal, NITZ, cell info).
- Create the missing Thumb functions first (`ghidra_thumb.py` over the vtable targets; dump.py then gets the
  ~590 absent functions), else slice sizes stay lower bounds.
- Per IPC the request/complete package layout is the linuxtsy contract: record it in the recovered headers as
  each slice lands (one table per slice).
