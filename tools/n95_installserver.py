#!/usr/bin/env python3
r"""Install the user's installserver mod (unsigned SIS, any capability) into an offline C: FAT image.

The mod is chosen by the phone's OS version (profile platform.os_version): 9.1/9.2 = SWmail's
installserver92.zip, 9.3/9.4 = installserver_9.3-9.4, Symbian^3 = Installserver_s^3, all from the user's
"Symbian Hack.zip". The loader takes C:\sys\bin\installserver.exe before Z:'s. No ROM rebuild needed.
"""
import argparse
import hashlib
import io
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time
import zipfile

ROOT = Path(__file__).resolve().parent.parent
# os_version -> (member of the archive, nested zip member or None, SHA-256 of the exe)
MODS = {
    '9.2': ('/installserver92.zip', 'installserver.exe',
            '280b68c451c0c9c5c65e84fcaef78a6802f2c59b56fcbe95f00635c1ce807cf0'),
    # imports checked against the C6-00 42.0.004 ROM (every ordinal within the DLL's export count) 2026-11-29
    '9.4': ('/installserver_9.3-9.4/installserver.exe', None,
            '09dfd642176926e6bea1b392614e143c8aa38f661dc91e8f13687d25efb49c73'),
    # not tried on a phone yet
    'symbian3': ('/Installserver_s^3/installserver.exe', None,
                 '4cb7169771e996d523e2537948e665a29e700b2177c541bd1efe555ab741e5db'),
}
MODS['9.1'] = MODS['9.2']
MODS['9.3'] = MODS['9.4']


def read_mod(archive, os_version):
    """The mod's bytes for this OS version, checked against the known hash (None, error)."""
    if os_version not in MODS:
        return None, f'no installserver mod known for OS version {os_version!r}'
    member, nested, sha = MODS[os_version]
    with zipfile.ZipFile(archive) as outer:
        names = [n for n in outer.namelist() if n.endswith(member)]
        if len(names) != 1:
            return None, f'expected exactly one {member} in {archive}'
        exe = outer.read(names[0])
        if nested:
            with zipfile.ZipFile(io.BytesIO(exe)) as inner:
                exe = inner.read(nested)
    if hashlib.sha256(exe).hexdigest() != sha:
        return None, f'unexpected hash of {member}; inspect this archive version first'
    return exe, None


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--archive', type=Path, default=Path.home() / 'Downloads/Symbian Hack.zip')
    ap.add_argument('--drive', type=Path, help="the C: image (default: the N95's primary instance's, tools/instance.py)")
    ap.add_argument('--instance', help='the instance whose C: it goes into (its device picks the mod)')
    ap.add_argument('--os', choices=sorted(MODS), help='OS version of the mod (default: the instance\'s device; 9.2 with --drive)')
    args = ap.parse_args()
    import sys
    sys.path.insert(0, str(ROOT / 'tools'))
    if not args.drive:
        import instance as instmod
        inst = instmod.read(args.instance) if args.instance else instmod.primary_for('nokia-n95-8gb-rm320')
        if not inst:
            ap.error('no N95 instance: --instance NAME or --drive IMG')
        args.drive = Path(inst['_dir']) / 'drives' / 'nvmemory.img'
        if not args.os:
            import device
            args.os = str(device.load(instmod.device_id(inst))['platform'].get('os_version', ''))
    args.os = args.os or '9.2'
    drive = args.drive.resolve(strict=True)
    for tool in ('mdir', 'mmd', 'mcopy', 'cp'):
        if not shutil.which(tool):
            ap.error(f'{tool} is required')
    # Run with host process visibility: sandboxed /proc can hide interactive QEMU.
    for proc in Path('/proc').glob('[0-9]*'):
        try:
            if 'qemu' not in (proc / 'comm').read_text():
                continue
            cmd = (proc / 'cmdline').read_bytes().split(b'\0')
            for arg in cmd:
                for part in os.fsdecode(arg).split(','):
                    if part.startswith('file='):
                        path = Path(part[5:])
                        if not path.is_absolute():
                            path = (proc / 'cwd').resolve() / path
                        if path.resolve() == drive:
                            ap.error(f'{drive} is in use by QEMU PID {proc.name}; close it first')
        except (FileNotFoundError, ProcessLookupError):
            continue
        except PermissionError:
            ap.error(f'cannot inspect {proc}; run with host process visibility')
    exe, err = read_mod(args.archive, args.os)
    if err:
        ap.error(err)
    env = dict(os.environ, MTOOLS_SKIP_CHECK='1')

    def mtool(name, *params, check=True):
        return subprocess.run([name, '-i', str(drive), *params], env=env,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=check)

    mtool('mdir', '::/')  # reject unformatted/wrong images before taking a backup
    backup = drive.with_name(drive.name + '.before-installserver-' + time.strftime('%Y%m%d-%H%M%S'))
    if backup.exists():
        ap.error(f'backup already exists: {backup}')
    subprocess.run(['cp', '--reflink=auto', '--sparse=always', str(drive), str(backup)], check=True)
    print(f'Backup: {backup}', flush=True)
    for directory in ('::/sys', '::/sys/bin'):
        if mtool('mdir', directory, check=False).returncode:
            mtool('mmd', directory)
    with tempfile.TemporaryDirectory(prefix='n95-installserver-') as tmp:
        source = Path(tmp) / 'installserver.exe'
        source.write_bytes(exe)
        mtool('mcopy', '-o', str(source), '::/sys/bin/installserver.exe')
        result = Path(tmp) / 'readback.exe'
        mtool('mcopy', '::/sys/bin/installserver.exe', str(result))
        if result.read_bytes() != exe:
            raise SystemExit(f'readback failed; restore {backup} before booting')
    print(f'Installed and verified C:\\sys\\bin\\installserver.exe ({len(exe)} bytes)')
    print(f'mod for OS {args.os}, SHA-256: {MODS[args.os][2]}')


if __name__ == '__main__':
    main()
