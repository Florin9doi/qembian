#!/usr/bin/env python3
"""Builds and runs tests/kms_flipq_test.c: the hosted glserver's page-flip queue (src/hosted/glserver/kms_flipq.h)
against a fake kernel. Regression of 2026-12-02 (N9 "boot dots step back"): a flip slower than 100 ms was taken as
done, the shown buffer drawn into and the next flips dropped EBUSY.

    python3 tests/kms_flipq_test.py
"""
import os, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def main():
    with tempfile.TemporaryDirectory() as d:
        exe = os.path.join(d, 'kms_flipq_test')
        r = subprocess.run(['cc', '-O1', '-g', '-Wall', '-Wno-unused-function', '-o', exe,
                            os.path.join(ROOT, 'tests/kms_flipq_test.c')], capture_output=True, text=True)
        if r.returncode:
            print(r.stdout + r.stderr)
            return 1
        return subprocess.run([exe]).returncode


if __name__ == '__main__':
    sys.exit(main())
