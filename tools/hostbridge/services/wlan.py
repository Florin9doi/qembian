"""Host-bridge service `wlan`: the radio under the 808's own WLAN engine (docs/hostbridge/wlan.md). Our WLAN LDD
(src/standins/wlanldd, in place of wlanldd.ldd + wlanpdd.pdd) turns the engine's UMAC commands into these requests;
the engine, its scan list, the connection wizard, eapol (the 4-way handshake), wlannif and the IP stack stay the
808's. Original work.

Ops (payload little-endian; the LDD is the only client):
  1 INFO        -> u8 mac[6], u16 flags (bit 0: real mode)
  2 SCAN        u8 ssid_len, u8 ssid[32] (0 = every network) -> one NOTIFY 0x20 BSS per network, then the REPLY
                u16 count. A second SCAN while one runs: KErrInUse
  3 STOP_SCAN   -> KErrNone (a running SCAN answers KErrCancel)
  4 CONNECT     u8 bssid[6], u8 ssid_len, u8 ssid[32], u8 pad, u16 auth_alg, u16 pad, u32 encryption,
                u32 pairwise_cipher, u16 ie_len, u8 ies[ie_len] (the station's RSN IE for the association)
                -> KErrNone = associated; KErrNotFound = no such network now; KErrNotSupported = a security this
                radio cannot give (WPA3/SAE, 802.1X, WEP); KErrAccessDenied = WPA2 with a passphrase the host does not
                have (real mode). WPA2: message 1 of the 4-way handshake follows as a FRAME notice.
  5 DISCONNECT  -> KErrNone
  6 TX          u16 flags (bit 0: from the management side = EAPOL), u16 pad, Ethernet II frame -> no reply
  7 ADD_KEY     u32 type, u32 index, u8 mac[6], u16 len, u8 key[len] -> KErrNone (logged: does the pairwise key
                match the handshake's TK)
  8 USER_DATA   u8 enable -> KErrNone (data frames flow only while enabled, as the UMAC's port)
  9 RCPI        -> u8 rcpi of the joined network
NOTIFY 0x20 BSS      u8 rcpi, u8 channel, u16 pad, an 802.11 management frame (24-byte header + body) for the engine:
                     probe responses during a SCAN, the association response before a CONNECT's reply
NOTIFY 0x21 FRAME    an Ethernet II frame for the station (EAPOL or data)
NOTIFY 0x22 LINKDOWN i32 reason (802.11 reason code: 15 = 4-way handshake timeout, 3 = AP left, ...)

fake  the networks of <socket dir>/wlan.json (`sydb wlan`; default FAKE_WORLD below: "qembian" WPA2 passphrase
      "qembianwlan", "qembian-open", "Neighbour" WPA2 weak, "qembian-wpa3" SAE only). A WPA2 join runs a real 4-way
      handshake against the passphrase (wrong passphrase = no message 3, then LINKDOWN 15, as an AP).
      Data: QEMU's slirp through a dgram socket pair when the session has one (<socket dir>/wlan-qemu.sock, QEMU
      -netdev dgram + hubport to -netdev user: tools/sydb/daemon.py), else a built-in gateway (ARP, DHCP, ping).
real  scan = NetworkManager's list (`nmcli dev wifi list`), Linux keeps its own connection: the 808 joins a network
      virtually and its traffic goes through Linux by NAT. Passphrases: HOSTBRIDGE_WLAN_PSK_FILE (json ssid ->
      passphrase), else NetworkManager's saved connection of that SSID (`nmcli -s`); the 808's own passphrase is checked
      against it in the handshake. Data: HOSTBRIDGE_WLAN_TUN (a TUN the bundle's run.sh made, with NAT: host profile
      wlan_tun, "syw0" on the Pixel) behind the built-in gateway (ARP, DHCP: phone HOSTBRIDGE_WLAN_PHONE 10.0.4.15,
      gateway HOSTBRIDGE_WLAN_GW 10.0.4.1 = Linux's end of the TUN, DNS HOSTBRIDGE_WLAN_DNS, else the gateway itself:
      DnsRelay asks the host's resolver, HOSTBRIDGE_WLAN_DNS_UPSTREAM or /etc/resolv.conf's first, per query).
"""
import fcntl
import json
import os
import socket
import struct
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _wlan80211 as w  # noqa: E402

