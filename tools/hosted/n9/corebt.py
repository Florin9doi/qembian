#!/usr/bin/env python3
"""Backtrace of the GL server's newest core on the N9 when gdb's unwinder stops in a closed library (PowerVR's):
every word on the crashed thread's stack that points into the GL server's .text, symbolized on the PC with
llvm-symbolizer against build/n9/glserver/glserver (the same binary). Usage: tools/hosted/n9/corebt.py [N words]"""
import os, re, subprocess, sys
here = os.path.dirname(os.path.abspath(__file__)); root = os.path.join(here, '../../..')
exe = os.path.join(root, 'build/n9/glserver/glserver')
n = sys.argv[1] if len(sys.argv) > 1 else '2048'
sh = lambda c, t=120: subprocess.run([sys.executable, here + '/n9sh.py', c, str(t)], capture_output=True, text=True).stdout
out = sh('C=$(ls -t /mnt/q/root/run/core.glserver.* | head -1); chroot /mnt/q/root /usr/bin/gdb -q -batch -ex "info files" '
         '-ex "info registers pc lr" -ex "x/%swx \\$sp" /q/glserver/glserver /run/$(basename $C) 2>/dev/null | '
         'grep -E "is .text$|^pc|^lr|^0x[0-9a-f]+:"' % n)
m = re.search(r'(0x[0-9a-f]+) - (0x[0-9a-f]+) is \.text', out)
if not m: sys.exit('corebt: no .text in:\n' + out[:2000])
lo, hi = int(m.group(1), 16), int(m.group(2), 16)
tv = int(subprocess.run(['readelf', '-SW', exe], capture_output=True, text=True).stdout.split(' .text')[1].split()[1], 16)
bias = lo - tv
for l in out.splitlines():
    if l.startswith(('pc', 'lr')): print(l)
seen = []
for l in out.splitlines():
    if not l.startswith('0x') or ':' not in l: continue
    for w in re.findall(r'0x[0-9a-f]{8}', l.split(':', 1)[1]):
        v = int(w, 16)
        if lo <= v < hi and v not in seen: seen.append(v)
for v in seen[:30]:
    s = subprocess.run(['llvm-symbolizer', '--obj=' + exe, hex(v - bias - 1)], capture_output=True, text=True).stdout.split('\n')
    print('%#x  %s %s' % (v, s[0], s[1] if len(s) > 1 else ''))
