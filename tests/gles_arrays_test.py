#!/usr/bin/env python3
"""Builds and runs tests/gles_arrays_test.c: src/khr/gles_arrays.c (OpenGL ES 2 draws that do not wait, the
guest's array state) against a recording transport on the PC."""
import os, subprocess, tempfile, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


class GlesArrays(unittest.TestCase):
    def test_commands(self):
        d = tempfile.mkdtemp()
        gen = os.path.join(d, 'gen')
        os.makedirs(gen)
        sdk = os.environ.get('S3SDK', os.path.expanduser('~/work/Nokia_Symbian3_SDK_v1.0/epoc32'))
        subprocess.run(['python3', '-I', os.path.join(ROOT, 'tools/gen-gles.py'), os.path.join(sdk, 'include'),
                        gen, gen], check=True, capture_output=True)
        exe = os.path.join(d, 't')
        r = subprocess.run(['cc', '-O1', '-g', '-DKHR_TEST_TPIDR', '-Wno-int-to-pointer-cast', '-Wno-pointer-to-int-cast', '-I', gen,
                            '-I', os.path.join(ROOT, 'src/khr'), '-o', exe,
                            os.path.join(ROOT, 'tests/gles_arrays_test.c'), os.path.join(ROOT, 'src/khr/gles_arrays.c'), os.path.join(ROOT, 'src/khr/gles_query.c'),
                            os.path.join(ROOT, 'src/khr/gles.c')], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        r = subprocess.run([exe], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('ok', r.stdout)


if __name__ == '__main__':
    unittest.main()
