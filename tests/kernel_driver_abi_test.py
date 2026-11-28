#!/usr/bin/env python3
"""Kernel driver ABI chosen by the device's personality (2026-11-26).

Bug: personalities/sym92/patches/0008 gave every kernel we build the Symbian 9.2 driver-facing class layout (DObject 6
virtual slots, DLogicalChannel::SendMsg after HandleMsg) plus a shim keyed on "driver loaded from outside the XIP core".
Symbian^3 / Belle kernels (N8, E6, 808, 701: tools/personality/kabi.py against their own ekern) have the EPL layout
(DObject 8 slots). RomPatcher+'s patcherS3.ldd on the 701 / N8 Delight called our kernel through shifted slots and the
whole phone hung (FAULT: Exception 0x10000000 at driver load).

Now: personalities/<p>/kabi.toml driver_abi -> tools/device.py writes baseport/<bp>/kabi.mmh (__KERNEL_ABI_92__ or
__KERNEL_ABI_SYMBIAN3__) -> variant.mmh (baseport patch 0030) -> kernel.h picks the layout (kernelhwsrv patch 0028).
Every kernel-side binary of our kernel image that depends on the layout is built per variant (patch 0031), so one
baseport = one ABI. Traps met on the way, each pinned below: drivers compile against the *exported* kernel.h
(epoc32/include/platform/kernel), not the source tree's; ELOCD / EXSTART built once into the shared release dir kept
the old layout (EXSTART calls DProcess virtuals).
  python3 tests/kernel_driver_abi_test.py"""
import json
import os
import re
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import device  # noqa: E402

EPOC = ROOT / 'build/epocroot'
KHW = EPOC / 'sf/os/kernelhwsrv'
BASEPORT = EPOC / 'sf/adapt/qemu/baseport'
PATCH = ROOT / 'patches/kernelhwsrv/platform/0028-kernel-driver-abi-by-personality.patch'
# kernel-side binaries of our kernel image that stay shared, with the reason they cannot depend on the layout
SHARED_OK = {'KDEBUG.DLL': 'calls only DObject::Close (slot 2 in both layouts); reads fields, which the layout does not move'}


class Personalities(unittest.TestCase):
    def test_every_device_personality_declares_its_driver_abi(self):
        for d in device.device_ids():
            pr = device.load(d)
            if get_pers(pr):
                self.assertIn(device.driver_abi(pr), device.DRIVER_ABIS, d)

    def test_symbian3_line_is_epl_layout(self):
        """Measured on the phones' own kernels: Symbian^3, Belle, Belle FP2 = EPL layout; 9.x = 9.2 layout."""
        for p, abi in (('symbian3', 'symbian3'), ('sym101', 'symbian3'), ('sym102', 'symbian3'),
                       ('sym92', '9.2'), ('sym94', '9.2')):
            with open(ROOT / 'personalities' / p / 'kabi.toml', 'rb') as f:
                self.assertEqual(tomllib.load(f)['driver_abi'], abi, p)

    def test_one_abi_per_baseport(self):
        """Devices sharing a baseport share its kernel build: they must agree (device.py refuses otherwise)."""
        bps = {device.get(device.load(d), 'kernel.baseport', 'syborg') for d in device.device_ids()}
        got = {bp: device.baseport_driver_abi(bp) for bp in bps}
        self.assertEqual(got.get('syborgfx'), 'symbian3')
        self.assertEqual(got.get('syborg'), '9.2')

    def test_conflict_refused(self):
        orig = device.driver_abi
        try:
            device.driver_abi = lambda pr: 'symbian3' if pr['_id'].startswith('nokia-n95') else orig(pr)
            with self.assertRaises(device.DeviceError):
                device.baseport_driver_abi('syborg')
        finally:
            device.driver_abi = orig


def get_pers(pr):
    return device.get(pr, 'platform.personality')


