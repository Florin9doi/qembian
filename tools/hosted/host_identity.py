#!/usr/bin/env python3
"""The Linux phone's identity for the hosted Symbian phone: one source for IMEI, IMSI, WLAN MAC and BD address.

  python3 tools/hosted/host_identity.py            # prints 'HOST_IMEI=... HOST_IMSI=... HOST_WLAN_MAC=... HOST_BT_ADDR=...'
  python3 tools/hosted/host_identity.py --json     # the same as JSON (diagnostics)

run.sh (tools/hosted/device-bundle.py) runs it on the device before the kernel starts and adds its output to the
kernel's env; src/hosted/variant/hmodem.cpp puts the values first in the fake modem core's board config
(modem.imei, sim.imsi, modem.wlan_mac, modem.bt_addr), so *#06# (the TSY's 1B 00), ETel and the stock ISI clients
(wlanhwinit 1B 23, the BT initialisor 1B 17) agree. A value Linux does not have is left out: the core then answers
the device profile's value (modem.imei / sim.imsi from the profile) or its fixed fallback address (H-host-identity,
H-radio-addr). QEMU sessions never run this: they keep the profile values.

Sources (each optional; a missing tool or device just leaves the value out):
- IMEI: ModemManager, `mmcli -m any -K` (modem.3gpp.imei, else a 15-digit modem.generic.equipment-identifier).
- IMSI: the modem's SIM, `mmcli -i <modem.generic.sim> -K` (sim.properties.imsi).
- WLAN MAC: /sys/class/net/$HOST_WLAN_IF/address (host profile wlan_if).
- BD address: /sys/class/bluetooth/$HOST_BT_IF/address, else `btmgmt --index N info`, `hciconfig`, `bluetoothctl list`
  (host profile bt_if). 00:00:00:00:00:00 counts as no address (a controller that has none yet).

linuxtsy (src/recovered/nokiatsy/README.md, the Linux TSY) and the host bridge's modem services read the same values
through identity() of this module, so GetPhoneId and the fake core never disagree.
"""
import json
import os
import re
import subprocess
import sys

IMEI_RE = re.compile(r'\d{15}')
IMSI_RE = re.compile(r'\d{6,15}')
ADDR_RE = re.compile(r'[0-9A-Fa-f]{2}(:[0-9A-Fa-f]{2}){5}')
ENV = (('imei', 'HOST_IMEI'), ('imsi', 'HOST_IMSI'), ('wlan_mac', 'HOST_WLAN_MAC'), ('bt_addr', 'HOST_BT_ADDR'))


def run_cmd(argv):
    """stdout of a command, '' when it is missing, fails or hangs"""
    try:
        r = subprocess.run(argv, capture_output=True, text=True, timeout=5)
    except (OSError, subprocess.SubprocessError):
        return ''
    return r.stdout if r.returncode == 0 else ''


def keyvalue(text):
    """mmcli -K output ('key   : value' per line) -> dict"""
    out = {}
    for line in text.splitlines():
        k, sep, v = line.partition(':')
        if sep:
            out[k.strip()] = v.strip()
    return out


def addr(v):
    """'AA:bb:..' -> 'aa:bb:..' when it is a real address, else None"""
    v = (v or '').strip().lower()
    if ADDR_RE.fullmatch(v) and v != '00:00:00:00:00:00':
        return v
    return None


def read_file(path):
    try:
        with open(path) as f:
            return f.read()
    except OSError:
        return ''


def modem_ids(run=run_cmd):
    """(imei, imsi) from ModemManager, each None when not known"""
    m = keyvalue(run(['mmcli', '-m', 'any', '-K']))
    imei = next((v for v in (m.get('modem.3gpp.imei'), m.get('modem.generic.equipment-identifier'))
                 if v and IMEI_RE.fullmatch(v)), None)
    imsi = None
    sim = m.get('modem.generic.sim', '')
    if sim and sim != '--':
        v = keyvalue(run(['mmcli', '-i', sim, '-K'])).get('sim.properties.imsi', '')
        imsi = v if IMSI_RE.fullmatch(v) else None
    return imei, imsi


def bt_address(iface, run=run_cmd, read=read_file, sys_root='/sys'):
    if not iface:
        return None
    a = addr(read(os.path.join(sys_root, 'class/bluetooth', iface, 'address')))
    if a:
        return a
    idx = re.fullmatch(r'hci(\d+)', iface)
    if idx:
        m = re.search(r'\baddr\s+(\S+)', run(['btmgmt', '--index', idx.group(1), 'info']))
        if m and addr(m.group(1)):
            return addr(m.group(1))
    m = re.search(r'BD Address:\s*(\S+)', run(['hciconfig', iface]))
    if m and addr(m.group(1)):
        return addr(m.group(1))
    if idx and idx.group(1) == '0':         # bluetoothctl names no index: only for the first controller
        m = re.search(r'Controller\s+(\S+)', run(['bluetoothctl', 'list']))
        if m and addr(m.group(1)):
            return addr(m.group(1))
    return None


def identity(env=None, run=run_cmd, read=read_file, sys_root='/sys'):
    """{'imei', 'imsi', 'wlan_mac', 'bt_addr'}: the values Linux has (None for the others). Interfaces by the host
    profile's names (HOST_WLAN_IF, HOST_BT_IF); none named: that address is not looked up."""
    env = os.environ if env is None else env
    imei, imsi = modem_ids(run)
    wlan = env.get('HOST_WLAN_IF', '')
    return {'imei': imei, 'imsi': imsi,
            'wlan_mac': addr(read(os.path.join(sys_root, 'class/net', wlan, 'address'))) if wlan else None,
            'bt_addr': bt_address(env.get('HOST_BT_IF', ''), run, read, sys_root)}


def env_line(ident):
    """'HOST_IMEI=... HOST_WLAN_MAC=...' for the values there are (validated above: digits / hex and colons only)"""
    return ' '.join('%s=%s' % (e, ident[k]) for k, e in ENV if ident.get(k))


def main(argv):
    ident = identity()
    if '--json' in argv:
        print(json.dumps(ident, indent=1))
    else:
        print(env_line(ident))
        print('host_identity: %s' % ', '.join('%s %s' % (k, ident[k] or '(profile)') for k, _ in ENV), file=sys.stderr)
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
