#!/usr/bin/env python3
"""tools/n95_installserver.py: the mod is chosen by OS version and checked by hash (synthetic archives,
no firmware or user files needed). Added 2026-11-29 with the 9.3/9.4 mod for the C6-00."""
import hashlib
import io
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'tools'))
import n95_installserver as m


def archive(path, members):
    with zipfile.ZipFile(path, 'w') as z:
        for name, data in members.items():
            z.writestr(name, data)


class ModTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.saved = dict(m.MODS)

    def tearDown(self):
        m.MODS.clear()
        m.MODS.update(self.saved)
        self.tmp.cleanup()

    def fake(self, key, data):
        member, nested, _ = m.MODS[key]
        m.MODS[key] = (member, nested, hashlib.sha256(data).hexdigest())

    def test_versions_share_mods(self):
        self.assertIs(m.MODS['9.1'], m.MODS['9.2'])
        self.assertIs(m.MODS['9.3'], m.MODS['9.4'])

    def test_plain_member_94(self):
        data = b'E32 9.4 mod'
        self.fake('9.4', data)
        a = self.dir / 'h.zip'
        archive(a, {'Sybian Hack/installserver_9.3-9.4/installserver.exe': data,
                    'Sybian Hack/Installserver_s^3/installserver.exe': b'other'})
        exe, err = m.read_mod(a, '9.4')
        self.assertIsNone(err)
        self.assertEqual(exe, data)

    def test_nested_zip_92(self):
        data = b'E32 9.2 mod'
        self.fake('9.2', data)
        inner = io.BytesIO()
        with zipfile.ZipFile(inner, 'w') as z:
            z.writestr('installserver.exe', data)
        a = self.dir / 'h.zip'
        archive(a, {'Sybian Hack/Installserver_9.1-9.2/N95/installserver92.zip': inner.getvalue()})
        exe, err = m.read_mod(a, '9.2')
        self.assertIsNone(err)
        self.assertEqual(exe, data)

    def test_wrong_hash_refused(self):
        a = self.dir / 'h.zip'
        archive(a, {'Sybian Hack/installserver_9.3-9.4/installserver.exe': b'tampered'})
        exe, err = m.read_mod(a, '9.4')
        self.assertIsNone(exe)
        self.assertIn('unexpected hash', err)

    def test_unknown_version_refused(self):
        exe, err = m.read_mod(self.dir / 'none.zip', '8.1')
        self.assertIsNone(exe)
        self.assertIn('no installserver mod', err)

    def test_missing_member_refused(self):
        a = self.dir / 'h.zip'
        archive(a, {'readme.txt': b''})
        exe, err = m.read_mod(a, 'symbian3')
        self.assertIsNone(exe)
        self.assertIn('expected exactly one', err)


if __name__ == '__main__':
    unittest.main()