KErrNone, KErrNotFound, KErrCancel, KErrNotSupported, KErrArgument = 0, -1, -3, -5, -6
KErrAccessDenied, KErrInUse, KErrNotReady = -21, -14, -18
OP_INFO, OP_SCAN, OP_STOP_SCAN, OP_CONNECT, OP_DISCONNECT, OP_TX, OP_ADD_KEY, OP_USER_DATA, OP_RCPI = range(1, 10)
NOTE_BSS, NOTE_FRAME, NOTE_LINKDOWN = 0x20, 0x21, 0x22
TX_MGMT = 1
REASON_UNSPECIFIED, REASON_AP_LEFT, REASON_4WAY_TIMEOUT = 1, 3, 15
MSG1_RETRIES, MSG1_INTERVAL = 3, 1.0
SCAN_TIME = 0.3                        # fake: seconds a scan takes
TUNSETIFF, IFF_TUN, IFF_NO_PI = 0x400454ca, 0x0001, 0x1000

# the station's MAC: the same one the 808's engine gets from wlanhwinit (the fake modem's 1B 23 answer, H-radio-addr:
# modem.wlan_mac, else 02:51:4d:00:00:01), so the NIF (our LDD's GetConfig) and the engine's eapol agree
FAKE_MAC = '02:51:4d:00:00:01'
FAKE_WORLD = {
    'aps': [
        {'ssid': 'qembian', 'bssid': '02:51:3e:00:00:01', 'channel': 6, 'security': 'wpa2',
         'passphrase': 'qembianwlan', 'rcpi': 170},
        {'ssid': 'qembian-open', 'bssid': '02:51:3e:00:00:02', 'channel': 1, 'security': 'open', 'rcpi': 150},
        {'ssid': 'Neighbour', 'bssid': '02:51:3e:00:00:03', 'channel': 11, 'security': 'wpa2',
         'passphrase': 'not-for-you-1', 'rcpi': 70},
        {'ssid': 'qembian-wpa3', 'bssid': '02:51:3e:00:00:04', 'channel': 36, 'security': 'wpa3', 'rcpi': 120},
    ]
}
GW_MAC = '02:51:3e:00:ff:01'           # the built-in gateway's MAC


def rcpi_of_dbm(dbm):
    return max(0, min(220, int((dbm + 110) * 2)))


# ---------------------------------------------------------------- worlds (where the networks come from)

class FakeWorld:
    def __init__(self, path):
        self.path = path

    def load(self):
        try:
            with open(self.path) as f:
                d = json.load(f)
        except (OSError, ValueError):
            d = FAKE_WORLD
        return [dict(a) for a in d.get('aps', [])]

    def scan(self):
        return self.load()

    def passphrase(self, ap):
        return ap.get('passphrase')


def nmcli_split(line):
    """nmcli -t -e yes: fields split at ':' that is not escaped by a backslash"""
    out, cur, esc = [], '', False
    for c in line:
        if esc:
            cur += c
            esc = False
        elif c == '\\':
            esc = True
        elif c == ':':
            out.append(cur)
            cur = ''
        else:
            cur += c
    out.append(cur)
    return out


def security_of(nm):
    s = nm.upper()
    if not s or s == '--':
        return 'open'
    if 'WPA2' in s or 'WPA1' in s:
        return 'wpa2-eap' if '802.1X' in s else 'wpa2'
    if 'WPA3' in s:
        return 'wpa3'
    if 'WEP' in s:
        return 'wep'
    return 'wpa2'


