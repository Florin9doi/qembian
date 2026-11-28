#!/usr/bin/env python3
"""The modem's PC port (a PC on USB PhoNet, device 0x10): tools/cmt/pcport.py and the n95-cmt "pcport" map line.

Unit tests need nothing. The ModemAlone tests run the N95 8GB modem firmware without a phone (probe.py --pc) and
need the RM-320 flash file in the ROM store and the modern QEMU build; they skip otherwise.
Docs: docs/research/n95-cmt-pc-port.md.
"""
import json, os, re, shutil, socket, struct, subprocess, sys, tempfile, threading, time, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'cmt'))
import pcport  # noqa: E402
import probe  # noqa: E402

VERSION_Q = bytes.fromhex('1b0010d100050001000300')
MTC_STATE_Q = bytes.fromhex('1b0010150006000401130000')          # MTC_STATE_QUERY_REQ, tid 01, from object 04
MTC_STATE_A = bytes.fromhex('1b1000150006043001761200')          # the real phone's answer (state 0x12)


def pair(tc=None):
    a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
    if tc:
        tc.addCleanup(a.close)
        tc.addCleanup(b.close)
    return pcport.Port(sock=a), pcport.Port(sock=b)


class Framing(unittest.TestCase):
    def test_u16_le_length_then_frame(self):
        a, b = pair(self)
        a.send(VERSION_Q)
        raw = b.s.recv(64)
        self.assertEqual(raw[:2], struct.pack('<H', len(VERSION_Q)))
        self.assertEqual(raw[2:], VERSION_Q)

    def test_frames_split_and_merged_on_the_stream(self):
        a, b = pair(self)
        data = struct.pack('<H', len(VERSION_Q)) + VERSION_Q + struct.pack('<H', len(MTC_STATE_Q)) + MTC_STATE_Q
        for i in range(len(data)):                 # one byte at a time
            a.s.sendall(data[i:i + 1])
        self.assertEqual(b.recv(1), VERSION_Q)
        self.assertEqual(b.recv(1), MTC_STATE_Q)
        self.assertIsNone(b.recv(0.05))

    def test_refuses_frames_without_usb_media_byte(self):
        a, _ = pair(self)
        with self.assertRaises(ValueError):
            a.send(b'\x00' + VERSION_Q[1:])
        with self.assertRaises(ValueError):
            a.send(VERSION_Q[:5])

    def test_closed_port_raises(self):
        a, b = pair(self)
        b.close()
        with self.assertRaises(ConnectionError):
            a.recv(1)


def rows(*frames):
    return [(i, d, bytes.fromhex(h)) for i, (d, h) in enumerate(frames, 1)]


class Matching(unittest.TestCase):
    def test_answer_matched_by_tid_and_object(self):
        r = rows(('out', MTC_STATE_Q.hex()),
                 ('in', '1b10001b0006042f05080100'),          # other tid: not this request's
                 ('in', MTC_STATE_A.hex()))
        (fn, f, ans), = pcport.expected_answers(r)
        self.assertEqual(ans, [MTC_STATE_A])

    def test_search_stops_when_tid_is_reused(self):
        r = rows(('out', MTC_STATE_Q.hex()), ('out', MTC_STATE_Q.hex()), ('in', MTC_STATE_A.hex()))
        reqs = pcport.expected_answers(r)
        self.assertEqual(reqs[0][2], [])                       # the answer belongs to the second request
        self.assertEqual(reqs[1][2], [MTC_STATE_A])

    def test_verdicts(self):
        A, B = MTC_STATE_A, bytes.fromhex('1b1000150006043001761100')
        C = bytes.fromhex('1b1000150006043001f01400')
        self.assertEqual(pcport.verdict([A], [A]), 'same')
        self.assertEqual(pcport.verdict([A], [B]), 'same-msg')
        self.assertEqual(pcport.verdict([A], [C]), 'differ')
        self.assertEqual(pcport.verdict([A], []), 'missing')
        self.assertEqual(pcport.verdict([], [A]), 'extra')
        self.assertEqual(pcport.verdict([], []), 'ok-quiet')

    def test_select_stops_before_flash_frames(self):
        ups = '1b00106f000600160003000000'                 # ADL (resource 0x6f): UPS upload starts
        r = rows(('out', MTC_STATE_Q.hex()), ('out', ups), ('out', VERSION_Q.hex()))
        reqs = pcport.expected_answers(r)
        self.assertEqual([x[0] for x in pcport.select(reqs)], [1])
        self.assertEqual([x[0] for x in pcport.select(reqs, include_adl=True)], [1, 2, 3])
        self.assertEqual([x[0] for x in pcport.select(reqs, first=2, last=2, include_adl=True)], [2])


