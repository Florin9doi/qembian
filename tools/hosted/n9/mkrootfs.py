#!/usr/bin/env python3
"""Build the N9 GPU user space as a plain directory tree from .deb packages (no apt, no maintainer scripts):
Maemo Leste daedalus (SGX Mesa + TI SGX user libraries for OMAP3) over Devuan daedalus (armhf base).
Resolves Depends (first alternative, version constraints ignored: one suite), downloads into a cache,
unpacks data.tar.* into the output directory, writes out/MANIFEST.

  tools/hosted/n9/mkrootfs.py OUTDIR PACKAGE...     (docs/research/n9-hosted-808.md, GPU user space)
"""
import gzip, io, lzma, os, re, sys, tarfile, urllib.request

ROOT = os.path.dirname(os.path.abspath(__file__)) + "/../../.."
DL = os.path.join(ROOT, "build/n9/dl/leste")
REPOS = [  # first wins for a package name
	("https://maedevu.maemo.org/leste", os.path.join(DL, "daedalus-main.gz")),
	("http://deb.devuan.org/merged", os.path.join(DL, "devuan-daedalus-main.gz")),
]
SKIP = {"debconf", "dpkg", "perl-base", "init-system-helpers", "libc-bin", "base-files", "lsb-base",
	"sysvinit-utils", "debianutils", "usrmerge", "adduser", "passwd", "libpam-runtime", "ucf"}

def parse(path, base):
	pk = {}
	for stanza in gzip.open(path, "rt", errors="replace").read().split("\n\n"):
		f = {}
		key = None
		for line in stanza.splitlines():
			if line[:1] in " \t" and key:
				f[key] += " " + line.strip(); continue
			if ":" in line:
				key, v = line.split(":", 1); f[key] = v.strip()
		if "Package" in f and f.get("Architecture") in ("armhf", "all"):
			f["_base"] = base
			pk.setdefault(f["Package"], f)
			for p in f.get("Provides", "").split(","):
				p = p.strip().split(" ")[0]
				if p: pk.setdefault("virtual:" + p, f)
	return pk

def rootfs_filter(member, dest):
	"""Absolute symlinks (Debian dev packages: libX.so -> /lib/...) point inside the tree being built: make them
	relative, then apply the standard safe 'tar' filter."""
	if member.issym() and member.linkname.startswith("/"):
		here = os.path.dirname("/" + member.name.lstrip("./"))
		member = member.replace(linkname=os.path.relpath(member.linkname, here), deep=False)
	return tarfile.tar_filter(member, dest)

def main():
	out, want = sys.argv[1], sys.argv[2:]
	db = {}
	for base, path in REPOS:
		for k, v in parse(path, base).items():
			db.setdefault(k, v)
	order, seen = [], set()
	def need(name):
		name = re.sub(r":any$", "", name)
		if name in seen or name in SKIP: return
		f = db.get(name) or db.get("virtual:" + name)
		if not f: print(f"mkrootfs: missing {name}", file=sys.stderr); return
		seen.add(name); seen.add(f["Package"])
		for dep in (f.get("Pre-Depends", "") + "," + f.get("Depends", "")).split(","):
			dep = dep.strip()
			if not dep: continue
			alt = dep.split("|")[0].strip().split(" ")[0]
			need(alt)
		order.append(f)
	for w in want: need(w)
	cache = os.path.join(DL, "debs"); os.makedirs(cache, exist_ok=True); os.makedirs(out, exist_ok=True)
	total = 0
	with open(os.path.join(out, "MANIFEST"), "w") as man:
		for f in order:
			fn = os.path.join(cache, os.path.basename(f["Filename"]))
			if not os.path.exists(fn):
				urllib.request.urlretrieve(f["_base"] + "/" + f["Filename"], fn + ".part"); os.rename(fn + ".part", fn)
			data = open(fn, "rb").read()
			assert data[:8] == b"!<arch>\n", fn
			i = 8
			while i < len(data):
				name = data[i:i+16].decode().strip().rstrip("/"); size = int(data[i+48:i+58]); body = data[i+60:i+60+size]
				i += 60 + size + (size & 1)
				if name.startswith("data.tar"):
					raw = lzma.decompress(body) if name.endswith(".xz") else gzip.decompress(body) if name.endswith(".gz") else body
					if name.endswith(".zst"): sys.exit("mkrootfs: zstd data member, unsupported: " + fn)
					with tarfile.open(fileobj=io.BytesIO(raw)) as t:
						t.extractall(out, filter=rootfs_filter)
			total += int(f.get("Installed-Size", "0"))
			man.write(f"{f['Package']} {f['Version']} {f['_base']}\n")
	print(f"mkrootfs: {len(order)} packages, ~{total // 1024} MB installed -> {out}")

if __name__ == "__main__":
	main()
