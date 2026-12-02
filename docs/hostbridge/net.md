# Internet for Symbian through Linux's network (PROPOSAL, 2026-11-30; task pixel-internet-tun)

Status: (c1) **built** 2026-11-30 (section "(c1) as built"); (a) **built** 2026-12-01 as an opt-in ROM variant (section "(a) as built"). Question: which path gives every Symbian app IP connectivity through Linux's
Wi-Fi/cellular with the least new code, as an interim before our TSY carries packet data. Evidence:
src/recovered/bcatoisc/README.md (the packet-data BCA, recovered whole), docs/research/n8-packet-data-mock.md,
docs/devices/nokia-n8-rm596/ethernet.md, `src/qemu-syborg/hw/arm/syborg_modem_core.c`.

## The 808's packet-data path [V unless marked]

```
app -> ESock (tcpip6.prt, ipproto.dll) -> pdp.dll (PDP tier: RPacketService/RPacketContext on ETel)
    -> rawip.dll (BCA named by CommsDat ModemBearer.BCAStack = "BcaToIsc"; bare IP datagrams, MTU 1500)
    -> bcatoisc.dll (MBca: Read = ISA DataReceive, Write = DataSend behind flow control; Ioctl unsupported)
    -> ISA data channel -> (our phones) iscpeer stand-in -> fake modem core -> host network hook
control plane: pdp.dll -> ETel -> COMMONTSY -> nokiatsy (slice c) -> GPDS 0x31 + PN_PIPE 0xD9 -> fake modem core
```

The fake modem core (shared by QEMU and the hosted board) already answers the whole control plane with a virtual
SIM and bridges the data channel to the host as Ethernet frames: QEMU feeds them to slirp (N8 browser loads pages,
commit 8c8ba54; 808 "SIM, data, settings message" commit 315f887). It does its own MSS clamping and fragmentation
for the guest's 1402-byte receive buffer (MTU `sim.mtu`, 1400). **The hosted board's three net hooks are empty**
(`src/hosted/variant/hmodem.cpp` `HostNetPresent/Send/Flush`; hacks.md "no packet data (no network)").

## Candidates

| | seam | new code | works for every app? | verdict |
|---|---|---|---|---|
| (c1) | hosted fake modem net hooks -> Linux TUN, virtual SIM on (nokiatsy + fake modem unchanged) | ~150 lines host C++ in hmodem.cpp, a TUN + NAT set-up in the bundle's run.sh; **no Symbian code** | yes: the stock packet-data IAP, destinations, browser rules | **chosen now** |
| (a) | our BCA replacing bcatoisc.dll over a host-bridge `net` channel to a TUN; PDP set-up by the TSY | ~300 lines guest C++ (hbbca.dll) + a daemon service; needs a TSY that activates a context | yes | **chosen for linuxtsy** (when nokiatsy and the fake modem leave, (c1) leaves with them) |
| (b) | LAN bearer (EthInt.nif + packet driver) or a new NIF with its own IAP | packet driver/LDD, CommsDat records | **no**: no CMManager LAN plug-in in the firmware, the browser's connection manager never offers LAN, RConnection::Start -1 (tried on the N8, ethernet.md) | rejected |
| (c2) | fake WLAN (wlannif + our WLAN LDD/PDD pair) | the WLAN driver pair's contract (large) | yes, offline-capable | later, as phone-services #12 (real Wi-Fi inside Symbian) |
| (c3) | tun.prt / tundriveragt (VPN tunnel interface) | - | needs a real underlying interface | not a bearer |

Why (c1) first: everything above the host hook exists and is tested in QEMU on the 808; the hosted board only lacks
the hook bodies. Its cost is identity: the phone shows the virtual SIM's test network ("qembian", 001/01), not the
Pixel's SIM, which is what the 808 shows on the Pixel today anyway (no SIM). It is an interim by construction: it
lives in the fake modem.