class ReplayAgainstFake(unittest.TestCase):
    """replay() against a fake emulator: answers from a table, one late answer, one request it ignores."""

    def test_replay_verdicts(self):
        q2 = bytes.fromhex('1b00101b00060004030b0001')
        a2_real = bytes.fromhex('1b10001b000e042f030c00014d080002aa000000')
        a2_emul = bytes.fromhex('1b10001b000e042f030c00014d08000230000000')
        q3 = bytes.fromhex('1b00101000060003081001150000')          # a subscription: nobody answers
        capture = rows(('out', MTC_STATE_Q.hex()), ('in', MTC_STATE_A.hex()),
                       ('out', q2.hex()), ('in', a2_real.hex()),
                       ('out', q3.hex()))
        answers = {MTC_STATE_Q: MTC_STATE_A, q2: a2_emul}
        a, b = pair(self)

        def fake():
            try:
                while True:
                    f = b.recv(5)
                    if f is None:
                        return
                    if f in answers:
                        b.send(answers[f])
            except (ConnectionError, OSError):
                return
        t = threading.Thread(target=fake, daemon=True)
        t.start()
        res = pcport.replay(a, pcport.select(pcport.expected_answers(capture)), wait=2, quiet_wait=0.1,
                            log=lambda *_: None)
        self.assertEqual([r['verdict'] for r in res], ['same', 'same-msg', 'ok-quiet'])
        self.assertEqual(pcport.summary(res), {'same': 1, 'same-msg': 1, 'ok-quiet': 1})
        a.close()


def _rm320_flash_file():
    try:
        import nor
        return nor.device_c0r('nokia-n95-8gb-rm320')
    except Exception:
        return None


HAVE_QEMU = os.path.exists(probe.QEMU)
HAVE_C0R = bool(_rm320_flash_file())


