"""A scripted Bluetooth BR/EDR controller for the host-bridge `bt` service in fake mode (QEMU sessions, tests).
docs/hostbridge/bt.md "Fake controller". Original work.

It takes H4 packets the way a controller behind a UART does (byte 0 = type: 1 command, 2 ACL, 3 SCO) and produces H4
event packets (type 4). It answers the commands the 808's Bluetooth stack sends at power-on and in a device search,
with return parameters of a plausible Bluetooth 2.1 + EDR controller [inferred: values chosen by us, not a real chip's],
runs an inquiry that finds the fake devices (Inquiry Result in the mode the host wrote: standard, with RSSI or
extended with the name in the EIR) and answers Remote Name Requests. Connections are refused (page timeout): pairing
is checked on the real controller (the Pixel), not here [doubt: a fake peer for pairing tests would need LMP-level
behaviour we do not model].

Unknown commands get Command Complete with status 0x01 (Unknown HCI Command), as a real controller answers them;
vendor commands (OGF 0x3F) are answered by the service before they reach here (bt.py `vendor_reply`).
"""
import struct

EV_INQUIRY_COMPLETE, EV_INQUIRY_RESULT, EV_CONN_COMPLETE = 0x01, 0x02, 0x03
EV_REMOTE_NAME, EV_CMD_COMPLETE, EV_CMD_STATUS = 0x07, 0x0E, 0x0F
EV_INQUIRY_RESULT_RSSI, EV_EXT_INQUIRY_RESULT = 0x22, 0x2F

ST_OK, ST_UNKNOWN_CMD, ST_UNKNOWN_CONN, ST_PAGE_TIMEOUT, ST_INVALID_PARAMS = 0x00, 0x01, 0x02, 0x04, 0x12


def op(ogf, ocf):
    return (ogf << 10) | ocf


def addr_str(a):
    """6 bytes least significant first (HCI order) -> 'aa:bb:cc:dd:ee:ff'"""
    return ':'.join('%02x' % b for b in reversed(a))


def addr_bytes(s):
    """'aa:bb:cc:dd:ee:ff' -> 6 bytes least significant first"""
    b = bytes(int(x, 16) for x in s.split(':'))
    if len(b) != 6:
        raise ValueError('bad address %r' % s)
    return bytes(reversed(b))


def event(code, params):
    return bytes([4, code, len(params)]) + params


def cmd_complete(opcode, params=b'\0'):
    return event(EV_CMD_COMPLETE, struct.pack('<BH', 1, opcode) + params)


def cmd_status(opcode, status=ST_OK):
    return event(EV_CMD_STATUS, struct.pack('<BBH', status, 1, opcode))


def eir(name):
    """extended inquiry response data: the complete local name (type 0x09), zero-padded to 240 bytes"""
    n = name.encode('utf-8')[:238]
    return (bytes([len(n) + 1, 0x09]) + n).ljust(240, b'\0')


class FakeDevice:
    def __init__(self, addr, name, cod=0x240404, rssi=-60):
        self.addr, self.name, self.cod, self.rssi = addr_bytes(addr), name, cod, rssi


DEFAULT_DEVICES = [FakeDevice('02:51:4d:00:00:10', 'qembian headset', 0x240404, -55)]

# Bluetooth 2.1 + EDR feature page 0: 3/5-slot, encryption, role switch, hold/sniff/park, RSSI, CQD, SCO HV2/HV3,
# u-law/A-law/CVSD, power control, transparent SCO, EDR ACL 2/3 Mbps, eSCO EV3, AFH, inquiry with RSSI, extended
# inquiry response, secure simple pairing, link supervision timeout event, extended features [inferred: a typical
# 2.1 controller's set, no LE]
FEATURES = bytes([0xff, 0xfe, 0x8f, 0xfe, 0x9b, 0xff, 0x59, 0x83])
SUPPORTED_COMMANDS = bytes([0xff] * 22 + [0x00] * 42)        # [inferred] everything up to 2.1, nothing LE