class NmWorld:
    """NetworkManager: scan list and saved passphrases. run(argv) -> stdout (tests replace it)"""

    def __init__(self, env, run=None):
        self.env = env
        self.run = run or (lambda argv: subprocess.run(argv, capture_output=True, text=True, timeout=15).stdout)

    def scan(self):
        out = self.run(['nmcli', '-t', '-e', 'yes', '-f', 'SSID,BSSID,CHAN,SIGNAL,SECURITY', 'dev', 'wifi', 'list',
                        '--rescan', 'auto'])
        aps = []
        for line in out.splitlines():
            f = nmcli_split(line)
            if len(f) < 5 or not f[0]:
                continue
            try:
                ch, sig = int(f[2]), int(f[3])
            except ValueError:
                continue
            aps.append({'ssid': f[0], 'bssid': f[1].lower(), 'channel': ch, 'security': security_of(f[4]),
                        'rcpi': rcpi_of_dbm(sig / 2 - 100)})
        return aps

    def passphrase(self, ap):
        pf = self.env.get('HOSTBRIDGE_WLAN_PSK_FILE')
        if pf:
            try:
                with open(pf) as f:
                    p = json.load(f).get(ap['ssid'])
                if p:
                    return p
            except (OSError, ValueError):
                pass
        for line in self.run(['nmcli', '-t', '-e', 'yes', '-f', 'NAME,TYPE', 'connection', 'show']).splitlines():
            f = nmcli_split(line)
            if len(f) < 2 or 'wireless' not in f[1]:
                continue
            ssid = self.run(['nmcli', '-g', '802-11-wireless.ssid', 'connection', 'show', 'id', f[0]]).strip()
            if ssid == ap['ssid']:
                psk = self.run(['nmcli', '-s', '-g', '802-11-wireless-security.psk', 'connection', 'show', 'id',
                                f[0]]).strip()
                if psk:
                    return psk
        return None


# ---------------------------------------------------------------- data backends

def host_resolver(path='/etc/resolv.conf'):
    """the host's first resolver (systemd-resolved's stub 127.0.0.53 included: the daemon runs on the host)"""
    try:
        with open(path) as f:
            for line in f:
                p = line.split()
                if len(p) >= 2 and p[0] == 'nameserver' and '.' in p[1]:
                    return p[1]
    except OSError:
        pass
    return None


class DnsRelay:
    """DNS for the station at the gateway's own address: each UDP query goes to the host's resolver from a socket of
    the daemon, the answer comes back as from gateway:53. Bug wifi-dns-unanswered (Pixel 2026-12-01): /etc/resolv.conf
    there is systemd-resolved's stub only, run.sh found no resolver to give the phone, DHCP named the gateway and nothing
    on Linux answers 10.0.4.1:53 (inet filter input drops syw0), so the browser failed on every name. Asking the
    host's resolver per query also follows Linux to another network (no DNS address fixed at start).
    `upstream`: a fixed resolver (HOSTBRIDGE_WLAN_DNS_UPSTREAM), else the first nameserver of `resolv`, read per query.
    UDP only [doubt]: a truncated answer (TC) makes the station retry over TCP to the gateway, which nothing serves."""

    TIMEOUT = 5.0

    def __init__(self, ctx, upstream=None, resolv='/etc/resolv.conf', sock=socket.socket):
        self.ctx, self.upstream, self.resolv, self.sock = ctx, upstream, resolv, sock
        self.pending = {}                       # socket -> timer
        self.stats = {'queries': 0, 'answers': 0, 'failed': 0}

    def _sel(self):
        return getattr(self.ctx, 'sel', None)

    def query(self, payload, answer):
        """send one DNS message; answer(bytes) is called with the reply (never on failure or timeout)"""
        self.stats['queries'] += 1
        server = self.upstream or host_resolver(self.resolv)
        if not server:
            self.stats['failed'] += 1
            return False
        try:
            s = self.sock(socket.AF_INET, socket.SOCK_DGRAM)
            s.setblocking(False)
            s.connect((server, 53))
            s.send(payload)
        except OSError as e:
            self.stats['failed'] += 1
            if self.stats['failed'] <= 3:
                self.ctx.log('wlan: DNS relay to %s: %s' % (server, e))
            return False
        sel = self._sel()
        if sel is None:                         # no event loop (tests without one): wait briefly here
            s.settimeout(self.TIMEOUT)
            try:
                self._answer(s, answer, s.recv(65535))
            except OSError:
                self.stats['failed'] += 1
            s.close()
            return True
        t = self.ctx.call_later(self.TIMEOUT, lambda: self._drop(s))
        self.pending[s] = t
        sel.register(s, 1, lambda _f: self._readable(s, answer))
        return True

    def _answer(self, s, answer, data):
        self.stats['answers'] += 1
        if self.stats['answers'] == 1:
            self.ctx.log('wlan: DNS relay: first answer (%d bytes)' % len(data))
        answer(data)

    def _readable(self, s, answer):
        try:
            data = s.recv(65535)
        except OSError:
            data = None
        self._drop(s, failed=not data)
        if data:
            self._answer(s, answer, data)

    def _drop(self, s, failed=True):
        t = self.pending.pop(s, None)
        if t is None:
            return
        t.cancelled = True
        if failed:
            self.stats['failed'] += 1
        sel = self._sel()
        if sel is not None:
            try:
                sel.unregister(s)
            except (KeyError, ValueError):
                pass
        s.close()

    def close(self):
        for s in list(self.pending):
            self._drop(s, failed=False)


