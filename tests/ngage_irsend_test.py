"""eka1/tools/ngage_irsend.py: the IrDA peer script, driven against a scripted fake phone (no QEMU).

Run: python3 tests/ngage_irsend_test.py
"""
import struct
import sys
import time
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'eka1/tools'))
import ngage_irsend as I  # noqa: E402


class FakeLink:
    """Hands the script the phone's frames, one batch per read; records what the script writes."""

    def __init__(self, batches=()):
        self.batches, self.sent = list(batches), []

    def write(self, data):
        self.sent += I.SirReader().feed(data)

    def read(self, timeout):
        if self.batches:
            return b''.join(I.sir_wrap(f, 0) for f in self.batches.pop(0))
        time.sleep(min(timeout, 0.01))
        return b''


def connected_lap(link, ca=0x5e):
    lap = I.IrLap(link, ftimer=0.05, retries=1)
    lap.daddr, lap.ca = b'PHON', ca
    lap._apply_qos(I.qos_params(bytes.fromhex('01012082010183013f840101850180860104080110')))  # the 6600's UA
    lap._link_up(True)
    return lap


class SendToPhoneFreeze(unittest.TestCase):
    """send_to_phone_freezes_6600: from the capture of script -> 6600. The script advertised the Computer hint
    (84 20); the phone, Infrared on, took it for a PC Suite host and its mRouter probed us during the push, then
    dropped the link without answering OBEX DISCONNECT, sent SNRMs that the script ignored, and froze."""

    def test_discovery_hints_have_no_computer_bit(self):
        info = I.discovery_info(b'qembian')
        self.assertFalse(info[0] & 0x04, 'Computer hint bit set')
        self.assertTrue(info[0] & 0x80 and info[1] & 0x20, 'OBEX hint missing')
        self.assertEqual(info[2:], b'\x00qembian')

    def test_hints_can_be_overridden(self):
        self.assertEqual(I.discovery_info(b'x', bytes([0x92, 0x25])), b'\x92\x25\x00x')

    def test_xid_answer_in_listen_uses_the_hints(self):
        peer, ours = b'\x49\x5f\xad\x60', None
        xid = bytes([0xFF, I.XID_CMD | I.PF, 0x01]) + peer + b'\xff' * 4 + bytes([0x00, 0x00, 0x00])
        link = FakeLink([[xid]])
        lap = I.IrLap(link)
        lap.listen(time.monotonic() + 0.1)
        rsp = [f for f in link.sent if f[1] == I.XID_RSP | I.PF]
        self.assertEqual(len(rsp), 1)
        self.assertEqual(rsp[0][14:16], I.DISCOVERY_HINTS)

    def test_snrm_from_phone_while_primary_is_refused_with_dm(self):
        link = FakeLink()
        lap = connected_lap(link)
        snrm = bytes([0xFF, I.SNRM | I.PF]) + b'PHON' + lap.saddr + bytes([0x34]) + bytes.fromhex('01013e')
        link.batches = [[snrm]]
        with self.assertRaises(I.LinkLost) as cm:
            lap.exchange([])
        self.assertIn('SNRM', str(cm.exception))
        self.assertFalse(lap.connected)
        self.assertEqual(link.sent[-1], bytes([0xFE, I.DM | I.PF]))

    def test_snrm_for_another_station_is_ignored(self):
        link = FakeLink()
        lap = connected_lap(link)
        snrm = bytes([0xFF, I.SNRM | I.PF]) + b'PHON' + b'ELSE' + bytes([0x34])
        rr = bytes([lap.ca << 1, I.PF | I.RR])
        link.batches = [[snrm, rr]]
        self.assertEqual(lap.exchange([]), [])
        self.assertTrue(lap.connected)
        self.assertNotIn(bytes([0xFE, I.DM | I.PF]), link.sent)

    def test_no_frames_sent_after_the_link_dropped(self):
        link = FakeLink()
        lap = connected_lap(link)
        lap.connected = False
        with self.assertRaises(I.LinkLost):
            lap.exchange([b'\x09\x11\x01data'])
        self.assertEqual(link.sent, [])


class Framing(unittest.TestCase):
    def test_sir_round_trip_with_escapes(self):
        f = bytes([0x5e << 1 | 1, 0x10, I.BOF, I.EOF, I.CE, 0x00])
        self.assertEqual(I.SirReader().feed(I.sir_wrap(f, 3)), [f])

    def test_bad_fcs_dropped(self):
        w = bytearray(I.sir_wrap(b'\xbc\x11abc', 0))
        w[3] ^= 1
        self.assertEqual(I.SirReader().feed(bytes(w)), [])


