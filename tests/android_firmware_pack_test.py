#!/usr/bin/env python3
"""android-app M1: the firmware pack (tools/hosted/android/firmware_pack.py): QSPARSE round trips (holes, zero blocks,
unaligned data ranges, empty files), damaged packs refused, the nk_rom.args template. The app's Kotlin reader has its
own test against files written here (android-hosted/app/src/test). Temporary files in build/android-hosted/test-tmp.
  python3 tests/android_firmware_pack_test.py
"""
import json
import os
import shutil
import struct
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'hosted', 'android'))
import firmware_pack as fp  # noqa: E402

TMPROOT = os.path.join(ROOT, 'build', 'android-hosted', 'test-tmp')


class Qsparse(unittest.TestCase):
    def setUp(self):
        os.makedirs(TMPROOT, exist_ok=True)
        self.d = tempfile.mkdtemp(dir=TMPROOT)

    def tearDown(self):
        shutil.rmtree(self.d)

    def p(self, n):
        return os.path.join(self.d, n)

    def roundtrip(self, writer, size):
        with open(self.p('src'), 'wb') as f:
            f.truncate(size)
            writer(f)
        apparent, stored = fp.encode(self.p('src'), self.p('q'))
        self.assertEqual(apparent, size)
        self.assertEqual(fp.decode(self.p('q'), self.p('dst')), size)
        self.assertEqual(open(self.p('src'), 'rb').read(), open(self.p('dst'), 'rb').read())
        return stored

    def test_sparse_file_keeps_only_data(self):
        def w(f):
            f.seek(0); f.write(b'A' * 100)
            f.seek(50 << 20); f.write(b'B' * 70000)
        stored = self.roundtrip(w, 200 << 20)
        self.assertLessEqual(stored, 4 * fp.BLOCK)

    def test_written_zeros_are_dropped(self):
        def w(f):
            f.seek(0); f.write(b'\0' * (1 << 20) + b'x')
        self.assertEqual(self.roundtrip(w, 2 << 20), fp.BLOCK)

    def test_unaligned_ranges_in_one_block(self):
        # two data ranges inside the same 64 KB block (4 KB file system pages): one record, no overlap (bug of the
        # first version: the second range was aligned down and written again, the reader refused the order)
        def w(f):
            f.seek(4096); f.write(b'a' * 10)
            f.seek(40960); f.write(b'b' * 10)
        self.roundtrip(w, 1 << 20)

    def test_data_to_the_end(self):
        def w(f):
            f.seek((3 << 20) - 5); f.write(b'12345')
        self.roundtrip(w, 3 << 20)

    def test_size_not_a_block_multiple(self):
        def w(f):
            f.seek(0); f.write(os.urandom(100001))
        self.roundtrip(w, 100001)

    def test_empty_file(self):
        self.assertEqual(self.roundtrip(lambda f: None, 0), 0)

    def test_all_holes(self):
        self.assertEqual(self.roundtrip(lambda f: None, 1 << 30), 0)

    def bad(self, data):
        open(self.p('q'), 'wb').write(data)
        with self.assertRaises(fp.Bad):
            fp.decode(self.p('q'), self.p('dst'))

    def test_bad_magic(self):
        self.bad(b'NOTSPARS' + struct.pack('<QI', 0, fp.BLOCK) + struct.pack('<QQ', 0, 0))

    def test_truncated(self):
        self.bad(fp.MAGIC + struct.pack('<QI', 100, fp.BLOCK) + struct.pack('<QQ', 0, 50) + b'x' * 10)

    def test_no_end_record(self):
        self.bad(fp.MAGIC + struct.pack('<QI', 100, fp.BLOCK) + struct.pack('<QQ', 0, 1) + b'x')

    def test_record_past_the_end(self):
        self.bad(fp.MAGIC + struct.pack('<QI', 10, fp.BLOCK) + struct.pack('<QQ', 5, 10) + b'x' * 10 +
                 struct.pack('<QQ', 10, 0))

    def test_records_out_of_order(self):
        self.bad(fp.MAGIC + struct.pack('<QI', 100, fp.BLOCK) + struct.pack('<QQ', 50, 1) + b'x' +
                 struct.pack('<QQ', 10, 1) + b'y' + struct.pack('<QQ', 100, 0))

    def test_end_record_wrong_size(self):
        self.bad(fp.MAGIC + struct.pack('<QI', 100, fp.BLOCK) + struct.pack('<QQ', 99, 0))

    def test_trailing_bytes(self):
        self.bad(fp.MAGIC + struct.pack('<QI', 0, fp.BLOCK) + struct.pack('<QQ', 0, 0) + b'z')