class Gateway:
    """the built-in gateway for one station: ARP + DHCP + ping of the gateway; DNS at the gateway's address through
    `relay` (a DnsRelay) when the DHCP lease names the gateway as resolver (dns empty); other IPv4 to `ip_out` (a TUN)
    or dropped; ip_in() takes IPv4 from the TUN for the station"""

    def __init__(self, phone='10.0.4.15', gw='10.0.4.1', dns=(), ip_out=None, relay=None):
        self.phone, self.gw, self.dns, self.ip_out, self.relay = phone, gw, list(dns), ip_out, relay
        self.sta = None

    def frame_from_station(self, frame, to_station):
        self.sta = frame[6:12]
        rep = w.arp_reply(frame, self.gw, GW_MAC) or w.dhcp_reply(frame, self.gw, GW_MAC, self.phone, self.dns or [self.gw])
        if rep:
            to_station(rep)
            return
        if frame[12:14] != b'\x08\x00':
            return
        ip = frame[14:]
        if ip[16:20] == socket.inet_aton(self.gw) and len(ip) >= 28 and ip[9] == 1:
            import net as _net               # the net service's ICMP echo reply
            r = _net.echo_reply(bytes(ip))
            if r:
                to_station(w.ether(self.sta, GW_MAC, w.ETH_IP, r))
            return
        if self.relay and ip[16:20] == socket.inet_aton(self.gw) and ip[9] == 17 and len(ip) >= 28:
            ihl = (ip[0] & 15) * 4
            sport, dport = struct.unpack_from('!HH', ip, ihl)
            if dport == 53:
                src, sta = socket.inet_ntoa(ip[12:16]), self.sta
                self.relay.query(bytes(ip[ihl + 8:]), lambda a: to_station(
                    w.ether(sta, GW_MAC, w.ETH_IP, w.udp4(self.gw, 53, src, sport, a))))
                return
        if self.ip_out:
            self.ip_out(bytes(ip))

    def ip_in(self, ip, to_station):
        if self.sta:
            to_station(w.ether(self.sta, GW_MAC, w.ETH_IP, ip))


def handshake_verdict(hs, msg1_sent, sta):
    """why a 4-way handshake ended without a valid message 2, from what the station sent meanwhile (hs: frames, eapol,
    mic counts). Pixel 2026-12-01: 'no valid message 2 (wrong passphrase?)' was logged when the 808 had sent no EAPOL
    frame at all (message 1 went to the wrong station address): the passphrase was never checked."""
    if hs['mic']:
        return ('%d message 2 with a wrong MIC: the passphrase the 808 used differs from the host\'s for this network '
                '(NetworkManager\'s saved one or HOSTBRIDGE_WLAN_PSK_FILE)' % hs['mic'])
    if hs['eapol']:
        return ('%d EAPOL frames from the station, none a message 2 of this handshake (replay counter or key info '
                'not matching message 1): not the passphrase' % hs['eapol'])
    return ('no EAPOL frame from the station at all after %d message 1 to %s (%d other frames from it): the station '
            'did not take message 1 (its MAC differs from %s? HOST_WLAN_MAC for the daemon and the kernel) or its '
            'frames do not reach the bridge (driver): not the passphrase' % (msg1_sent, sta, hs['frames'], sta))


# ---------------------------------------------------------------- the service

