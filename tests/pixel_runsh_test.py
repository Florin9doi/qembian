#!/usr/bin/env python3
"""run.sh of a hosted bundle on a phone's own panel (KMS) sets what the phone needs at every start.

Bugs 2026-11-28 (re3 / GTA III on the Pixel 3a, 2-3 fps):
- the big cluster's `performance` governor was set only by qembian-mode when switching modes; after a reboot of the
  Pixel schedutil stayed and every GL round trip was slow (re3 2.2 -> 3.2 fps once set again);
- h-display mirrored the framebuffer for a viewer window nobody opens in KMS mode (206 ms/s of memcmp).
Both now happen in run.sh when KMS is set, and only then.

Bug 2026-12-01 (Wi-Fi join on the Pixel 3a): run.sh gave the host identity (HOST_WLAN_MAC, from host_identity.py)
only to the kernel. The 808's engine took the Pixel's wlan0 MAC (1B 23), the bridge's wlan service the default
02:51:4d:00:00:01, so every WPA2 message 1 went to a foreign address and the 808's eapol never answered. The daemon
now starts with the same identity.

Bug 2026-12-01 (task wlan-pixel-bundle): run.sh made no WLAN TUN and gave the daemon no HOSTBRIDGE_WLAN_TUN: a join
had no data path. run.sh now makes its own TUN (host profile wlan_tun, syw0) with NAT before the daemon starts, next
to packet data's sym0, and removes both at exit (wlan_tun below runs those blocks with stand-in ip/nft/python3)."""
import importlib.util, os, re, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def wlan_mac_to_daemon(sh):
    """run the identity block and the daemon's launch line of run.sh with stand-in python3 scripts: the daemon must see
    the HOST_WLAN_MAC the kernel gets"""
    a = sh.find('IDENT=\n')
    b = sh.find('HBPID=$!')
    if a < 0 or b < 0:
        return ['run.sh: no IDENT block or no daemon launch']
    blk = sh[a:b]
    blk = blk[:blk.find('\nif [ -n "${KMS:-}" ]')] + '\n' + blk[blk.find('        env @HOSTENV@ $IDENT'):]
    blk = blk.replace('@HOSTENV@', 'HOST_X=1').replace(' > /dev/null 2>&1 &', '')
    with tempfile.TemporaryDirectory() as t:
        bindir = os.path.join(t, 'bin')
        os.makedirs(bindir)
        py = os.path.join(bindir, 'python3')
        open(py, 'w').write('#!/bin/sh\ncase "$1" in *host_identity.py) echo HOST_WLAN_MAC=9e:5d:88:a9:f7:cf;;\n'
                            '*hostbridged.py) echo "daemon HOST_WLAN_MAC=$HOST_WLAN_MAC";; esac\n')
        os.chmod(py, 0o755)
        script = 'B=/b\nRUN=%s\nGL=0\nENVV=\n%s\necho "kernel $ENVV"\n' % (t, blk)
        r = subprocess.run(['sh', '-c', script], capture_output=True, text=True,
                           env=dict(os.environ, PATH=bindir + ':' + os.environ['PATH']))
    out = r.stdout
    if 'daemon HOST_WLAN_MAC=9e:5d:88:a9:f7:cf' not in out or 'HOST_WLAN_MAC=9e:5d:88:a9:f7:cf' not in \
            out[out.find('kernel'):]:
        return ['run.sh: kernel and bridge daemon do not share HOST_WLAN_MAC: rc %d, %r %r' % (r.returncode, out,
                                                                                             r.stderr)]
    return []