Why (a) next: once linuxtsy (slice a, ModemManager) replaces nokiatsy, no GPDS reaches the fake modem. linuxtsy's
packet context (slice c, task nokiatsy-slice-c / its linuxtsy port) answers RPacketContext with an address from the
daemon, and data needs a path that does not go through ISI: the BCA is the narrowest one (10 methods, bare IP, one
packet per call; interface in src/recovered/bcatoisc/README.md). Later the same `net` service switches from TUN to
the real bearer (ModemManager's rmnet/ipa netdev) without touching the guest.

## (c1) hosted modem -> TUN (build task pixel-internet-tun-hosted)

- `hmodem.cpp`: open the TUN fd given by the bundle (`HOST_NET_TUN=/dev/net/tun:sym0` or an inherited fd;
  `IFF_TUN|IFF_NO_PI`). `HostNetPresent` = fd open. `HostNetSend(frame)`: the core sends Ethernet frames to slirp's
  gateway MAC: drop non-IPv4 (ethertype != 0x0800), write `frame+14` to the TUN. A reader thread: `read()` one
  datagram, prepend `dst 52:54:00:12:34:99 (the core's data_mac), src 52:55:0a:00:02:02 (gw_mac), 08 00`, hand it to
  `sybmodem_net_receive` under the modem lock (as HostedModemSetPower does); a 0 return keeps the packet until
  `HostNetFlush`. ARP never reaches Linux (the core answers its own; TX uses a fixed gateway MAC).
- Addresses: phone `sim.ip` 10.0.2.15, TUN peer 10.0.2.2/24 on Linux, `sim.dns` = a resolver reachable from the
  TUN (the Pixel's upstream from NetworkManager, or 10.0.2.2 with a dnsmasq/systemd-resolved stub listening there).
- run.sh (once per boot, sudo): `ip tuntap add dev sym0 mode tun user $USER; ip addr add 10.0.2.2/24 dev sym0;
  ip link set sym0 up; sysctl -w net.ipv4.ip_forward=1;` NAT
  `nft add table ip qembian; nft add chain ip qembian post '{ type nat hook postrouting priority 100; }';
  nft add rule ip qembian post ip saddr 10.0.2.15 oifname != "sym0" masquerade` (or the iptables MASQUERADE
  equivalent). The emulator then needs no capability. `NET=0` skips it.
- Device profile: the 808 instance on the Pixel gets `[overrides.sim] present = true` (+ APN "internet" in the
  operator settings the virtual SIM already sends).
- Tests: `src/hosted/tests/kn_modem*` with a socketpair standing in for the TUN (frame strip/prepend, non-IPv4 drop,
  backpressure: receive 0 then flush); QEMU unchanged (slirp). Owner check: the 808 browser opens a page on the Pixel.

### (c1) as built (2026-11-30)

What differs from the plan above, and what is verified [V] or still to check [I]:
- **Kernel** (`src/hosted/variant/hmodem.cpp`): `HOST_NET_TUN` = an interface name (opened through `/dev/net/tun`,
  `TUNSETIFF` `IFF_TUN|IFF_NO_PI`; the interface exists already: run.sh) or `fd:N` (an inherited descriptor). With it
  set, `HostedModemAttach` prepends `sim.present=1;sim.ip=$HOST_NET_PHONE;sim.dns=$HOST_NET_DNS;` to the board config
  (the core takes the first match): **the virtual SIM comes with the TUN**, no profile override needed. A TUN that
  cannot be opened is logged and the phone runs without packet data. `HostedModemNetAttach(fd)` is the test entry.
- TX (`HostNetSend`, under the modem lock): non-IPv4 frames dropped and counted (only the core's ARP replies can be
  such: it already drops non-IPv4 from the guest), `write(frame + 14)`. RX: one host thread `h-modemnet` reads one
  datagram, drops IPv6 and runts, prepends `52:54:00:12:34:99 <- 52:55:0a:00:02:02, 08 00` and hands it to the core
  under the modem lock **after `sybmodem_net_can_receive`** (the core's `modem_push` drops a frame when its queue is
  full; QEMU asks can_receive first, so must we). Not taken = held (the reader sleeps on a futex) until the core's
  `net_flush` (guest read the queue down to half, or a context became active) delivers it. [V: kn_modemnet]
- **run.sh** (`tools/hosted/device-bundle.py`): `[host] net_tun/net_host/net_phone/net_dns` of the host profile
  (`platform/hosts/google-sargo.toml`: sym0, 10.0.2.2/24, 10.0.2.15, empty) become run.sh's `NET_*` (not `HOST_*` env:
  the kernel gets `HOST_NET_*` only when the set-up worked). Set-up: old leftovers removed; TUN by `ip tuntap` or,
  with BusyBox `ip`, python3 `TUNSETIFF` + `TUNSETPERSIST`; address, up; `ip_forward` 1 (old value restored at exit);
  NAT nft `table ip qembian` (postrouting masquerade for the phone's address leaving through any other interface) or
  iptables MASQUERADE; a distribution `inet filter forward` chain (policy drop) gets two accept rules commented
  "qembian" (an accept in our own table cannot override its drop). DNS: `NET_DNS=`, else the first non-127.x
  nameserver of /etc/resolv.conf (none: a warning, the phone has no resolver). Everything is removed by the EXIT trap
  (INT/TERM exit through it). `NET=0`: nothing done, no SIM. A failed set-up starts the phone without packet data.
  [V: the net part run in `unshare -rn` with nft, with iptables only, with a forward-drop `inet filter` table and a
  BusyBox-like `ip`: created, listed, removed; I: pmOS's own firewall and resolv.conf on the Pixel]
- **Tests**: `kn_modemnet` (socketpair as the TUN: strip/prepend, IPv6/runt drops, 1500-byte fragmentation by the
  core, 80 datagrams with no guest reads: 60 queued, one held, all 80 in order after the reads, a datagram before the
  context dropped); `kn_modemtun` (the VM kernel now has `CONFIG_INET`/`CONFIG_TUN`: the test re-executes itself with
  `HOST_NET_*` in its environment, the attach opens `qtun0` with the 32-bit `TUNSETIFF` on arm64, the activation reports
  the environment's address and DNS, a Linux UDP datagram reaches the guest and the guest's reaches a Linux socket).
  The hosted 808 boots through start-up with `HOST_NET_TUN` in the VM (kn_efile `--rom nokia-808-rm807 --gl --env
  HOST_NET_TUN=qtun0 ...`: SIM, registration, pipe made; the same four start-up panics as without it). QEMU unchanged:
  808 instance with `[overrides.sim] present = true`, sms-provision, Save, browser -> http://example.com/ loaded over
  slirp (2026-11-30). [I: the 808 browser on the Pixel: owner check, phone-services.md checklist]
- **Access point**: the browser needs the "Internet" IAP the operator settings SMS creates. `HOST_SMS_FIFO` (run.sh
  makes `$RUN/sms.fifo` with packet data on): one SMS-DELIVER TPDU in hex per line into the core's `sybmodem_sms`
  (held until the 808 switches SMS reception on); `sudo ./run.sh provision [APN]` writes tools/sms_provision.py's
  message there. Then Messaging > Configuration message > Yes (untrusted server) > Options > Save. [V: kn_modemnet
  FIFO part; the same message saved and used on the QEMU 808]
- Not done: the browser in the hosted VM (no network device in the test VM, and driving the hosted 808's browser there
  costs more than the owner's check on the Pixel).

## (a) host-bridge service `net` (build task hb-bca-net, after linuxtsy slice c)

Guest: `hbbca.dll` (ordinal 1 `NewBcaFactoryL`), shadowing bcatoisc.dll from ROFS (same name; or CommsDat
BCAStack set to `HbBca`). It ignores the channel name except for logging.

### Ops (little-endian; header and rules: docs/hosted-eka2/host-bridge.md)

| op | dir | payload | reply / notes |
|---|---|---|---|
| 1 OPEN | req | `u16 len, channel id (UTF-8)` | status; payload `u16 mtu` (1500). Starts RX notifications |
| 2 TX | req | one IP datagram (<= mtu) | KErrNone as soon as written to the TUN (or dropped: also KErrNone; a host error never tears the connection down) |
| 3 CLOSE | req | - | KErrNone; stops RX |
| 4 CONFIG | req | - | `u8 ip4[4], u8 dns1[4], u8 dns2[4], u16 mtu, u8 ip6_iid[8]` (linuxtsy's RPacketContext::GetConfig reads it; one source of truth for the address) |
| 0x10 RX | notify | `u16 count, {u16 len, datagram}*` packed to <= 8192 | several packets per notice |
| 0x11 DOWN | notify | `i32 reason` | the Linux bearer went away; the BCA completes the pending Read with KErrDisconnected |

BCA mapping: Open -> OPEN; Write -> TX (one outstanding, completes on the reply); Read -> next packet from a small
guest queue fed by RX notices (refill by keeping one `Notify` outstanding); Close/Shutdown -> CLOSE + NotifyCancel;
Ioctl -> KErrNotSupported.

### Packet ring needs

The generic ring carries it at browsing rates: 32 KB each way, 8 KB payload. Two limits matter: 16 queued
notifications per channel with the **oldest dropped** (a 16-notice burst = ~24 KB of downlink lost without batching)
and 16 outstanding requests. So: batch RX packets in one notice (above), give the `net` channel a deeper notice queue
(64) in hostbridge.ldd, and leave the per-channel shared-memory bulk ring (host-bridge choice 2) for when throughput
above ~10 Mbit/s is wanted (measure with a download on the Pixel first).

### Linux side

`tools/hostbridge/services/net.py`: opens the TUN `sym0` created by run.sh (above; no root in the daemon), adds the
fd to the selector loop, batches reads into RX notices, writes TX payloads. Fake mode (QEMU tests): no TUN; answers
ICMP echo to the gateway address and drops the rest, enough for an in-guest ping test. Real bearer later:
ModemManager `Bearer.Interface` (rmnet_data0) replaces the TUN as the next hop: route 10.0.2.15 through NAT to it,
or hand the bearer's own address to CONFIG and bridge datagrams to a raw socket on that netdev.

### (a) as built (2026-12-01, task hb-bca-net; hack H-net-hostbridge; opt-in ROM variant `net-hostbridge`)

- **Guest** `src/adaptation/hbbca` (build.sh): our `bcatoisc.dll` (uid3 0x102857a0, ordinal 1 `NewBcaFactoryL`, no
  writable data, inline channel code from hostbridge_inline.h) in ROFS3 shadows the XIP original, so rawip loads it
  unchanged through CommsDat `BCAStack` "BcaToIsc". Written against src/recovered/_shared/inc/bca/bca.h; no EPL code.
  Payload code in `inc/hbbcamap.h` (host-compiled in the tests). The control plane is unchanged: nokiatsy + the fake
  modem's GPDS activate the context and give its address (10.0.2.15); only datagrams move.
- **Deviation from the ops table above: RX is pulled, not pushed.** op 5 **RECV** (one outstanding per channel, a
  second = KErrInUse) is answered as soon as one packet is queued, with `u16 count, {u16 len, datagram}*` <= 8192
  (batching); the BCA hands the batch out one datagram per Read and asks again when it is used up. Reason: the LDD
  keeps 16 notices per channel and drops the oldest, so pushed downlink bursts would be lost inside the guest; pulled
  ones wait in the daemon (256 packets, oldest dropped and counted). So no LDD change was needed. NOTIFY 0x11 DOWN is
  sent as planned and the pending RECV completes KErrDisconnected (that is what the BCA uses). OPEN/TX/CLOSE/CONFIG as
  in the table; TX/RECV before OPEN = KErrNotReady, after DOWN = KErrDisconnected.
- **BCA rules**: Write completes KErrNone always (link down / oversize = dropped); RECV or TX answered KErrNotReady
  (no daemon, a restarted one: the LDD re-opens the channel at HOSTUP but the new daemon knows no link) -> OPEN again
  every 300 ms until it works; only DOWN reaches rawip (the pending Read fails KErrDisconnected, rawip tears the
  connection down). Close/Shutdown = cancel all + close the channel (the daemon's handler closes the link). Ioctl:
  KErrNotSupported (rawip asks 404/22 and 404/30 and copes) [V]. Serial lines `HBBCA:` (first 6 packets each way, then
  every 1024th).
- **Daemon** `tools/hostbridge/services/net.py`. Fake mode: ICMP echo requests to any address answered; everything
  else to a loop socket `<socket dir>/net-loop.sock` (or `HOSTBRIDGE_NET_LOOP`), bound while the link is open: a peer
  that sends there (`HELLO`) gets the guest's other packets, and what it sends goes to the guest (`DOWN`+i32 = DOWN,
  `UP`). Real mode: `HOSTBRIDGE_NET_TUN` = an existing TUN (IFF_TUN|IFF_NO_PI, no root), a read error = DOWN; CONFIG
  from `HOSTBRIDGE_NET_PHONE/DNS/MTU`.
- **Channel id**: rawip passes `100Int_13` on the 808 (data channel 13 of the context; matches bcatoisc's "digits after
  Int_ anywhere") [V] - this closes the first "Open" item below.
- **Verified** [V, 808 QEMU session, ROM variant net-hostbridge, SIM present, IAP made by `netap gprs`,
  build/evidence/net-hostbridge/]: `netap ping 1 10.0.2.2 3` -> 3 of 3 answered through hbbca (1-7 ms); `netap test 1
  example.com` -> the DNS query reached a host peer on the loop socket, its answer came back, resolved 10.0.2.2, TCP SYNs
  reached the peer; `sydb hostbridge restart` mid-connection -> `RECV -18: opening again`, `link up (re-open)`, then
  `ping 8.8.8.8` 2 of 2 on the same connection. Tests: tests/hostbridge_test.py NetPackets, NetService (echo, batching,
  queue overflow, DOWN, close/cancel, CONFIG, real mode without TUN), NetDaemon (ping, loop both ways + DOWN, daemon
  restart), NetBca (hbbcamap.h, the built DLL's ordinal 1 and no `__cxa_pure_virtual` call).
- **Not done / not verified**: DOWN in the guest (host-side tests only); real mode against a TUN (unit-tested only for
  its failure path); run.sh does not yet hand the TUN to the daemon instead of the kernel (with (c1) the kernel holds
  `sym0`; for linuxtsy, give the daemon `HOSTBRIDGE_NET_TUN` and leave `HOST_NET_TUN` unset); the browser through
  hbbca; IPv6; throughput. The default ROM keeps bcatoisc.dll (the ISA path).
- Note for sessions: use `--gl host` (the default); `--gl soft` is not supported on GPU-first ROMs such as the 808 (it boot-loops; docs/sydb.md).

## Open

- Which channel name the 808's nokiatsy hands rawip (`Int_<n>` for bcatoisc, or `DATAPORT::0`) [not read; irrelevant
  to both chosen seams].
- IPv6: the fake modem's context is IPv4 (PDP type 0x21); the `net` service carries both, CONFIG's ip6 is optional.
- Whether rawip ever asks Ioctl KBCAMtu: bcatoisc refuses every option, so rawip copes with KErrNotSupported [V].
