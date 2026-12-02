"""802.11 / WPA2 helpers for the host-bridge `wlan` service (tools/hostbridge/services/wlan.py; docs/hostbridge/wlan.md).
Original work, written from the public standards (IEEE 802.11-2012 clauses 8 and 11.6, RFC 3394, FIPS 197); no code
taken from any other implementation. Not loaded as a service (the leading underscore).

What is here:
  aes128_encrypt / aes_key_wrap / aes_key_unwrap   AES-128 (encrypt direction only) and the RFC 3394 key wrap, pure
                                                    Python: the Pixel's python3 may have no `cryptography` package
  pmk / prf / ptk                                   PSK -> PMK (PBKDF2-SHA1, 4096), the 802.11 PRF, PTK split
  ie / rsn_ie / beacon_body / mgmt_frame             information elements and probe-response frames
  eapol_key / parse_eapol_key / eapol_mic            EAPOL-Key frames (descriptor type 2, key descriptor version 2)
  Authenticator                                     the AP side of the 4-way handshake (CCMP pairwise + group)
  ether / arp_reply / dhcp_reply                    a tiny L2/L3 terminator (ARP for the gateway, DHCP for one station)
"""
import hashlib
import hmac
import os
import socket
import struct

# ---------------------------------------------------------------- AES-128 (FIPS 197), encrypt direction

def _xt(a):
    a <<= 1
    return (a ^ 0x11b) & 0xff if a & 0x100 else a


def _sbox():
    s = [0] * 256
    p = q = 1
    while True:                       # walk the multiplicative group with generator 3, inverse with 0xf6
        p = p ^ _xt(p)
        q ^= q << 1
        q ^= q << 2
        q ^= q << 4
        q &= 0xff
        if q & 0x80:
            q ^= 0x09
        x = q ^ ((q << 1) | (q >> 7)) ^ ((q << 2) | (q >> 6)) ^ ((q << 3) | (q >> 5)) ^ ((q << 4) | (q >> 4))
        s[p] = (x ^ 0x63) & 0xff
        if p == 1:
            break
    s[0] = 0x63
    return s


SBOX = _sbox()
INV_SBOX = [0] * 256
for _i, _v in enumerate(SBOX):
    INV_SBOX[_v] = _i


def _expand(key):
    assert len(key) == 16
    w = [list(key[i:i + 4]) for i in range(0, 16, 4)]
    rcon = 1
    for i in range(4, 44):
        t = list(w[i - 1])
        if i % 4 == 0:
            t = [SBOX[b] for b in t[1:] + t[:1]]
            t[0] ^= rcon
            rcon = _xt(rcon)
        w.append([a ^ b for a, b in zip(w[i - 4], t)])
    return [sum(w[r * 4:r * 4 + 4], []) for r in range(11)]


def aes128_encrypt(key, block):
    rk = _expand(bytes(key))
    s = [b ^ k for b, k in zip(block, rk[0])]
    for r in range(1, 11):
        s = [SBOX[b] for b in s]
        s = [s[((c + row) % 4) * 4 + row] for c in range(4) for row in range(4)]
        if r != 10:
            m = []
            for c in range(4):
                a = s[c * 4:c * 4 + 4]
                t = a[0] ^ a[1] ^ a[2] ^ a[3]
                m += [a[i] ^ t ^ _xt(a[i] ^ a[(i + 1) % 4]) for i in range(4)]
            s = m
        s = [b ^ k for b, k in zip(s, rk[r])]
    return bytes(s)


def aes128_decrypt(key, block):
    rk = _expand(bytes(key))
    s = [b ^ k for b, k in zip(block, rk[10])]
    for r in range(9, -1, -1):
        s = [s[((c - row) % 4) * 4 + row] for c in range(4) for row in range(4)]
        s = [INV_SBOX[b] for b in s]
        s = [b ^ k for b, k in zip(s, rk[r])]
        if r:
            m = []
            for c in range(4):
                a = s[c * 4:c * 4 + 4]
                u = _xt(_xt(a[0] ^ a[2]))
                v = _xt(_xt(a[1] ^ a[3]))
                a = [a[0] ^ u, a[1] ^ v, a[2] ^ u, a[3] ^ v]
                t = a[0] ^ a[1] ^ a[2] ^ a[3]
                m += [a[i] ^ t ^ _xt(a[i] ^ a[(i + 1) % 4]) for i in range(4)]
            s = m
    return bytes(s)