class KernelSource(unittest.TestCase):
    def test_patch_keys_layout_and_shim_on_the_macro(self):
        p = PATCH.read_text()
        self.assertIn('+#ifdef __KERNEL_ABI_92__', p)
        self.assertIn('+ \tIMPORT_C virtual TInt SendMsg(TMessageBase* aMsg);\t// the EPL (Symbian^3) slot, before HandleMsg', p)
        self.assertIn('IMPORT_C virtual TInt RequestUserHandle(DThread* aThread, TOwnerType aType, TUint aAttr);', p)
        dev = KHW / 'kernel/eka/kernel/device.cpp'
        if dev.exists():           # every use of the shim sits inside a 9.2-only block
            s = dev.read_text()
            for m in re.finditer(r'Is92Driver', s):
                before = s[:m.start()]
                self.assertGreater(before.rfind('#ifdef __KERNEL_ABI_92__'), before.rfind('#endif'), m.start())

    def test_patched_tree_and_export_agree(self):
        """Drivers compile against the exported header; a stale export rebuilt ELOCD with the old layout."""
        src, exp = KHW / 'kernel/eka/include/kernel/kernel.h', EPOC / 'epoc32/include/platform/kernel/kernel.h'
        if not src.exists():
            self.skipTest('no composed epocroot')
        self.assertIn('__KERNEL_ABI_SYMBIAN3__', src.read_text())
        self.assertEqual(src.read_bytes(), exp.read_bytes())

    def test_kabi_mmh_matches_the_baseport(self):
        for bp in ('syborg', 'syborgfx', 'syborgmv', 'syborg6k'):
            f = BASEPORT / bp / 'kabi.mmh'
            if not f.exists():
                continue
            want = device.DRIVER_ABIS[device.baseport_driver_abi(bp)]
            self.assertIn(want, f.read_text(), bp)
            self.assertIn('#include "kabi.mmh"', (BASEPORT / bp / 'variant.mmh').read_text(), bp)


class KernelImage(unittest.TestCase):
    def test_every_kernel_side_binary_is_per_variant(self):
        """kernel.iby: primary/variant/extension/device entries come from the variant's build (_##VARIANT##_)."""
        for bp in ('syborg', 'syborgfx', 'syborgmv', 'syborg6k'):
            iby = BASEPORT / bp / 'rom/kernel.iby'
            if not iby.exists():
                self.skipTest('no composed epocroot')
            for ln in iby.read_text(errors='replace').splitlines():
                m = re.match(r'^\s*(primary|variant|extension|device)\[VARID\]\s*=\s*(\S+)', ln)
                if not m:
                    continue
                name = m.group(2).split('\\')[-1]
                if name.upper() in SHARED_OK:
                    continue
                self.assertIn('_##VARIANT##_', m.group(2), '%s: %s' % (bp, ln.strip()))

    def test_rm_debug_per_variant(self):
        iby = KHW / 'kernel/eka/rombuild/rm_debug_svr.iby'
        if not iby.exists():
            self.skipTest('no composed epocroot')
        self.assertIn('_##VARIANT##_rm_debug.ldd', iby.read_text(errors='replace'))

    def test_variant_twins_in_patch(self):
        p = PATCH.read_text()
        for mmp in ('elocd_variant.mmp', 'ecomm_variant.mmp', 'pipe_variant.mmp', 'soundsc_variant.mmp',
                    'rm_debug_kerneldriver_variant.mmp', 'exstart_variant.mmp'):
            self.assertIn(mmp, p)

    def test_701_kernel_matches_the_phones_own(self):
        """The composed 701 kernel's driver base classes equal the 701 firmware ekern's, slot by slot."""
        try:
            d = device.paths(device.load('nokia-701-rm774-delight'))['dir']
        except device.DeviceError:
            self.skipTest('no 701 profile')
        if not os.path.exists(os.path.join(d, 'hybrid.img')):
            self.skipTest('701 not built')
        with tempfile.NamedTemporaryFile(suffix='.json') as f:
            r = subprocess.run([sys.executable, str(ROOT / 'tools/personality/kabi.py'), '--json', f.name],
                               capture_output=True, text=True, env=dict(os.environ, SYBORG_DEVICE='nokia-701-rm774-delight'))
            self.assertEqual(r.returncode, 0, r.stderr)
            t = json.load(open(f.name))
        for cls in ('DObject', 'DLogicalDevice', 'DPhysicalDevice', 'DLogicalChannelBase', 'DLogicalChannel'):
            self.assertEqual(t[cls]['n95'], t[cls]['ours'], cls)


if __name__ == '__main__':
    unittest.main()
