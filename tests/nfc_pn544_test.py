#!/usr/bin/env python3
"""The PN544 model behind the 808's NFC driver stand-in (src/standins/nfcdrv/pn544.h), on the host.

Bug 2026-11-28: the 808 had no NfcDrv.LDD; nfcserver.exe left at start ("CNfcAi::NewL error -1") and Bounce Boing
Battle hung on its "nfc" splash (llcp.dll CLlcpProvider::NewL never returned). The stand-in's chip had to learn,
one boot at a time: LLC reset and HCI answers, frames split over writes, the download mode the HAL boots the chip
into (RESET is not answered: answering it misaligned every later read), write/read-back of the chip's memory,
memory and registers shared between download and HCI, and chip state (session identity, pipes, memory) kept across
driver opens (the HAL reopens the driver; with a forgetful chip it repatched it on every start and looked up the
version registers on pipes it no longer knew). Frames below are from the 808's boot log."""
import os, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = r'''
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include "pn544.h"
static int Quiet = 1;
static void Log(const char* f, ...) { if (Quiet) return; va_list a; va_start(a, f); vfprintf(stderr, f, a); va_end(a); fputc('\n', stderr); }
static Pn544::SChip Mem;
/* stdin: "W hex.." write bytes; "R" print and consume what the chip has; "L line value"; "N" reopen (a new channel,
   same chip); "P addr" peek; "M" mode */
int main(void) {
    Pn544::TChip* c = new Pn544::TChip(Mem, Log);
    char cmd[8];
    while (scanf("%7s", cmd) == 1) {
        if (cmd[0] == 'W') {
            char line[4096]; if (!fgets(line, sizeof line, stdin)) break;
            unsigned char b[2048]; int n = 0; char* p = line;
            while (*p) { while (*p == ' ') p++; if (*p == '\n' || !*p) break; b[n++] = (unsigned char)strtoul(p, &p, 16); }
            c->Write(b, n);
        } else if (cmd[0] == 'R') {
            for (int i = 0; i < c->RxLen(); i++) printf("%02x%s", c->Rx()[i], i + 1 < c->RxLen() ? " " : "");
            printf("\n"); c->Consume(c->RxLen());
        } else if (cmd[0] == 'L') {
            unsigned l, v; scanf("%u %u", &l, &v); c->SetLine(l, v);
        } else if (cmd[0] == 'N') {
            delete c; c = new Pn544::TChip(Mem, Log);
        } else if (cmd[0] == 'P') {
            unsigned a; scanf("%x", &a); printf("%02x\n", c->Peek(a));
        } else if (cmd[0] == 'M') {
            printf("%s\n", c->Mode() == Pn544::TChip::EDownload ? "download" : "llc");
        }
        fflush(stdout);
    }
    return 0;
}
'''


def crc_b(data):
    c = 0xffff
    for b in data:
        b ^= c & 0xff
        b ^= (b << 4) & 0xff
        c = ((c >> 8) ^ (b << 8) ^ (b << 3) ^ (b >> 4)) & 0xffff
    return (~c) & 0xffff


def frame(hdr, payload=b''):
    f = bytes([len(payload) + 3, hdr]) + payload
    c = crc_b(f)
    return f + bytes([c & 0xff, c >> 8])


def hx(b):
    return ' '.join('%02x' % x for x in b)


def iframe(ns, nr, pipe, instr, data=b'', typ=0):
    return frame(0x80 | ns << 3 | nr, bytes([0x80 | pipe, typ << 6 | instr]) + data)