class Template(unittest.TestCase):
    ARGS = ('rom /rom/hybrid.img\nbase 80000000\nreplies /rom/gen/isi-replies-hosted.tab\nrofs /rom/hybrid.img.rofs\n'
            'nvmem /seed/nvmemory.img\nnvmem2 /seed/nvmemory2.img\nboardconfig a=/rom/x;b=1')

    def test_paths_become_placeholders(self):
        text, files = fp.template(self.ARGS)
        self.assertIn('rom @ROM@/hybrid.img\n', text)
        self.assertIn('nvmem2 @SEED@/nvmemory2.img\n', text)
        self.assertNotIn(' /rom/', text)
        self.assertEqual([f[2] for f in files], ['hybrid.img', 'gen/isi-replies-hosted.tab', 'hybrid.img.rofs',
                                                  'nvmemory.img', 'nvmemory2.img'])

    def test_values_inside_boardconfig_untouched(self):
        text, files = fp.template(self.ARGS)
        self.assertIn('boardconfig a=/rom/x;b=1', text)

    def test_unpack_writes_args_with_dest_paths(self):
        os.makedirs(TMPROOT, exist_ok=True)
        d = tempfile.mkdtemp(dir=TMPROOT)
        try:
            src = os.path.join(d, 'img')
            open(src, 'wb').write(b'rom bytes')
            pk = os.path.join(d, 'pack')
            os.makedirs(os.path.join(pk, 'rom'))
            fp.encode(src, os.path.join(pk, 'rom', 'hybrid.img.qsp'))
            json.dump({'format': 1, 'rom': 'x', 'args': 'rom @ROM@/hybrid.img\n',
                       'files': [{'name': 'rom/hybrid.img', 'size': 9, 'pack': 'rom/hybrid.img.qsp'}]},
                      open(os.path.join(pk, 'manifest.json'), 'w'))
            dest = os.path.join(d, 'dest')
            fp.unpack(pk, dest)
            self.assertEqual(open(os.path.join(dest, 'nk_rom.args')).read(), 'rom %s/rom/hybrid.img\n' % dest)
            self.assertEqual(open(os.path.join(dest, 'rom', 'hybrid.img'), 'rb').read(), b'rom bytes')
        finally:
            shutil.rmtree(d)


class Keys(unittest.TestCase):
    """manifest "keys" for the app's key strip and menu (S23 2026-12-02: no way to press Lock to unlock the 808)"""
    def test_scancode_forms(self):
        km = {'keys': [{'key': 'menu', 'scancode': '0xb4', 'group': 'front', 'col': 1, 'label': 'Menu'},
                       {'key': 'five', 'scancode': "'5'"},
                       {'key': 'ok', 'scancode': 'EStdKeyDevice3', 'group': 'front', 'style': 'ok'}]}
        k = fp.keys_from_keymap(km, {'EStdKeyDevice3': 0xa7})
        self.assertEqual([x['scan'] for x in k], [0xb4, ord('5'), 0xa7])
        self.assertEqual(k[1]['label'], 'five')         # no label: the key's name
        self.assertEqual((k[1]['group'], k[1]['col']), ('', 0))
        self.assertEqual(k[2]['style'], 'ok')
        self.assertEqual(fp.keys_from_keymap({}, {}), [])

    def test_808_has_lock_and_front_keys(self):
        try:
            k = fp.keys_list('nokia-808-rm807')
        except Exception as e:
            self.skipTest('no device model here (%s)' % e)
        by = {x['key']: x for x in k}
        self.assertEqual(by['lock']['scan'], 0xb3)
        self.assertEqual(sorted(x['key'] for x in k if x['group'] == 'front'), ['call', 'end', 'menu'])