class FakeController:
    """emit(h4_packet) is called for every event; later(seconds, fn) schedules (the daemon's call_later)"""

    def __init__(self, emit, later, addr='02:51:4d:00:00:02', devices=None, log=None):
        self.emit, self.later, self.log = emit, later, log or (lambda s: None)
        self.devices = list(DEFAULT_DEVICES if devices is None else devices)
        self.addr = addr_bytes(addr)
        self.reset()

    def reset(self):
        self.name = b'qembian'.ljust(248, b'\0')
        self.cod, self.scan, self.inquiry_mode, self.ssp = 0, 0, 0, 0
        self.page_timeout, self.conn_accept_timeout, self.voice = 0x2000, 0x1fa0, 0x0060
        self.auth, self.encrypt, self.link_policy = 0, 0, 0
        self.page_scan, self.inq_scan = (0x0800, 0x0012), (0x1000, 0x0012)
        self.page_scan_type = self.inq_scan_type = 0
        self.event_mask = b'\xff\xff\xfb\xff\x07\xf8\xbf\x3d'
        self.inquiry_token = 0                      # bumps on every inquiry / cancel: stale timers do nothing
        self.unknown = []

    # ---- packets from the host stack
    def packet(self, pkt):
        if not pkt:
            return
        if pkt[0] == 1 and len(pkt) >= 4:
            opcode, plen = struct.unpack_from('<HB', pkt, 1)
            self.command(opcode, bytes(pkt[4:4 + plen]))
        # ACL / SCO: no connection can exist, so nothing to do [inferred: a real controller drops data for an
        # unknown handle too]

    def command(self, opcode, p):
        h = self.HANDLERS.get(opcode)
        if h is None:
            self.unknown.append(opcode)
            self.log('fake controller: unknown command %04x (OGF %02x OCF %03x) -> status 01'
                     % (opcode, opcode >> 10, opcode & 0x3ff))
            self.emit(cmd_complete(opcode, bytes([ST_UNKNOWN_CMD])))
            return
        h(self, opcode, p)

    # ---- helpers
    def ok(self, opcode, ret=b''):
        self.emit(cmd_complete(opcode, b'\0' + ret))

    # ---- link control
    def c_inquiry(self, opcode, p):
        if len(p) < 5:
            self.emit(cmd_status(opcode, ST_INVALID_PARAMS))
            return
        length, num = p[3], p[4]
        self.inquiry_token += 1
        tok = self.inquiry_token
        self.emit(cmd_status(opcode))
        found = self.devices[:num] if num else list(self.devices)
        for i, d in enumerate(found):
            self.later(0.3 + 0.2 * i, lambda d=d: tok == self.inquiry_token and self.emit(self.inquiry_result(d)))
        # the real inquiry lasts length x 1.28 s; ours ends sooner (a search in the UI takes ~2 s) [our choice]
        dur = min(length * 1.28, 2.0) if length else 2.0
        self.later(dur, lambda: self._inquiry_done(tok))

    def _inquiry_done(self, tok):
        if tok == self.inquiry_token:
            self.inquiry_token += 1
            self.emit(event(EV_INQUIRY_COMPLETE, b'\0'))

    def inquiry_result(self, d):
        cod = struct.pack('<I', d.cod)[:3]
        if self.inquiry_mode == 2:
            return event(EV_EXT_INQUIRY_RESULT, b'\x01' + d.addr + b'\x01\x00' + cod + b'\0\0'
                         + struct.pack('<b', d.rssi) + eir(d.name))
        if self.inquiry_mode == 1:
            return event(EV_INQUIRY_RESULT_RSSI, b'\x01' + d.addr + b'\x01\x00' + cod + b'\0\0'
                         + struct.pack('<b', d.rssi))
        return event(EV_INQUIRY_RESULT, b'\x01' + d.addr + b'\x01\x00\x00' + cod + b'\0\0')

    def c_inquiry_cancel(self, opcode, p):
        self.inquiry_token += 1
        self.ok(opcode)

    def c_create_connection(self, opcode, p):
        if len(p) < 6:
            self.emit(cmd_status(opcode, ST_INVALID_PARAMS))
            return
        bd = p[:6]
        self.emit(cmd_status(opcode))
        # Connection Complete: status, handle, bdaddr, link type ACL, encryption off
        self.later(1.0, lambda: self.emit(event(EV_CONN_COMPLETE, bytes([ST_PAGE_TIMEOUT]) + b'\0\0' + bd
                                                + b'\x01\x00')))

    def c_create_connection_cancel(self, opcode, p):
        self.emit(cmd_complete(opcode, bytes([ST_UNKNOWN_CONN]) + (p[:6] if len(p) >= 6 else b'\0' * 6)))

    def c_remote_name(self, opcode, p):
        if len(p) < 6:
            self.emit(cmd_status(opcode, ST_INVALID_PARAMS))
            return
        bd = bytes(p[:6])
        self.emit(cmd_status(opcode))
        dev = next((d for d in self.devices if d.addr == bd), None)
        if dev is None:
            self.later(1.0, lambda: self.emit(event(EV_REMOTE_NAME, bytes([ST_PAGE_TIMEOUT]) + bd + b'\0' * 248)))
        else:
            name = dev.name.encode('utf-8')[:247].ljust(248, b'\0')
            self.later(0.2, lambda: self.emit(event(EV_REMOTE_NAME, b'\0' + bd + name)))

    def c_remote_name_cancel(self, opcode, p):
        self.emit(cmd_complete(opcode, bytes([ST_UNKNOWN_CONN]) + (p[:6] if len(p) >= 6 else b'\0' * 6)))

    # ---- link policy
    def c_read_default_link_policy(self, opcode, p):
        self.ok(opcode, struct.pack('<H', self.link_policy))

    def c_write_default_link_policy(self, opcode, p):
        if len(p) >= 2:
            self.link_policy = struct.unpack_from('<H', p)[0]
        self.ok(opcode)

    # ---- controller and baseband
    def c_set_event_mask(self, opcode, p):
        self.event_mask = bytes(p[:8])
        self.ok(opcode)

    def c_reset(self, opcode, p):
        self.reset()
        self.ok(opcode)

    def c_simple_ok(self, opcode, p):
        self.ok(opcode)

    def c_read_stored_link_key(self, opcode, p):
        self.ok(opcode, struct.pack('<HH', 8, 0))

    def c_delete_stored_link_key(self, opcode, p):
        self.ok(opcode, struct.pack('<H', 0))

    def c_write_local_name(self, opcode, p):
        self.name = bytes(p[:248]).ljust(248, b'\0')
        self.ok(opcode)

    def c_read_local_name(self, opcode, p):
        self.ok(opcode, self.name)

    def _rw16(attr):
        def r(self, opcode, p):
            self.ok(opcode, struct.pack('<H', getattr(self, attr)))

        def w(self, opcode, p):
            if len(p) >= 2:
                setattr(self, attr, struct.unpack_from('<H', p)[0])
            self.ok(opcode)
        return r, w

    def _rw8(attr):
        def r(self, opcode, p):
            self.ok(opcode, bytes([getattr(self, attr)]))

        def w(self, opcode, p):
            if p:
                setattr(self, attr, p[0])
            self.ok(opcode)
        return r, w

    def _rwpair(attr):
        def r(self, opcode, p):
            self.ok(opcode, struct.pack('<HH', *getattr(self, attr)))

        def w(self, opcode, p):
            if len(p) >= 4:
                setattr(self, attr, struct.unpack_from('<HH', p))
            self.ok(opcode)
        return r, w

    c_read_page_timeout, c_write_page_timeout = _rw16('page_timeout')
    c_read_conn_accept_timeout, c_write_conn_accept_timeout = _rw16('conn_accept_timeout')
    c_read_voice, c_write_voice = _rw16('voice')
    c_read_scan, c_write_scan = _rw8('scan')
    c_read_auth, c_write_auth = _rw8('auth')
    c_read_encrypt, c_write_encrypt = _rw8('encrypt')
    c_read_inquiry_mode, c_write_inquiry_mode = _rw8('inquiry_mode')
    c_read_ssp, c_write_ssp = _rw8('ssp')
    c_read_page_scan_type, c_write_page_scan_type = _rw8('page_scan_type')
    c_read_inq_scan_type, c_write_inq_scan_type = _rw8('inq_scan_type')
    c_read_page_scan_act, c_write_page_scan_act = _rwpair('page_scan')
    c_read_inq_scan_act, c_write_inq_scan_act = _rwpair('inq_scan')

    def c_read_cod(self, opcode, p):
        self.ok(opcode, struct.pack('<I', self.cod)[:3])

    def c_write_cod(self, opcode, p):
        if len(p) >= 3:
            self.cod = p[0] | p[1] << 8 | p[2] << 16
        self.ok(opcode)

    def c_read_num_iac(self, opcode, p):
        self.ok(opcode, b'\x01')

    def c_read_current_iac(self, opcode, p):
        self.ok(opcode, b'\x01\x33\x8b\x9e')                  # one IAC: the GIAC 0x9e8b33

    def c_read_inq_tx_power(self, opcode, p):
        self.ok(opcode, b'\x04')

    def c_read_eir(self, opcode, p):
        self.ok(opcode, b'\0' * 241)

    def c_read_le_host(self, opcode, p):
        self.ok(opcode, b'\0\0')

    def c_read_afh_mode(self, opcode, p):
        self.ok(opcode, b'\x01')

    # ---- informational
    def c_read_local_version(self, opcode, p):
        # HCI 2.1 (4), revision, LMP 2.1 (4), manufacturer 0x05f1 (The Linux Foundation) [our choice], LMP subversion
        self.ok(opcode, struct.pack('<BHBHH', 4, 0x0001, 4, 0x05f1, 0x0001))

    def c_read_local_commands(self, opcode, p):
        self.ok(opcode, SUPPORTED_COMMANDS)

    def c_read_local_features(self, opcode, p):
        self.ok(opcode, FEATURES)

    def c_read_local_ext_features(self, opcode, p):
        page = p[0] if p else 0
        self.ok(opcode, bytes([page, 1]) + (FEATURES if page == 0 else b'\x01' + b'\0' * 7))

    def c_read_buffer_size(self, opcode, p):
        # ACL 1021 bytes x 8, SCO 64 bytes x 1 [inferred: a common UART controller's figures]
        self.ok(opcode, struct.pack('<HBHH', 1021, 64, 8, 1))

    def c_read_country(self, opcode, p):
        self.ok(opcode, b'\0')

    def c_read_bd_addr(self, opcode, p):
        self.ok(opcode, self.addr)

    def c_read_rssi(self, opcode, p):
        self.emit(cmd_complete(opcode, bytes([ST_UNKNOWN_CONN]) + (p[:2] if len(p) >= 2 else b'\0\0') + b'\0'))

    HANDLERS = {
        op(1, 0x01): c_inquiry, op(1, 0x02): c_inquiry_cancel, op(1, 0x05): c_create_connection,
        op(1, 0x08): c_create_connection_cancel, op(1, 0x19): c_remote_name, op(1, 0x1a): c_remote_name_cancel,
        op(2, 0x0e): c_read_default_link_policy, op(2, 0x0f): c_write_default_link_policy,
        op(3, 0x01): c_set_event_mask, op(3, 0x03): c_reset, op(3, 0x05): c_simple_ok,      # set event filter
        op(3, 0x0d): c_read_stored_link_key, op(3, 0x11): c_simple_ok, op(3, 0x12): c_delete_stored_link_key,
        op(3, 0x13): c_write_local_name, op(3, 0x14): c_read_local_name,
        op(3, 0x15): c_read_conn_accept_timeout, op(3, 0x16): c_write_conn_accept_timeout,
        op(3, 0x17): c_read_page_timeout, op(3, 0x18): c_write_page_timeout,
        op(3, 0x19): c_read_scan, op(3, 0x1a): c_write_scan,
        op(3, 0x1b): c_read_page_scan_act, op(3, 0x1c): c_write_page_scan_act,
        op(3, 0x1d): c_read_inq_scan_act, op(3, 0x1e): c_write_inq_scan_act,
        op(3, 0x1f): c_read_auth, op(3, 0x20): c_write_auth,
        op(3, 0x21): c_read_encrypt, op(3, 0x22): c_write_encrypt,
        op(3, 0x23): c_read_cod, op(3, 0x24): c_write_cod,
        op(3, 0x25): c_read_voice, op(3, 0x26): c_write_voice,
        op(3, 0x31): c_simple_ok,                   # set controller to host flow control
        op(3, 0x33): c_simple_ok,                   # host buffer size
        op(3, 0x38): c_read_num_iac, op(3, 0x39): c_read_current_iac, op(3, 0x3a): c_simple_ok,
        op(3, 0x3f): c_simple_ok,                   # set AFH host channel classification
        op(3, 0x42): c_read_inq_scan_type, op(3, 0x43): c_write_inq_scan_type,
        op(3, 0x44): c_read_inquiry_mode, op(3, 0x45): c_write_inquiry_mode,
        op(3, 0x46): c_read_page_scan_type, op(3, 0x47): c_write_page_scan_type,
        op(3, 0x48): c_read_afh_mode, op(3, 0x49): c_simple_ok,
        op(3, 0x51): c_read_eir, op(3, 0x52): c_simple_ok,
        op(3, 0x55): c_read_ssp, op(3, 0x56): c_write_ssp, op(3, 0x58): c_read_inq_tx_power,
        op(3, 0x59): c_simple_ok,                   # write inquiry transmit power level
        op(3, 0x5b): c_simple_ok,                   # write default erroneous data reporting
        op(3, 0x63): c_simple_ok,                   # set event mask page 2
        op(3, 0x6c): c_read_le_host, op(3, 0x6d): c_simple_ok,
        op(4, 0x01): c_read_local_version, op(4, 0x02): c_read_local_commands,
        op(4, 0x03): c_read_local_features, op(4, 0x04): c_read_local_ext_features,
        op(4, 0x05): c_read_buffer_size, op(4, 0x07): c_read_country, op(4, 0x09): c_read_bd_addr,
        op(5, 0x05): c_read_rssi,
    }
