# Wi-Fi inside Symbian: the 808's own WLAN stack over the host bridge (task pixel-wlan-driver)

Status: built 2026-12-01 (hack H-wlan-hostbridge), in the 808's default ROM (and so in `pixel`); ROM variant `no-wlan`
leaves it out. QEMU-verified [V, build/evidence/wlan-hostbridge/]: the Wi-Fi app lists the fake APs, the WPA2 key query
and the 4-way handshake with the 808's own eapol succeed (both keys installed), a wrong passphrase fails (the 808 asks
for the key again), an open network joins, netap ping/HTTP and the 808 browser load http://example.com/ over the WLAN
IAP, a stopped daemon gives an empty list (no hang) and a restarted one is used again. The hosted kernel on the Pixel
(real mode) [verified 2026-12-01: join with NetworkManager's saved passphrase, the browser over Wi-Fi]. Goal (owner): the 808's own
WLAN UI (Settings > Connectivity > WLAN, the scan list, the connection wizard, WLAN access points in the browser) shows
real networks on the Pixel, joins them with real passwords and browses.

## The 808's WLAN stack, top to bottom [verified unless marked; recovered contracts in src/recovered/]

```
wlansniffer.exe / wsfserver.exe (Wi-Fi app, scan list, wizard)      kept
connection manager, wlanagt.agt, CommsDat WLAN IAPs                   kept
wlmserverexe.exe + wlmserversrv.dll (WLAN engine: core_server = an 802.11 SME: scan parsing, join, roaming)
   eapol.dll via wlaneapolif.dll (the supplicant: WPA/WPA2 4-way handshake, EAP)   kept
   wlanhwinit.dll (MAC from the modem: ISI 1B 23 on ISC 0x38; PMM group 0x139 tuning)   kept
   driver interface: LDD "wlan" unit 1 (src/recovered/wlmserversrv/README.md)
wlannif.nif (ESock flow + MCPR; Ethernet II frames): LDD "wlan" unit 0 (src/recovered/wlannif/README.md)
-------------------------------------------------------------- replaced here
wlanldd.ldd (UMAC 802.11 MAC, 165 KB; channel side src/recovered/wlanldd/README.md)
wlanpdd.pdd ("wlan.phys", TI WiLink LMAC over SPI, 395 KB), wlanhpa.dll, spi2.dll
```

## The seam (decision, with evidence)

Replaced: wlanldd.ldd + wlanpdd.pdd. Kept: everything above, including the engine's 802.11 SME and eapol. Why there:
- The channel API is small and fully visible from the user sides: unit 1 requests 0..5, controls 0/1, fast control
  0x0E000000; unit 0 requests 0/1, controls 0/3/4, fast controls 0x0F000000..2; one 0x1d000-byte shared chunk whose
  user-visible parts are four positions counted from its end [V: the three recovered slices agree].
- The OIDs (0x0C000000..) are UMAC commands, not chip commands: scan, connect with BSSID/SSID/security + the
  association IEs, disconnect, keys, user-data port, RCPI. The chip below (WHA, TI firmware over SPI) is not needed.
- The engine parses scan results itself from 802.11 beacon / probe-response frames (type 1 on the unit-1 RX path) and
  runs the WPA2 handshake itself (eapol over EAPOL frames, type 0, on the same path). So the host side must speak 802.11
  frames and EAPOL, but nothing below.
- Rejected: below the UMAC (a fake WHA chip: 395 KB PDD, the TI command set, firmware blobs from wlanhwinit) and above
  the engine (a replacement wlmserver: loses the UI's own behaviour, much more code).

Data path decision: the 808 gets its own private subnet behind NAT on Linux, not a second station on wlan0. Linux keeps
its own connection (and USB ssh). The 808 "joins" a network virtually: association, the 4-way handshake and DHCP run
against our service, the traffic leaves through Linux's uplink. What this cannot fake [I]: the real network's own DHCP,
LAN services (printers, mDNS) and captive portals of a network other than the one Linux is on. The alternative (a
second station via a virtual interface, `iw dev wlan0 interface add`) is possible on ath10k but breaks "Linux keeps its
connection" on single-channel hardware: left for later if the owner wants LAN visibility.

Passwords: the WPA2 handshake is the 808's (eapol); the service is the authenticator and checks the 808's message 2 MIC
against the passphrase it knows. Fake mode: the fake APs' passphrases. Real mode: a JSON file
(`HOSTBRIDGE_WLAN_PSK_FILE`) or NetworkManager's saved connection of that SSID (`nmcli -s`). So the 808's own password
entry is checked for real, and a wrong one fails the way a real AP fails it (no message 3, then a deauthentication).
**Limit** [V by design]: a WPA2 network Linux has no passphrase for cannot be joined (the passphrase never leaves the
808's eapol: the LDD sees only EAPOL frames and the derived keys). Lifting it needs the passphrase from the 808 side: a
replacement of the eapol plug-in (wlaneapolif.dll interface) that hands it to the host, task wlan-eapol-seam (proposed).

## Our pieces

| piece | where | what |
|---|---|---|
| WLAN LDD "wlan" | src/standins/wlanldd/wlanldd.cpp (`wlanldd.ldd`) | units 0/1 as the 808's; OIDs -> service requests; the shared chunk with the 808's layout; RX slots (34 x 0x640) shared by both units, a 64-frame backlog for scan bursts; EAPOL/WAPI ethertypes to unit 1, the rest to unit 0 |
| empty PDD "wlan.phys" | src/standins/wlanldd/wlanpdd.cpp (`wlanpdd.pdd`) | the engine loads wlanpdd.pdd before the LDD |
| kernel clients of the bridge | src/standins/hostbridge/hostbridge_kern.h (HbKern, hostbridge.ldd ordinals 2..8) | an LDD opens a service channel without a user thread (callbacks in the bridge DFC under its mutex) |
| service `wlan` | tools/hostbridge/services/wlan.py, _wlan80211.py | fake APs / NetworkManager, probe responses, the WPA2 authenticator (PBKDF2, PRF, MIC, AES key wrap in pure Python), data to slirp (QEMU) or a TUN behind a built-in ARP/DHCP gateway (phone) |
| QEMU data path | tools/sydb/daemon.py | every session with the hostbridge: `-netdev user,net=10.0.3.0/24` + `-netdev dgram` (unix sockets `<session>/wlan-qemu.sock` <-> `wlan-frames.sock`) on hub 73 |
| WLAN hardware on | models/nokia-808-rm807/model.toml `[modem] product_profile` | PP 0x108 = 1 -> feature 0x6d (see "Traps") |
| ROM | `[[standins]] hack = "H-wlan-hostbridge"` (default ROM); variant `no-wlan` omits the hack and gets its own kernel-side-no-wlan.img | tools/device.py hack-gated stand-ins |

## Service protocol (`wlan`, little-endian)

| op | payload | reply |
|---|---|---|
| 1 INFO | - | `mac[6], u16 flags` (bit 0 real mode) |
| 2 SCAN | `u8 ssid_len, ssid[32]` | NOTIFY 0x20 per network first, then `u16 count`; a second SCAN: KErrInUse |
| 3 STOP_SCAN | - | KErrNone; the running SCAN answers KErrCancel (the LDD completes the OID KErrNone) |
| 4 CONNECT | `bssid[6], u8 ssid_len, ssid[32], u8 0, u16 auth_alg, u16 0, u32 encryption, u32 pairwise, u16 ie_len, ies` | KErrNone associated (WPA2: message 1 follows as a FRAME); KErrNotFound; KErrNotSupported (WPA3/SAE, 802.1X, WEP); KErrAccessDenied (real mode, no passphrase). The LDD turns failures into 802.11 status codes for the engine (1 unspecified, 13 unsupported authentication): a positive completion is the AP's status to the engine |
| 5 DISCONNECT | - | KErrNone |
| 6 TX | `u16 flags (bit 0 management side), u16 0, Ethernet II frame` | none (no reply is sent) |
| 7 ADD_KEY | the 0xa4-byte OID message | KErrNone (logs whether the pairwise key equals the handshake's TK) |
| 8 USER_DATA | `u8 enable` | KErrNone; data frames pass only while enabled and authorized |
| 9 RCPI | - | `u8 rcpi` |
| NOTIFY 0x20 BSS | `u8 rcpi, u8 channel, u16 0, 802.11 probe response (24-byte header + body)` | |
| NOTIFY 0x21 FRAME | Ethernet II frame for the station | |
| NOTIFY 0x22 LINKDOWN | `i32 802.11 reason` (15 = 4-way handshake timeout) | the LDD indicates media disconnect (0) |

The station address: the engine takes its MAC from wlanhwinit (the fake modem's 1B 23 answer, H-radio-addr:
`modem.wlan_mac`, else 02:51:4d:00:00:01); the NIF takes the LDD's (GetConfig = the service's INFO MAC). The service
defaults to the same 02:51:4d:00:00:01 (`HOSTBRIDGE_WLAN_MAC`, else `HOST_WLAN_MAC` as run.sh exports it for the
modem). The authenticator uses the station address of the EAPOL frames, so a mismatch cannot break the handshake.

## Fake mode (QEMU sessions)

Networks: `<session>/wlan.json` (`{"aps": [{ssid, bssid, channel, security: open|wpa2|wpa3|wpa2-eap|wep, passphrase,
rcpi}]}`), default "qembian" (WPA2, passphrase `qembianwlan`), "qembian-open", "Neighbour" (WPA2, weak) and
"qembian-wpa3" (SAE only: unsupported). Data: QEMU's slirp of the session (DHCP 10.0.3.15, DNS 10.0.3.3, NAT); without
it a built-in gateway answers ARP, DHCP (10.0.4.15) and pings to 10.0.4.1 only.

## Real mode (the Pixel)

Scan: `nmcli -t -e yes -f SSID,BSSID,CHAN,SIGNAL,SECURITY dev wifi list --rescan auto` (NetworkManager owns
wpa_supplicant on postmarketOS; nmcli needs no Python D-Bus binding) [I: pmOS ships nmcli with NetworkManager].
Data (task wlan-pixel-bundle, 2026-12-01): the bundle's run.sh makes the TUN **before** the daemon starts (the service
opens it by name) and gives the daemon `HOSTBRIDGE_WLAN_TUN/PHONE/GW/DNS`. Host profile `[host]` keys (device-bundle.py
`host_wlan`; not `HOST_*` env for the kernel):

| key | Pixel (google-sargo) | what |
|---|---|---|
| `wlan_tun` | `syw0` | the TUN (empty: no Wi-Fi data path) |
| `wlan_host` | `10.0.4.1/24` | Linux's end = `HOSTBRIDGE_WLAN_GW`, the router the service's DHCP announces |
| `wlan_phone` | `10.0.4.15` | the address the service's DHCP gives the 808 |
| `wlan_dns` | empty | the resolver the DHCP announces; empty: the gateway itself, which relays each UDP query to Linux's resolver (below) |

NAT: nft table `ip qembian_wlan` (masquerade of the phone's address out of any interface but the TUN), plus
`comment "qembian-wlan"` accept rules in a distribution's `inet filter forward` chain if there is one; iptables when
there is no nft. Packet data's TUN (`net_tun` sym0, 10.0.2.0/24, table `ip qembian`) can be up at the same time: own
interface, subnet, table and rule comment; the bundle build refuses the same TUN name or overlapping subnets. At exit
both are removed in the reverse order and ip_forward is put back as found. `WLAN=0 ./run.sh`: no TUN (the scan list and
the join still work, the daemon logs `real mode without HOSTBRIDGE_WLAN_TUN: no data path`); the set-up failing (no
CONFIG_TUN, no nft/iptables) prints `run.sh: Wi-Fi data set-up failed` and the phone starts without it. run.sh's
output line when it worked: `qembian: Wi-Fi data on syw0 (10.0.4.1/24, phone 10.0.4.15, DNS relayed by the gateway, NAT nft)`; the
daemon's: `wlan: TUN syw0 open`. Tests: tests/pixel_runsh_test.py (the blocks run with stand-in ip/nft/python3).
- [verified: Pixel 2026-12-01, tcpdump on syw0 + the 808 browser showing http://httpbin.org/ip, build/evidence/
  pixel-camera-wifi/] the TUN, the NAT out of wlan0 and the 808 browsing, once DNS was answered (next item).
- DNS (bug wifi-dns-unanswered, Pixel 2026-12-01): pmOS's /etc/resolv.conf is systemd-resolved's stub `127.0.0.53`
  only, so run.sh's `host_dns` (non-`127.*` servers) found none, the lease named the gateway 10.0.4.1 and nothing on
  Linux answers 10.0.4.1:53 (the distribution's `inet filter input` drops syw0 anyway): the browser's `A? httpbin.org`
  went unanswered and every page failed ("Browser unable to connect"); not TLS. Now, with `wlan_dns` empty, the
  wlan service's gateway is the resolver: `DnsRelay` (tools/hostbridge/services/wlan.py) sends each UDP query to the
  host's resolver from the daemon (`HOSTBRIDGE_WLAN_DNS_UPSTREAM`, else /etc/resolv.conf's first `nameserver`, read per
  query, stub included) and answers as 10.0.4.1:53, so names keep resolving when Linux changes networks. The daemon
  logs `wlan: DNS for the phone: ...` at the channel open and `wlan: DNS relay: first answer`. `host_dns` also reads
  systemd-resolved's uplink list (/run/systemd/resolve/resolv.conf) now, for packet data's `net_dns` (same bug on sym0:
  `DNS none`). Tests: tests/hostbridge_test.py WifiDnsUnanswered, tests/pixel_runsh_test.py wifi_dns_unanswered.
- [doubt] DNS over TCP to the gateway (an answer with TC set) is not relayed: nothing serves 10.0.4.1:53/tcp.
- [doubt] Which access point the browser uses: on the owner's 808 its setting was the "Internet" destination, which held
  only the packet-data AP ("Viettel Internet"); the joined WLAN "katyakbgn" was saved under "Uncategorised", so the
  browser (phone offline) failed at once without asking. Selecting katyakbgn in the browser's Settings > General >
  Access point (done 2026-12-01) makes it join and browse. Whether a real 808 files a WLAN joined from the WLAN list
  under "Internet" (and ours does not because of a setting of ours) was not checked.
- [doubt] Linux's own networks are not checked against `wlan_host` at run time: a Wi-Fi LAN that is itself 10.0.4.0/24
  would clash (change `wlan_host`/`wlan_phone` in the profile then).
- [inferred] DNS with a fixed `wlan_dns`: the 808 gets that resolver by DHCP once, at the join; with the relay (the
  default) a resolver change on Linux needs nothing.

Handshake failures: when message 1 has gone out `MSG1_RETRIES` (3) times without a valid message 2 the service ends the
link (LINKDOWN 15) and logs `wlan: 4-way handshake failed: <verdict>`, from what the station sent meanwhile:
- `N message 2 with a wrong MIC: the passphrase the 808 used differs from the host's ...`: the passphrase (the 808's
  typed or saved key vs NetworkManager's / `HOSTBRIDGE_WLAN_PSK_FILE`);
- `no EAPOL frame from the station at all after 3 message 1 to <MAC> (N other frames from it): ...`: not the passphrase.
  Message 1 did not reach the 808's eapol (its MAC differs from the one the service addresses: `HOST_WLAN_MAC` must be
  the same for the daemon and the kernel, commit 31110ddc), or the station's frames do not reach the bridge (LDD/TX
  path). Before 2026-12-01 this case was logged as "no valid message 2 (wrong passphrase?)" and misled the first Pixel
  test;
- `N EAPOL frames from the station, none a message 2 of this handshake ...`: frames that came but did not match
  message 1 (replay counter, key info): not the passphrase either.
- [doubt] A station that answers message 3 with no message 4 is not timed out (the link stays up without data).

## Traps (found on the way)

- **The engine needs three things a UMAC does that the OID list does not show** [V, 2026-12-01 QEMU]: (1) a scan ends
  with the scan-completed indication (11), the SCAN command's completion only means "started" (without it the list
  stays "searching"); (2) after CONNECT it waits for the 802.11 association-response frame on the RX path (EPL
  core_sub_operation_connect core_state_connect_frame) before eapol may run; (3) the management TX (request 2) is
  synchronous: it must always complete.
- **Kernel stack**: a user thread's supervisor stack is 4 KB; frame buffers live in the radio object, not on the stack
  (a 2.5 KB local overflowed it: kernel FAULT with DFAR just above SVC sp).
- **Driver reload**: the engine unloads the driver when WLAN is idle and the LDD's static data starts again at the next
  load; the host channel is closed with the last unit (else one channel leaked per load, of 32).
- **Saved keys**: the Wi-Fi app saves the IAP with the key typed first; a later attempt reuses it (a test with a wrong
  key first leaves a wrong saved key: the capture check proved the MIC math identical to the 808's).

- **WLAN was off by the modem's product profile**, not by a missing driver: safeatureinfoservice asks PN_INFO 1B 29 for
  PP ids 0x108/0x23/0x135/0x121/0x154 and maps PP 0x108 to feature 0x6d (KFeatureIdProtocolWlan); our fake modem echoed
  every value 0, so WlanServer's ConstructL left -5 at once (wlmserversrv 0x81e6a63a; the catch's return address
  0x81e6a63f) [V]. That was the "-5 on a WLAN scan". `[modem] product_profile` declares the 808's values.
- **Start-up**: until the global system state reaches a normal state (P&S 101f8766/41 = 109 RF on / 110 RF off) the
  engine answers scans KErrNotReady (core "WLAN disabled") [V: IPC trace, M:2 -> -18 at 67 s, state 110 at 70 s].
- **WLAN master switch**: KErrWlanOff (-30235) when CenRep 101f8e44/0x52 says off; the seed's persisted copy did [V]
  (the ROM default is on). The Wi-Fi app's toolbar switches it on.

## Open doubts

- [doubt] AddTxFrame returning 0: we return 0 only when the bridge ring is full (frame dropped); the 808's UMAC meaning
  (queued-but-full vs rejected) is not recovered.
- [inferred] TIndication 0 = media disconnect for a LINKDOWN (EPL order; the engine's table at 0x81e704ae maps 0 to
  core media_disconnect); after two handshake failures the 808 asks for the key again [V], which is its own handling.
- [doubt] The hosted kernel: Kern::ChunkCreate (shared kernel, multiple) and the HbKern kernel channel are not run on
  the hosted board yet (the LDD is in the `pixel` ROM through the default).
- [doubt] The 808 shows "limited connectivity" for a joined network: its internet-connectivity test server (Nokia's)
  no longer exists [inferred]; browsing works.
- [inferred] TScanMsg +0x5c/+0x60 (Belle words) are ignored.
- [doubt] whether the engine needs the association response IEs after CONNECT for WPA2 (the core may compare the AP's
  RSN IE from the scan with message 3's): the service sends the same RSN IE in both.