@unittest.skipUnless(HAVE_QEMU and HAVE_C0R, 'needs build/qemu-modern and the RM-320 flash file in the ROM store')
class ModemAlone(unittest.TestCase):
    """The modem firmware alone (no phone) with the PC port: the MTC server answers the PC."""

    @classmethod
    def setUpClass(cls):
        cls.dir = tempfile.mkdtemp(prefix='pcport-')
        cls.sock = os.path.join(cls.dir, 'pc.sock')
        cls.out = os.path.join(cls.dir, 'modem')
        cls.p = subprocess.Popen([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'probe.py'), '--secs', '0',
                                  '--device', 'nokia-n95-8gb-rm320', '--pc', cls.sock, '--out', cls.out],
                                 stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT, cwd=ROOT)
        for _ in range(100):
            if os.path.exists(cls.sock):
                break
            time.sleep(0.1)
        cls.port = pcport.Port(cls.sock)
        # a bad frame first (media byte 0, not USB): dropped by the port, the stream stays in step
        bad = b'\x00' + MTC_STATE_Q[1:]
        cls.port.s.sendall(struct.pack('<H', len(bad)) + bad)
        cls.port.send(MTC_STATE_Q)
        cls.answer = None
        end = time.time() + 60
        while time.time() < end and cls.answer is None:
            f = cls.port.recv(end - time.time())
            if f and len(f) >= 10 and f[3] == 0x15 and f[8] == MTC_STATE_Q[8]:
                cls.answer = f
        cls.port.close()
        time.sleep(0.3)                                # the disconnect line
        cls.p.terminate()
        cls.p.wait(10)
        with open(os.path.join(cls.out, 'access.log'), errors='replace') as f:
            cls.log = f.read()

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.dir, ignore_errors=True)

    def test_mtc_answers_the_pc(self):
        self.assertIsNotNone(self.answer, 'no MTC answer on the PC port')
        self.assertEqual(self.answer[9], 0x76)                 # MTC_STATE_QUERY_RESP

    def test_answer_is_a_usb_frame(self):
        # media byte 0x1b, to device 0x10 from 0x00, length big-endian (the modem's SSI messages are little-endian)
        a = self.answer
        self.assertEqual(a[:4], bytes([0x1b, 0x10, 0x00, 0x15]))
        self.assertEqual(a[4] << 8 | a[5], len(a) - 6)
        self.assertEqual(a[6], MTC_STATE_Q[7])                 # back to the PC's object

    def test_request_reached_the_modem_little_endian(self):
        self.assertRegex(self.log, r'ISI PC->CMT queued res=15 tid=01 id=13 .*: 1b 00 10 15 06 00 00 04')

    def test_bad_frame_dropped_stream_in_step(self):
        self.assertIn('PC port: bad frame dropped (12 bytes, media 00', self.log)
        self.assertRegex(self.log, r'PC port: PC disconnected \(in 1, out \d+, dropped 1\)')

    def test_pc_messages_not_logged_as_the_phones(self):
        # tools/cmt/isirecord.py reads "APE->CMT" lines as the phone's: the PC's must not look like them
        # bug (2026-11-25): the delivery line (no "queued") still said APE->CMT for the PC's message
        self.assertNotRegex(self.log, r'ISI APE->CMT (queued )?res=15 tid=01 id=13 robj=00 sobj=04')
        self.assertRegex(self.log, r'ISI PC->CMT res=15 tid=01 id=13 robj=00 sobj=04')

    def test_early_pc_message_held_until_media_active(self):
        # bug (2026-11-25): a PC message sent at 0 s went to the modem before its SOS proxy registered and was
        # dropped there, so the PC never got an answer; the port now holds it until the modem answers the media
        # activate
        self.assertRegex(self.log, r'ISI PC->CMT held res=15 tid=01 id=13')
        held = self.log.index('ISI PC->CMT held res=15')
        active = self.log.index('SOS media control from the modem')
        released = self.log.index('PC port: 1 held message(s) released')
        self.assertLess(held, active)
        self.assertLess(active, released)


def _qmp(path, *cmds):
    s = socket.socket(socket.AF_UNIX)
    s.connect(path)
    f = s.makefile('rw')
    f.readline()
    out = []
    for c in ('qmp_capabilities',) + cmds:
        f.write('{"execute": "%s"}\n' % c)
        f.flush()
        while True:
            r = f.readline()
            if '"return"' in r or '"error"' in r:
                out.append(r)
                break
    s.close()
    return out