STUB_IP = r"""#!/bin/sh
echo "ip $*" >> "$LOG"
[ "$1 $2 $3" = "tuntap add dev" ] && [ "$4" = "${FAIL_TUN:-}" ] && exit 1
exit 0
"""
STUB_NFT = r"""#!/bin/sh
case "$*" in
'-f -') echo "nft -f: $(cat | tr '\n' ' ')" >> "$LOG";;
'list chain inet filter forward') [ -n "${FWCHAIN:-}" ];;
'-a list chain inet filter forward') printf '%s\n' \
    'iifname "sym0" accept comment "qembian" # handle 5' \
    'iifname "syw0" accept comment "qembian-wlan" # handle 9' \
    'iifname "x" accept comment "other" # handle 11';;
*) echo "nft $*" >> "$LOG";;
esac
"""
STUB_PY = r"""#!/bin/sh
case "$1" in
*host_identity.py) echo HOST_WLAN_MAC=9e:5d:88:a9:f7:cf;;
*hostbridged.py) echo "daemon $(env | grep '^HOSTBRIDGE_WLAN_' | sort | tr '\n' ' ')" >> "$LOG";;
-c) echo "python3-tun $3 $4" >> "$LOG"; [ "$3" = "${FAIL_TUN:-}" ] && exit 1;;
esac
exit 0
"""


def run_tun_blocks(db, sh, resolv_text='nameserver 127.0.0.53\nnameserver 192.0.2.53\n', uplink_text=None, **env):
    """run.sh from its TUN helpers to the kernel's start (the Wi-Fi TUN, the daemon's launch, packet data's TUN and
    both traps) with stand-in ip/nft/python3, /proc's ip_forward and /etc/resolv.conf as temp files; the kernel's start
    prints its env. Returns (stdout, the stand-ins' log, ip_forward after exit)"""
    a, b = sh.find('tun_dev() {'), sh.find('cd "$RUN"\necho "qembian: $DEVICE starting')
    if a < 0 or b < 0:
        raise AssertionError('run.sh: no tun_dev() or no kernel start')
    blk = sh[a:b]
    for k, v in list(db.host_net('google-sargo').items()) + list(db.host_wlan('google-sargo').items()):
        blk = blk.replace('@%s@' % k.upper(), v)
    blk = blk.replace('@HOSTENV@', 'HOST_X=1').replace(' > /dev/null 2>&1 &', '')
    with tempfile.TemporaryDirectory() as t:
        bindir = os.path.join(t, 'bin')
        os.makedirs(bindir)
        for name, body in (('ip', STUB_IP), ('nft', STUB_NFT), ('python3', STUB_PY)):
            open(os.path.join(bindir, name), 'w').write(body)
            os.chmod(os.path.join(bindir, name), 0o755)
        fwd, resolv, uplink, log = (os.path.join(t, n) for n in ('ip_forward', 'resolv.conf', 'uplink.conf', 'log'))
        open(fwd, 'w').write('0\n')
        open(resolv, 'w').write(resolv_text)
        if uplink_text is not None:         # systemd-resolved's uplink list (absent: none, as without resolved)
            open(uplink, 'w').write(uplink_text)
        open(log, 'w').close()
        blk = blk.replace('/proc/sys/net/ipv4/ip_forward', fwd).replace('/etc/resolv.conf', resolv) \
                 .replace('/run/systemd/resolve/resolv.conf', uplink)
        script = 'set -e\nB=/b\nRUN=%s\nGL=0\nIDENT=\nENVV=\n%s\necho "kernel $ENVV"\n' % (t, blk)
        r = subprocess.run(['sh', '-c', script], capture_output=True, text=True,
                           env=dict(os.environ, PATH=bindir + ':' + os.environ['PATH'], LOG=log, **env))
        if r.returncode:
            raise AssertionError('run.sh TUN blocks: rc %d: %s %s' % (r.returncode, r.stdout, r.stderr))
        return r.stdout, open(log).read(), open(fwd).read().strip()


