#!/usr/bin/env python3
"""Nokia N9 kernel: the TI composite mux has no latch unless its node names one (bug, 2026-12-03: kzalloc left the
latch at bit 0, so every parent change pulsed bit 0 of the clock-select register and odd mux indices never reached the
hardware: the SGX asked for CORE/2, 195.2 MHz, ran at 96 MHz while Linux reported 195.2 MHz; patch 0006). Checks:
  - patch 0006 is in the stack and sets the latch from ti,latch-bit, else -EINVAL;
  - in the kernel tree (build/n9/linux, skipped when absent) of_ti_composite_mux_clk_setup assigns mux->latch before
    the mux is registered, as the plain mux setup does;
  - a model of ti_clk_mux_set_parent + ti_clk_latch: with latch -EINVAL every index 0..7 reaches the register, with
    the old latch 0 the odd ones lose bit 0 (what was measured: 5 -> 4, 3 -> 2, 7 -> 6, 1 -> 0);
  - the N9 device tree asks for the SGX's CORE/2 parent on the composite sgx_fck (not on sgx_mux_fck, which deferred
    the GPU module for ever).
The phone-side check (real clock against Linux's): tools/hosted/n9/sgxclock.sh check.

    python3 tests/n9_clk_mux_latch_test.py
"""
import os, re, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PATCH = os.path.join(ROOT, 'platform/hosts/nokia-n9/patches/0006-clk-ti-composite-mux-no-latch.patch')
TREE = os.path.join(ROOT, 'build/n9/linux/drivers/clk/ti/mux.c')
DTS = os.path.join(ROOT, 'platform/hosts/nokia-n9/omap3-n9-qembian.dts')
fails = 0


def check(cond, what):
    global fails
    fails += not cond
    print('  %s %s' % ('ok' if cond else 'FAIL', what))


def set_parent(reg, index, latch, mask=7, shift=0):
    """ti_clk_mux_set_parent then ti_clk_latch (drivers/clk/ti/mux.c, clk.c) on a register value"""
    reg = (reg & ~(mask << shift)) | (index << shift)
    if latch >= 0:
        reg |= 1 << latch
        reg &= ~(1 << latch)
    return reg


def setup_body(src):
    m = re.search(r'of_ti_composite_mux_clk_setup\(struct device_node \*node\)\n\{(.*?)\n\}', src, re.S)
    return m.group(1) if m else ''


def main():
    p = open(PATCH).read() if os.path.exists(PATCH) else ''
    check(bool(p), 'patch 0006 in the N9 kernel patch stack')
    check('ti,latch-bit' in p and 'latch = -EINVAL' in p and 'mux->latch = latch' in p,
          'patch 0006: latch from ti,latch-bit, else -EINVAL')
    if os.path.exists(TREE):
        b = setup_body(open(TREE).read())
        k = b.find('mux->latch = latch')
        check(k >= 0 and k < b.find('ti_clk_add_component'),
              'kernel tree: the composite mux setup sets its latch before registering the mux')
    else:
        print('  skip: no kernel tree at build/n9/linux')
    got_old = [set_parent(0, i, 0) for i in range(8)]
    got_new = [set_parent(0, i, -22) for i in range(8)]
    check(got_new == list(range(8)), 'model, no latch: every index reaches the register %s' % got_new)
    check(got_old == [0, 0, 2, 2, 4, 4, 6, 6], 'model, latch bit 0 (the bug): odd indices lose bit 0 %s' % got_old)
    d = open(DTS).read()
    m = re.search(r'&sgx_module\s*\{([^}]*)\}', d)
    check(bool(m) and 'assigned-clocks = <&sgx_fck>' in m.group(1) and '<&core_d2_ck>' in m.group(1),
          'N9 device tree: sgx_fck from core_d2_ck (195.2 MHz)')
    check(bool(m) and 'sgx_mux_fck' not in m.group(1), 'N9 device tree: not on sgx_mux_fck (deferred the module)')
    print('n9_clk_mux_latch_test: %s' % ('PASS' if not fails else '%d FAILED' % fails))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