@unittest.skipUnless(HAVE_QEMU and HAVE_C0R, 'needs build/qemu-modern and the RM-320 flash file in the ROM store')
class ModemWarmReset(unittest.TestCase):
    """Bug 2026-11-25: after a warm reset of the modem (the reboot into the update agent) the SSI peer kept the link
    "up" from the first boot, the new software's SSI set-up got no wake test and nothing from the PC reached it.
    Now the peer starts over on reset: after a reset (no update requested: MCUSW again) the PC is answered again."""

    def test_pc_answered_after_reset(self):
        d = tempfile.mkdtemp(prefix='pcreset-')
        self.addCleanup(shutil.rmtree, d, True)
        sock, out = os.path.join(d, 'pc.sock'), os.path.join(d, 'modem')
        p = subprocess.Popen([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'probe.py'), '--secs', '0',
                              '--device', 'nokia-n95-8gb-rm320', '--pc', sock, '--out', out],
                             stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT, cwd=ROOT)
        self.addCleanup(p.wait, 10)
        self.addCleanup(p.terminate)
        for _ in range(100):
            if os.path.exists(sock):
                break
            time.sleep(0.1)

        def mtc_answer(tid):
            port = pcport.Port(sock)
            q = bytearray(MTC_STATE_Q)
            q[8] = tid
            got, end = None, time.time() + 60
            while got is None and time.time() < end:
                port.send(bytes(q))
                t = time.time() + 3
                while time.time() < t:
                    f = port.recv(t - time.time())
                    if f and len(f) >= 10 and f[3] == 0x15 and f[8] == tid:
                        got = f
                        break
            port.close()
            return got

        self.assertIsNotNone(mtc_answer(0x01), 'no MTC answer before the reset')
        _qmp(os.path.join(out, 'qmp.sock'), 'system_reset')
        self.assertIsNotNone(mtc_answer(0x02), 'no MTC answer after the reset: the SSI link did not come back')
        with open(os.path.join(out, 'access.log'), errors='replace') as f:
            log = f.read()
        self.assertGreaterEqual(log.count('reset: the link starts over'), 2)      # at start-up and on the reset
        self.assertGreaterEqual(log.count('link up (wake test passed)'), 2)


CAPTURE = os.path.expanduser('~/work/nokia_flash/test/capture_packets.jsonl')
CAPTURE2 = os.path.expanduser('~/work/nokia_flash/test/capture_phase2.jsonl')


def _capture_rows(path, first, last, limit_bytes=None):
    rows = []
    with open(path) as f:
        for line in f:
            r = json.loads(line)
            if r['f'] > last:
                break
            if r['f'] >= first:
                rows.append((r['f'], r['d'], bytes.fromhex(r['h'])))
    return rows


@unittest.skipUnless(HAVE_QEMU and HAVE_C0R and os.path.exists(CAPTURE) and os.path.exists(CAPTURE2),
                     'needs build/qemu-modern, the RM-320 flash file and the owner\'s RM-320 USB captures')