def wlan_tun(db, sh):
    """the Wi-Fi data path (task wlan-pixel-bundle). Bug 2026-12-01: run.sh never made a WLAN TUN nor gave the daemon
    HOSTBRIDGE_WLAN_TUN, so a join on the Pixel had no data ('real mode without HOSTBRIDGE_WLAN_TUN: no data path')"""
    fails = []
    try:
        out, log, fwd = run_tun_blocks(db, sh, FWCHAIN='1')
        lines = log.splitlines()
        daemon = next((l for l in lines if l.startswith('daemon ')), '')
        for want in ('HOSTBRIDGE_WLAN_TUN=syw0', 'HOSTBRIDGE_WLAN_PHONE=10.0.4.15', 'HOSTBRIDGE_WLAN_GW=10.0.4.1 ',
                     'HOSTBRIDGE_WLAN_DNS= '):
            if want not in daemon + ' ':
                fails.append('both up: the daemon lacks %s: %r' % (want, daemon))
        if 'ip tuntap add dev syw0 mode tun' not in lines or lines.index('ip tuntap add dev syw0 mode tun') > \
                lines.index(daemon):
            fails.append('both up: syw0 not made before the daemon starts: %r' % lines)
        for want in ('ip addr add 10.0.4.1/24 dev syw0', 'ip addr add 10.0.2.2/24 dev sym0',
                     'nft delete table ip qembian_wlan', 'nft delete table ip qembian', 'ip link del syw0',
                     'ip link del sym0'):
            if want not in lines:
                fails.append('both up: no %r' % want)
        if not any('table ip qembian_wlan' in l and 'ip saddr 10.0.4.15 oifname != "syw0" masquerade' in l
                   for l in lines) or not any('table ip qembian {' in l and 'oifname != "sym0"' in l for l in lines):
            fails.append('both up: not two NAT tables of their own: %r' % lines)
        if lines.count('nft delete rule inet filter forward handle 9') != 1 or \
                lines.count('nft delete rule inet filter forward handle 5') != 1 or 'handle 11' in log:
            fails.append('both up: each exit removes exactly its own forward rule: %r' % lines)
        kernel = out[out.find('kernel '):]
        if 'HOST_NET_TUN=sym0' not in kernel or 'HOSTBRIDGE_WLAN' in kernel:
            fails.append('both up: kernel env %r' % kernel)
        if fwd != '0':      # regression (2026-12-01): Wi-Fi's clean-up ran first and packet data's put back its 1
            fails.append('both up: ip_forward %r after exit, want the 0 found' % fwd)
        if 'Wi-Fi data on syw0 (10.0.4.1/24, phone 10.0.4.15, DNS relayed by the gateway, NAT nft)' not in out:
            fails.append('both up: no Wi-Fi data line: %r' % out)
    except AssertionError as e:
        fails.append(str(e))
    for name, env, want_net in (('WLAN=0', {'WLAN': '0'}, True), ('HOSTBRIDGE=0', {'HOSTBRIDGE': '0'}, True)):
        try:
            out, log, fwd = run_tun_blocks(db, sh, **env)
            if 'syw0' in log or 'HOSTBRIDGE_WLAN_TUN' in log:
                fails.append('%s: a WLAN TUN anyway: %r' % (name, log))
            if want_net and 'ip addr add 10.0.2.2/24 dev sym0' not in log:
                fails.append('%s: packet data went too: %r' % (name, log))
            if fwd != '0':
                fails.append('%s: ip_forward %r' % (name, fwd))
        except AssertionError as e:
            fails.append('%s: %s' % (name, e))
    try:
        # regression (found 2026-12-01 writing this test): the EXIT trap began with kill, which fails when the GL
        # server / daemon already died (or none ran); under set -e that ended the trap and the TUNs, NAT and ip_forward
        # stayed. GLPID of a process that is gone:
        out, log, fwd = run_tun_blocks(db, sh, GLPID='999999999')
        if 'ip link del syw0' not in log or 'ip link del sym0' not in log or fwd != '0':
            fails.append('dead GL server: the exit trap did not clean up: %r %r' % (log, fwd))
    except AssertionError as e:
        fails.append('dead GL server: %s' % e)
    try:   # the TUN cannot be made (no CONFIG_TUN): the phone still starts, the daemon without a data path, NET intact
        out, log, fwd = run_tun_blocks(db, sh, FAIL_TUN='syw0')
        daemon = next((l for l in log.splitlines() if l.startswith('daemon')), None)
        if daemon is None or 'HOSTBRIDGE_WLAN_TUN' in daemon or 'Wi-Fi data set-up failed' not in out or \
                'HOST_NET_TUN=sym0' not in out or fwd != '0':
            fails.append('syw0 fails: %r %r %r' % (out, log, fwd))
    except AssertionError as e:
        fails.append('syw0 fails: %s' % e)
    return fails


