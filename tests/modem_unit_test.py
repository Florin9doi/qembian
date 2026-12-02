#!/usr/bin/env python3
"""Host-only regression tests for the fake modem's packet and SMS helpers (no QEMU, no phone).

- The TCP MSS clamp of syborg_modem.c (data_clamp_mss and its checksum helpers, compiled from the source file as they
  are, with data_mtu replaced by a constant): MSS at an even and an odd option offset, checksum checked against an
  independent full recompute (review 2026-11-12 N4).
- tools/sms_provision.py: TPDU sizes, UDH port addressing and concatenation, payload reassembly, fresh references.
- The modem core's request-dependent ISI replies (the whole syborg_modem_core.c, built as the hosted board builds it,
  driven by tests/modem_core_harness.c with the N95's generated reply table): the realignment to the N95 modem
  firmware of 2026-11-18 (docs/research/n95-isi-encoders.md).

  python3 tests/modem_unit_test.py
"""
import os
import re
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import sms_provision  # noqa: E402

MODEM = os.path.join(ROOT, 'src/qemu-syborg/hw/arm/syborg_modem_core.c')   # the functions live in the core (split 2026-11-12)


def extract(src, name):
    """the text of one top-level C function (static ...name(...) { ... })"""
    m = re.search(r'^static [^\n;]*\b%s\(' % name, src, re.M)
    if not m:
        raise AssertionError('function %s not found' % name)
    i = src.index('{', m.end())
    depth = 0
    for j in range(i, len(src)):
        depth += {'{': 1, '}': -1}.get(src[j], 0)
        if depth == 0:
            return src[m.start():j + 1]
    raise AssertionError('unbalanced %s' % name)


