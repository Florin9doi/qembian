#!/usr/bin/env python3
"""The Linux phone's buttons for the hosted phone: platform/hosts/<id>.toml [[buttons]] -> the GL server's
--buttons file (src/hosted/glserver/buttons.h), checked against the device's keymap.

    python3 tools/hosted/host_buttons.py HOST [--rom DEVICE]     # prints the file

Each [[buttons]] entry: device = the evdev device's name (EVIOCGNAME, /proc/bus/input/devices "N: Name="), code =
the key code it sends (a KEY_* name or a number), key = what the hosted phone gets: a key name of the device's
keymap (models/<model>/keymap.toml `key`) or the role "power" (tap = the keymap's "lock", held 0.7 s = one press
of its "power": buttons.h; a device without "lock", the N95, gets "power" for both). Paths of /dev/input are
never named: event numbers change between boots.
Output lines: "CODE KEY DEVICE NAME" (the name last: it may contain spaces). Original work for qembian.
"""
import argparse, os, sys, tomllib

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

# linux/input-event-codes.h (stable ABI): the codes a phone's buttons send
KEY_CODES = {
    'KEY_POWER': 116, 'KEY_VOLUMEUP': 115, 'KEY_VOLUMEDOWN': 114, 'KEY_MUTE': 113, 'KEY_CAMERA': 212,
    'KEY_CAMERA_FOCUS': 0x210, 'KEY_MEDIA': 226, 'KEY_PLAYPAUSE': 164, 'KEY_NEXTSONG': 163, 'KEY_PREVIOUSSONG': 165,
    'KEY_HOMEPAGE': 172, 'KEY_BACK': 158, 'KEY_MENU': 139, 'KEY_SEARCH': 217, 'KEY_ASSISTANT': 0x247,
    'KEY_VOICECOMMAND': 0x246, 'BTN_0': 0x100,
}
ROLES = {'power': ('power',)}        # role -> keymap keys it needs ("lock" optional: without, a tap = power)


def host_profile(host):
    p = os.path.join(ROOT, 'platform', 'hosts', host + '.toml')
    if not os.path.exists(p):
        raise SystemExit('no host profile %s' % p)
    with open(p, 'rb') as f:
        return tomllib.load(f)


def keymap_names(device):
    """the key names of the device's keymap (tools/device.py)"""
    sys.path.insert(0, os.path.join(ROOT, 'tools'))
    import device as devmodel
    names = set()
    for line in devmodel.qemu_keymap(devmodel.load(device)):
        parts = line.split('#', 1)
        if len(parts) == 2 and parts[0].strip() and not line.startswith('#'):
            names.add(parts[1].strip().split()[0])
    return names


def code_of(v, where):
    if isinstance(v, int) and 0 < v < 0x300:
        return v
    if isinstance(v, str) and v in KEY_CODES:
        return KEY_CODES[v]
    raise SystemExit('%s: code %r: a KEY_* name of tools/hosted/host_buttons.py KEY_CODES or a number' % (where, v))


def buttons_txt(host, device=None, names=None):
    """the --buttons file for HOST ('' when the profile has no [[buttons]]); every key checked against the
    device's keymap names (NAMES, or read from DEVICE's keymap)"""
    if not host:
        return ''
    entries = host_profile(host).get('buttons', [])
    if entries and names is None and device:
        names = keymap_names(device)
    out, seen = [], set()
    for i, b in enumerate(entries):
        where = 'platform/hosts/%s.toml [[buttons]] #%d' % (host, i + 1)
        dev, key = b.get('device', ''), b.get('key', '')
        if not dev or '\n' in dev or not key:
            raise SystemExit('%s: needs device (the evdev name) and key' % where)
        code = code_of(b.get('code'), where)
        if (dev, code) in seen:
            raise SystemExit('%s: %s code %d given twice' % (where, dev, code))
        seen.add((dev, code))
        if names is not None:
            need = ROLES.get(key, (key,))
            missing = [k for k in need if k not in names]
            if missing:
                raise SystemExit('%s: key %r: the device has no %s (its keymap: %s)' % (
                    where, key, ', '.join(missing), ' '.join(sorted(names))))
        out.append('%d %s %s\n' % (code, key, dev))
    return ''.join(out)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('host')
    ap.add_argument('--rom', default=os.environ.get('SYBORG_DEVICE'))
    a = ap.parse_args()
    sys.stdout.write(buttons_txt(a.host, a.rom))


if __name__ == '__main__':
    main()
