#!/usr/bin/env python3
"""Guard against treating interposable ARM calls as equivalent local branches."""
import struct
import sys
from pathlib import Path
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools/clang'))
from audit_objects import Elf


def sample(word=0xebfffffe, at=0, target=16, binding=0, visibility=0, relocation=28):
    elf = Elf.__new__(Elf)
    elf.raw = bytes(at) + struct.pack('<I', word)
    section = dict(name='.text', type=1, flags=6, offset=0, size=len(elf.raw))
    elf.sections = [dict(name='', type=0), section]
    symbol = dict(name='callee', value=target, bind=binding, visibility=visibility, section=1)
    elf.relocations = [dict(section=1, offset=at, type=relocation, symbol=symbol)]
    return elf, section


class BranchNormalization(unittest.TestCase):
    def test_local_forward_branch_matches_resolved_encoding(self):
        elf, section = sample()
        code, relocs, resolved = elf.normalized(section)
        self.assertEqual(code, struct.pack('<I', 0xeb000002))  # BL 0x10 from address 0
        self.assertEqual(relocs, [])
        self.assertEqual(resolved, [0])

    def test_local_backward_branch_matches_resolved_encoding(self):
        elf, section = sample(at=4, target=0)
        code, relocs, _ = elf.normalized(section)
        self.assertEqual(code[4:], struct.pack('<I', 0xebfffffd))  # BL 0 from address 4
        self.assertEqual(relocs, [])

    def test_default_visible_global_must_not_be_resolved(self):
        # The linker may use a PLT entry even when the definition is in this object.
        elf, section = sample(binding=1)
        code, relocs, resolved = elf.normalized(section)
        self.assertEqual(code, elf.raw)
        self.assertEqual(relocs, [[0, 28, 'callee', 1, 0]])
        self.assertEqual(resolved, [])

    def test_hidden_global_can_be_resolved(self):
        elf, section = sample(binding=1, visibility=2)
        code, relocs, _ = elf.normalized(section)
        self.assertEqual(code, struct.pack('<I', 0xeb000002))
        self.assertEqual(relocs, [])

    def test_thumb_target_is_not_treated_as_arm(self):
        elf, section = sample(target=17)
        code, relocs, resolved = elf.normalized(section)
        self.assertEqual(code, elf.raw)
        self.assertTrue(relocs)
        self.assertEqual(resolved, [])

    def test_unknown_relocation_is_preserved(self):
        elf, section = sample(relocation=57)
        code, relocs, resolved = elf.normalized(section)
        self.assertEqual(code, elf.raw)
        self.assertEqual(relocs[0][1], 57)
        self.assertEqual(resolved, [])


if __name__ == '__main__':
    unittest.main()