class ReceiverDeafAfterAbandonedLink(unittest.TestCase):
    """nokia9210_second_send_fails: the phone gave up a link without a DISC the script saw; the receiver stayed in
    respond() until link_timeout (60 s), ignoring the phone's new discovery, so every retry in that time failed
    ("No other infrared device found")."""

    XID = bytes([0xFF, I.XID_CMD | I.PF, 0x01]) + b'PHON' + b'\xff' * 4 + bytes([0x00, 0x00, 0x00])

    def secondary(self, link):
        lap = connected_lap(link)
        lap.primary, lap.link_timeout = False, 5.0
        lap.ua = bytes([lap.ca << 1, I.UA | I.PF])
        return lap

    def test_new_discovery_ends_the_session_at_once(self):
        lap = self.secondary(FakeLink([[self.XID]]))
        t0 = time.monotonic()
        with self.assertRaises(I.LinkLost):
            lap.respond([])
        self.assertLess(time.monotonic() - t0, 1.0)
        self.assertEqual(lap.pending[0], self.XID)      # left for listen() to answer
        self.assertFalse(lap.connected)

    def test_snrm_repeat_for_this_link_is_still_answered(self):
        link = FakeLink()
        lap = self.secondary(link)
        snrm = bytes([0xFF, I.SNRM | I.PF]) + lap.daddr + lap.saddr + bytes([lap.ca << 1])
        link.batches = [[snrm, bytes([lap.ca << 1 | 1, I.RR | I.PF])]]
        lap.respond([])
        self.assertIn(lap.ua, link.sent)


class NicknameUnicode(unittest.TestCase):
    """nokia9210_nickname_unicode: the 9210 announces "EPOC" in charset 0xFF (UTF-16, little-endian) and the
    script printed it as "E P O C " (latin-1 with the zero bytes)."""

    def test_9210_utf16le(self):
        self.assertEqual(I.discovery_nickname(bytes([0x92, 0x24, 0xFF]) + 'EPOC'.encode('utf-16-le')), 'EPOC')

    def test_utf16be(self):
        self.assertEqual(I.discovery_nickname(bytes([0x04, 0xFF]) + 'EPOC'.encode('utf-16-be')), 'EPOC')

    def test_ascii_6600(self):
        self.assertEqual(I.discovery_nickname(bytes([0x92, 0x25, 0x00]) + b'Nokia 6600'), 'Nokia 6600')

    def test_no_name(self):
        self.assertEqual(I.discovery_nickname(bytes([0x92])), '?')


class PipeStream(I.IrCommStream):
    """IrCommStream over two in-memory queues instead of TinyTP: the SCEP layer without the IrDA link."""

    def __init__(self, rx, tx):
        self.rx_q, self.tx_q, self.timeout, self.rx = rx, tx, 5, bytearray()

    def read_exact(self, n):
        while len(self.rx) < n:
            self.rx.extend(self.rx_q.get(timeout=self.timeout))
        out = bytes(self.rx[:n])
        del self.rx[:n]
        return out

    def write(self, data):
        self.tx_q.put(bytes(data))


def scep_pair():
    """A primary and a secondary SCEP endpoint with different MachineIDs, connected through queues."""
    import queue
    import threading
    a2b, b2a = queue.Queue(), queue.Queue()
    box = {}
    th = threading.Thread(target=lambda: box.update(
        sec=I.ScepEndpoint(PipeStream(a2b, b2a), False, 5, machine_id=b'SECONDAR')))
    th.start()
    pri = I.ScepEndpoint(PipeStream(b2a, a2b), True, 5, machine_id=b'PRIMARY!')
    th.join(5)
    return pri, box['sec']


