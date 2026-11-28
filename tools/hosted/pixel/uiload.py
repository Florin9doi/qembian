#!/usr/bin/env python3
"""A repeatable UI workload for the hosted phone on the Pixel 3a (KMS mode), run on the phone as root.

Input goes through the board's shared file like the GL server's own (src/hosted/variant/hdisplay.cpp rings):
pointer samples in guest screen fractions (0..1, so the same script fits any guest size and scale) and key scan
codes from the bundle's gl/keys.txt. The GL server counts presents and page flips in the same file (0xC0, 0xC4),
so each step reports the pictures it caused.

    sudo python3 uiload.py [--shm /run/qembian/phone.shm] [--keys DIR/gl/keys.txt] [--rounds 3] [--wake] [--shots DIR]

Steps per round: two home-screen swipes each way, Menu, two list scrolls, back to home (End). --wake first
presses End first. The phone must be unlocked (Power tap) before a run: the script never presses lock.
Prints one line per step: seconds, presents, flips, presents/s. Original work for qembian.
"""
import argparse, mmap, os, shutil, struct, sys, time

KEY_HEAD, KEY_TAIL, KEY_RING = 0x100, 0x104, 0x108
PTR_HEAD, PTR_TAIL, PTR_RING = 0x400, 0x404, 0x408
PRESENTS, FLIPS = 0xC0, 0xC4


class Phone:
    def __init__(self, shm, keys):
        f = open(shm, 'r+b')
        self.mm = mmap.mmap(f.fileno(), 4 << 20)
        self.keys = {}
        for line in open(keys):
            p = line.split()
            if len(p) >= 2:
                self.keys[p[0]] = int(p[1], 16)

    def word(self, off):
        return struct.unpack_from('<I', self.mm, off)[0]

    def _push(self, head_off, tail_off, ring_off, slots, words):
        for _ in range(200):                 # the board drains every 10 ms: wait for room, never drop
            head, tail = self.word(head_off), self.word(tail_off)
            if (head - tail) & 0xffffffff < slots:
                break
            time.sleep(0.002)
        for i, w in enumerate(words):
            struct.pack_into('<I', self.mm, ring_off + (4 * len(words)) * (head % slots) + 4 * i, w)
        struct.pack_into('<I', self.mm, head_off, (head + 1) & 0xffffffff)

    def ptr(self, fx, fy, down):
        x = max(0, min(32767, int(fx * 32768)))
        y = max(0, min(32767, int(fy * 32768)))
        self._push(PTR_HEAD, PTR_TAIL, PTR_RING, 64, [x | y << 16, 1 if down else 0])

    def key(self, name, hold=0.08):
        code = self.keys[name]
        self._push(KEY_HEAD, KEY_TAIL, KEY_RING, 64, [code & 0xffff | 0x80000000])
        time.sleep(hold)
        self._push(KEY_HEAD, KEY_TAIL, KEY_RING, 64, [code & 0xffff])

    def swipe(self, x0, y0, x1, y1, ms=300, steps=20):
        self.ptr(x0, y0, True)
        for i in range(1, steps + 1):
            time.sleep(ms / 1000.0 / steps)
            self.ptr(x0 + (x1 - x0) * i / steps, y0 + (y1 - y0) * i / steps, True)
        self.ptr(x1, y1, False)

    def tap(self, x, y):
        self.ptr(x, y, True)
        time.sleep(0.06)
        self.ptr(x, y, False)

    def shot(self, out, timeout=3.0):
        """the composed screen (guest resolution) from the GL server into `out` (PPM); False if it did not answer"""
        n = (self.word(0xCC) + 1) & 0xffffffff
        struct.pack_into('<I', self.mm, 0xCC, n)
        t = time.time() + timeout
        while time.time() < t:
            if self.word(0xD0) == n:
                shutil.move('/run/qembian/shot.ppm', out)    # /run and the target may be different filesystems
                return True
            time.sleep(0.02)
        return False

    def counters(self):
        return self.word(PRESENTS), self.word(FLIPS)


SHOTS = [None, 0]


def step(ph, name, fn, settle):
    p0, f0 = ph.counters()
    t0 = time.time()
    fn()
    time.sleep(settle)
    dt = time.time() - t0
    p1, f1 = ph.counters()
    print('%-22s %5.2f s  presents %4d  flips %4d  %5.1f presents/s' % (name, dt, p1 - p0, f1 - f0, (p1 - p0) / dt),
          flush=True)
    if SHOTS[0]:
        SHOTS[1] += 1
        ph.shot(os.path.join(SHOTS[0], 'step-%02d.ppm' % SHOTS[1]))
    return p1 - p0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--shm', default='/run/qembian/phone.shm')
    ap.add_argument('--keys', default='/opt/qembian/current/gl/keys.txt')
    ap.add_argument('--rounds', type=int, default=3)
    ap.add_argument('--wake', action='store_true')
    ap.add_argument('--shots', help='directory: a screenshot after every step (step-NN.ppm)')
    a = ap.parse_args()
    ph = Phone(a.shm, a.keys)
    if a.shots:
        os.makedirs(a.shots, exist_ok=True)
        SHOTS[0] = a.shots
    if a.wake:
        # End only. Bug 2026-11-28: "no picture after a test swipe -> press lock" locked an unlocked (just slow)
        # phone and the rest of the run measured the lock screen. Unlock by hand (Power tap) before a run.
        ph.key('end')
        time.sleep(1)
    for r in range(a.rounds):
        print('round %d' % (r + 1), flush=True)
        step(ph, 'home swipe left', lambda: ph.swipe(0.85, 0.5, 0.15, 0.5), 0.8)
        step(ph, 'home swipe left', lambda: ph.swipe(0.85, 0.5, 0.15, 0.5), 0.8)
        step(ph, 'home swipe right', lambda: ph.swipe(0.15, 0.5, 0.85, 0.5), 0.8)
        step(ph, 'home swipe right', lambda: ph.swipe(0.15, 0.5, 0.85, 0.5), 0.8)
        step(ph, 'menu open', lambda: ph.key('menu'), 1.5)
        step(ph, 'list scroll up', lambda: ph.swipe(0.5, 0.8, 0.5, 0.25, 400), 1.0)
        step(ph, 'list scroll down', lambda: ph.swipe(0.5, 0.25, 0.5, 0.8, 400), 1.0)
        step(ph, 'back home (end)', lambda: ph.key('end'), 1.5)


if __name__ == '__main__':
    sys.exit(main())