def wifi_dns_unanswered(db, sh):
    """bug wifi-dns-unanswered (Pixel 2026-12-01): pmOS's /etc/resolv.conf is systemd-resolved's stub 127.0.0.53 only;
    host_dns() dropped it and found nothing, so Wi-Fi's DHCP named the gateway (nothing answers 10.0.4.1:53) and packet
    data got no DNS: the 808 browser failed on every name. Now: Wi-Fi leaves DNS to the daemon's relay (no
    HOSTBRIDGE_WLAN_DNS unless WLAN_DNS is set), packet data takes systemd-resolved's uplink server"""
    fails = []
    stub = 'nameserver 127.0.0.53\noptions edns0 trust-ad\nsearch .\n'
    uplink = '# resolved\nnameserver 192.168.88.1\nnameserver 10.5.49.254\nnameserver 1.1.1.1\n'
    try:
        out, log, _ = run_tun_blocks(db, sh, resolv_text=stub, uplink_text=uplink)
        daemon = next((l for l in log.splitlines() if l.startswith('daemon ')), '') + ' '
        if 'HOSTBRIDGE_WLAN_DNS= ' not in daemon:
            fails.append('stub only: Wi-Fi DNS must be the relay (empty HOSTBRIDGE_WLAN_DNS): %r' % daemon)
        if 'HOST_NET_DNS=192.168.88.1' not in out or 'DNS none' in out:
            fails.append('stub only: packet data DNS not systemd-resolved\'s uplink 192.168.88.1: %r' % out)
        out, log, _ = run_tun_blocks(db, sh, resolv_text=stub)
        if 'DNS none' not in out or 'set NET_DNS=' not in out:
            fails.append('stub only, no uplink list: packet data must say it has no DNS: %r' % out)
        out, log, _ = run_tun_blocks(db, sh, resolv_text=stub, uplink_text=uplink, WLAN_DNS='9.9.9.9')
        daemon = next((l for l in log.splitlines() if l.startswith('daemon ')), '') + ' '
        if 'HOSTBRIDGE_WLAN_DNS=9.9.9.9 ' not in daemon:
            fails.append('WLAN_DNS=9.9.9.9 not passed to the daemon: %r' % daemon)
    except AssertionError as e:
        fails.append('wifi-dns-unanswered: %s' % e)
    return fails


