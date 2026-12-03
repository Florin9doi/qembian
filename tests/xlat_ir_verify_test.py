#!/usr/bin/env python3
"""xi_verify against hand-made IR (outside review 2026-12-02, finding 5): the verifier checked textual definition order
only, so a forward branch that skipped a definition and reached a later use passed. Now a use must be dominated by its
definition, and operand/result widths are checked. src/hosted/xlat/ir/tests/xi_verify_test.c holds the cases; the
lifter's blocks (census, enumeration) are checked by xlat_insn_test.py and xlat_a64_emit_test.py, which verify every
block they lift."""
import os, shutil, subprocess, tempfile, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
IR = os.path.join(ROOT, 'src', 'hosted', 'xlat', 'ir')
CC = shutil.which('cc') or shutil.which('gcc')


@unittest.skipUnless(CC, 'needs a C compiler')
class Verify(unittest.TestCase):
    def test_hand_made_blocks(self):
        tmp = tempfile.mkdtemp(prefix='xiv_', dir=os.path.join(ROOT, 'build'))
        try:
            exe = os.path.join(tmp, 'xiv')
            subprocess.run([CC, '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', IR, '-I', os.path.join(IR, '..', 'decode'),
                            '-o', exe, os.path.join(IR, 'tests', 'xi_verify_test.c'), os.path.join(IR, 'xi.c')], check=True)
            p = subprocess.run([exe], capture_output=True, text=True, timeout=60)
        finally:
            shutil.rmtree(tmp, True)
        cases = [ln.split() for ln in p.stdout.splitlines() if ln.startswith('case ')]
        self.assertGreaterEqual(len(cases), 16, p.stdout)
        self.assertEqual([c[1] for c in cases if c[2] != 'ok'], [], p.stdout)
        self.assertIn('regression_branch_skips_definition', {c[1] for c in cases})
        self.assertEqual(p.returncode, 0, p.stdout)


if __name__ == '__main__':
    unittest.main()
