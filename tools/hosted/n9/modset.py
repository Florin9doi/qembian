#!/usr/bin/env python3
"""List the .ko files (dependencies first) needed to load the given modules from a kernel build dir, reading each
module's .modinfo 'depends=' (no modinfo/depmod on the PC). Usage: modset.py KBUILD NAME... -> one path per line."""
import os, sys
kb, names = sys.argv[1], sys.argv[2:]
index = {}
for d, _, fs in os.walk(kb):
	for f in fs:
		if f.endswith(".ko"): index[f[:-3].replace("-", "_")] = os.path.join(d, f)
def deps(path):
	data = open(path, "rb").read()
	for chunk in data.split(b"\0"):
		if chunk.startswith(b"depends="):
			return [x.replace("-", "_") for x in chunk[8:].decode().split(",") if x]
	return []
order, seen = [], set()
def visit(n):
	n = n.replace("-", "_")
	if n in seen: return
	seen.add(n)
	if n not in index: sys.exit(f"modset: no module {n} in {kb}")
	for d in deps(index[n]): visit(d)
	order.append(index[n])
for n in names: visit(n)
print("\n".join(order))