class FlashModeEntry(unittest.TestCase):
    """The modem half of entering flash mode, as a flasher does it (2026-11-25): the CMT update-server upload and
    READY_FOR_REBOOT from the RM-320 capture, then the phone's warm-reset request on the link (what syborg-modem sends
    on REBOOT 21/04 00); NOLO must start the uploaded update agent, which must answer the flasher's first flash-mode
    frames as the real phone did. Regression for: the SSI peer not starting over on a reset, the interrupt
    controller keeping MCUSW's lines, the media activate holding the PC's frames, the media byte making the agent
    answer over the modem's own USB."""

    def test_update_agent_answers_flash_mode_handshake(self):
        d = tempfile.mkdtemp(prefix='flashentry-')
        self.addCleanup(shutil.rmtree, d, True)
        pc_sock, link_sock, out = (os.path.join(d, n) for n in ('pc.sock', 'link.sock', 'modem'))
        p = subprocess.Popen([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'probe.py'), '--secs', '0',
                              '--device', 'nokia-n95-8gb-rm320', '--pc', pc_sock, '--link', link_sock, '--out', out],
                             stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT, cwd=ROOT)
        self.addCleanup(p.wait, 10)
        self.addCleanup(p.terminate)
        for _ in range(100):
            if os.path.exists(pc_sock) and os.path.exists(link_sock):
                break
            time.sleep(0.1)
        phone = socket.socket(socket.AF_UNIX)          # a silent phone on the link: reads and ignores the modem
        phone.connect(link_sock)
        self.addCleanup(phone.close)
        stop = threading.Event()

        def drain():
            phone.settimeout(0.2)
            while not stop.is_set():
                try:
                    if not phone.recv(65536):
                        return
                except socket.timeout:
                    continue
                except OSError:
                    return
        t = threading.Thread(target=drain, daemon=True)
        t.start()
        self.addCleanup(stop.set)

        port = pcport.Port(pc_sock)
        self.addCleanup(port.close)
        upload = [r for r in _capture_rows(CAPTURE, 341, 2216) if r[1] == 'out' and r[2][3] == 0x6f
                  and r[2][9] != 0x01]                 # 6F/00, 6F/02, 112 x 6F/03, 6F/09 (6F/01 needs the APE)
        reqs = pcport.expected_answers(_capture_rows(CAPTURE, 341, 2216))
        want = {fn: ans for fn, f, ans in reqs}
        res = pcport.replay(port, [(fn, f, want[fn]) for fn, _, f in upload], wait=20, log=lambda *_: None)
        self.assertEqual({r['verdict'] for r in res}, {'same'})

        phone.sendall(struct.pack('<H', 2) + b'\xfe\x01')    # REBOOT into flash mode: warm reset of the modem
        time.sleep(3)
        hs = [r for r in _capture_rows(CAPTURE2, 2346, 2349)]
        res = pcport.replay(port, pcport.expected_answers(hs), wait=30, log=lambda *_: None)
        self.assertEqual([r['verdict'] for r in res], ['same', 'same'], res)   # 6F/00 -> 20 00 80, 6F/80 -> 81

        # 6F/84 MS info (H-cmt-ms-info): bug (2026-11-25) the agent answered 85 01 00 (its PAs on per-phone data are not
        # emulated), so a flasher could not pick the signed variant by the root key hash and stopped
        res = pcport.replay(port, pcport.expected_answers(_capture_rows(CAPTURE2, 2358, 2359)), wait=10,
                            log=lambda *_: None)
        self.assertEqual([r['verdict'] for r in res], ['same'], res)
        port.send(bytes.fromhex('1b00106f00080016f1840200 0006'.replace(' ', '')))   # RKH + IMEI: IMEI not given
        ans = port.recv(10)
        self.assertEqual(ans.hex(), '1b10006f00061600f1850100')       # all or nothing, as the agent

        with open(os.path.join(out, 'access.log'), errors='replace') as f:
            log = f.read()
        self.assertIn('the phone asks for a warm reset of the modem', log)
        self.assertNotIn('ISI APE->CMT res=d7', log.split('the phone asks for a warm reset')[1])  # no media activate



def _flash_regions(path):
    """the modem regions a capture programs: [(BLOCK_ADDR address, data)] from its 6F/4C + 6F/4B frames"""
    regs = []
    with open(path) as f:
        for line in f:
            r = json.loads(line)
            b = bytes.fromhex(r['h'])
            if r['d'] != 'out' or len(b) < 10 or b[3] != 0x6f:
                continue
            if b[9] == 0x4c:
                regs.append((struct.unpack('>I', b[16:20])[0], bytearray()))
            elif b[9] == 0x4b:
                n = struct.unpack('>H', b[10:12])[0]
                regs[-1][1].extend(b[14:14 + n])
    return regs


def _wait_for(path, text, secs):
    end = time.time() + secs
    while time.time() < end:
        with open(path, errors='replace') as f:
            if text in f.read():
                return True
        time.sleep(0.2)
    return False


@unittest.skipUnless(HAVE_QEMU and HAVE_C0R and os.path.exists(CAPTURE) and os.path.exists(CAPTURE2),
                     'needs build/qemu-modern, the RM-320 flash file and the nokia_flash captures')