class IrTranP(unittest.TestCase):
    def test_ircomm_frame_roundtrip(self):
        params = I.ircomm_ias_parameters()
        self.assertEqual(I.parse_ircomm_parameters(params), [(0, b'\x02'), (1, b'\x00')])
        control, user = I.parse_ircomm_frame(I.ircomm_frame(b'SCEP', params))
        self.assertEqual((control, user), ([(0, b'\x02'), (1, b'\x00')], b'SCEP'))

    def test_regression_cack_peer_id_was_our_own(self):
        """The primary read the Cack's PrimaryID (its own, echoed) as the peer's MachineID: every command header
        was addressed to ourselves. SecondaryID is the second of the two."""
        pri, sec = scep_pair()
        self.assertEqual(pri.peer_id, b'SECONDAR')
        self.assertEqual(sec.peer_id, b'PRIMARY!')

    def test_segmented_put_roundtrip(self):
        """A picture larger than the negotiated PDU is segmented, reassembled and answered."""
        import threading
        pri, sec = scep_pair()
        body = bytes(i * 7 & 0xFF for i in range(5000))
        got = {}

        def serve():
            header, data = sec.recv_command()
            got['attrs'] = {x.name: x.value for x in I.parse_bftp_attributes(data)}
            sec.send_reply(header, I.bftp_attributes((I.BftpAttribute(b'RPL0', 1, b'IMG00001.JPG'),)))
        th = threading.Thread(target=serve)
        th.start()
        reply = pri.send_command(I.bftp_put_request('IMG.JPG', body, long_name='photo.jpg'))
        th.join(5)
        self.assertEqual(got['attrs'][b'BDY0'], body)
        self.assertEqual(got['attrs'][b'FIL0'], b'IMG.JPG')
        self.assertEqual(got['attrs'][b'LFL0'], b'photo.jpg')
        self.assertEqual(I.parse_bftp_attributes(reply)[0].value, b'IMG00001.JPG')

    def test_error_reply_rejects_the_command(self):
        import threading
        pri, sec = scep_pair()
        th = threading.Thread(target=lambda: sec.send_reply(sec.recv_command()[0], error=0x0011))
        th.start()
        with self.assertRaises(I.LinkLost):
            pri.send_command(I.bftp_query_request('RIMG'))
        th.join(5)

    def test_ias_parameters_is_an_octet_sequence(self):
        """IrCOMM's Parameters attribute went out as a user string (type 3); the IAS type is an octet sequence (2)."""
        lmp = I.IrLmp(None)
        I._irtranp_ias(lmp)
        cls, attr = b'IrDA:IrCOMM', b'Parameters'
        r = lmp._ias_answer(bytes([0x80 | I.IAS_GET_VALUE_BY_CLASS, len(cls)]) + cls + bytes([len(attr)]) + attr)
        self.assertEqual(r[6], 2)
        self.assertEqual(struct.unpack('>H', r[7:9])[0], len(I.ircomm_ias_parameters()))
        self.assertEqual(r[9:], I.ircomm_ias_parameters())

    def test_regression_data_before_the_lm_connect_confirm(self):
        """IrCOMM's peer talks first: a data PDU reached TinyTp.data() while the connect was still waiting for
        its confirm, before .credit existed (AttributeError). Its credit must also survive the confirm."""
        import types

        class Lmp:
            conns = {}
            lap = types.SimpleNamespace(data_size=64)

            def connect(self, ours, theirs, udata, timeout):
                self.conns[(ours, theirs)].data(bytes([0x02]) + b'early')      # 2 credits + a PDU
                return bytes([0x05])                                            # the confirm: 5 credits
        t = I.TinyTp(Lmp(), 0x13, 0x12, 1, preserve_sdus=True)
        self.assertEqual(t.credit, 7)
        self.assertEqual(t.rx_sdus, [b'early'])

    def test_con_and_cack_layout_of_the_9210(self):
        """The 9210's irtranp.dll builds Con as 00 10 00 01 01 L 10 04 IDs NegInf 10 02 00 00 and Cack as
        00 11 01 L 10 04 IDs NegInf (ROM 0x5085A634 / 0x5085A474); the first version of the script put an extra
        byte between the IDs and a 3-byte extension, so the phone waited for the rest of the PDU for ever."""
        sec, pri = b'S' * 8, b'P' * 8
        con = I.scep_connect(pri, sec, 2048, product='x')
        neg = b'\x11fr: 3\r\nid: x\r\n'
        self.assertEqual(con, b'\x00\x10\x00\x01\x01' + bytes((18 + len(neg),)) + b'\x10\x04' + sec + pri + neg
                         + b'\x10\x02\x00\x00')
        self.assertEqual(len(con), con[5] + 10)           # the phone's length check: L + 10
        cack = I.scep_cack(pri, sec, 2048, product='x')
        self.assertEqual(cack, b'\x00\x11\x01' + bytes((18 + len(neg),)) + b'\x10\x04' + pri + sec + neg)
        self.assertEqual(len(cack), cack[3] + 4)

    def test_data_pdu_layout_of_the_9210(self):
        """00 20 03 L1 10 C1 Length3 | 58 type Length4 IDs PIDs CmdID | data; L1 counts what follows it (the
        9210 builds user + 0x20, 0x50858A83C) and Length4 = user + 0x16."""
        h = I.scep_command_header(0x40, 5, b'D' * 8, b'S' * 8, 8, 1, 7)
        self.assertEqual(len(h), 28)
        self.assertEqual(h[:6], b'\x58\x40\x00\x00\x00\x1b')
        pdu, = I.scep_command_pdus(h, b'hello', 2048)
        self.assertEqual(pdu[:6], b'\x00\x20\x03' + bytes((5 + 0x20,)) + b'\x10\xc1')
        self.assertEqual(pdu[6:8], (28 + 5).to_bytes(2, 'big'))
        self.assertEqual(I.parse_scep_data_pdu(pdu), (0xc1, None, None, h + b'hello'))

    def test_segments_count_down_and_fit(self):
        """First 41h with SeqNo 0 / RestNo N, then 01h, last 81h with RestNo 1 (the 9210 checks SeqNo = previous + 1
        and RestNo = 1 on the last); no PDU over the negotiated size."""
        h = I.scep_command_header(0, 5000, bytes(8), bytes(8), 8, 1, 1)
        pdus = I.scep_command_pdus(h, bytes(5000), 1024)
        parsed = [I.parse_scep_data_pdu(p) for p in pdus]
        n = len(pdus)
        self.assertGreater(n, 4)
        self.assertEqual([(f, s, r) for f, s, r, _ in parsed][0], (0x41, 0, n))
        self.assertEqual([(f, s, r) for f, s, r, _ in parsed][-1], (0x81, n - 1, 1))
        self.assertEqual([s for _, s, _, _ in parsed], list(range(n)))
        self.assertTrue(all(len(p) <= 1024 for p in pdus))
        self.assertEqual(b''.join(d for *_, d in parsed), h + bytes(5000))

    def test_disconnect_has_a_16_bit_reason(self):
        self.assertEqual(I.scep_disconnect(1), b'\x00\x30\x20\x02\x00\x01')

    def test_put_starts_with_the_put_command(self):
        attrs = I.parse_bftp_attributes(I.bftp_put_request('A.JPG', b'x'))
        self.assertEqual([a.name for a in attrs], [b'CMD0', b'FIL0', b'BDY0'])
        self.assertEqual(attrs[0].value, bytes(4))

    def test_upf_layout_the_9210_reads(self):
        """IrTran-P carries UPF files, not JPEG: the 9210 reads the entry table at 0xF0 (start, size, starts counted
        from 0x180) and the picture size at entry + 10; a bare JPEG put made its Imaging app panic (USER 22)."""
        try:
            from PIL import Image
        except ImportError:
            self.skipTest('Pillow needed')
        import io
        buf = io.BytesIO()
        Image.new('RGB', (100, 50), (200, 30, 30)).save(buf, 'JPEG')
        upf = I.make_upf(buf.getvalue())
        self.assertEqual(upf[:16], b'SSS V100UPF V100')
        (istart, isize), (mstart, msize) = struct.unpack_from('>II', upf, 0xf0), struct.unpack_from('>II', upf, 0x114)
        self.assertEqual(struct.unpack_from('>HH', upf, 0x114 + 10), (640, 480))
        self.assertEqual(struct.unpack_from('>HH', upf, 0xf0 + 10), (80, 64))
        self.assertEqual(upf[0x180 + istart:0x180 + istart + 2], b'\xff\xd8')
        self.assertEqual(upf[0x180 + mstart:0x180 + mstart + 2], b'\xff\xd8')
        self.assertEqual(0x180 + mstart + msize, len(upf))
        self.assertEqual(Image.open(io.BytesIO(upf[0x180 + mstart:])).size, (640, 480))
        self.assertEqual(I.make_upf(upf), upf)              # UPF in, UPF out

    def test_ppp_on_ircomm_is_reported_as_no_irtranp(self):
        """The 6600's only IrCOMM service (IAS LSAP 1, serial) answers with PPP (7E FF 7D ...): the script reported
        'unexpected SCEP PDU start 7eff7d'; it now says the phone has no IrTran-P receiver."""
        import queue
        q = queue.Queue()
        q.put(b'\x7e\xff\x7d\x23\xc0\x21')
        s = PipeStream(q, queue.Queue())
        with self.assertRaisesRegex(I.LinkLost, 'PPP'):
            s.read_pdu()


if __name__ == '__main__':
    unittest.main()
