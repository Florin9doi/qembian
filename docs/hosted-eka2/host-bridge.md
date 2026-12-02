# Host-bridge: one channel from Symbian adaptation plug-ins to Linux (design, 2026-11-29)

Status: core built 2026-11-29 (device in QEMU and hosted, hostbridge.ldd + hostbridge.dll, hostbridged with `echo` and
`clock`; "As built" below). Users: the 808's HWRM power state (H-power-hostbridge), light, vibra and haptics plug-ins (H-hwrm-hostbridge; docs/hostbridge/). Serves docs/hosted-eka2/phone-services.md "Direction": our replacement adaptation modules
(TSY, SA services, HWRM plug-ins, SSYs, audio adaptation, ECam plug-in, WLAN driver, BT HCI transport) talk to Linux
through this one channel instead of fake hardware or fake modem messages.

## Picture

```
 Symbian (hosted kernel process or QEMU guest)                 Linux host
 ─────────────────────────────────────────────                 ──────────────────────────────────────────────
 our adaptation plug-in (user side, e.g. linuxtsy.tsy)
   │ RHostBridge (hostbridge.dll): Open("modem"), Request(op, in, out, status), Notify(status)
   ▼
 hostbridge.ldd (our LDD, channel per open) ── shared ring + doorbell ──► syborg-hostbridge device model
                                            ◄── IRQ on completion/notify ─┘        │ Unix socket (SOCK_SEQPACKET)
                                                                                   ▼
                                                              hostbridged: one handler per service
                                                                power   -> /sys/class/power_supply
                                                                light   -> /sys/class/backlight, KMS DPMS (glserver)
                                                                haptics -> evdev FF
                                                                modem   -> ModemManager (D-Bus) / QMI
                                                                wlan    -> wpa_supplicant (D-Bus), tap device
                                                                bt      -> HCI user channel
                                                                audio   -> ALSA (control only; PCM on a shm ring)
```

## Choices and why

1. **A daemon outside the kernel process, over a Unix socket.** Service code in any language (Python with D-Bus for
   ModemManager and wpa_supplicant is the fast way), crash isolation (a dying handler never takes the phone down;
   it restarts and channels re-open), and the *same* daemon runs on the PC under QEMU (with fake handlers) and on the
   Pixel (with Linux handlers). The hosted device model and the QEMU device are both thin forwarders.
2. **One generic LDD for all services.** One Symbian driver to write and keep correct (cancellation, client death,
   server restart); services are names, not new drivers. Bulk data that must be fast (audio PCM, camera frames,
   Wi-Fi frames) uses a shared-memory ring per channel announced over the same protocol, with the doorbell only for
   wake-ups.
3. **Request/reply plus notifications.** Every adaptation interface we replace is asynchronous with cancellation
   (ETel, HWRM, SSM): a request carries an id; the reply completes the client's TRequestStatus; Cancel(id) is a
   message; host-initiated events (battery changed, incoming SMS, call state) arrive on an outstanding Notify.
4. **Versioned, length-prefixed, little-endian messages:**
   `{u16 version, u16 type (open/close/request/reply/cancel/notify), u32 channel, u32 id, u32 op, u32 status,
   u32 length, payload}`. Each service documents its ops and payloads in `docs/hostbridge/<service>.md`, with the
   Symbian contract it serves (from the recovered adaptation module) beside the Linux call.

## Pieces

