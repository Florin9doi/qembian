"""The R380 stand-in GSM side's reply table (src/qemu-ngage/r380-ose-replies.txt), checked without an emulator.

Regressions:
- r380_fresh_closed_flip_blank: on a fresh phone, after the language choice restarted the UI, closing the flip left a
  blank screen. tele's start-up chain stopped at 0x07F0 sub 0x76, then 0x065E sub 7, 0x06B8 sub 5 and 0x06B8 sub 0,
  which had no replies. Each reply must name the reply signal its jreq stub waits for, start with the sub-command
  (the decoders check sig+2) and carry the OK byte the decoder wants at sig+3.
- r380_phonebook_info_unanswered: 0x179B (phone book store info, store type 4) had no reply; erigsm.tsy reads the
  used/total counts from four 16-bit values at sig+8..15 of 0x176F, and sig+3 must be non-0.
- r380_table_too_long: QEMU refused the whole table (no replies at all) when one reply had 210 data bytes. The peer
  holds at most 200 data bytes and 128 entries (p910i_gsm_peer.h).
Run: python3 -m unittest -v tests/r380_ose_replies_test.py
"""
import unittest
from pathlib import Path

TABLE = Path(__file__).resolve().parent.parent / 'src/qemu-ngage/r380-ose-replies.txt'
MAX_DATA, MAX_ENTRIES = 200, 128


def entries():
    out = []
    for n, line in enumerate(TABLE.read_text().splitlines(), 1):
        f = line.split('#')[0].split()
        if f and f[0] in ('reply', 'unasked', 'every'):
            out.append((n, f))
    return out


def replies():
    return {f[1].upper(): (f[2].upper(), [int(b, 16) for b in f[3:]]) for _, f in entries() if f[0] == 'reply'}


class R380Table(unittest.TestCase):
    def test_r380_table_too_long(self):
        e = entries()
        self.assertLessEqual(len(e), MAX_ENTRIES)
        for n, f in e:
            data = f[3:]
            self.assertLessEqual(len(data), MAX_DATA, 'line %d' % n)
            for b in data:
                self.assertRegex(b, r'^[0-9A-Fa-f]{2}$', 'line %d' % n)

    def test_r380_fresh_closed_flip_blank(self):
        r = replies()
        # request/sub: (reply signal, data length, the decoder's OK byte must be non-0, extra byte checks)
        want = {
            '07F0/76': ('1954', 3, {}),
            '065E/07': ('19D2', 3 + 50, {3: 0x1F}),        # record mask 0x1F: every field absent
            '06B8/05': ('19D0', 3 + 6, {}),
            '06B8/00': ('19D0', 9, {6: 0}),                # header byte 4 (sig+8) 0: code 2, the block is not read
        }
        for key, (sig, length, extra) in want.items():
            self.assertIn(key, r)
            rsig, data = r[key]
            self.assertEqual(rsig, sig, key)
            self.assertEqual(len(data), length, key)
            self.assertEqual(data[0], int(key.split('/')[1], 16), key + ': sub-command echo')
            self.assertNotEqual(data[1], 0, key + ': OK byte')
            for i, v in extra.items():
                self.assertEqual(data[i], v, key)

    def test_r380_phonebook_info_unanswered(self):
        rsig, data = replies()['179B']
        self.assertEqual(rsig, '176F')
        self.assertNotEqual(data[1], 0)                    # sig+3: OK
        vals = [data[i] | data[i + 1] << 8 for i in (6, 8, 10, 12)]   # sig+8, +10, +12, +14
        self.assertLessEqual(vals[1], vals[0])             # used <= total (types other than 4)
        self.assertLessEqual(vals[3], vals[2])             # used <= total (type 4)
        self.assertGreater(vals[2], 0)


if __name__ == '__main__':
    unittest.main()