class Handler:
    def __init__(self, ctx, channel):
        self.ctx, self.ch = ctx, channel
        self.env = getattr(ctx, 'env', None) or os.environ
        self.real = getattr(ctx, 'mode', 'fake') == 'real'
        sdir = os.path.dirname(os.path.abspath(getattr(ctx, 'path', None) or '.'))
        self.sdir = sdir
        self.world = NmWorld(self.env) if self.real else FakeWorld(self.env.get('HOSTBRIDGE_WLAN_WORLD')
                                                                     or os.path.join(sdir, 'wlan.json'))
        self.mac = w.mac_bytes(self.env.get('HOSTBRIDGE_WLAN_MAC') or self.env.get('HOST_WLAN_MAC') or FAKE_MAC)
        self.scan_id = None
        self.ap, self.auth, self.authorized, self.user_data = None, None, False, False
        self.msg1_timer = 0
        self.hs = {'frames': 0, 'eapol': 0, 'mic': 0}
        self.stats = {'tx': 0, 'rx': 0, 'dropped': 0}
        self.slirp = self.tun = None
        self.gateway = self.relay = None
        self._data_setup()

    def log(self, text):
        log = getattr(self.ctx, 'log', None)
        if log:
            log('wlan: ' + text)

    def _sel(self):
        return getattr(self.ctx, 'sel', None)

    # ---- data backend
    def _data_setup(self):
        if self.real:
            name = self.env.get('HOSTBRIDGE_WLAN_TUN', '')
            dns = [d for d in self.env.get('HOSTBRIDGE_WLAN_DNS', '').split(',') if d]
            # no resolver given (run.sh's default): the lease names the gateway, which relays to the host's resolver
            self.relay = None if dns else DnsRelay(self.ctx, self.env.get('HOSTBRIDGE_WLAN_DNS_UPSTREAM') or None,
                                                   self.env.get('HOSTBRIDGE_WLAN_RESOLV', '/etc/resolv.conf'))
            self.gateway = Gateway(self.env.get('HOSTBRIDGE_WLAN_PHONE', '10.0.4.15'),
                                   self.env.get('HOSTBRIDGE_WLAN_GW', '10.0.4.1'), dns, self._tun_write, self.relay)
            self.log('DNS for the phone: %s' % (', '.join(dns) if dns else 'the gateway, relayed to the host\'s '
                                                 'resolver (%s)' % (self.relay.upstream or host_resolver(
                                                     self.relay.resolv) or 'none in /etc/resolv.conf')))
            if name:
                try:
                    fd = os.open('/dev/net/tun', os.O_RDWR | os.O_NONBLOCK)
                    fcntl.ioctl(fd, TUNSETIFF, struct.pack('16sH', name.encode(), IFF_TUN | IFF_NO_PI))
                    self.tun = fd
                    if self._sel():
                        self._sel().register(fd, 1, lambda _f: self._tun_readable())
                    self.log('TUN %s open' % name)
                except OSError as e:
                    self.log('TUN %s: %s (no data path)' % (name, e))
            else:
                self.log('real mode without HOSTBRIDGE_WLAN_TUN: no data path (run.sh: WLAN=0, no wlan_tun in the '
                         'host profile, or its Wi-Fi data set-up failed: see its output)')
            return
        qemu = self.env.get('HOSTBRIDGE_WLAN_QEMU') or os.path.join(self.sdir, 'wlan-qemu.sock')
        mine = os.path.join(self.sdir, 'wlan-frames.sock')
        if os.path.exists(qemu):
            s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
            try:
                if os.path.exists(mine):
                    os.unlink(mine)
                s.bind(mine)
                s.connect(qemu)
                s.setblocking(False)
                self.slirp = s
                if self._sel():
                    self._sel().register(s, 1, lambda _f: self._slirp_readable())
                self.log('frames to QEMU slirp (%s)' % qemu)
                return
            except OSError as e:
                self.log('slirp socket %s: %s (built-in gateway)' % (qemu, e))
                s.close()
        self.gateway = Gateway('10.0.4.15', '10.0.4.1', ['10.0.4.1'])

    def _tun_write(self, ip):
        if self.tun is not None:
            try:
                os.write(self.tun, ip)
            except OSError:
                self.stats['dropped'] += 1

    def _tun_readable(self):
        for _ in range(64):
            try:
                ip = os.read(self.tun, 65536)
            except BlockingIOError:
                return
            except OSError as e:
                self.log('TUN read: %s' % e)
                return
            if ip and ip[0] >> 4 == 4 and self.gateway:
                self.gateway.ip_in(ip, self._data_to_station)

    def _slirp_readable(self):
        for _ in range(64):
            try:
                f = self.slirp.recv(65536)
            except (BlockingIOError, OSError):
                return
            self._data_to_station(f)

    def _data_to_station(self, frame):
        if not (self.ap and self.authorized and self.user_data):
            self.stats['dropped'] += 1
            return
        self.stats['rx'] += 1
        self.ch.notify(NOTE_FRAME, 0, bytes(frame))

    # ---- requests
    def request(self, id, op, data):
        if op == OP_INFO:
            return KErrNone, self.mac + struct.pack('<H', 1 if self.real else 0)
        if op == OP_SCAN:
            if self.scan_id is not None:
                return KErrInUse, b''
            want = data[1:1 + data[0]] if data and data[0] <= 32 else b''
            self.scan_id = id
            self.ctx.call_later(0 if self.real else SCAN_TIME, lambda: self._scan_done(id, want))
            return None
        if op == OP_STOP_SCAN:
            if self.scan_id is not None:
                self.ch.reply(self.scan_id, KErrCancel)
                self.scan_id = None
            return KErrNone, b''
        if op == OP_CONNECT:
            return self._connect(data), b''
        if op == OP_DISCONNECT:
            self._leave('disconnect')
            return KErrNone, b''
        if op == OP_TX:
            self._tx(data[4:], struct.unpack_from('<H', data)[0] if len(data) >= 4 else 0)
            return None                              # no reply: the LDD does not wait for one
        if op == OP_ADD_KEY:
            # the LDD sends the engine's whole ADD_CIPHER_KEY message (0xa4 bytes, layout in
            # src/recovered/wlmserversrv/README.md); the pairwise key is checked by finding the handshake's TK in it
            if self.auth and self.auth.tk:
                if self.auth.tk in data:
                    self.log('ADD_KEY: the pairwise key matches the handshake')
                elif self.auth.gtk in data:
                    self.log('ADD_KEY: the group key matches the handshake')
                else:
                    self.log('ADD_KEY: a key that is not from the handshake')
            else:
                self.log('ADD_KEY (%d bytes)' % len(data))
            return KErrNone, b''
        if op == OP_USER_DATA:
            self.user_data = bool(data and data[0])
            self.log('user data %s' % ('on' if self.user_data else 'off'))
            return KErrNone, b''
        if op == OP_RCPI:
            return KErrNone, bytes([self.ap.get('rcpi', 0) if self.ap else 0])
        return KErrNotSupported, b''

    def _scan_done(self, id, want):
        if self.scan_id != id:
            return
        self.scan_id = None
        try:
            aps = self.world.scan()
        except Exception as e:                       # nmcli missing, timeout: an empty list, not a dead service
            self.log('scan failed: %s' % e)
            aps = []
        n = 0
        for i, ap in enumerate(aps):
            ssid = ap['ssid'].encode()
            if want and ssid != want:
                continue
            body = w.beacon_body(ssid, ap['channel'], ap['security'], tsf=1000000 + i)
            frame = w.mgmt_frame(w.FC_PROBE_RESP, self.mac, ap['bssid'], ap['bssid'], body, seq=i)
            self.ch.notify(NOTE_BSS, 0, struct.pack('<BBH', ap.get('rcpi', 100), ap['channel'] & 0xff, 0) + frame)
            n += 1
        self.log('scan: %d networks' % n)
        self.ch.reply(id, KErrNone, struct.pack('<H', n))

    def _connect(self, data):
        if len(data) < 6 + 1 + 32 + 1 + 4 + 4 + 4 + 2:
            return KErrArgument
        bssid = data[0:6]
        ssid = data[7:7 + min(data[6], 32)].decode('utf-8', 'replace')
        auth_alg = struct.unpack_from('<H', data, 40)[0]
        enc, pair = struct.unpack_from('<II', data, 44)
        ielen = struct.unpack_from('<H', data, 52)[0]
        self._leave('new connect')
        try:
            aps = self.world.scan() if self.real else self.world.load()
        except Exception as e:
            self.log('connect: network list failed: %s' % e)
            aps = []
        ap = next((a for a in aps if w.mac_bytes(a['bssid']) == bssid), None) or \
            next((a for a in aps if a['ssid'] == ssid), None)
        self.log('CONNECT "%s" %s auth %d enc %d pairwise %d ie %d: %s' % (ssid, w.mac_str(bssid), auth_alg, enc, pair,
                                                                            ielen, ap and ap['security'] or 'not found'))
        if not ap:
            return KErrNotFound
        sec = ap['security']
        if sec in ('wpa3', 'wpa2-eap', 'wep'):
            return KErrNotSupported
        self.ap = dict(ap)
        # the engine's connect step waits for the association response frame, as the UMAC forwards it
        self.ch.notify(NOTE_BSS, 0, struct.pack('<BBH', ap.get('rcpi', 100), ap['channel'] & 0xff, 0)
                       + w.mgmt_frame(w.FC_ASSOC_RESP, self.mac, ap['bssid'], ap['bssid'], w.assoc_resp_body(sec)))
        if sec == 'open':
            self.authorized = True
            return KErrNone
        pw = self.world.passphrase(ap)
        if pw is None and self.real:
            self.log('no passphrase on the host for "%s"' % ssid)
            self.ap = None
            return KErrAccessDenied
        self.authorized = False
        self.auth = w.Authenticator(pw, ap['ssid'], ap['bssid'], self.mac, w.rsn_ie(), self._eapol_out)
        self.hs = {'frames': 0, 'eapol': 0, 'mic': 0}  # what the station sent during this handshake (handshake_verdict)
        self.msg1_timer += 1
        t = self.msg1_timer
        self.ctx.call_later(0.05, lambda: self._msg1(t))
        return KErrNone

    def _msg1(self, t):
        if t != self.msg1_timer or not self.auth or self.auth.state not in ('idle', 'msg1'):
            return
        if self.auth.msg1_sent >= MSG1_RETRIES:
            self.log('4-way handshake failed: %s: link down' % handshake_verdict(self.hs, self.auth.msg1_sent,
                                                                                 w.mac_str(self.mac)))
            self._leave('handshake timeout')
            self.ch.notify(NOTE_LINKDOWN, 0, struct.pack('<i', REASON_4WAY_TIMEOUT))
            return
        self.auth.start()
        self.ctx.call_later(MSG1_INTERVAL, lambda: self._msg1(t))

    def _eapol_out(self, eapol):
        k = w.parse_eapol_key(eapol)
        self.log('EAPOL to %s: key info %s' % (w.mac_str(self.mac), hex(k['info']) if k else '-'))
        self.ch.notify(NOTE_FRAME, 0, w.ether(self.mac, self.ap['bssid'], w.ETH_EAPOL, eapol))

    def _leave(self, why):
        if self.ap:
            self.log('leave "%s": %s' % (self.ap['ssid'], why))
        self.ap, self.auth, self.authorized = None, None, False
        self.msg1_timer += 1

    def _tx(self, frame, flags):
        if len(frame) < 14 or not self.ap:
            self.stats['dropped'] += 1
            return
        etype = struct.unpack_from('>H', frame, 12)[0]
        if self.auth:
            self.hs['frames'] += 1
        if etype == w.ETH_EAPOL:
            k = w.parse_eapol_key(frame[14:])
            self.log('EAPOL from %s: key info %s, %d bytes' % (w.mac_str(frame[6:12]), hex(k['info']) if k else '-',
                                                               len(frame)))
            if self.auth:
                self.hs['eapol'] += 1
                r = self.auth.on_frame(frame[14:], frame[6:12])
                if r == 'mic':
                    self.hs['mic'] += 1
                    self.log('4-way handshake: message MIC wrong (passphrase mismatch)')
                    if not self.real:              # fake networks only: the capture lets a test check the MIC math
                        self.log('capture: aa %s spa %s anonce %s msg2 %s' % (
                            w.mac_str(self.auth.aa), w.mac_str(self.auth.spa), self.auth.anonce.hex(), frame[14:].hex()))
                elif r == 'done':
                    self.authorized = True
                    self.log('4-way handshake done: "%s" authorized' % self.ap['ssid'])
            return
        if not (self.authorized and self.user_data):
            self.stats['dropped'] += 1
            return
        self.stats['tx'] += 1
        if self.slirp:
            try:
                self.slirp.send(frame)
            except OSError:
                self.stats['dropped'] += 1
        elif self.gateway:
            self.gateway.frame_from_station(bytes(frame), self._data_to_station)

    def cancel(self, id):
        if id == self.scan_id:
            self.scan_id = None

    def close(self):
        self._leave('channel closed')
        if self.relay:
            self.relay.close()
        for attr in ('slirp',):
            s = getattr(self, attr)
            if s is not None:
                if self._sel():
                    try:
                        self._sel().unregister(s)
                    except (KeyError, ValueError):
                        pass
                s.close()
                setattr(self, attr, None)
        if self.tun is not None:
            if self._sel():
                try:
                    self._sel().unregister(self.tun)
                except (KeyError, ValueError):
                    pass
            os.close(self.tun)
            self.tun = None


def create(ctx, channel):
    return Handler(ctx, channel)