class ModemFlashCycle(unittest.TestCase):
    """The modem half of a whole USB flash (step 4, 2026-11-25), as the RM-320 captures do it: upload the update agent,
    warm reset into it, then every 6F frame of phase 2 (erase, BLOCK_ADDR + DATA into the free software bank,
    FLASH_END = READY_FOR_REBOOT, REBOOT 02); the 0x21 (application side) frames are left out."""

    def start_modem(self):
        d = tempfile.mkdtemp(prefix='flashcyc-')
        self.addCleanup(shutil.rmtree, d, True)
        pc_sock, link_sock, out = (os.path.join(d, n) for n in ('pc.sock', 'link.sock', 'modem'))
        p = subprocess.Popen([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'probe.py'), '--secs', '0',
                              '--device', 'nokia-n95-8gb-rm320', '--pc', pc_sock, '--link', link_sock, '--out', out],
                             stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT, cwd=ROOT)
        self.addCleanup(p.wait, 10)
        self.addCleanup(p.terminate)
        for _ in range(100):
            if os.path.exists(pc_sock) and os.path.exists(link_sock):
                break
            time.sleep(0.1)
        phone = socket.socket(socket.AF_UNIX)          # a silent phone on the link
        phone.connect(link_sock)
        self.addCleanup(phone.close)
        stop = threading.Event()

        def drain():
            phone.settimeout(0.2)
            while not stop.is_set():
                try:
                    if not phone.recv(65536):
                        return
                except socket.timeout:
                    continue
                except OSError:
                    return
        threading.Thread(target=drain, daemon=True).start()
        self.addCleanup(stop.set)
        port = pcport.Port(pc_sock)
        self.addCleanup(port.close)
        rows = _capture_rows(CAPTURE, 341, 2216)
        upload = [r for r in rows if r[1] == 'out' and r[2][3] == 0x6f and r[2][9] != 0x01]
        want = {fn: ans for fn, f, ans in pcport.expected_answers(rows)}
        res = pcport.replay(port, [(fn, f, want[fn]) for fn, _, f in upload], wait=20, log=lambda *_: None)
        self.assertEqual({r['verdict'] for r in res}, {'same'})
        phone.sendall(struct.pack('<H', 2) + b'\xfe\x01')    # REBOOT 21/04 00: the modem into its update agent
        time.sleep(3)
        return d, out, port

    def flash(self, port, last):
        reqs = [x for x in pcport.expected_answers(_capture_rows(CAPTURE2, 2346, last)) if x[1][3] == 0x6f]
        return pcport.replay(port, reqs, wait=30, log=lambda *_: None)

    def dump_nor(self, out, path):
        q = probe.Qmp(os.path.join(out, 'qmp.sock'))
        try:
            q.cmd('pmemsave', val=0, size=0x1000000, filename=path)
        finally:
            q.f.close()
            q.s.close()

    def test_whole_flash_programs_the_free_bank_and_boots_it(self):
        # bugs fixed with it: DATA blocks over 4096 bytes ("frame too long", the stream out of step after ~8 blocks:
        # SSI_MAXMSG), the agent's reset request only logged (the modem sat in the agent after REBOOT 02), the board
        # always starting NOLO at bank 1's 0xa0400 (erased by the switch: nothing ran after the flash)
        d, out, port = self.start_modem()
        reqs = [x for x in pcport.expected_answers(_capture_rows(CAPTURE2, 2346, 10 ** 9)) if x[1][3] == 0x6f]
        reboot = reqs[-1]
        self.assertEqual((reboot[1][9], reboot[1][10]), (0x04, 0x02))     # REBOOT 6F/04 02, the last 6F frame
        res = pcport.replay(port, reqs[:-1], wait=30, log=lambda *_: None)
        # bugs (2026-11-26), both with a PC message right after REBOOT 02 (the owner's flasher asks at once in
        # post-flash mode; a phone's USB is gone until it enumerates again, so nothing can reach the modem before
        # its reset): PostFlashQueryDroppedAtReset: still queued at the reset, it went out at link-up, before the
        # modem's SOS media, and was dropped. PostFlashQueryLostBeforeReset: sent back to back with REBOOT, it reached
        # the update agent just before its reset and was lost with it. Phase 3 got no answer either way.
        port.send(reboot[1])
        port.send(MTC_STATE_Q)
        got = port.recv(60)
        self.assertIsNotNone(got, 'no answer after the post-flash reset')
        self.assertEqual(got[3], 0x15)
        verdicts = {}
        for r in res:
            verdicts.setdefault(r['verdict'], []).append(r['frame'])
        self.assertEqual(set(verdicts), {'same'})                    # 6F/84 too (H-cmt-ms-info, step 5)
        self.assertIn(2358, verdicts['same'])
        self.assertIn(8996 - 1, verdicts['same'])                    # FLASH_END 6F/09 -> 29 00 00
        log = os.path.join(out, 'access.log')
        self.assertTrue(_wait_for(log, 'BOOT sub-TOC 2: NOLO at 0x140400', 20), 'no reboot into bank 2')
        self.assertTrue(_wait_for(log, 'r2=003e0000 r3=00000000 -> 1 (authenticate image: OK)', 30))
        with open(log, errors='replace') as f:
            text = f.read()
        self.assertNotIn('too long', text)
        self.assertIn('PC->CMT held res=15', text)                    # the query waited for the reset and the media
        after = text.split('BOOT sub-TOC 2')[1]
        self.assertIn('r2=003e0000', after)                          # NOLO from bank 2 authenticated MCUSW
        nor_path = os.path.join(d, 'nor.bin')
        self.dump_nor(out, nor_path)
        with open(nor_path, 'rb') as f:
            img = f.read()
        import nor
        self.assertEqual(nor.tocboot_entry(img), (2, 0x140400))
        for addr, data in _flash_regions(CAPTURE2):
            if addr in (0, 0x1000, 0x80000):     # PAPUBKEYS (PASUBTOC), root TOC (kept), SWBL TOC (relocated)
                continue
            at = addr + 0xa0000 if 0xa0000 <= addr < 0x120000 else addr   # bank 1 addresses -> bank 2
            self.assertEqual(img[at:at + len(data)], bytes(data), f'region {addr:#x} not at {at:#x}')
        self.assertEqual(img[0x80000:0x80400], b'\xff' * 0x400)     # the old bank's sub-TOC erased: the switch

    def test_interrupted_flash_still_boots_the_update_agent(self):
        # the owner's RM-320 was bricked by an unfinished flash; on the modem side a flash cut off after the erase
        # and part of the programming (frame 2500: NOLO in bank 2, DSP0 half written, no FLASH_END) must leave bank 1
        # bootable with the SUSD boot flag still on "update": a cold boot runs the update agent (USB reflash works)
        d, out, port = self.start_modem()
        self.flash(port, 2500)
        nor_path = os.path.join(d, 'nor-cut.bin')
        self.dump_nor(out, nor_path)
        with open(nor_path, 'rb') as f:
            img = f.read()
        import nor
        self.assertEqual(nor.tocboot_entry(img), (1, 0xa0400))
        boot = os.path.join(d, 'boot')
        subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'probe.py'), '--secs', '12', '--device',
                        'nokia-n95-8gb-rm320', '--nor-image', nor_path, '--out', boot],
                       stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT, cwd=ROOT, timeout=120)
        with open(os.path.join(boot, 'access.log'), errors='replace') as f:
            self.assertIn('BOOT sub-TOC 1: NOLO at 0xa0400', f.read())
        import xti
        with open(os.path.join(boot, 'access.log.stream')) as f:
            text = '\n'.join(xti.render(m) for _, m in xti.messages(f))
        self.assertIn('Starting Update Agent', text)
        self.assertIn('UpdateAgent is up', text)

if __name__ == '__main__':
    unittest.main()