def aes_key_wrap(kek, data):
    """RFC 3394 with the default IV; len(data) a multiple of 8, >= 16"""
    n = len(data) // 8
    assert len(data) % 8 == 0 and n >= 2
    a, r = b'\xa6' * 8, [data[i * 8:i * 8 + 8] for i in range(n)]
    for j in range(6):
        for i in range(n):
            b = aes128_encrypt(kek, a + r[i])
            t = n * j + i + 1
            a = (int.from_bytes(b[:8], 'big') ^ t).to_bytes(8, 'big')
            r[i] = b[8:]
    return a + b''.join(r)


def aes_key_unwrap(kek, data):
    """RFC 3394 unwrap; None when the integrity check fails (tests and the authenticator's self-check)"""
    n = len(data) // 8 - 1
    a, r = data[:8], [data[8 + i * 8:16 + i * 8] for i in range(n)]
    for j in range(5, -1, -1):
        for i in range(n - 1, -1, -1):
            t = n * j + i + 1
            b = aes128_decrypt(kek, (int.from_bytes(a, 'big') ^ t).to_bytes(8, 'big') + r[i])
            a, r[i] = b[:8], b[8:]
    return b''.join(r) if a == b'\xa6' * 8 else None


# ---------------------------------------------------------------- keys (802.11 11.6.1)

def pmk(passphrase, ssid):
    """the PSK of a passphrase (8..63 ASCII) or a 64-hex-digit PSK given as such"""
    if isinstance(passphrase, str) and len(passphrase) == 64 and all(c in '0123456789abcdefABCDEF' for c in passphrase):
        return bytes.fromhex(passphrase)
    p = passphrase.encode() if isinstance(passphrase, str) else passphrase
    s = ssid.encode() if isinstance(ssid, str) else ssid
    return hashlib.pbkdf2_hmac('sha1', p, s, 4096, 32)