def host_wlan_checks(db):
    """the host profile's wlan_* keys: values, and the clashes device-bundle.py refuses"""
    fails = []
    v = db.host_wlan('google-sargo')
    if v != {'wlan_tun': 'syw0', 'wlan_host': '10.0.4.1/24', 'wlan_phone': '10.0.4.15', 'wlan_dns': ''}:
        fails.append('google-sargo wlan_*: %r' % v)
    if 'HOST_WLAN_TUN' in db.host_env('google-sargo') or 'HOST_WLAN_IF=wlan0' not in db.host_env('google-sargo'):
        fails.append('host_env: wlan_tun etc. must stay out of HOST_*, wlan_if in: %r' % db.host_env('google-sargo'))
    if db.host_wlan(None)['wlan_tun'] != '':
        fails.append('no host profile: no Wi-Fi TUN')
    net = {'net_tun': 'sym0', 'net_host': '10.0.2.2/24', 'net_phone': '10.0.2.15', 'net_dns': ''}
    base = {'wlan_tun': 'syw0', 'wlan_host': '10.0.4.1/24', 'wlan_phone': '10.0.4.15'}
    for what, h, n in (('same TUN as packet data', dict(base, wlan_tun='sym0'), net),
                       ('overlapping subnet', dict(base, wlan_host='10.0.0.1/16', wlan_phone='10.0.4.15'), net),
                       ('phone outside the subnet', dict(base, wlan_phone='10.0.5.15'), net),
                       ('phone on Linux\'s address', dict(base, wlan_phone='10.0.4.1'), net),
                       ('no prefix', dict(base, wlan_host='10.0.4.1'), net),
                       ('bad name', dict(base, wlan_tun='a b'), net),
                       ('bad dns', dict(base, wlan_dns='x'), net)):
        try:
            db.wlan_values(h, n)
            fails.append('host_wlan accepts %s' % what)
        except SystemExit:
            pass
    try:
        db.wlan_values(dict(base, wlan_host='10.0.2.1/24', wlan_phone='10.0.2.15'), dict(net, net_tun=''))
    except SystemExit as e:
        fails.append('no packet data TUN: its subnet is free: %s' % e)
    return fails


def main():
    spec = importlib.util.spec_from_file_location('db', os.path.join(ROOT, 'tools/hosted/device-bundle.py'))
    db = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(db)
    sh = db.RUN_SH
    fails = []
    m = re.search(r'if \[ -n "\$\{KMS:-\}" \]; then(.*?)\nfi', sh, re.S)
    if not m:
        fails.append('run.sh: no KMS-only block')
    else:
        blk = m.group(1)
        if 'NOMIRROR=1' not in blk:
            fails.append('run.sh: NOMIRROR=1 not set for KMS')
        if 'scaling_governor' not in blk or 'performance' not in blk or 'cpuinfo_max_freq' not in blk:
            fails.append('run.sh: the big cluster\'s performance governor is not set for KMS')
        # the block as a shell script on a fake sysfs: only the big cluster (max >= 1.9 GHz) changes
        with tempfile.TemporaryDirectory() as t:
            for pol, mx in (('policy0', 1708800), ('policy6', 2016000)):
                os.makedirs(os.path.join(t, pol))
                open(os.path.join(t, pol, 'cpuinfo_max_freq'), 'w').write('%d\n' % mx)
                open(os.path.join(t, pol, 'scaling_governor'), 'w').write('schedutil\n')
            script = 'set -e\nKMS=1\nENVV=x\n' + 'if [ -n "${KMS:-}" ]; then' + blk.replace(
                '/sys/devices/system/cpu/cpufreq', t) + '\nfi\necho "$ENVV"\n'
            r = subprocess.run(['sh', '-c', script], capture_output=True, text=True)
            gov = {p: open(os.path.join(t, p, 'scaling_governor')).read().strip() for p in ('policy0', 'policy6')}
            if r.returncode or gov != {'policy0': 'schedutil', 'policy6': 'performance'} or 'NOMIRROR=1' not in r.stdout:
                fails.append('KMS block on a fake sysfs: rc %d, governors %r, env %r' % (r.returncode, gov, r.stdout.strip()))
    fails += wlan_mac_to_daemon(sh)
    fails += wlan_tun(db, sh)
    fails += wifi_dns_unanswered(db, sh)
    fails += host_wlan_checks(db)
    src = open(os.path.join(ROOT, 'src/hosted/variant/hdisplay.cpp')).read()
    if 'NOMIRROR' not in src or '&& mirror' not in src:
        fails.append('hdisplay.cpp: NOMIRROR does not stop the mirror')
    for f in fails:
        print('  FAIL ' + f)
    print('pixel_runsh_test: %s' % ('FAIL' if fails else 'ok'))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
