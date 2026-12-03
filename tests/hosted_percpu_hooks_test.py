#!/usr/bin/env python3
"""Shared hosted nanokernel code (src/hosted/nkern/linux/*.cpp) may call per-CPU hooks that live in
nkern/linux/{arm,a64}/lxprobe.cpp. A hook defined for one host CPU only links on that CPU alone.

Regression (2026-12-02, kn_efile_a64_link_hostedexecgrant): lxhost.cpp's FaultHandler called
HostedExecGrant, defined only in arm/lxprobe.cpp (N9 no-exec user data), so every arm64 kernel failed to
link with "undefined reference to HostedExecGrant(unsigned long, hucontext*)"."""
import pathlib
import re
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
NK = ROOT / "src/hosted/nkern/linux"
CPUS = ("arm", "a64")
DEF = re.compile(r"^(?:volatile\s+)?[A-Za-z_][\w:]*\s*\*?\s*\(?\*?((?:Hosted|LxCpu)\w+)\s*[\(;)]", re.M)
EXTERN = re.compile(r"\bextern\s+[^;(]*?\b((?:Hosted|LxCpu)\w+)\s*\(")


def defined(cpu):
    text = "".join(p.read_text(errors="replace") for p in (NK / cpu).glob("*.cpp"))
    return set(DEF.findall(text))


def shared_externs():
    out = {}
    for p in NK.glob("*.cpp"):
        for name in EXTERN.findall(p.read_text(errors="replace")):
            out.setdefault(name, p.name)
    return out


class PerCpuHooks(unittest.TestCase):
    def test_regression_kn_efile_a64_link_hostedexecgrant(self):
        a64 = defined("a64")
        self.assertIn("HostedExecGrant", a64, "a64/lxprobe.cpp must define HostedExecGrant (lxhost.cpp calls it)")

    def test_shared_hooks_defined_for_every_cpu(self):
        defs = {cpu: defined(cpu) for cpu in CPUS}
        every = set().union(*defs.values())
        for name, where in shared_externs().items():
            if name not in every:
                continue			# defined in shared code (not a per-CPU hook)
            for cpu in CPUS:
                self.assertIn(name, defs[cpu], f"{where} calls {name}, which {cpu}/ does not define")


if __name__ == "__main__":
    unittest.main()