def main():
    d = tempfile.mkdtemp(prefix='pn544-')
    c, exe = os.path.join(d, 't.cpp'), os.path.join(d, 't')
    open(c, 'w').write(SRC)
    r = subprocess.run([os.environ.get('CXX', 'c++'), '-O1', '-Wall', '-I', os.path.join(ROOT, 'src/standins/nfcdrv'),
                        '-o', exe, c], capture_output=True, text=True)
    if r.returncode:
        print(r.stderr)
        print('nfc_pn544_test: FAIL (build)')
        return 1
    ua = frame(0xe6)
    rset = bytes.fromhex('05f90400c3e5')
    on = 'L 1 2'
    # (commands, expected output lines, what)
    cases = [
        ([on, 'W ' + hx(rset), 'R'], ['03 e6 17 a7'], 'RSET -> UA, CRC-B as the HAL computes it (05 f9 04 00 c3 e5)'),
        ([on] + ['W %02x' % b for b in rset] + ['R'], [hx(ua)], 'a frame split into single-byte writes'),
        ([on, 'W ' + hx(rset + iframe(0, 0, 1, 0x03)), 'R'],
         [hx(ua + bytes.fromhex('058181 80a5d5'.replace(' ', '')))], 'RSET + open admin pipe in one write: UA, then '
         'ANY_OK in an I-frame acknowledging the host\'s (05 81 81 80 a5 d5, as logged)'),
        ([on, 'W ' + hx(rset), 'R', 'W ' + hx(iframe(0, 0, 1, 0x10, bytes([0x05, 0x00, 0x05]))), 'R'],
         ['03 e6 17 a7', hx(iframe(0, 1, 1, 0x00, bytes([0x01, 0x05, 0x00, 0x05, 0x02]), 2))],
         'create pipe gate 05: source host 01, gates, new pipe id 02'),
        ([on, 'W ' + hx(bytes.fromhex('05f90400c3e6')), 'R'], [''], 'a bad CRC is dropped, no answer'),
        (['P 9fd0', 'P 9fd1', 'P 9fdf'], ['5a', '96', '5a'], 'the factory chip carries the HAL\'s patch marker at 0x9fd0'),
        # download mode
        ([on, 'L 2 2', 'L 1 1', 'L 1 2', 'M'], ['download'], 'powered on with the download line high: download mode'),
        (['L 2 2', 'L 1 1', 'L 1 2', 'W 01 00 00', 'R'], [''], 'download RESET is not answered'),
        (['L 2 2', 'L 1 1', 'L 1 2', 'W 01 00 00', 'W 0a 00 01 01', 'R'], ['00 00 00'],
         'RESET then ACTIVATE_PATCH: exactly one 3-byte answer'),
        (['L 2 2', 'L 1 1', 'L 1 2', 'W 08 00 09 00 80 79 00 04 00 00 00 6e', 'R', 'W 07 00 05 00 80 79 00 04', 'R'],
         ['00 00 00', '00 00 04 00 00 00 6e'], 'download write, then read back the same bytes (the HAL verifies)'),
        (['L 2 2', 'L 1 1', 'L 1 2', 'W 08 00 07 01 a1 e0 00 02 a5 d0', 'R', 'W 07 00 05 01 a1 e0 00 02', 'R'],
         ['00 00 00', '00 00 02 a5 d0'], 'memory above 64 KB (0x01a1e0) too'),
        (['L 2 2', 'L 1 1', 'L 1 2', 'W 08 00 06 00 9e b3 00 01 02', 'R', 'L 2 1', 'L 1 1', 'L 1 2', 'M',
          'W ' + hx(rset), 'R', 'W ' + hx(iframe(0, 0, 1, 0x10, bytes([0x90, 0x00, 0x90]))), 'R'],
         ['00 00 00', 'llc', '03 e6 17 a7', None], 'back to HCI after the download line drops'),
        (['W ' + hx(iframe(1, 0, 3, 0x3e, bytes([0x00, 0x9e, 0xb3]))), 'R'],
         [hx(iframe(1, 2, 3, 0x00, bytes([0x02]), 2))],
         'HCI register read (system management gate, pipe 03) sees the byte the download wrote'),
        # chip state across driver opens
        (['N', on, 'W ' + hx(rset), 'R', 'W ' + hx(iframe(0, 0, 1, 0x01, bytes([0x01]) + bytes.fromhex('df914e4f4b4e4643'))),
          'R', 'N', on, 'W ' + hx(rset), 'R', 'W ' + hx(iframe(0, 0, 1, 0x02, bytes([0x01]))), 'R'],
         ['03 e6 17 a7', None, '03 e6 17 a7', hx(iframe(0, 1, 1, 0x00, bytes.fromhex('df914e4f4b4e4643'), 2))],
         'the session identity set before a reopen is read back after it'),
        (['N', on, 'W ' + hx(rset), 'R', 'W ' + hx(iframe(0, 0, 3, 0x3e, bytes([0x00, 0x9e, 0xb3]))), 'R'],
         ['03 e6 17 a7', hx(iframe(0, 1, 3, 0x00, bytes([0x02]), 2))],
         'pipes outlive a reopen: pipe 03 is still the system management gate'),
    ]
    p = subprocess.Popen([exe], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    fails = 0
    for cmds, want, what in cases:
        got = []
        for cmd in cmds:
            p.stdin.write(cmd + '\n')
            p.stdin.flush()
            if cmd[0] in 'RPM':
                got.append(p.stdout.readline().rstrip('\n'))
        ok = len(got) == len(want) and all(w is None or g == w for g, w in zip(got, want))
        fails += not ok
        print('  %s %s%s' % ('ok' if ok else 'FAIL', what, '' if ok else ': got %r, want %r' % (got, want)))
    p.stdin.close()
    p.wait()
    print('nfc_pn544_test: %s' % ('FAIL' if fails else 'ok'))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
