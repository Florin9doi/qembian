#!/usr/bin/env python3
"""The GL test harness writes a channel word in one store (tests/glserver_test.py Chan.put).

Bug 2026-12-03 (glserver_diag_modes_test failed 1 run in ~15; a stress loop: 10 of 300 runs): Chan.put used
struct.pack_into, and CPython zero-fills the target bytes before packing the value. The server, in another process,
could read the request sequence word as 0 in that window: it ran the request under sequence 0, then again under the
real number, the second time without the PID the first had consumed ("refused kernel run without PID"). The phone's
client (src/hosted/variant/hgl.cpp St) stores with __atomic_store_n and never had this. Now put stores through a
memoryview cast to 32-bit words (one aligned store).
Check: another process polls a word of the channel file while this one puts 200000 values that are never 0; the
poller must never see 0.

    python3 tests/glserver_harness_store_test.py
"""
import mmap, os, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
import glserver_test as G

POLLER = r'''
import mmap, struct, sys, time
f = open(sys.argv[1], 'r+b'); m = mmap.mmap(f.fileno(), 4096)
off = int(sys.argv[2]); mv = memoryview(m).cast('I')
zeros = reads = 0
print('ready', flush=True)
while mv[1] != 0xdead:
    reads += 1
    if mv[off] == 0:
        zeros += 1
print(zeros, reads, flush=True)
'''


def main():
    d = tempfile.mkdtemp()
    path = os.path.join(d, 'chan')
    open(path, 'wb').truncate(G.BYTES)
    c = G.Chan(path)
    k = 'REQ_SEQ'
    c.put(k, 1)
    p = subprocess.Popen([sys.executable, '-c', POLLER, path, str(G.W[k])], stdout=subprocess.PIPE, text=True)
    p.stdout.readline()
    for i in range(200000):
        c.put(k, (i % 1000) + 1)
    mm = memoryview(c.m).cast('I')
    mm[1] = 0xdead
    zeros, reads = map(int, p.stdout.readline().split())
    p.wait(10)
    ok = zeros == 0 and reads > 1000
    print('  %s a word written 200000 times is never seen as 0 by another process (%d zero reads of %d)' %
          ('ok' if ok else 'FAIL', zeros, reads))
    print('glserver_harness_store_test: %s' % ('PASS' if ok else 'FAILED'))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