def csum(data):
    if len(data) % 2:
        data += b'\0'
    s = sum(struct.unpack('!%dH' % (len(data) // 2), data))
    while s >> 16:
        s = (s & 0xffff) + (s >> 16)
    return s


def tcp_ok(pkt):
    ihl = (pkt[0] & 15) * 4
    tcp = pkt[ihl:]
    pseudo = pkt[12:20] + struct.pack('!BBH', 0, 6, len(tcp))
    return csum(pseudo + tcp) == 0xffff


def make_syn(options):
    tcp = bytearray(struct.pack('!HHIIBBHHH', 0x1234, 80, 1, 0, 0, 0x02, 0xffff, 0, 0)) + options
    while len(tcp) % 4:
        tcp += b'\x01'
    tcp[12] = (len(tcp) // 4) << 4
    ip = bytearray(struct.pack('!BBHHHBBH4s4s', 0x45, 0, 20 + len(tcp), 0, 0x4000, 64, 6, 0,
                               bytes([10, 0, 2, 15]), bytes([54, 172, 45, 38])))
    pkt = ip + tcp
    pseudo = pkt[12:20] + struct.pack('!BBH', 0, 6, len(tcp))
    c = 0xffff - csum(pseudo + bytes(tcp))
    pkt[20 + 16:20 + 18] = struct.pack('!H', c)
    assert tcp_ok(pkt)
    return pkt


class MssClamp(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        with open(MODEM) as f:
            src = f.read()
        body = '\n'.join(extract(src, f) for f in ('csum_add', 'csum_fold', 'tcp_checksum', 'data_clamp_mss'))
        body = body.replace('SyborgModemState *s, ', '').replace('data_mtu(s)', '1400')
        prog = '#include <stdint.h>\n#include <stdio.h>\n#include <stdbool.h>\n' + body + r'''
int main(void) {
    uint8_t d[128]; int n = 0, c;
    while (n < 128 && (c = getchar()) != EOF) d[n++] = c;
    data_clamp_mss(d, n);
    fwrite(d, 1, n, stdout);
    return 0;
}'''
        cls.tmp = tempfile.mkdtemp()
        cfile, cls.exe = os.path.join(cls.tmp, 'mss.c'), os.path.join(cls.tmp, 'mss')
        with open(cfile, 'w') as f:
            f.write(prog)
        subprocess.run(['gcc', '-O1', '-Wall', '-o', cls.exe, cfile], check=True)

    def run_clamp(self, pkt):
        return subprocess.run([self.exe], input=bytes(pkt), capture_output=True, check=True).stdout

    def mss_of(self, pkt):
        tcp = pkt[20:]
        o = 20
        while o < (tcp[12] >> 4) * 4:
            if tcp[o] == 1:
                o += 1
                continue
            if tcp[o] == 2:
                return struct.unpack('!H', tcp[o + 2:o + 4])[0]
            o += tcp[o + 1]
        return None

    def test_even_offset(self):
        out = self.run_clamp(make_syn(b'\x02\x04\x05\xb4'))
        self.assertEqual(self.mss_of(out), 1360)
        self.assertTrue(tcp_ok(out))

    def test_odd_offset(self):
        out = self.run_clamp(make_syn(b'\x01\x02\x04\x05\xb4'))      # NOP, MSS: the value at an odd offset
        self.assertEqual(self.mss_of(out), 1360)
        self.assertTrue(tcp_ok(out))

    def test_small_mss_untouched(self):
        pkt = make_syn(b'\x02\x04\x02\x00')
        self.assertEqual(self.run_clamp(pkt), bytes(pkt))

    def test_not_syn_untouched(self):
        pkt = make_syn(b'\x02\x04\x05\xb4')
        pkt[20 + 13] = 0x10                                            # ACK only (checksum now wrong: untouched)
        self.assertEqual(self.run_clamp(pkt), bytes(pkt))


class SmsProvision(unittest.TestCase):
    def parse(self, tpdu):
        self.assertLessEqual(len(tpdu), 164)
        self.assertEqual(tpdu[0] & 0x43, 0x40)                        # SMS-DELIVER with UDHI
        oalen = tpdu[1]
        o = 3 + (oalen + 1) // 2
        o += 2 + 7                                                     # PID, DCS, SCTS
        udl = tpdu[o]
        ud = tpdu[o + 1:]
        self.assertEqual(len(ud), udl)
        self.assertLessEqual(udl, 140)
        udhl = ud[0]
        udh, payload = ud[1:1 + udhl], ud[1 + udhl:]
        ies, i = {}, 0
        while i < len(udh):
            ies[udh[i]] = udh[i + 2:i + 2 + udh[i + 1]]
            i += 2 + udh[i + 1]
        self.assertEqual(ies[0x05][:2], b'\x0b\x84')                   # destination port 2948
        return ies.get(0x00), payload

    def message(self, pin):
        body = sms_provision.wsp_push(sms_provision.provisioning_doc('internet', 'Internet'), pin)
        return body, sms_provision.sms_deliver_tpdus(body, '12345')

    def test_reassembly(self):
        for pin in (None, '1234'):
            body, tpdus = self.message(pin)
            parts = [self.parse(t) for t in tpdus]
            if len(tpdus) > 1:
                refs = {c[0] for c, _ in parts}
                self.assertEqual(len(refs), 1)
                self.assertEqual([c[2] for c, _ in parts], list(range(1, len(tpdus) + 1)))
            self.assertEqual(b''.join(p for _, p in parts), body)

    def test_reference(self):
        body = bytes(300)
        a = [self.parse(t)[0][0] for t in sms_provision.sms_deliver_tpdus(body, '1', ref=7)]
        self.assertEqual(set(a), {7})                                  # one reference for all parts of a message
        seen = {self.parse(sms_provision.sms_deliver_tpdus(body, '1')[0])[0][0] for _ in range(20)}
        self.assertGreater(len(seen), 1)                               # a fresh one per message by default

    def test_rejects(self):
        with self.assertRaises(ValueError):
            sms_provision.sms_deliver_tpdus(b'x', '12a')
        with self.assertRaises(ValueError):
            sms_provision.sms_deliver_tpdus(bytes(130 * 256), '1')
        with self.assertRaises(ValueError):
            sms_provision.istr('a\x00b')


HARNESS = os.path.join(ROOT, 'tests', 'modem_core_harness.c')
N95 = 'nokia-n95-8gb-rm320'


class ModemCoreReplies(unittest.TestCase):
    """2026-11-18: the canned and core-built ISI replies differed from what the N95 8GB's own modem firmware encodes
    (docs/research/n95-isi-encoders.md 10, 11.5). Each test pins one realigned reply, as the core sends it with the
    N95's layered table (platform/isi/replies-bb5.txt + models/nokia-n95-8gb-rm320/isi-replies.txt)."""

    @classmethod
    def setUpClass(cls):
        import isi
        import device as devmodel
        cls.tmp = tempfile.mkdtemp()
        cls.exe = os.path.join(cls.tmp, 'core')
        core = os.path.join(ROOT, 'src/qemu-syborg/hw/arm')
        subprocess.run(['gcc', '-std=gnu11', '-O1', '-Wall', '-Wno-unused-function', '-DSYBMODEM_HOSTED',
                        '-I', core, '-I', os.path.join(ROOT, 'src/hosted/include/board'), '-o', cls.exe, HARNESS,
                        os.path.join(core, 'syborg_ccpu.c')], check=True)
        cls.tab = os.path.join(cls.tmp, 'n95.tab')
        with open(cls.tab, 'w') as f:
            f.write(isi.table_text(devmodel.load(N95)))

    def ask(self, *reqs, config='', wall=-1):
        """[(res, id, tid, data bytes)] for every frame the core delivers"""
        out = subprocess.run([self.exe, config, self.tab, str(wall)] + list(reqs), capture_output=True, text=True,
                             check=True).stdout
        frames = []
        for ln in out.splitlines():
            b = [int(x, 16) for x in ln.split()]
            frames.append((b[0], b[1], b[2], b[3:]))
        return frames

    def one(self, req, **kw):
        f = self.ask(req, **kw)
        self.assertEqual(len(f), 1, f)
        return f[0]

    # recorded from the N95's own modem firmware (tools/cmt/isirecord.py, 2026-11-22): requests that table mode left
    # unanswered (tools/isi.py log of a table boot: PN_CALL AA, GPDS 06, 02 06, INFO 0B), now answered as the real
    # modem does (docs/research/n95-cmt-recorded-isi.md)
    def test_recorded_answers_for_requests_table_mode_left_unanswered(self):
        self.assertEqual(self.one('1B,0B,00,02,00,00,00,00')[1:], (0x0C, 0x42, [0x00, 0x01, 0x4E, 0x08, 0x00, 0x01,
                                                                                0x00, 0x00, 0x00, 0x00]))
        self.assertEqual(self.one('01,AA,00,00,07,04,01,01')[1], 0xAB)
        self.assertEqual(self.one('02,06,01,01,0D,08,07,00,00,00,00,00')[1:], (0x07, 0x42, [0x00, 0x00]))
        self.assertEqual(self.one('02,25,01,55')[1:], (0x26, 0x42, [0x00, 0x00]))
        self.assertEqual(self.one('31,06,FE,21,00,00')[1:], (0x07, 0x42, [0xFE, 0x01]))

    def test_recorded_audio_route_release_completes(self):
        # 77 07 (route release): the real modem sends 08 {00 55} then 09; the table gives the releasing 09 only
        self.assertEqual(self.one('77,07,00,00')[1:], (0x09, 0x42, [0x00, 0x00]))

    def test_recorded_sim_de_no_card(self):
        # the N95 modem's no-card answer to 09 DE is DF {01 FB} (the shared table's long form is the N8's)
        self.assertEqual(self.one('09,DE,01,00,00,00,00,01,01,90,00,00')[1:], (0xDF, 0x42, [0x01, 0xFB]))

    # 1. MTC_RF_STATUS_QUERY 15 16 -> 79 {x, rf}: rf = 1 in NORMAL (section 2)
    def test_mtc_rf_status_on_in_normal(self):
        self.assertEqual(self.one('15,16')[1:], (0x79, 0x42, [0x00, 0x01]))

    def test_mtc_rf_status_off_when_rf_inactive(self):
        f = self.ask('15,01,0A,00', '15,16')
        self.assertEqual(f[-1][3], [0x00, 0x00])                 # RF_INACTIVE (offline): rf 0

    # 2. 1B 2E -> 2F: the real layout (sb F000, len8 at +2) cut to the 16-byte sub-block the phone reads (18 data
    # bytes); the modem's own 138 bytes now get through our ISC stand-in too (KErrNoMemory + needed length, iscrx.h),
    # but no table reply exceeds SAServer's 128-byte buffer (2026-11-18 regression; n95-isi-encoders.md 6, 12)
    def test_product_profile_bits_fits_saserver_buffer(self):
        res, mid, _, d = self.one('1B,2E,00')
        self.assertEqual(mid, 0x2F)
        self.assertEqual(d, [0x00, 0x01, 0xF0, 0x00, 0x10, 0x00] + [0] * 12)
        self.assertLessEqual(10 + len(d), 128)

    # 3. EM 17 00 / 17 0A: one sub-block per set mask bit, in bit order (section 5)
    def test_em_mask_03_gives_two_subblocks(self):
        self.assertEqual(self.one('17,00,03,00')[3], [0x01, 0x02, 0x00, 0x04, 0x02, 0x00, 0x01, 0x04, 0x00, 0x00])

    def test_em_battery_mask_02_gives_bars_only(self):
        self.assertEqual(self.one('17,0A,02,00')[3], [0x01, 0x01, 0x16, 0x04, 0x07, 0x07])

    def test_em_charger_before_bars(self):
        self.assertEqual(self.one('17,0A,03,00')[3], [0x01, 0x02, 0x15, 0x04, 0x01, 0x00, 0x16, 0x04, 0x07, 0x07])

    def test_em_all_bits_default_blocks(self):
        d = self.one('17,0A,1F,00')[3]
        self.assertEqual(d[:2], [0x01, 0x05])
        self.assertEqual([d[2 + 4 * i] for i in range(5)], [0x15, 0x16, 0x17, 0x18, 0x25])
        self.assertEqual(d[-4:], [0x25, 0x04, 0xFF, 0xFF])

    def test_em_mask_zero_or_unknown_bit_fails(self):
        self.assertEqual(self.one('17,0A,00,00')[3], [0x02, 0x00])
        self.assertEqual(self.one('17,0A,20,00')[3], [0x02, 0x00])
        self.assertEqual(self.one('17,08,04,00')[3], [0x02, 0x00])

    def test_em_08_unchanged(self):
        self.assertEqual(self.one('17,08,01,00')[3], [0x01, 0x01, 0x13, 0x04, 0x01, 0x00])

    def test_em_without_table_line_unanswered(self):
        out = subprocess.run([self.exe, '', '-', '-1', '17,0A,03,00'], capture_output=True, text=True, check=True)
        self.assertEqual(out.stdout, '')

    # 4. SEC 08 11 -> 12: 6 bytes {05, 16, flag, 00 00 00} (section 3)
    # pixel-identity-source / pixel-radio-addresses (2026-12-01): IMEI and the radio addresses from the board config
    # (hosted: HOST_IMEI / HOST_WLAN_MAC / HOST_BT_ADDR first in it), parsers read in Ghidra (H-radio-addr)
    def test_imei_from_config_and_first_key_wins(self):
        d = self.one('1B,00,00,00', config='modem.imei=358240051111110;modem.imei=490154203237518')[3]
        self.assertEqual(bytes(d[6:21]).decode(), '358240051111110')

    def test_imei_string_length_counts_the_nul_so_star_hash_06_shows_15_digits(self):
        # bug 2026-12-01: [sb+3] was 0x0f; the 808 TSY copies [sb+3] - 1 characters, *#06# showed 14 digits
        d = self.one('1B,00,41', config='modem.imei=358240051111110')[3]
        self.assertEqual(d[2:6], [0x41, 0x14, 0x00, 0x10])
        self.assertEqual(bytes(d[6:6 + d[5] - 1]).decode(), '358240051111110')
        self.assertEqual(d[21], 0)

    def test_imei_malformed_keeps_the_default(self):
        self.assertEqual(bytes(self.one('1B,00,00,00', config='modem.imei=1234')[3][6:21]).decode(), '490154203237518')

    def test_pp_read_values_from_config_wlan_feature_on(self):
        # bug 2026-12-01 (pixel-wlan-driver): the PP read echoed every value 0, so the 808's safeatureinfoservice
        # turned feature 0x6d (WLAN, PP 0x108) off and WlanServer left -5 at start; [modem] product_profile sets it
        req = '1B,29,00,01,74,00,00,10,00,00,00,02,01,08,00,00,00,23,00,00'
        self.assertEqual(self.one(req, config='modem.pp=0108:0001')[1:],
                         (0x2A, 0x42, [0x00, 0x01, 0x74, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x02,
                                       0x01, 0x08, 0x00, 0x01, 0x00, 0x23, 0x00, 0x00]))
        self.assertEqual(self.one(req)[3][10:], [0x01, 0x08, 0x00, 0x00, 0x00, 0x23, 0x00, 0x00])   # no config: 0
        self.assertEqual(self.one(req, config='modem.pp=0108:zz01')[3][12:14], [0x00, 0x00])        # malformed: kept

    def test_wlan_mac_reply_is_lsb_first_at_11(self):
        # wlanhwinit: [9] 24, [10] status 0, [11..16] the MAC least significant byte first
        self.assertEqual(self.one('1B,23,00,00', config='modem.wlan_mac=AA:bb:CC:01:02:03')[1:],
                         (0x24, 0x42, [0x00, 0x03, 0x02, 0x01, 0xCC, 0xBB, 0xAA, 0x00]))

    def test_bt_addr_reply_subblock_01_len_0c(self):
        # h4plushciv2_initialisor: [10] 0, [11] nsb != 0, sb at [12] id 01 len 0C, address at sb+4..+9 LSB first
        self.assertEqual(self.one('1B,17,01,00', config='modem.bt_addr=00:1a:7d:da:71:13')[1:],
                         (0x18, 0x42, [0x00, 0x01, 0x01, 0x0C, 0x06, 0x00, 0x13, 0x71, 0xDA, 0x7D, 0x1A, 0x00,
                                       0x00, 0x00]))

    def test_radio_addresses_fallback_without_config(self):
        self.assertEqual(self.one('1B,23,00,00')[3][1:7], [0x01, 0x00, 0x00, 0x4D, 0x51, 0x02])
        self.assertEqual(self.one('1B,17,01,00')[3][6:12], [0x02, 0x00, 0x00, 0x4D, 0x51, 0x02])

    def test_radio_address_malformed_falls_back(self):
        for bad in ('aa:bb:cc:dd:ee', 'aa-bb-cc-dd-ee-ff', 'zz:bb:cc:dd:ee:ff', 'aa:bb:cc:dd:ee:ff:00'):
            self.assertEqual(self.one('1B,23,00,00', config='modem.wlan_mac=' + bad)[3][1:7],
                             [0x01, 0x00, 0x00, 0x4D, 0x51, 0x02], bad)

    def test_sec_state_resp_is_6_bytes(self):
        self.assertEqual(self.one('08,11,00,00')[1:], (0x12, 0x42, [0x05, 0x16, 0x00, 0x00, 0x00, 0x00]))

    # 5. NET_RAT 0A 36 -> 37: sub-block 2C is 8 bytes (section 4.1, 11.5 item 7)
    def test_rat_subblock_2c_is_8_bytes(self):
        gsm = [0x00, 0x01, 0x2C, 0x08, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00]
        self.assertEqual(self.one('0A,36,00')[3], gsm)                                       # no SIM: table
        self.assertEqual(self.one('0A,36,00', config='sim.present=1;sim.rat=1')[3], gsm)     # SIM: core
        self.assertEqual(self.one('0A,36,00', config='sim.present=1;sim.rat=2')[3],
                         [0x00, 0x01, 0x2C, 0x08, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00])

    def test_rat_on_pn_modem_network_unchanged(self):
        # the N8's PN_MODEM_NETWORK path (another modem, TSY-verified) keeps its 4-byte block
        self.assertEqual(self.one('C8,36,00', config='sim.present=1;sim.rat=1')[3], [0x00, 0x01, 0x2C, 0x04, 0x01, 0x00])

    # 6. NET_MODEM_REG_STATUS 0A 00 -> 01 (+ IND 02): sub-block 00 is 8 bytes, then sub-block 09 (24 bytes)
    def test_reg_status_common_subblock_is_8_bytes_no_sim(self):
        d = self.one('0A,00,00')[3]
        self.assertEqual(d[:10], [0x00, 0x02, 0x00, 0x08, 0x06, 0x02, 0x00, 0x00, 0x00, 0x00])
        self.assertEqual(d[10:12], [0x09, 0x18])
        self.assertEqual(len(d), 34)

    # 8C 21 (UICC power control, the 808's NFC server). Bug 2026-11-28: a table line answered every service with F7;
    # once the NFC chip came up nfcserver's TSY asked {F5}, dropped the F7 answer, nfcserver's ETel request 36002
    # never completed and its server thread stopped serving (Bounce Boing Battle hung on its "nfc" splash)
    def test_uicc_power_control_f7_no_secure_element(self):
        self.assertEqual(self.one('8C,21,F7')[1:], (0x22, 0x42, [0xF7, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x2A,
                                                                0x00, 0x08, 0x00, 0x00, 0x00, 0x00]))

    def test_uicc_power_control_other_service_echoed_fail(self):
        self.assertEqual(self.one('8C,21,F5')[1:], (0x22, 0x42, [0xF5, 0x01, 0x00, 0x00, 0x00, 0x00]))

    def test_uicc_power_control_with_sim_echoes_service(self):
        f = self.one('8C,21,F5', config='sim.present=1')
        self.assertEqual(f[1], 0x22)
        self.assertEqual(f[3][:2], [0xF5, 0x01])

    def test_reg_status_common_subblock_is_8_bytes_with_sim(self):
        f = self.ask('0A,00,00', config='sim.present=1;sim.mcc=001;sim.mnc=01;sim.lac=258;sim.ci=1')
        self.assertEqual([x[1] for x in f], [0x01, 0x02])                # RESP, then the IND
        for _, _, _, d in f:
            self.assertEqual(d[:10], [0x00, 0x02, 0x00, 0x08, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00])
            sb = d[10:]
            self.assertEqual(sb[:4], [0x09, 0x18, 0x01, 0x02])           # LAC 0x0102 at +2
            self.assertEqual(sb[8:11], [0x00, 0xF1, 0x10])               # PLMN 001/01 at +8
            self.assertEqual(sb[0x0d:0x10], [1, 1, 1])                   # packet capability
            self.assertEqual(len(sb), 0x18)

    def test_reg_status_on_pn_modem_network_unchanged(self):
        d = self.one('C8,00,00', config='sim.present=1')[3]
        self.assertEqual(d[:6], [0x00, 0x02, 0x00, 0x04, 0x00, 0x02])
        self.assertEqual(len(d), 30)

    # 7. 0A 40: F0 not supported (section 4.1, 11.5 item 9)
    def test_net_0a40_not_supported_on_n95(self):
        self.assertEqual(self.one('0A,40,00')[1:], (0xF0, 0x42, [0x01, 0x40, 0x00, 0x00, 0x00, 0x00]))

    # 8. SIM read 09 19 -> 1A: no SIM {2F FB}; SIM {2F 24 00 00 00 00} (section 9.1)
    def test_sim_read_no_sim_is_fb(self):
        self.assertEqual(self.one('09,19,2F,00')[1:], (0x1A, 0x42, [0x2F, 0xFB]))

    def test_sim_read_with_sim_is_6_bytes(self):
        self.assertEqual(self.one('09,19,2F,00', config='sim.present=1')[3], [0x2F, 0x24, 0x00, 0x00, 0x00, 0x00])

    # 9. SIM_STATUS 09 C0 -> C1 (section 9.1)
    def test_sim_status_no_sim_is_6_bytes(self):
        self.assertEqual(self.one('09,C0,00,00')[3], [0x00, 0x06, 0x00, 0xFF, 0x00, 0x00])

    def test_sim_status_other_service_stays_2_bytes(self):
        self.assertEqual(self.one('09,C0,01,00', config='modem.simst=01:01')[3], [0x01, 0x01])
        self.assertEqual(self.one('09,C0,01,00')[3], [0x01, 0x06])

    def test_sim_status_ready_sim(self):
        self.assertEqual(self.one('09,C0,00,00', config='sim.present=1')[3], [0x00, 0x01, 0x01, 0x00, 0x00, 0x00])

    # 10. RTC 19 0A -> 0B: date/time sub-block 01 before sub-block 04 (section 11.1)
    def test_rtc_time_reply_has_datetime_subblock(self):
        d = self.one('19,0A,00,00', wall=951868747)[3]                   # 2000-02-29 23:59:07 UTC
        self.assertEqual(d[:2], [0x01, 0x02])
        self.assertEqual(d[2:6], [0x01, 0x0C, 0x01, 0x00])
        self.assertEqual(d[6:13], [0x07, 0xD0, 2, 29, 23, 59, 7])
        self.assertEqual(d[14:], [0x04, 0x04, 0x01, 0x00])
        self.assertEqual(len(d), 18)

    def test_rtc_time_dates(self):
        import datetime
        for t in (0, 1795003200, 4102444799, 1709251199):       # 1970, 2026-11-18, 2099-12-31 23:59:59, 2024-02-29
            with self.subTest(t=t):
                u = datetime.datetime.fromtimestamp(t, datetime.timezone.utc)
                d = self.one('19,0A,00,00', wall=t)[3]
                self.assertEqual(d[6:13], [u.year >> 8, u.year & 0xFF, u.month, u.day, u.hour, u.minute, u.second])

    def test_rtc_time_without_host_clock_is_the_table_date(self):
        d = self.one('19,0A,00,00', wall=-1)[3]
        self.assertEqual(d[6:13], [0x07, 0xEA, 11, 18, 12, 0, 0])


class GeneratedN95ReplyTable(unittest.TestCase):
    """the table QEMU and the hosted board load (tools/device.py qemu-args writes <build dir>/gen/isi-replies.tab)
    carries the realigned bytes (2026-11-18)"""

    def test_generated_tab_has_realigned_replies(self):
        env = dict(os.environ, SYBORG_DEVICE=N95)
        env.pop('SYBORG_INSTANCE', None)
        args = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/device.py'), 'qemu-args'], env=env,
                              capture_output=True, text=True, check=True).stdout.split()
        tab = [a.split('=', 1)[1] for a in args if a.startswith('syborg-modem.replies=')][0]
        lines = {}
        with open(tab) as fh:
            text = fh.read()
        for ln in text.splitlines():
            f = ln.partition('#')[0].split()
            if f:
                lines[(f[0], f[1])] = ' '.join(f[2:])
        self.assertEqual(lines[('0A', '36')], '37 0A 00 01 2C 08 01 01 00 00 00 00')
        self.assertTrue(lines[('0A', '00')].startswith('01 22 00 02 00 08 06 02 00 00 00 00 09 18'))
        self.assertEqual(lines[('0A', '40')], 'F0 06 01 40 00 00 00 00')
        self.assertEqual(lines[('09', '19')], '1A 02 2F FB')
        self.assertEqual(lines[('1B', '2E')], '2F 12 00 01 F0 00 10 00')   # 18 bytes: sb F000 len 16, within SAServer's buffer (2026-11-18 regression)
        self.assertTrue(lines[('19', '0A')].startswith('0B 12 01 02 01 0C 01 00'))
        self.assertTrue(lines[('19', '0A')].endswith('04 04 01 00'))
        self.assertEqual(lines[('17', '0A')], '0B 0A 01 02 15 04 01 00 16 04 07 07')
        self.assertNotIn(('15', '16'), lines)            # answered by the core from the MTC state



class PhoneServices(unittest.TestCase):
    """Phone services #2 (vibra) and #3 (battery, charger) in the modem core (2026-11-29, docs/hosted-eka2/
    phone-services.md): the vibra hook's decoding of 1C 9E (haptics packets) and 1C 67 (SA vibra), the EM replies
    and the indication 17 21 from the host's power supply (docs/research/em-battery-808.md), with the 808's table."""

    DEV = 'nokia-808-rm807'

    @classmethod
    def setUpClass(cls):
        import isi
        import device as devmodel
        cls.tmp = tempfile.mkdtemp()
        cls.exe = os.path.join(cls.tmp, 'core')
        core = os.path.join(ROOT, 'src/qemu-syborg/hw/arm')
        subprocess.run(['gcc', '-std=gnu11', '-O1', '-Wall', '-Wno-unused-function', '-DSYBMODEM_HOSTED',
                        '-I', core, '-I', os.path.join(ROOT, 'src/hosted/include/board'), '-o', cls.exe, HARNESS,
                        os.path.join(core, 'syborg_ccpu.c')], check=True)
        cls.tab = os.path.join(cls.tmp, '808.tab')
        with open(cls.tab, 'w') as f:
            f.write(isi.table_text(devmodel.load(cls.DEV)))

    def run_core(self, *args):
        return subprocess.run([self.exe, '', self.tab, '-1'] + list(args), capture_output=True, text=True,
                              check=True).stdout.splitlines()

    def frames(self, *args):
        return [[int(x, 16) for x in ln.split()] for ln in self.run_core(*args) if not ln.startswith('VIBRA')]

    def vibra(self, *args):
        return [ln.split()[1:] for ln in self.run_core(*args) if ln.startswith('VIBRA')]

    # ---- battery and charger
    def bars(self, cap):
        f = self.frames('P,%d,0,2' % cap, '17,0A,02,FF')
        return f[-1][3:]

    def test_bars_mapping_edges(self):
        # capacity % -> 1..7 bars (sub-block 16 {07 bars}); 0 % is still one bar, over 100 clamps
        for cap, bars in ((0, 1), (8, 1), (9, 2), (50, 4), (91, 6), (92, 7), (100, 7), (150, 7)):
            self.assertEqual(self.bars(cap), [0x01, 0x01, 0x16, 0x04, 0x07, bars], cap)

    def test_no_host_values_keep_the_table(self):
        # H-em as before: 7/7 bars, charger 1 (none), 13 {01}, 14 {00}
        self.assertEqual(self.frames('17,0A,03,FF')[0][3:], [0x01, 0x02, 0x15, 0x04, 0x01, 0x00, 0x16, 0x04, 0x07, 0x07])
        self.assertEqual(self.frames('17,08,03,FF')[0][3:], [0x01, 0x02, 0x13, 0x04, 0x01, 0x00, 0x14, 0x04, 0x00, 0x00])
        self.assertEqual(self.frames('P-', '17,0A,03,FF')[-1][3:],
                         [0x01, 0x02, 0x15, 0x04, 0x01, 0x00, 0x16, 0x04, 0x07, 0x07])

    def test_charger_and_charging_states(self):
        # (charger online, status) at 50 %: 15 battery status ok, 13 charging status, 14 (01 = none)
        cases = {(0, 2): (1, 1), (1, 1): (2, 0), (1, 4): (4, 0), (1, 3): (1, 0), (1, 2): (1, 0), (1, 0): (2, 0)}
        for (online, status), (charging, none) in cases.items():
            f = self.frames('P,50,%d,%d' % (online, status), '17,0A,01,FF', '17,08,03,FF')
            self.assertEqual(f[-2][3:], [0x01, 0x01, 0x15, 0x04, 0x01, 0x00], (online, status))
            self.assertEqual(f[-1][3:], [0x01, 0x02, 0x13, 0x04, charging, 0x00, 0x14, 0x04, none, 0x00], (online, status))

    def test_charger_plugged_is_not_a_low_battery(self):
        # regression 2026-11-29 (src/recovered/emadaptation): sub-block 15 is the battery status (1 ok, 2 low,
        # 3 empty); the stopgap sent 2/3 for "charging"/"not charging", so the 808 showed battery low while charging
        for cap, online, want in ((50, 1, 1), (10, 1, 1), (3, 1, 1), (50, 0, 1), (16, 0, 1), (15, 0, 2), (6, 0, 2),
                                  (5, 0, 3), (0, 0, 3)):
            f = self.frames('P,%d,%d,1' % (cap, online), '17,0A,01,FF')
            self.assertEqual(f[-1][3:], [0x01, 0x01, 0x15, 0x04, want, 0x00], (cap, online))

    def test_unknown_values_fall_back_to_the_table(self):
        # capacity -1: the table's 7 bars and battery status 1; charger -1: the table's 13/14
        self.assertEqual(self.frames('P,-1,1,1', '17,0A,03,FF')[-1][3:],
                         [0x01, 0x02, 0x15, 0x04, 0x01, 0x00, 0x16, 0x04, 0x07, 0x07])
        self.assertEqual(self.frames('P,30,-1,0', '17,0A,03,FF')[-1][3:],
                         [0x01, 0x02, 0x15, 0x04, 0x01, 0x00, 0x16, 0x04, 0x07, 0x03])

    def test_indication_on_change_to_subscribers_only(self):
        ind = [0x17, 0x21, 0x00, 0x00, 0x0C, 0x00, 0x00, 0x00, 0x00]
        f = self.frames('17,0A,03,FF', '17,08,03,FF', 'S,17,21', 'P,100,0,2', 'P,100,0,2', 'P,40,0,2', 'P,40,1,1')
        f = [x for x in f if x[:2] == [0x17, 0x21]]
        self.assertEqual(f, [
            ind + [0x13, 0x04, 0x01, 0x00, 0x14, 0x04, 0x01, 0x00, 0x15, 0x04, 0x01, 0x00, 0x16, 0x04, 0x07, 0x07],  # 14 {01}
            ind + [0x13, 0x04, 0x01, 0x00, 0x14, 0x04, 0x01, 0x00, 0x15, 0x04, 0x01, 0x00, 0x16, 0x04, 0x07, 0x03],
            ind + [0x13, 0x04, 0x02, 0x00, 0x14, 0x04, 0x00, 0x00, 0x15, 0x04, 0x01, 0x00, 0x16, 0x04, 0x07, 0x03]])
        # nobody subscribed: nothing is sent
        self.assertEqual(self.frames('P,40,1,1', 'P,10,0,2'), [])

    def test_no_indication_when_the_reply_already_told(self):
        # the phone asked after the host's values arrived: the indication for the same values is not repeated
        f = self.frames('S,17,21', 'P,40,1,1', '17,0A,03,FF', 'P,40,1,1')
        self.assertEqual(sum(1 for x in f if x[:2] == [0x17, 0x21]), 1)

    # ---- vibra
    @staticmethod
    def hap(*pkt, declared=None):
        """a 1C 9E request (data from offset 10) carrying the haptics packet pkt"""
        n = len(pkt) if declared is None else declared
        total = (len(pkt) + 0x16 + 3) & ~3
        sb = total - 12
        d = [0x00, 0x01, 0x64, 0x00, sb >> 8, sb & 0xff, 0, 0, 0, 0, n >> 8, n & 0xff] + list(pkt)
        d += [0] * (total - 10 - len(d))
        return '1C,9E,' + ','.join('%02X' % b for b in d)

    @staticmethod
    def le32(v):
        v &= 0xffffffff
        return [v & 0xff, v >> 8 & 0xff, v >> 16 & 0xff, v >> 24]

    def magsweep(self, op, dur, mag):
        return self.hap(*([op, 0x00] + self.le32(1) + self.le32(dur) + self.le32(mag) + [0x30] + [0] * 20))

    def test_magsweep_and_periodic(self):
        self.assertEqual(self.vibra(self.magsweep(0x1C, 500, 5000)), [['on', '5000', '500', '1C', '9E', '1C']])
        self.assertEqual(self.vibra(self.magsweep(0x1D, 200, 10000)), [['on', '10000', '200', '1C', '9E', '1D']])
        periodic = self.hap(*([0x1E, 0x00] + self.le32(1) + self.le32(1000) + self.le32(2500) + self.le32(50) + [0] * 21))
        self.assertEqual(self.vibra(periodic), [['on', '2500', '1000', '1C', '9E', '1E']])

    def test_magsweep_edges(self):
        self.assertEqual(self.vibra(self.magsweep(0x1C, 0x7FFFFFFF, 3000))[0][:3], ['on', '3000', '0'])  # infinite: until stopped
        self.assertEqual(self.vibra(self.magsweep(0x1C, -1, 3000))[0][:3], ['on', '3000', '0'])
        self.assertEqual(self.vibra(self.magsweep(0x1C, 100, 20000))[0][:3], ['on', '10000', '100'])     # clamped
        self.assertEqual(self.vibra(self.magsweep(0x1C, 100, -5))[0][:3], ['off', '0', '100'])          # negative: nothing
        self.assertEqual(self.vibra(self.magsweep(0x1C, 0, 5000))[0][:3], ['off', '5000', '0'])         # no duration
        self.assertEqual(self.vibra(self.hap(0x1C, 0x00, 1, 0, 0, 0, 5, 0)), [])                        # too short

    def test_ivt_play_and_stop(self):
        # the 808's touch feedback: op 05 (play loaded effect) -> a 30 ms full pulse; op 07/08 stop
        play = self.hap(0x05, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x35, 0x00, 0x00, 0x04)
        self.assertEqual(self.vibra(play), [['on', '10000', '30', '1C', '9E', '05']])
        self.assertEqual(self.vibra(self.hap(0x07, 0x00, 1, 0, 0, 0, 1, 0, 0, 0)), [['off', '0', '0', '1C', '9E', '07']])
        self.assertEqual(self.vibra(self.hap(0x08, 0x00, 1, 0, 0, 0)), [['off', '0', '0', '1C', '9E', '08']])

    def test_truncated_ivt_upload_still_pulses(self):
        # bug 2026-11-29 (QEMU check): the first touch feedback sends op 04 with ~3.9 KB of IVT data; the guest's TX
        # buffer cuts the message, the declared packet length exceeded it and the decoder dropped the vibration
        req = self.hap(0x04, 0x00, 0x40, 0x0F, 0x01, 0x00, 0x00, 0x00, 0x35, 0x00, 0x00, 0x01, 0x00, declared=0x0F4B)
        self.assertEqual(self.vibra(req), [['on', '10000', '30', '1C', '9E', '04']])

    def test_non_vibra_haptics_requests(self):
        # open/close/properties carry no vibration; malformed packets (length 0 or 1) neither; the reply stays the table's
        out = self.run_core(self.hap(0x12, 0x00, 1, 0, 0, 0), self.hap(0x10, 0x00, 1, 0, 0, 0, 5, 0, 0, 0, 1, 4, 0x10, 0x27, 0, 0),
                            self.hap(declared=0), self.hap(0x12, declared=1))
        self.assertFalse([ln for ln in out if ln.startswith('VIBRA')])
        self.assertEqual(len(out), 4)
        self.assertTrue(all(ln.startswith('1C 9F 42 00 01 64') for ln in out))

    def test_sa_vibra_1c67(self):
        # savibraservice: {40, intensity, command 1 start / 3 change / 4 stop} -> 1C 68 {00} (OK)
        out = self.run_core('1C,67,40,32,01', '1C,67,40,E2,03', '1C,67,40,00,04', '1C,67,40,00,01', '1C,67,41,32,01',
                            '1C,67,40,32,02', '1C,67,40,7F,01')
        self.assertEqual([ln.split()[1:4] for ln in out if ln.startswith('VIBRA')],
                         [['on', '5000', '0'], ['on', '3000', '0'], ['off', '0', '0'], ['off', '0', '0'],
                          ['on', '10000', '0']])
        self.assertEqual([ln for ln in out if not ln.startswith('VIBRA')], ['1C 68 42 00 00'] * 7)


class ModemCoreLink(unittest.TestCase):
    """Link mode (2026-11-21): the core routes ISI between the guest and a real modem (the n95-cmt machine running
    the N95's own modem firmware) instead of answering from tables (docs/research/n95-cmt-emulation.md)."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp()
        cls.exe = os.path.join(cls.tmp, 'core')
        core = os.path.join(ROOT, 'src/qemu-syborg/hw/arm')
        subprocess.run(['gcc', '-std=gnu11', '-O1', '-Wall', '-Wno-unused-function', '-DSYBMODEM_HOSTED',
                        '-I', core, '-I', os.path.join(ROOT, 'src/hosted/include/board'), '-o', cls.exe, HARNESS,
                        os.path.join(core, 'syborg_ccpu.c')], check=True)

    def run_core(self, *args):
        r = subprocess.run([self.exe, 'harness.link=1', '-', '-1'] + list(args), capture_output=True, text=True,
                           check=True)
        return r.stdout.splitlines(), r.stderr

    def test_request_goes_to_the_link_with_its_header_completed(self):
        out, _ = self.run_core('15,02')                  # MTC_STATE_QUERY_REQ on channel 7
        self.assertEqual(out, ['LINK 00 00 6C 15 04 00 00 07 42 02'])   # rdev modem, sdev APE, sobj = channel 7

    def test_no_table_answer_in_link_mode(self):
        out, _ = self.run_core('15,02', '17,0A,03,00')
        self.assertTrue(all(ln.startswith('LINK ') for ln in out))     # nothing answered locally

    def test_response_routed_by_receiver_object(self):
        out, _ = self.run_core('<00,6C,00,15,08,00,07,00,42,65,01,01,00,00')
        self.assertEqual(out, ['15 65 42 01 01 00 00'])

    def test_indication_routed_by_subscription(self):
        out, err = self.run_core('<00,6C,00,15,06,00,00,00,00,C0,01,03')   # MTC_STATE_INFO_IND, object 0
        self.assertEqual(out, [])                          # nobody subscribed: dropped (and said so)
        self.assertIn('no channel', err)
        out, _ = self.run_core('S,15,C0', '<00,6C,00,15,06,00,00,00,00,C0,01,03')
        self.assertEqual([ln for ln in out if not ln.startswith('LINK ')], ['15 C0 00 01 03'])

    def test_subscription_forwarded_to_the_modem(self):
        # bug (2026-11-21): the guest's indication subscriptions never reached the real modem, which sends
        # MTC_STATE_INFO_IND after a state change only to subscribers (n95-cmt-normal-state.md): the phone waited
        # for NORMAL forever. Now the union of the subscribed resources goes out as PN_COMMGR 10/10 from object 0
        out, _ = self.run_core('S,15,C0,15,C2')
        self.assertEqual(out, ['LINK 00 00 6C 10 06 00 00 00 00 10 01 15'])
        out, _ = self.run_core('S,15,C0', 'S,15,C0')       # the same set again: nothing new sent
        self.assertEqual(out, ['LINK 00 00 6C 10 06 00 00 00 00 10 01 15'])

    def test_served_resources_registered_with_the_name_service(self):
        # bug (2026-11-25): a server's resources (EInfoServer: PN_EPOC_INFO 0x62, from its ISC open) never reached
        # the real modem, whose router drops requests for unknown resources: the ADL server's 6F/01 (a flasher's
        # phone-info request) asked 62/07 and 62/0B and the PC never got an answer. Now each served resource goes
        # out as PNS_NAME_ADD_REQ {name = resource, device 6C, object = the channel}
        out, _ = self.run_core('+62')
        self.assertEqual(out, ['LINK 00 00 6C DB 0E 00 00 00 01 05 00 00 00 00 00 62 6C 07 00 00'])

    def test_served_resources_registered_again_when_the_modem_is_up(self):
        # bug (2026-11-25): EInfoServer opens before the modem's name service runs and that first add was lost
        # (no DB 06); MTC_STATE_INFO_IND (the modem's servers are up) registers every served resource again
        out, _ = self.run_core('+62,5A', '<00,6C,00,15,06,00,00,00,00,C0,01,03')
        names = [ln for ln in out if ln.startswith('LINK 00 00 6C DB')]
        self.assertEqual(len(names), 4)
        self.assertEqual([ln.split()[16] for ln in names], ['62', '5A', '62', '5A'])

    def test_name_service_answer_to_our_add_is_not_delivered(self):
        out, err = self.run_core('+62', '<00,6C,00,DB,05,00,00,00,01,06,00')
        self.assertEqual([ln for ln in out if not ln.startswith('LINK ')], [])
        self.assertNotIn('no channel', err)

    def test_new_served_list_removes_the_old_names(self):
        # a new list (here: empty) first removes the object's earlier names (PNS_NAME_REMOVE_REQ), so no name keeps
        # pointing at a channel object that no longer serves it; TX_OPEN/TX_CLOSE do the same
        out, _ = self.run_core('+62', '+')
        self.assertIn('LINK 00 00 6C DB 0A 00 00 00 02 07 00 00 00 00 00 62', out)

    # the application side's ADL server for a PC (PN 0x21, docs/research/n95-cmt-pc-port.md "Step 3"): requests come
    # from the PC (device 0x10) through the link; answers go back to it, as the RM-320 capture's
    def test_ape_adl_upload_answers_as_the_phone(self):
        out, _ = self.run_core('<1B,00,10,21,0A,00,00,16,9F,02,00,1E,00,00,00,04',      # init: 4 bytes in all
                               '<1B,00,10,21,0E,00,00,16,A0,03,00,01,00,00,00,02,AA,BB',  # block 1: 2 bytes
                               '<1B,00,10,21,0E,00,00,16,A1,03,00,02,00,00,00,02,CC,DD',  # block 2: 2 bytes
                               '<1B,00,10,21,06,00,00,16,D8,09,00,00')                   # READY_FOR_REBOOT
        self.assertEqual(out, ['LINK 00 10 00 21 06 00 16 8E 9F 22 00 00',
                               'LINK 00 10 00 21 0A 00 16 8E A0 23 00 01 00 00 00 00',
                               'LINK 00 10 00 21 0A 00 16 8E A1 23 00 02 00 00 00 00',
                               'LINK 00 10 00 21 06 00 16 8E D8 29 00 00'])

    def test_ape_adl_block_order_checked(self):
        out, _ = self.run_core('<1B,00,10,21,0A,00,00,16,9F,02,00,1E,00,00,00,04',
                               '<1B,00,10,21,0E,00,00,16,A0,03,00,02,00,00,00,02,AA,BB',  # block 2 first: skipped
                               '<1B,00,10,21,0E,00,00,16,A1,03,00,01,00,00,00,05,AA,BB',  # length does not match
                               '<1B,00,10,21,06,00,00,16,D8,09,00,00')                   # incomplete: READY fails
        self.assertEqual([ln.split()[13] for ln in out[1:3]], ['07', '0E'])
        self.assertEqual(out[3], 'LINK 00 10 00 21 06 00 16 8E D8 29 01 00')

    def _msg_file(self, data):
        fd, path = tempfile.mkstemp(prefix='linkmsg-')
        with os.fdopen(fd, 'wb') as f:
            f.write(data)
        self.addCleanup(os.unlink, path)
        return '<<' + path

    def test_ape_adl_64k_block_from_the_link(self):
        # bug (2026-11-25): the link took messages of at most MODEM_MAX_MSG (2048) bytes, a flasher's 0x21 DATA blocks
        # run to 65014 (RM-320 phase-2 capture): they were dropped and the PC-port stream went out of step. The link
        # now takes MODEM_LINK_MAX (65535); the guest FIFO keeps its 2048 (its vmstate is unchanged)
        n = 65000
        blk = bytes([0x1B, 0x00, 0x10, 0x21, 0, 0, 0x00, 0x16, 0xA0, 0x03, 0x00, 0x01]) + struct.pack('>I', n) \
            + bytes(i & 0xff for i in range(n))
        blk = blk[:4] + struct.pack('<H', len(blk) - 6) + blk[6:]
        out, _ = self.run_core('<1B,00,10,21,0A,00,00,16,9F,02,00,1E,00,00,FD,E8',      # init: 65000 bytes in all
                               self._msg_file(blk),
                               '<1B,00,10,21,06,00,00,16,D8,09,00,00')                   # READY_FOR_REBOOT
        self.assertEqual(out[1:], ['LINK 00 10 00 21 0A 00 16 8E A0 23 00 01 00 00 00 00',
                                   'LINK 00 10 00 21 06 00 16 8E D8 29 00 00'])

    def test_link_message_over_the_cap_dropped(self):
        big = bytes([0x1B, 0x00, 0x10, 0x21, 0xFA, 0xFF, 0x00, 0x16, 0xA0, 0x03]) + bytes(65536 - 10)
        out, _ = self.run_core(self._msg_file(big))
        self.assertEqual(out, [])

    def test_ape_adl_reboot_to_flash_mode(self):
        # REBOOT 21/04 00: the modem is warm-reset (link control FE 01), the board stops Symbian (power 3), and from
        # then on the guest's requests no longer reach the modem
        out, err = self.run_core('<1B,00,10,21,06,00,00,16,D9,04,00,00', '15,02')
        self.assertEqual(out, ['APE N REBOOT 00: flash mode', 'LINK FE 01', 'POWER 3'])
        self.assertIn('REBOOT to flash mode', err)

    # the application side's update server in flash mode (docs/research/n95-cmt-pc-port.md "Step 6"): after REBOOT
    # 21/04 00 the PC's 0x21 frames are answered as the RM-320 capture does, erases and data go to the host's model
    # of the application flash ("APE E/W/N" lines here)
    APE_RKH = 'ba8710a7e1cd5a2909b9a875db27aa24'
    PAPUB = '9c5ea53a1f6dbd7df955715e780159991b4b6ea4'
    TO_FLASH = '<1B,00,10,21,06,00,00,16,D9,04,00,00'

    def run_ape(self, *msgs, keys=True):
        cfg = 'harness.link=1' + (f';ape.rkh={self.APE_RKH};ape.papub={self.PAPUB}' if keys else '')
        r = subprocess.run([self.exe, cfg, '-', '-1', self.TO_FLASH] + list(msgs), capture_output=True, text=True,
                           check=True)
        out = r.stdout.splitlines()
        self.assertEqual(out[:3], ['APE N REBOOT 00: flash mode', 'LINK FE 01', 'POWER 3'])
        return out[3:], r.stderr

    @staticmethod
    def frame(tid, mid, data=b''):
        n = 10 + len(data)
        return '<' + ','.join('%02X' % b for b in bytes([0x1b, 0x00, 0x10, 0x21, (n - 6) & 0xff, (n - 6) >> 8, 0x00,
                                                         0x16, tid, mid]) + data)

    def test_ape_update_server_answers_as_the_phone(self):
        out, _ = self.run_ape(self.frame(0xdc, 0x80), self.frame(0xe3, 0x84, bytes([2, 0, 1, 3])),
                              self.frame(0xe4, 0x86, bytes(8)), self.frame(0xe5, 0x10, bytes(94)),
                              self.frame(0xe6, 0x01, bytes(2)), self.frame(0xe8, 0x08, bytes(2)))
        link = [ln for ln in out if ln.startswith('LINK')]
        hexs = [''.join(ln.split()[1:]).lower() for ln in link]
        self.assertEqual(hexs[0], '001000210a001600dc81000200000000')
        self.assertEqual(hexs[1], '0010002132001600e385000213140110' + self.APE_RKH + '13180314' + self.PAPUB)
        self.assertEqual(hexs[2:], ['0010002106001600e4870000', '0010002106001600e5300000',
                                    '001000210e001600e62100010108000000020000', '0010002106001600e8280000'])

    def test_ape_84_without_keys_fails_all(self):
        out, _ = self.run_ape(self.frame(0xe3, 0x84, bytes([2, 0, 1, 3])), keys=False)
        self.assertEqual(out, ['LINK 00 10 00 21 06 00 16 00 E3 85 01 00'])

    def test_ape_erase_program_flash_end_reboot(self):
        blk = bytes([1, 0]) + struct.pack('>II', 0x400, 0x2000) + bytes(16)
        data = bytes([0x02, 0x00, 0, 0]) + bytes(range(256)) * 2
        erase = bytes([0, 1, 0x12, 0x0c, 1, 0]) + struct.pack('>II', 0x200, 0xafff)
        out, err = self.run_ape(self.frame(0xbb, 0x42, erase), self.frame(0xc5, 0x4c, blk),
                                self.frame(0xc6, 0x4b, data), self.frame(0xc7, 0x4b, data),
                                self.frame(0xe0, 0x09, bytes(2)), self.frame(0xe2, 0x04, bytes([2, 0])))
        self.assertEqual([ln for ln in out if ln.startswith('APE')],
                         ['APE E 200 ae00', 'APE W 2000 200: 00 01 02 03 04 05 06 07', 'APE W 2200 200: 00 01 02 03 04 05 06 07',
                          'APE N FLASH_END (1 regions, 2 data blocks, 0 refused)', 'APE N REBOOT 02'])
        self.assertEqual([ln.split()[10:12] for ln in out if ln.startswith('LINK')],
                         [['62', '00'], ['6C', '00'], ['6B', '00'], ['6B', '00'], ['29', '00']])
        self.assertEqual(out[-1], 'POWER 4')                          # the phone restarts
        self.assertIn('FLASH_END received', err)

    def test_ape_reboot_without_flash_end_is_logged(self):
        # the owner's RM-320 was bricked by a flash that restarted the phone without FLASH_END: say so
        out, err = self.run_ape(self.frame(0xe2, 0x04, bytes([2, 0])))
        self.assertIn('FLASH_END NOT received', err)
        self.assertEqual(out[-1], 'POWER 4')

    def test_ape_data_beyond_the_region_refused(self):
        blk = bytes([1, 0]) + struct.pack('>II', 0x200, 0x0) + bytes(16)
        big = bytes([0x04, 0x00, 0, 0]) + bytes(0x400)
        out, _ = self.run_ape(self.frame(0xc5, 0x4c, blk), self.frame(0xc6, 0x4b, big),
                              self.frame(0xc7, 0x4b, bytes([0x02, 0, 0, 0]) + bytes(0x200)))
        self.assertIn('APE N DATA of 1024 bytes refused (512 left in the region)', out)
        self.assertEqual([ln.split()[11] for ln in out if ln.startswith('LINK')], ['00', '01', '00'])
        self.assertIn('APE W 0 200: 00 00 00 00 00 00 00 00', out)

    def test_ape_named_region_is_relative_to_its_partition(self):
        # bug (2026-11-26, first whole run): SOS-USER regions (addresses from 0) were written at absolute 0, over
        # the low area; they belong to the first FAT (attribute 1) partition of the table the PC sent in 0x10
        table = bytes([1, 1, 0, 4, 6, 0, 0, 1, 0, 0, 0xff, 0xff, 0xff, 0xff])
        for pid, attr, st, ln in ((3, 2, 0xa40000, 0x3000000), (8, 1, 0x6f40000, 0x8940000)):
            table += bytes([6, 0x14, 0, 0]) + struct.pack('>IIII', pid, attr, st, ln)
        blk = bytes([1, 0]) + struct.pack('>II', 0x200, 0x400) + b'SOS-USER'.ljust(16, b'\0')
        out, _ = self.run_ape(self.frame(0xe5, 0x10, table), self.frame(0xc5, 0x4c, blk),
                              self.frame(0xc6, 0x4b, bytes([0x02, 0, 0, 0]) + bytes(0x200)))
        self.assertIn('APE N PARTITION 8 attribute 1 0x6f40000-0xf880000', out)
        self.assertIn('APE W 6f40400 200: 00 00 00 00 00 00 00 00', out)

    def test_ape_named_region_without_a_partition_refused(self):
        blk = bytes([1, 0]) + struct.pack('>II', 0x200, 0x400) + b'SOS-USER'.ljust(16, b'\0')
        out, _ = self.run_ape(self.frame(0xc5, 0x4c, blk))
        self.assertIn('APE N BLOCK_ADDR SOS-USER 0x400: no partition for it, data refused', out)
        self.assertEqual([ln.split()[11] for ln in out if ln.startswith('LINK')], ['01'])

    def test_ape_fault_injection_refuses_one_block(self):
        cfg = 'harness.link=1;ape.fail_data=2'
        blk = bytes([1, 0]) + struct.pack('>II', 0x600, 0x0) + bytes(16)
        d = self.frame(0xc6, 0x4b, bytes([0x02, 0, 0, 0]) + bytes(0x200))
        r = subprocess.run([self.exe, cfg, '-', '-1', self.TO_FLASH, self.frame(0xc5, 0x4c, blk), d, d, d],
                           capture_output=True, text=True, check=True)
        out = r.stdout.splitlines()
        self.assertIn('APE N DATA block 2 refused (fault injected)', out)
        self.assertEqual([ln.split()[11] for ln in out if ln.startswith('LINK') and ln.split()[10:11] == ['6B']],
                         ['00', '01', '00'])

    def test_ape_new_region_before_the_last_one_complete_noted(self):
        blk = bytes([1, 0]) + struct.pack('>II', 0x400, 0x0) + bytes(16)
        out, _ = self.run_ape(self.frame(0xc5, 0x4c, blk), self.frame(0xc6, 0x4c, blk))
        self.assertIn('APE N BLOCK_ADDR before the last region was complete (1024 bytes missing)', out)

    def test_message_for_a_closed_channel_dropped(self):
        out, err = self.run_core('<00,6C,00,15,08,00,09,00,42,65,01,01,00,00')    # object 9: not open
        self.assertEqual(out, [])
        self.assertIn('no channel', err)

    def run_core_ch(self, *args):
        r = subprocess.run([self.exe, 'harness.link=1;harness.showch=1', '-', '-1'] + list(args), capture_output=True,
                           text=True, check=True)
        return [ln for ln in r.stdout.splitlines() if not ln.startswith('LINK ')], r.stderr

    def test_reply_goes_to_the_object_that_asked_on_a_shared_channel(self):
        # bug (2026-11-22): the N95's audio server and Aamm's resource-0x77 client both open ISC channel 36. A
        # modem reply names only the channel number, and the core gave it to the object opened last, so the real
        # modem's 77/09 "route done" reached the audio server's object (no 0x77 handler there), the key tone never
        # finished, the key sound server blocked and Idle was killed (ViewSrv 11). Now it goes to the object that
        # sent a request to that resource last
        out, _ = self.run_core_ch('@1,24', '0B,00', '@2,24', '77,01,00,02', '@3,24',
                                  '<1B,6C,00,77,06,00,24,3B,00,09,00,00',
                                  '<1B,6C,00,0B,06,00,24,3A,00,01,04,00')
        self.assertEqual(out, ['h2 77 09 00 00 00', 'h1 0B 01 00 04 00'])

    def test_reply_to_the_last_asker_of_the_resource(self):
        # two objects asked the same resource: the later request's object gets the reply
        out, _ = self.run_core_ch('@1,24', '0B,00', '@2,24', '0B,00', '<1B,6C,00,0B,06,00,24,3A,00,01,04,00')
        self.assertEqual(out, ['h2 0B 01 00 04 00'])

    def test_reply_nobody_asked_goes_to_the_object_opened_last(self):
        out, _ = self.run_core_ch('@1,24', '@2,24', '<1B,6C,00,0B,06,00,24,3A,00,01,04,00')
        self.assertEqual(out, ['h2 0B 01 00 04 00'])

    def test_indication_reaches_every_subscribed_object_on_a_shared_channel(self):
        # subscriptions of every object count (not only the object opened last on a number)
        out, _ = self.run_core_ch('@1,24', 'S,1C,37', '@2,24', 'S,15,C0',
                                  '<1B,6C,00,1C,06,00,00,3A,00,37,00,00', '<1B,6C,00,15,06,00,00,00,00,C0,01,03')
        self.assertEqual(out, ['h1 1C 37 00 00 00', 'h2 15 C0 00 01 03'])

class HostModemState(unittest.TestCase):
    """H-modemstate (2026-12-01, docs/hostbridge/modemstate.md): the host's SIM/radio (hostbridge `modemstate` service ->
    the modemstate file -> hook radio_state) drives the start-up answers SAServer reads on channel 35 (UICC 8C 03/05/0B,
    MTC 15 02/16) and the TSY's PIN check (8C 09), with the 808's table. Flows verified on the 808 in QEMU."""

    DEV = 'nokia-808-rm807'
    PIN_REQ = '8C,09,11,01,00,00,00,01,08,0C,00,02,04,%s,00,00,00'     # as the 808's TSY sends it [V log]

    @classmethod
    def setUpClass(cls):
        import isi
        import device as devmodel
        cls.tmp = tempfile.mkdtemp()
        cls.exe = os.path.join(cls.tmp, 'core')
        core = os.path.join(ROOT, 'src/qemu-syborg/hw/arm')
        subprocess.run(['gcc', '-std=gnu11', '-O1', '-Wall', '-Wno-unused-function', '-DSYBMODEM_HOSTED',
                        '-I', core, '-I', os.path.join(ROOT, 'src/hosted/include/board'), '-o', cls.exe, HARNESS,
                        os.path.join(core, 'syborg_ccpu.c')], check=True)
        cls.tab = os.path.join(cls.tmp, '808.tab')
        with open(cls.tab, 'w') as f:
            f.write(isi.table_text(devmodel.load(cls.DEV)))

    def run_core(self, *args, config='harness.inds=1'):
        return subprocess.run([self.exe, config, self.tab, '-1'] + list(args), capture_output=True, text=True,
                              check=True).stdout.splitlines()

    def frames(self, *args, **kw):
        return [[int(x, 16) for x in ln.split()] for ln in self.run_core(*args, **kw) if not ln.startswith('RADIO')]

    @staticmethod
    def pin(code):
        return HostModemState.PIN_REQ % ','.join('%02X' % ord(c) for c in code)

    def card(self, f):
        """the card status of the 8C 04 answer in frames f"""
        return [x[-1] for x in f if x[:2] == [0x8C, 0x04]]

    def test_no_file_keeps_board_config(self):
        self.assertEqual(self.card(self.frames('8C,03,C5,00')), [0x23], 'no host state, no [sim]: no card (table)')
        self.assertEqual(self.card(self.frames('8C,03,C5,00', config='harness.inds=1;sim.present=1')), [0x21])

    def test_host_absent_overrides_config_sim(self):
        f = self.frames('R=sim=absent', '8C,03,C5,00', '53,00,00', config='harness.inds=1;sim.present=1')
        self.assertEqual(self.card(f), [0x23])
        self.assertFalse([x for x in f if x[0] == 0x53], '53 00 unanswered without a card (as before)')

    def test_host_present_without_config_sim(self):
        f = self.frames('R=sim=present', 'S,8C,05', '8C,03,C5,00', '53,00,00')
        self.assertEqual(self.card(f), [0x21])
        self.assertIn([0x8C, 0x05, 0x00, 0xC4, 0, 0, 0, 2, 0], f, 'CARD_IND C4 to the subscriber')
        self.assertIn([0x53, 0x01, 0x42, 0x00, 0x00], f, 'security state 53 01 {00}')

    def test_pin_at_boot(self):
        f = self.frames('R=sim=pin;pin=2468', '8C,03,C5,00', '8C,09,17,00', self.pin('1111'), self.pin('2468'),
                        'S,8C,0B', '8C,09,17,00')
        self.assertIn([0x8C, 0x0B, 0x00, 0x81, 0x01, 0x00, 0x40, 0, 0], f, 'PIN_IND 81 required after the card status')
        info = [x for x in f if x[:4] == [0x8C, 0x0A, 0x42, 0x17]]
        self.assertEqual([x[13:16] for x in info], [[0x40, 3, 10], [0x40, 3, 10]], 'PIN1 enabled, tries back to 3')
        v = [x for x in f if x[:4] == [0x8C, 0x0A, 0x42, 0x11]]
        self.assertEqual(v[0][4], 0x01, 'wrong PIN fails')
        self.assertEqual(v[0][-2:], [0x63, 0xC2], 'SW 63 C2: two tries left (the 808 shows "Code error")')
        self.assertEqual(v[1][4], 0x00, 'right PIN')
        self.assertIn([0x8C, 0x0B, 0x00, 0x84, 0x01, 0x00, 0x40, 0, 0], f, 'PIN_IND 84 verified (SAServer then asks 53 00)')

    def test_pin_blocked_then_puk(self):
        f = self.frames('R=sim=pin', '8C,03,C5,00', self.pin('0000'), self.pin('0000'), self.pin('0000'), '8C,09,17,00',
                        self.pin('1234'),
                        '8C,09,12,01,00,00,00,02,0A,0C,01,08,31,32,33,34,35,36,37,38,08,0C,01,01,04,39,39,39,39,00,00,00')
        v = [x for x in f if x[:4] == [0x8C, 0x0A, 0x42, 0x11]]
        self.assertEqual([x[-2:] for x in v], [[0x63, 0xC2], [0x63, 0xC1], [0x69, 0x83], [0x69, 0x83]],
                         'the third wrong PIN blocks; the right PIN no longer helps')
        self.assertIn([0x8C, 0x0B, 0x00, 0x82, 0x01, 0x00, 0x40, 0, 0], f, 'PIN_IND 82 blocked (the phone asks the PUK)')
        info = [x for x in f if x[:4] == [0x8C, 0x0A, 0x42, 0x17]]
        self.assertEqual(info[0][14], 0, "PIN_INFO: 0 tries")
        u = [x for x in f if x[:4] == [0x8C, 0x0A, 0x42, 0x12]]
        self.assertEqual(u[0][4], 0x00, 'default PUK 12345678 unblocks')

    def test_puk_state_at_boot(self):
        f = self.frames('R=sim=puk', '8C,03,C5,00')
        self.assertIn([0x8C, 0x0B, 0x00, 0x82, 0x01, 0x00, 0x40, 0, 0], f)

    def test_runtime_removal_and_insertion(self):
        f = self.frames('R=sim=present', 'S,8C,05', '8C,03,C5,00', 'R=sim=absent', 'R=sim=absent', 'R=sim=present')
        inds = [x[3] for x in f if x[:2] == [0x8C, 0x05]]
        self.assertEqual(inds, [0xC4, 0xC8, 0xC4], 'ready (start-up), removed (once), ready again')

    def test_change_before_card_asked_sends_nothing(self):
        self.assertEqual(self.frames('S,8C,05', 'R=sim=present', 'R=sim=absent'), [],
                         'the phone has not asked for the card yet: its start-up request gets the state')

    def test_host_pin_given_elsewhere(self):
        f = self.frames('R=sim=pin', 'S,8C,0B', '8C,03,C5,00', 'R=sim=present')
        self.assertEqual([x[3] for x in f if x[:2] == [0x8C, 0x0B]], [0x81, 0x84])

    def test_airplane(self):
        out = self.run_core('R=airplane=1', '15,02,00,00', '15,16,00,00', '15,01,01,00', '15,02,00,00', '15,01,0A,00',
                            config='harness.radio=1')
        self.assertEqual(out[0], '15 65 42 0A 0A 00 00', 'host airplane before the phone asked: RF_INACTIVE')
        self.assertEqual(out[1], '15 C0 00 0A 03')
        self.assertEqual(out[2], '15 79 42 00 00', 'RF status off')
        self.assertEqual(out[3:5], ['RADIO airplane 0', '15 64 42 00 00'], 'the phone asks NORMAL: the host hears it')
        self.assertEqual(out[5], '15 65 42 01 01 00 00', "then the phone's own request stands")
        self.assertEqual(out[7], 'RADIO airplane 1')

    def test_radio_line_needs_flag(self):
        """regression (2026-12-01): the harness printed RADIO lines for every MTC_STATE_REQ, and
        test_mtc_rf_status_off_when_rf_inactive could not parse them"""
        self.assertNotIn('RADIO airplane 1', self.run_core('15,01,0A,00', config=''))

    def test_parse(self):
        f = self.frames('R=# comment;sim = pin ;airplane=on;pin=99999999', '15,02,00,00', '8C,09,17,00')
        self.assertEqual(f[0][3:5], [0x0A, 0x0A])
        self.assertEqual(self.frames('R=sim=bogus', '8C,03,C5,00', config='harness.inds=1;sim.present=1')[0][-1], 0x21,
                         'an unknown value is no host state')


if __name__ == '__main__':
    unittest.main()