| piece | where | notes |
|---|---|---|
| syborg-hostbridge device | src/qemu-syborg/hw/arm/ (QEMU) and src/hosted/variant/ (hosted) | I/O registers: ring base/size, doorbell, IRQ ack; forwards ring messages to the socket |
| hostbridge.ldd + hostbridge.dll | src/standins/hostbridge/ (or src/adaptation/hostbridge/) | logical channel per open; Request/Cancel/Notify; client death closes channels |
| hostbridged | tools/hostbridge/ (Python first; C where latency matters) | service registry, per-service handlers, fake handlers for QEMU tests |
| socket path | host profile: HOST_BRIDGE_SOCKET (platform/hosts/*.toml), QEMU: device property | the daemon is started by the bundle's run.sh / by sydb for sessions |

## Tests

Protocol unit tests on both ends (framing, version mismatch, oversize, cancel races, daemon restart); an LDD test
program in the guest (open, request, cancel, notify, client killed mid-request); a QEMU session with the fake daemon;
on the Pixel, per service, the owner check listed in phone-services.md.

## First services through it

`power` (battery, charger) and `light` (backlight, screen power) replace the stopgaps once the recovered SA battery
service and HWRM light adaptation tell us the exact contract; `modem` follows with the TSY recovery.

`power` is built (2026-11-29): docs/hostbridge/power.md; its client is our HWRM power state plug-in
(src/adaptation/hbpowerstate, swapped in for the 808's emadaptation.dll; hack H-power-hostbridge). ROM-swapped plug-ins
use `src/standins/hostbridge/hostbridge_inline.h` (RHostBridgeChannel, the RHostBridge calls inline) because
hostbridge.dll is not in the ROM.

## As built (2026-11-29)

**Device** `syborg-hostbridge` (QEMU `src/qemu-syborg/hw/arm/syborg_hostbridge.c`, hosted
`src/hosted/variant/hhostbridge.cpp`; registers, ring and message format in `syborg_hostbridge.h`, copied byte for byte
to `src/standins/_shared/hostbridge_proto.h`): physical 0xc000b000 (the Syborg snapshot device's slot: mapped by the
bootstrap, `KHwSVPSnapDevice`, modelled by nothing; H-hostbridge-snap-slot), IRQ 17, id 0xc51d0060.

| reg | name | |
|---|---|---|
| 0 | ID | 0xc51d0060 |
| 1 | VERSION | 1 (message header version) |
| 2 / 3 | RING_BASE / RING_SIZE | guest-physical ring area; writing RING_SIZE checks the area header and enables (0 disables) |
| 4 | DOORBELL | the guest added TX messages or freed RX space |
| 5 / 6 / 7 | INT_STATUS / INT_ACK / INT_ENABLE | bit 0 RX |
| 8 | CONNECTED | a daemon is connected |
| 9 | MAX_PAYLOAD | 8192 |
| 10 | DROPPED | malformed messages dropped, both directions |
| 11 | RING_STATUS | 0 ok, else bad size / magic / layout / unmapped / corrupt |

Ring area (the LDD's: 0x11000 bytes): header {magic "HBR1", tx_off, tx_size, rx_off, rx_size, then tx_head (guest),
tx_tail (device), rx_head (device), rx_tail (guest)}, TX 32 KB, RX 32 KB; free-running byte counters, messages padded
to 4 and copied with wrap-around. The socket carries the same messages unpadded, one per SOCK_SEQPACKET packet.

**Messages** exactly as in choice 4: `{u16 version=1, u16 type, u32 channel, u32 id, u32 op, i32 status, u32 length,
payload}`, little-endian, payload <= 8192. Types: 1 OPEN (payload = service name, 1..32 bytes), 2 CLOSE, 3 REQUEST,
4 REPLY, 5 CANCEL, 6 NOTIFY, and two the design did not have, 7 HOSTDOWN / 8 HOSTUP (device to guest only).

**Rules both device models apply** (`hb_tx_action`, `hb_rx_reject` in the header): no daemon -> OPEN/REQUEST answered
KErrNotReady at once, CANCEL/CLOSE vanish; guest version mismatch -> KErrNotSupported; oversize -> KErrTooBig (a bad
OPEN name: KErrArgument); a length past the ring's used bytes -> the TX ring is skipped to its head; daemon packets that
are short, of another version, oversize, of a length that does not match the packet, or of a guest/device type are
dropped and counted. Host-to-guest messages that do not fit the RX ring wait in the device (QEMU: up to 256, then the
socket is not read; hosted: 128 KB, then its reader thread waits). The device reconnects every 500 ms.

**API** (`src/standins/hostbridge/hostbridge.h`, `hostbridge.dll`):
`RHostBridge::Open(service)` (logical channel per open, owned by the process; KErrNotFound: no such service),
`TInt id = Request(op, in, out, status)` (id > 0, or an error with status completed), `Cancel(id)`, `Notify(buf, status)`
(buf = `THostBridgeNotice {op, status}` + payload; KErrOverflow if cut), `NotifyCancel()`, `State()`
(connected/open bits). Channel interface: DoControl 1 request (args struct), 2 cancel, 3 state; DoRequest 0 notify;
DoCancel 1. Limits: 32 channels, 16 outstanding requests and 16 queued notifications per channel (the oldest dropped).

**Deviations from the design above, and why:**
- *HOSTDOWN / HOSTUP types*: the guest must learn that the daemon went (to fail outstanding requests with KErrNotReady
  instead of leaving them pending forever) and came back (to re-open its channels: a restarted daemon knows none).
- *Cancel completes at once in the LDD* (KErrCancel), then the CANCEL goes to the host, which may answer or not; a late
  reply is dropped by id. The client never waits on the daemon for a cancel, and the race has one outcome.
- *The LDD assigns request ids* and returns them from `Request` (a synchronous DoControl carrying the TRequestStatus),
  so Cancel(id) needs no client-side bookkeeping.
- *Open without a daemon succeeds* (the channel is kept and opened again at HOSTUP; requests meanwhile complete with
  KErrNotReady): adaptation servers start at boot, possibly before the daemon; failing their open would need retry
  logic in every plug-in.
- *No per-channel shared-memory bulk rings yet* (choice 2): nothing needs them before audio/camera/Wi-Fi.
- *Daemon start*: sydb starts it for every session of a device whose profile has the `hostbridge` stand-in
  (`<session>/hostbridge.sock`, `hostbridge.log`; `SYDB_HOSTBRIDGE=0` to not; `sydb hostbridge stop|start|restart`
  for restart tests), and the bundle's run.sh on the phone (`$RUN/hostbridge.sock` -> `HOST_BRIDGE_SOCKET`, `--mode
  real`; `HOSTBRIDGE=0` to not; needs python3 there).
- *The test VM kernel* gained `CONFIG_UNIX` (src/hosted/linux/hosted.config) for the hosted device's socket.

**Kernel clients** (2026-12-01, `src/standins/hostbridge/hostbridge_kern.h`, hostbridge.ldd ordinals 2..8): a driver of
ours opens a service channel without a user thread: `HbKern::Open(service, MHbKernClient&, handle)` (waits for the
daemon's answer like RHostBridge::Open; KErrNone also without a daemon), `Request(handle, op, payload, len, &id)` (id
NULL = no reply wanted), `Cancel`, `Close`, `Lock/Unlock` (the bridge mutex: callbacks HbOpened/HbReply/HbNotice/
HbHostDown run in the bridge DFC with it held), `State`. The first kernel open installs the bridge's logical device
(Kern::InstallLogicalDevice) when no user client loaded hostbridge.ldd yet; a later load then gets KErrAlreadyExists,
which RHostBridge::LoadDriver accepts. First user: the WLAN LDD (docs/hostbridge/wlan.md).

**Daemon** `tools/hostbridge/hostbridged.py` (framing `hbproto.py`): one selector loop, timers; per connection its
channels; services = built-ins `echo` (op 1 echo, 2 delayed echo, 3 notify back, 4 given status) and `clock` (op 1
host real/monotonic time + UTC offset, 2 periodic NOTIFY, 3 stop), every `tools/hostbridge/services/<name>.py`, and
`--service NAME=FILE.py`; a module's `create(ctx, channel)` handler gets `ctx.mode` fake/real (template:
`services/_example.py`). A raising handler answers KErrGeneral; a request on an unknown channel KErrBadHandle.

**Tests**: `tests/hostbridge_test.py` (header copies and numbers, the C rules compiled for the host, hbproto, the daemon
as a process: echo, clock, notify order, cancel race, bad packets, raising handler, client death, restart);
`src/hosted/tests/kn_hostbridge.cpp` (the hosted device with a fake daemon: registers, ring checks, no-daemon answers,
framing errors both ways, request/cancel order, RX-full queueing, daemon restart); the guest program
`src/n95apps/hbtest` (`hbtest`, `hbtest offline`; 23 + 3 checks, a child killed mid-request), run on the 808 in a sydb
session (QEMU).