class GlSettings(unittest.TestCase):
    """the GL server's settings in the pack (manifest "gl"; the app writes gl.args / gl.screen at import)"""
    QA = ['syborg-fb.width=360', 'syborg-fb.height=640', 'syborg-gl.identity=/x/gen/gl-identity.txt',
          'syborg-gl.gpu-memory-mb=128', 'syborg-gl.egl-configs=/m/egl-configs.txt', 'syborg-gl.msaa=4',
          'syborg-gl.compose=host', '-M', 'syborg']

    def test_from_profile(self):
        files, args, screen = fp.gl_from_qemu_args(self.QA)
        self.assertEqual(files, [('gl/gl-identity.txt', '/x/gen/gl-identity.txt'), ('gl/egl-configs.txt', '/m/egl-configs.txt')])
        self.assertEqual(args, ['--identity', '@FW@/gl/gl-identity.txt', '--egl-configs', '@FW@/gl/egl-configs.txt',
                                '--gpu-memory-mb', '128', '--msaa', '4'])
        self.assertEqual(screen, '360x640')

    def test_no_gl_device(self):
        self.assertEqual(fp.gl_from_qemu_args(['syborg-fb.width=240', 'syborg-fb.height=320']), ([], [], ''))

    def test_unpack_writes_gl_args(self):
        # 2026-12-02: this class sat after unittest.main() and never ran; unpack failed on a missing dest
        d = tempfile.mkdtemp(dir=os.path.join(ROOT, 'build'))
        try:
            pk, dest = os.path.join(d, 'pack'), os.path.join(d, 'out')
            os.makedirs(pk)
            json.dump({'format': fp.FORMAT, 'rom': 'r', 'args': 'x @ROM@/a\n', 'files': [],
                       'gl': {'args': ['--identity', '@FW@/gl/i.txt', '--msaa', '4'], 'screen': '360x640'},
                       'keys': [{'key': 'lock', 'scan': 0xb3}]},
                      open(os.path.join(pk, 'manifest.json'), 'w'))
            fp.unpack(pk, dest)
            self.assertEqual(open(os.path.join(dest, 'gl.args')).read().split('\n')[:4],
                             ['--identity', dest + '/gl/i.txt', '--msaa', '4'])
            self.assertEqual(json.load(open(os.path.join(dest, 'keys.json'))), [{'key': 'lock', 'scan': 0xb3}])
        finally:
            shutil.rmtree(d)


class Prune(unittest.TestCase):
    def test_other_variant_files_removed(self):
        # 2026-12-02: the default pack's hybrid.img files stayed next to the camera-hostbridge pack and went into the APK
        d = tempfile.mkdtemp(dir=os.path.join(ROOT, 'build'))
        try:
            for rel in ('rom/hybrid.img.qsp', 'rom/hybrid-camera-hostbridge.img.qsp', 'seed/nv.img.qsp', 'manifest.json'):
                os.makedirs(os.path.dirname(os.path.join(d, rel)), exist_ok=True)
                open(os.path.join(d, rel), 'w').write('x')
            fp.prune(d, {'files': [{'pack': 'rom/hybrid-camera-hostbridge.img.qsp'}, {'pack': 'seed/nv.img.qsp'}]})
            self.assertFalse(os.path.exists(os.path.join(d, 'rom/hybrid.img.qsp')))
            for rel in ('rom/hybrid-camera-hostbridge.img.qsp', 'seed/nv.img.qsp', 'manifest.json'):
                self.assertTrue(os.path.exists(os.path.join(d, rel)), rel)
        finally:
            shutil.rmtree(d)


if __name__ == '__main__':
    unittest.main()