def prf(key, label, data, bits):
    out, i = b'', 0
    while len(out) * 8 < bits:
        out += hmac.new(key, label + b'\0' + data + bytes([i]), hashlib.sha1).digest()
        i += 1
    return out[:bits // 8]


def ptk(pmk_, aa, spa, anonce, snonce):
    """(KCK, KEK, TK) for CCMP (PTK 384 bits)"""
    d = min(aa, spa) + max(aa, spa) + min(anonce, snonce) + max(anonce, snonce)
    p = prf(pmk_, b'Pairwise key expansion', d, 384)
    return p[:16], p[16:32], p[32:48]


# ---------------------------------------------------------------- frames

def mac_bytes(s):
    return bytes(int(x, 16) for x in s.split(':')) if isinstance(s, str) else bytes(s)


def mac_str(b):
    return ':'.join('%02x' % x for x in b)


def ie(eid, data):
    return bytes([eid, len(data)]) + data


OUI_IEEE = b'\x00\x0f\xac'
SUITE_CCMP, SUITE_TKIP = OUI_IEEE + b'\x04', OUI_IEEE + b'\x02'
AKM_PSK, AKM_8021X, AKM_SAE = OUI_IEEE + b'\x02', OUI_IEEE + b'\x01', OUI_IEEE + b'\x08'


def rsn_ie(akm=AKM_PSK, pairwise=SUITE_CCMP, group=SUITE_CCMP):
    return ie(48, struct.pack('<H', 1) + group + struct.pack('<H', 1) + pairwise + struct.pack('<H', 1) + akm
              + b'\x00\x00')


def channel_freq(ch):
    return 2484 if ch == 14 else 2407 + 5 * ch if ch < 14 else 5000 + 5 * ch


def freq_channel(mhz):
    return 14 if mhz == 2484 else (mhz - 2407) // 5 if mhz < 3000 else (mhz - 5000) // 5


CAP_ESS, CAP_PRIVACY, CAP_SHORT_PREAMBLE, CAP_SHORT_SLOT = 0x0001, 0x0010, 0x0020, 0x0400


def beacon_body(ssid, channel, security='wpa2', tsf=0, interval=100, extra_ies=b''):
    """fixed fields + IEs of a beacon / probe response: SSID, rates (b/g), DS parameter set, RSN for wpa2"""
    s = ssid.encode() if isinstance(ssid, str) else ssid
    cap = CAP_ESS | CAP_SHORT_SLOT | (CAP_PRIVACY if security != 'open' else 0)
    body = struct.pack('<QHH', tsf, interval, cap)
    body += ie(0, s) + ie(1, bytes([0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24]))
    if channel <= 14:
        body += ie(3, bytes([channel]))
    body += ie(50, bytes([0x30, 0x48, 0x60, 0x6c]))
    if security == 'wpa2':
        body += rsn_ie()
    elif security == 'wpa3':
        body += rsn_ie(akm=AKM_SAE)
    elif security == 'wpa2-eap':
        body += rsn_ie(akm=AKM_8021X)
    return body + extra_ies


FC_PROBE_RESP, FC_BEACON, FC_ASSOC_RESP = 0x0050, 0x0080, 0x0010


def assoc_resp_body(security='wpa2', status=0, aid=1):
    """capability, status code, AID (two top bits set), rates: the frame the 808's engine waits for after CONNECT
    (EPL core_sub_operation_connect core_state_connect_frame; docs/hostbridge/wlan.md)"""
    cap = CAP_ESS | CAP_SHORT_SLOT | (CAP_PRIVACY if security != 'open' else 0)
    return struct.pack('<HHH', cap, status, 0xC000 | aid) + ie(1, bytes([0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24])) \
        + ie(50, bytes([0x30, 0x48, 0x60, 0x6c]))


def mgmt_frame(fc, da, sa, bssid, body, seq=0):
    return struct.pack('<HH', fc, 0) + mac_bytes(da) + mac_bytes(sa) + mac_bytes(bssid) + struct.pack('<H', seq << 4) + body


def parse_ies(data):
    out, i = [], 0
    while i + 2 <= len(data):
        eid, ln = data[i], data[i + 1]
        if i + 2 + ln > len(data):
            break
        out.append((eid, data[i + 2:i + 2 + ln]))
        i += 2 + ln
    return out


# ---------------------------------------------------------------- EAPOL-Key (802.11 11.6.2)

ETH_EAPOL, ETH_IP, ETH_ARP, ETH_IP6 = 0x888E, 0x0800, 0x0806, 0x86DD
KI_VER2, KI_PAIRWISE, KI_INSTALL, KI_ACK, KI_MIC, KI_SECURE, KI_ERROR, KI_REQUEST, KI_ENC = \
    2, 1 << 3, 1 << 6, 1 << 7, 1 << 8, 1 << 9, 1 << 10, 1 << 11, 1 << 12


def eapol_key(info, replay, nonce=b'\0' * 32, data=b'', key_len=16, rsc=b'\0' * 8, mic=b'\0' * 16, version=2):
    body = struct.pack('>BHHQ', 2, info, key_len, replay) + nonce + b'\0' * 16 + rsc + b'\0' * 8 + mic \
        + struct.pack('>H', len(data)) + data
    return struct.pack('>BBH', version, 3, len(body)) + body


MIC_OFF = 4 + 1 + 2 + 2 + 8 + 32 + 16 + 8 + 8     # 81: the MIC field inside the EAPOL frame


def eapol_mic(kck, frame):
    z = frame[:MIC_OFF] + b'\0' * 16 + frame[MIC_OFF + 16:]
    return hmac.new(kck, z, hashlib.sha1).digest()[:16]


def with_mic(kck, frame):
    return frame[:MIC_OFF] + eapol_mic(kck, frame) + frame[MIC_OFF + 16:]


def parse_eapol_key(frame):
    """dict of the EAPOL-Key fields, or None (not an EAPOL-Key frame)"""
    if len(frame) < 4 + 95 or frame[1] != 3:
        return None
    ln = struct.unpack_from('>H', frame, 2)[0]
    b = frame[4:4 + ln]
    if len(b) < 95 or b[0] not in (2, 254):
        return None
    info, klen, replay = struct.unpack_from('>HHQ', b, 1)
    dlen = struct.unpack_from('>H', b, 93)[0]
    return {'info': info, 'key_len': klen, 'replay': replay, 'nonce': b[13:45], 'mic': b[77:93],
            'data': b[95:95 + dlen], 'frame': frame[:4 + ln]}


def ether(dst, src, etype, payload):
    return mac_bytes(dst) + mac_bytes(src) + struct.pack('>H', etype) + payload


class Authenticator:
    """the AP side of the 4-way handshake for one association (WPA2-PSK, CCMP). send(eth_payload) gets each EAPOL
    frame to transmit; start() sends message 1. on_frame(eapol) takes the station's frames and returns 'done' when
    message 4 arrived, 'mic' on a MIC failure (wrong passphrase: the frame is dropped, as an AP does), else None.
    The pairwise/group keys are kept (tk, gtk) so the ADD_KEY the station's driver gets can be checked."""

    def __init__(self, passphrase, ssid, aa, spa, ap_rsn_ie, send, rand=os.urandom):
        self.pmk = pmk(passphrase, ssid) if passphrase is not None else None
        self.aa, self.spa, self.rsn, self.send, self.rand = mac_bytes(aa), mac_bytes(spa), ap_rsn_ie, send, rand
        self.replay, self.anonce = 0, rand(32)
        self.gtk, self.state, self.tk, self.kck = rand(16), 'idle', None, None
        self.msg1_sent = 0

    def start(self):
        self.replay += 1
        self.state = 'msg1'
        self.msg1_sent += 1
        self.send(eapol_key(KI_VER2 | KI_PAIRWISE | KI_ACK, self.replay, self.anonce))

    def on_frame(self, frame, spa=None):
        """spa: the station's address from the frame's Ethernet header; the 808's engine takes its MAC from
        wlanhwinit (src/recovered/wlmserversrv/README.md), which may differ from the one the driver reports"""
        k = parse_eapol_key(frame)
        if not k:
            return None
        info = k['info']
        if spa and self.state == 'msg1':
            self.spa = mac_bytes(spa)
        if self.state == 'msg1' and info & KI_MIC and not info & KI_SECURE and k['replay'] == self.replay:
            if self.pmk is None:
                return 'mic'
            kck, kek, tk = ptk(self.pmk, self.aa, self.spa, self.anonce, k['nonce'])
            if not hmac.compare_digest(eapol_mic(kck, k['frame']), k['mic']):
                return 'mic'
            self.kck, self.kek, self.tk = kck, kek, tk
            gtk_kde = b'\xdd' + bytes([6 + len(self.gtk)]) + OUI_IEEE + b'\x01' + bytes([1, 0]) + self.gtk
            data = self.rsn + gtk_kde
            if len(data) % 8 or len(data) < 16:
                data += b'\xdd' + b'\0' * ((8 - (len(data) + 1) % 8) % 8)
            self.replay += 1
            self.state = 'msg3'
            m3 = eapol_key(KI_VER2 | KI_PAIRWISE | KI_INSTALL | KI_ACK | KI_MIC | KI_SECURE | KI_ENC, self.replay,
                           self.anonce, aes_key_wrap(kek, data))
            self.send(with_mic(kck, m3))
            return None
        if self.state == 'msg3' and info & KI_MIC and info & KI_SECURE and k['replay'] == self.replay:
            if not hmac.compare_digest(eapol_mic(self.kck, k['frame']), k['mic']):
                return 'mic'
            self.state = 'done'
            return 'done'
        return None


# ---------------------------------------------------------------- the station's IP set-up (real mode, and fake
# mode without QEMU's slirp): ARP for the gateway, DHCP for the one station, ICMP echo for the gateway

def _csum(data):
    if len(data) & 1:
        data += b'\0'
    s = sum(struct.unpack('!%dH' % (len(data) // 2), data))
    while s >> 16:
        s = (s & 0xffff) + (s >> 16)
    return ~s & 0xffff


def ip4(src, dst, proto, payload, ttl=64):
    h = struct.pack('!BBHHHBBH4s4s', 0x45, 0, 20 + len(payload), 0, 0, ttl, proto, 0,
                    socket.inet_aton(src), socket.inet_aton(dst))
    return h[:10] + struct.pack('!H', _csum(h)) + h[12:] + payload


def udp4(src, sport, dst, dport, payload):
    u = struct.pack('!HHHH', sport, dport, 8 + len(payload), 0) + payload
    ph = socket.inet_aton(src) + socket.inet_aton(dst) + struct.pack('!BBH', 0, 17, len(u))
    c = _csum(ph + u) or 0xffff
    return ip4(src, dst, 17, u[:6] + struct.pack('!H', c) + u[8:])


def arp_reply(frame, my_ip, my_mac):
    """the ARP reply to a request for my_ip in `frame` (an Ethernet frame), else None"""
    if len(frame) < 42 or frame[12:14] != b'\x08\x06':
        return None
    a = frame[14:42]
    if a[6:8] != b'\x00\x01' or a[24:28] != socket.inet_aton(my_ip):
        return None
    rep = struct.pack('!HHBBH', 1, 0x0800, 6, 4, 2) + mac_bytes(my_mac) + a[24:28] + a[8:14] + a[14:18]
    return ether(a[8:14], my_mac, ETH_ARP, rep)


DHCP_MAGIC = b'\x63\x82\x53\x63'


def dhcp_reply(frame, server_ip, server_mac, client_ip, dns, mask='255.255.255.0', lease=86400):
    """OFFER to a DISCOVER, ACK to a REQUEST (the frame: a broadcast/unicast DHCP client packet), else None"""
    if len(frame) < 14 + 20 + 8 + 240 or frame[12:14] != b'\x08\x00' or frame[23] != 17:
        return None
    ihl = (frame[14] & 15) * 4
    udp = frame[14 + ihl:]
    if struct.unpack_from('!H', udp, 2)[0] != 67:
        return None
    b = udp[8:]
    if b[0] != 1 or b[236:240] != DHCP_MAGIC:
        return None
    xid, chaddr = b[4:8], b[28:34]
    mtype = None
    for code, val in _dhcp_opts(b[240:]):
        if code == 53 and val:
            mtype = val[0]
    if mtype not in (1, 3):
        return None
    rtype = 2 if mtype == 1 else 5
    opts = bytes([53, 1, rtype]) + bytes([54, 4]) + socket.inet_aton(server_ip) + bytes([51, 4]) + struct.pack('!I', lease) \
        + bytes([1, 4]) + socket.inet_aton(mask) + bytes([3, 4]) + socket.inet_aton(server_ip)
    if dns:
        opts += bytes([6, 4 * len(dns)]) + b''.join(socket.inet_aton(d) for d in dns)
    opts += b'\xff'
    rep = bytes([2, 1, 6, 0]) + xid + b'\0\0' + b[10:12] + b'\0' * 4 + socket.inet_aton(client_ip) \
        + socket.inet_aton(server_ip) + b'\0' * 4 + chaddr + b'\0' * 10 + b'\0' * 192 + DHCP_MAGIC + opts
    return ether(chaddr, server_mac, ETH_IP, udp4(server_ip, 67, '255.255.255.255', 68, rep))


def _dhcp_opts(data):
    i = 0
    while i < len(data):
        c = data[i]
        if c == 255:
            break
        if c == 0:
            i += 1
            continue
        if i + 1 >= len(data):
            break
        ln = data[i + 1]
        yield c, data[i + 2:i + 2 + ln]
        i += 2 + ln
