#!/usr/bin/env python3
"""A hosted EKA2 phone bundle for a real arm64 Linux device (the Pixel 3a under postmarketOS): everything the phone
needs without the test VM, plus the window to show it. The Symbian side runs as a native 32-bit ARM process there,
exactly as in the test VM (docs/hosted-eka2/pixel-3a.md).

    python3 tools/hosted/device-bundle.py [--rom nokia-n95-8gb-rm320] [--out DIR] [--tar FILE.tar]

The bundle (default build/hosted/bundle/<device>/; it contains firmware and drive images: never commit or
publish it):
  run.sh            starts the phone on the device as root (sysctls, /t /rom /seed links, the GL server for phones
                    that compose on the GPU, the phone program); `run.sh view` opens the window (phone.py --attach)
  t/kn_efile        the hosted kernel + board + phone (the htest program, in phone mode), and t/nk_rom.args
  rom/              the composed ROM and what its arguments name (ROFS, the fake modem's reply table)
  seed/             the drives past first boot (SQLite logs checkpointed), sparse
  src/, scripts/    the GL server's sources: built on the device (`run.sh build-gl`, needs gcc, glib, epoxy)
  tools/, models/, platform/   the phone window (tools/hosted/phone.py), the device profile it reads, and the host
                    bridge's daemon (tools/hostbridge/hostbridged.py, started by run.sh: HOST_BRIDGE_SOCKET)
Original work for qembian.
"""
import argparse, os, re, shlex, shutil, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, 'tools/hosted'))


def copy_sparse(src, dst):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    subprocess.run(['cp', '--sparse=always', src, dst], check=True)
    subprocess.run(['fallocate', '--dig-holes', dst], check=False)     # zero blocks become holes


def copy_tree(src, dst, ignore=None):
    if os.path.exists(dst):
        shutil.rmtree(dst)
    shutil.copytree(src, dst, ignore=ignore, symlinks=True)


RUN_SH = r'''#!/bin/sh
# qembian hosted phone on a real device (docs/hosted-eka2/pixel-3a.md). As root:
#   ./run.sh build-gl    once: build the GL server here (phones that compose on the GPU: GL=1 below)
#   ./run.sh             start the phone (serial log: $RUN/phone.log); Ctrl-C stops it
#   ./run.sh view        the window (another terminal, in the graphical session; touch = mouse)
#   ./run.sh check       what this kernel offers the 32-bit Symbian process
#   ./run.sh reset-drives  the phone's C:/E: back to the bundle's seed (factory state of this bundle)
#   ./run.sh provision [APN]  the operator's settings SMS (Internet access point) to the running phone (packet data)
#   NET=0 ./run.sh       no packet data (no TUN/NAT, no virtual SIM); host profile [host] net_* (docs/hostbridge/net.md)
#   WLAN=0 ./run.sh      no Wi-Fi data (no WLAN TUN/NAT; scan and join still work); [host] wlan_tun etc. (docs/hostbridge/wlan.md)
set -e
B=$(cd "$(dirname "$0")" && pwd)
RUN=${RUN:-/tmp/qembian}
DEVICE=@DEVICE@
GL=@GL@
# the phone's own drives: copies of the bundle's seed images, written in place (NVPERSIST), outside the bundle so a
# deploy keeps them. Bug 2026-11-28: the seed was mapped private, every setting (the language) was lost at restart.
# PERSIST=0: the old behaviour (drives from the seed, changes dropped at exit)
STATE=${STATE:-/var/lib/qembian/$DEVICE}
case "$1" in
build-gl)
    cd "$B" && CC=${CC:-cc} bash scripts/build-glserver.sh
    exit ;;
view)
    exec python3 "$B/tools/hosted/phone.py" --rom "$DEVICE" --attach "$RUN/phone.shm" --serial "$RUN/phone.log" ;;
check)
    echo "kernel: $(uname -a)"
    for f in /proc/sys/abi/swp /proc/sys/abi/cp15_barrier /proc/sys/abi/setend; do
        [ -e "$f" ] && echo "$f present" || echo "$f missing (ARMv5/v6 user code needs it; Belle phones may not)"
    done
    # packet data (NET=1): the TUN and NAT (nft or iptables)
    [ -e /dev/net/tun ] && echo "/dev/net/tun present" || echo "/dev/net/tun missing (CONFIG_TUN): no packet data"
    for t in ip nft iptables python3; do command -v $t >/dev/null && echo "$t: $(command -v $t)" || echo "$t: missing"; done
    zcat /proc/config.gz 2>/dev/null | grep -E '^CONFIG_(TUN|NF_TABLES|NFT_MASQ|NFT_NAT|NF_NAT|IP_NF_TARGET_MASQUERADE)=' || true
    zcat /proc/config.gz 2>/dev/null | grep -E '^CONFIG_(COMPAT|SECCOMP_FILTER|ARMV8_DEPRECATED|SWP_EMULATION|CP15_BARRIER_EMULATION|COMPAT_ALIGNMENT_FIXUPS|MEMFD_CREATE|CROSS_MEMORY_ATTACH)=' \
        || echo "no /proc/config.gz: check the kernel config by hand (docs/hosted-eka2/pixel-3a.md)"
    file "$B/t/kn_efile" 2>/dev/null || true
    exit ;;
provision)
    # the operator's settings message on the virtual SIM (packet data on, the phone running): the phone offers to save
    # the "Internet" access point the browser uses (Messaging: open it, Options > Save). $2: the APN (default internet)
    python3 - "$RUN/sms.fifo" "${2:-internet}" "$B/tools" <<'PY'
import os, sys
sys.path.insert(0, sys.argv[3])
import sms_provision
try:
    fd = os.open(sys.argv[1], os.O_WRONLY | os.O_NONBLOCK)      # ENXIO/ENOENT: no phone reading it
except OSError as e:
    sys.exit('run.sh provision: %s: %s (is the phone running with packet data? NET=0 has none)' % (sys.argv[1], e.strerror))
tpdus = sms_provision.sms_deliver_tpdus(sms_provision.wsp_push(sms_provision.provisioning_doc(sys.argv[2], 'Internet')), '12345')
os.write(fd, ''.join(t.hex() + '\n' for t in tpdus).encode())
print('run.sh provision: %d SMS sent (APN %s): open it in Messaging, Options > Save' % (len(tpdus), sys.argv[2]))
PY
    exit ;;
reset-drives)
    rm -f "$STATE"/nvmemory*.img
    echo "run.sh: $STATE cleared; the next start copies the seed"
    exit ;;
esac
[ "$(id -u)" = 0 ] || { echo "run.sh: as root (sysctls, /t /rom /seed)"; exit 1; }
echo 1 > /proc/sys/abi/swp 2>/dev/null || true
echo 1 > /proc/sys/abi/cp15_barrier 2>/dev/null || true
# the phone program reads /t/nk_rom.args, /rom/... and /seed/... (the test VM's layout)
SEED="$B/seed"
if [ "${PERSIST:-1}" = 1 ]; then
    mkdir -p "$STATE"
    for f in "$B"/seed/*.img; do
        t="$STATE/$(basename "$f")"
        if [ ! -e "$t" ]; then
            echo "qembian: first start: copying $(basename "$f") to $STATE"
            # sparse copy (the 808's E: is an 8 GB file, mostly holes): rsync -S; BusyBox cp has no --sparse
            # (bug 2026-11-28, postmarketOS: the first start failed and the service stopped)
            if command -v rsync >/dev/null; then rsync -S "$f" "$t.new"; else cp "$f" "$t.new"; fi && mv -f "$t.new" "$t"
        fi
    done
    SEED="$STATE"
fi
for d in t rom seed; do
    src="$B/$d"; [ "$d" = seed ] && src="$SEED"
    if [ -L "/$d" ] || [ ! -e "/$d" ]; then ln -sfn "$src" "/$d"; else echo "run.sh: /$d exists and is not our link"; exit 1; fi
done
mkdir -p "$RUN"
# the previous run's logs are kept (a boot that failed and was restarted by the service: 2026-11-28)
for f in phone.log gl.log; do [ -f "$RUN/$f" ] && mv -f "$RUN/$f" "$RUN/$f.1"; done
rm -f "$RUN/phone.shm"; truncate -s 4M "$RUN/phone.shm"
# every nanothread on one CPU (the last: on the Pixel 3a a big Cortex-A75 core), helper threads on the others;
# HPIN=ffffffff ./run.sh turns it off (lxhost.cpp)
ENVV="HTEST=1 PHONE=$RUN/phone.shm HPIN=${HPIN:-$(printf %x $(($(nproc) - 1)))}"
# HOSTED_ENV: more KEY=VALUE pairs for the kernel process (e.g. GLSTAT=1 GLTRACE=1: docs/hosted-eka2/tests.md)
ENVV="$ENVV ${HOSTED_ENV:-}"
# host profile (platform/hosts/<id>.toml [host] via --host): HOST_* paths of the Linux phone's devices
ENVV="$ENVV @HOSTENV@"
# the Linux phone's identity (tools/hosted/host_identity.py): IMEI/IMSI from ModemManager, the WLAN MAC and BD address
# of the profile's wlan_if / bt_if -> HOST_IMEI HOST_IMSI HOST_WLAN_MAC HOST_BT_ADDR for the fake modem core (*#06#,
# 1B 23, 1B 17); what Linux lacks stays the profile's. IDENTITY=0: the profile's values only. Log $RUN/identity.log
# The bridge's daemon gets them too: its wlan service must address the station by the MAC the 808's engine took from
# 1B 23 (Pixel 2026-12-01: daemon on the default MAC, the 808's eapol dropped every handshake message 1)
IDENT=
if [ "${IDENTITY:-1}" = 1 ] && command -v python3 >/dev/null; then
    IDENT="$(env @HOSTENV@ python3 "$B/tools/hosted/host_identity.py" 2> "$RUN/identity.log")"
    ENVV="$ENVV $IDENT"
fi
if [ -n "${KMS:-}" ]; then
    # the panel is the GL server's: no framebuffer mirror for a viewer window (hdisplay.cpp NOMIRROR)
    ENVV="$ENVV NOMIRROR=1"
    # the big cluster at full clock while the phone runs: its GL threads hand requests back and forth in short bursts
    # that never raise schedutil's clock (Pixel 3a night 2026-11-28: frames x3.7). Set at every start: qembian-mode set
    # it only when switching modes, and a reboot of the Pixel left schedutil (re3: 2.2 -> 3.2 fps once set again)
    for p in /sys/devices/system/cpu/cpufreq/policy*; do
        [ "$(cat "$p/cpuinfo_max_freq" 2>/dev/null || echo 0)" -ge 1900000 ] && echo performance > "$p/scaling_governor" 2>/dev/null
    done
fi
[ "${PERSIST:-1}" = 1 ] && ENVV="$ENVV NVPERSIST=1"
if [ "$GL" = 1 ]; then
    [ -x "$B/build/hosted/glserver/glserver" ] || { echo "run.sh: build the GL server first: ./run.sh build-gl"; exit 1; }
    rm -f "$RUN/gl.chan"; truncate -s 64M "$RUN/gl.chan"
    # KMS=1: the GL server draws on the panel itself (no window, nothing else may hold the panel: qembian-mode)
    # KMS=1 also gives the GL server the touchscreen and the buttons (into phone.shm's rings; gl/keys.txt: the
    # device's key scan codes); STRIP=0: no key strip under the picture. gl/buttons.txt: the host profile's [[buttons]]
    # (evdev device names -> the phone's keys: tools/hosted/host_buttons.py); empty without --host (by capability)
    # KMS=1: the host profile's panel (tools/hosted/host_panel.py): OLED keeps the idle clock's band lit (no DPMS) while
    # the display light is off in partial mode, at idle_brightness on the backlight; LCD: panel off
    # KMS=1: OpenVG MSAA off when the guest is shown 1:1 on the panel (H-pixel-msaa: 4x at 1080x1920 cost the Pixel 3a
    # a third of its frames), the profile's when it is scaled up (stock 808: 360x640 at 3x); MSAA=N: N in any case.
    # QEMU and the PC keep the profile's value.
    "$B/build/hosted/glserver/glserver" --chan "$RUN/gl.chan" @GLARGS@ \
        ${KMS:+--kms --phone-shm "$RUN/phone.shm" --keys "$B/gl/keys.txt" --screen @SCREEN@ --msaa-at-1x "${MSAA:-0}"} \
        ${KMS:+@PANELARGS@} \
        ${MSAA:+--msaa "$MSAA"} \
        ${KMS:+$( [ -s "$B/gl/buttons.txt" ] && echo --buttons "$B/gl/buttons.txt" )} \
        $( [ "$STRIP" = 0 ] && echo --no-strip ) \
        > "$RUN/gl.log" 2>&1 &
    GLPID=$!
    ENVV="$ENVV GLCHAN=$RUN/gl.chan"
fi
tun_dev() {     # $1 interface, $2 = 1 make the persistent TUN, 0 remove it (BusyBox ip has no tuntap: python3)
    if [ "$2" = 1 ] && ip tuntap add dev "$1" mode tun 2>/dev/null; then return 0; fi
    if [ "$2" = 0 ] && ip link del "$1" 2>/dev/null; then return 0; fi
    python3 -c 'import fcntl, os, struct, sys
f = os.open("/dev/net/tun", os.O_RDWR)
fcntl.ioctl(f, 0x400454ca, struct.pack("16sH22x", sys.argv[1].encode(), 0x1001))   # TUNSETIFF IFF_TUN|IFF_NO_PI
fcntl.ioctl(f, 0x400454cb, int(sys.argv[2]))                                       # TUNSETPERSIST' "$1" "$2"
}
# Linux's first resolver that is not a local stub (NetworkManager writes the network's own servers there); with
# systemd-resolved /etc/resolv.conf is its stub 127.0.0.53 only and the network's servers are in its uplink list (bug
# wifi-dns-unanswered, Pixel 2026-12-01: pmOS has only the stub, so the phone got no DNS server at all)
host_dns() {
    for f in /etc/resolv.conf /run/systemd/resolve/resolv.conf; do
        d=$(sed -n 's/^nameserver[[:space:]]*\([0-9.]*\)[[:space:]]*$/\1/p' "$f" 2>/dev/null | grep -v '^127\.' | head -n 1)
        [ -n "$d" ] && { echo "$d"; return 0; }
    done
    return 0
}
# Wi-Fi data (docs/hostbridge/wlan.md "Real mode"): the bridge's wlan service is the 808's access point; it answers
# ARP/DHCP itself (phone WLAN_PHONE, gateway = Linux's end of the TUN) and writes the phone's IP packets to this TUN,
# NAT to whatever network Linux has. Its own TUN, table and subnet: packet data's (NET_*) may be up at the same time.
# Made before the daemon starts (the service opens it by name). Host profile [host] wlan_tun/wlan_host/wlan_phone/
# wlan_dns; WLAN=0: none (the scan list and the join still work, no data). Removed again at exit.
WLAN_TUN=@WLAN_TUN@
WLAN_HOST=@WLAN_HOST@
WLAN_PHONE=@WLAN_PHONE@
WLAN_DNS=${WLAN_DNS:-@WLAN_DNS@}
WLAN_ON=
WLAN_FWD=
WLAN_FW=
WLANENV=
wlan_down() {
    [ -n "$WLAN_ON" ] || return 0
    set +e
    if [ "$WLAN_FW" = nft ]; then
        nft delete table ip qembian_wlan 2>/dev/null
        for h in $(nft -a list chain inet filter forward 2>/dev/null | sed -n 's/.*comment "qembian-wlan".*# handle \([0-9]*\)/\1/p'); do
            nft delete rule inet filter forward handle "$h"
        done
    elif [ "$WLAN_FW" = iptables ]; then
        iptables -t nat -D POSTROUTING -s "$WLAN_PHONE" ! -o "$WLAN_TUN" -j MASQUERADE
        iptables -D FORWARD -i "$WLAN_TUN" -j ACCEPT
        iptables -D FORWARD -o "$WLAN_TUN" -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT
    fi 2>/dev/null
    tun_dev "$WLAN_TUN" 0 2>/dev/null
    [ -n "$WLAN_FWD" ] && echo "$WLAN_FWD" > /proc/sys/net/ipv4/ip_forward
    WLAN_ON=
    WLAN_FWD=
}
wlan_up() {
    tun_dev "$WLAN_TUN" 0 2>/dev/null; nft delete table ip qembian_wlan 2>/dev/null    # what a run that died left behind
    WLAN_ON=1
    tun_dev "$WLAN_TUN" 1 && ip addr add "$WLAN_HOST" dev "$WLAN_TUN" && ip link set "$WLAN_TUN" up || return 1
    WLAN_FWD=$(cat /proc/sys/net/ipv4/ip_forward)
    echo 1 > /proc/sys/net/ipv4/ip_forward
    if command -v nft >/dev/null; then
        WLAN_FW=nft
        printf 'table ip qembian_wlan {\n chain post { type nat hook postrouting priority 100; ip saddr %s oifname != "%s" masquerade; }\n}\n' \
            "$WLAN_PHONE" "$WLAN_TUN" | nft -f - || return 1
        if nft list chain inet filter forward >/dev/null 2>&1; then
            nft insert rule inet filter forward iifname "$WLAN_TUN" accept comment '"qembian-wlan"'
            nft insert rule inet filter forward oifname "$WLAN_TUN" ct state established,related accept comment '"qembian-wlan"'
        fi
    elif command -v iptables >/dev/null; then
        WLAN_FW=iptables
        iptables -t nat -A POSTROUTING -s "$WLAN_PHONE" ! -o "$WLAN_TUN" -j MASQUERADE || return 1
        iptables -I FORWARD -i "$WLAN_TUN" -j ACCEPT
        iptables -I FORWARD -o "$WLAN_TUN" -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT
    else
        echo "run.sh: neither nft nor iptables: no NAT"; return 1
    fi
    # no WLAN_DNS (the default): the lease names the gateway and the daemon relays each query to Linux's own resolver
    # (stub included), so names keep resolving when Linux changes networks (bug wifi-dns-unanswered)
    return 0
}
# kill fails when nothing is left to kill (a daemon that died): under set -e that ended the trap before the clean-up
trap 'kill ${GLPID:-} 2>/dev/null || true; wlan_down' EXIT
if [ "${WLAN:-1}" = 1 ] && [ -n "$WLAN_TUN" ] && [ "${HOSTBRIDGE:-1}" = 1 ]; then
    if wlan_up; then
        # the daemon's wlan service: HOSTBRIDGE_WLAN_GW = Linux's end (its DHCP router); DNS: WLAN_DNS, else the gateway
        # relays to Linux's resolver (tools/hostbridge/services/wlan.py DnsRelay)
        WLANENV="HOSTBRIDGE_WLAN_TUN=$WLAN_TUN HOSTBRIDGE_WLAN_PHONE=$WLAN_PHONE HOSTBRIDGE_WLAN_GW=${WLAN_HOST%/*} HOSTBRIDGE_WLAN_DNS=$WLAN_DNS"
        echo "qembian: Wi-Fi data on $WLAN_TUN ($WLAN_HOST, phone $WLAN_PHONE, DNS ${WLAN_DNS:-relayed by the gateway}, NAT $WLAN_FW)"
    else
        echo "run.sh: Wi-Fi data set-up failed: the phone joins networks but has no data over them (WLAN=0 skips the attempt)"
        wlan_down
    fi
fi
# the host bridge's daemon (docs/hosted-eka2/host-bridge.md, tools/hostbridge): Linux handlers (--mode real) behind the
# phone's hostbridge.ldd; log $RUN/hostbridge.log. HOSTBRIDGE=0: not started (channels answer KErrNotReady)
if [ "${HOSTBRIDGE:-1}" = 1 ]; then
    if command -v python3 >/dev/null; then
        [ -f "$RUN/hostbridge.log" ] && mv -f "$RUN/hostbridge.log" "$RUN/hostbridge.log.1"
        # HOST_* (the host profile) for its services too: power reads HOST_BATTERY / HOST_CHARGER
        # GLCHAN: the light service asks the GL server for the panel power (screen off/on) through the channel
        # IDENT: HOST_WLAN_MAC etc.: the wlan service addresses the station by the MAC the 808 uses (H-wlan-hostbridge)
        # WLANENV: HOSTBRIDGE_WLAN_TUN/PHONE/GW/DNS, the Wi-Fi data path (empty: WLAN=0 or the set-up failed)
        env @HOSTENV@ $IDENT $WLANENV $( [ "$GL" = 1 ] && echo "GLCHAN=$RUN/gl.chan" ) python3 "$B/tools/hostbridge/hostbridged.py" --socket "$RUN/hostbridge.sock" --mode real \
            --log "$RUN/hostbridge.log" > /dev/null 2>&1 &
        HBPID=$!
        # the modemstate service's file (ModemManager's SIM/radio) -> the fake modem's ch 35 answers (H-modemstate)
        ENVV="$ENVV HOST_BRIDGE_SOCKET=$RUN/hostbridge.sock HOST_MODEMSTATE=$RUN/modemstate"
    else
        echo "run.sh: no python3: the host bridge's daemon is not started (apk add python3)"
    fi
fi
# packet data (docs/hostbridge/net.md (c1)): the fake modem's data channel to a TUN, NAT to whatever network Linux has
# (Wi-Fi, its own cellular). The phone then has the virtual SIM (test network "qembian"): the kernel puts it in when
# HOST_NET_TUN is set. Host profile [host] net_*; NET=0: no TUN, no SIM, no packet data. Removed again at exit.
NET_TUN=@NET_TUN@
NET_HOST=@NET_HOST@
NET_PHONE=@NET_PHONE@
NET_DNS=${NET_DNS:-@NET_DNS@}
NET_ON=
NET_FWD=
NET_FW=
net_tun() {     # $1 = 1 make the persistent TUN, 0 remove it
    tun_dev "$NET_TUN" "$1"
}
net_down() {
    [ -n "$NET_ON" ] || return 0
    set +e
    if [ "$NET_FW" = nft ]; then
        nft delete table ip qembian 2>/dev/null
        for h in $(nft -a list chain inet filter forward 2>/dev/null | sed -n 's/.*comment "qembian".*# handle \([0-9]*\)/\1/p'); do
            nft delete rule inet filter forward handle "$h"
        done
    elif [ "$NET_FW" = iptables ]; then
        iptables -t nat -D POSTROUTING -s "$NET_PHONE" ! -o "$NET_TUN" -j MASQUERADE
        iptables -D FORWARD -i "$NET_TUN" -j ACCEPT
        iptables -D FORWARD -o "$NET_TUN" -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT
    fi 2>/dev/null
    net_tun 0 2>/dev/null
    [ -n "$NET_FWD" ] && echo "$NET_FWD" > /proc/sys/net/ipv4/ip_forward
    NET_ON=
    NET_FWD=
}
net_up() {
    net_tun 0 2>/dev/null; nft delete table ip qembian 2>/dev/null    # what a run that died left behind
    NET_ON=1
    net_tun 1 && ip addr add "$NET_HOST" dev "$NET_TUN" && ip link set "$NET_TUN" up || return 1
    NET_FWD=$(cat /proc/sys/net/ipv4/ip_forward)
    echo 1 > /proc/sys/net/ipv4/ip_forward
    if command -v nft >/dev/null; then
        NET_FW=nft
        printf 'table ip qembian {\n chain post { type nat hook postrouting priority 100; ip saddr %s oifname != "%s" masquerade; }\n}\n' \
            "$NET_PHONE" "$NET_TUN" | nft -f - || return 1
        # a distribution firewall that drops forwarded packets (an inet filter forward chain with policy drop) would
        # drop the phone's: accept them there too (an accept in our own table does not override its drop)
        if nft list chain inet filter forward >/dev/null 2>&1; then
            nft insert rule inet filter forward iifname "$NET_TUN" accept comment '"qembian"'
            nft insert rule inet filter forward oifname "$NET_TUN" ct state established,related accept comment '"qembian"'
        fi
    elif command -v iptables >/dev/null; then
        NET_FW=iptables
        iptables -t nat -A POSTROUTING -s "$NET_PHONE" ! -o "$NET_TUN" -j MASQUERADE || return 1
        iptables -I FORWARD -i "$NET_TUN" -j ACCEPT
        iptables -I FORWARD -o "$NET_TUN" -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT
    else
        echo "run.sh: neither nft nor iptables: no NAT"; return 1
    fi
    # the phone's resolver: the profile's (NET_DNS=), else Linux's first one that is not a local stub (NetworkManager
    # writes the network's own servers there)
    [ -n "$NET_DNS" ] || NET_DNS=$(host_dns)
    [ -n "$NET_DNS" ] || echo "run.sh: no resolver in /etc/resolv.conf that the phone can reach (only a local stub?): set NET_DNS="
    return 0
}
# packet data's clean-up before Wi-Fi's (the reverse of the set-up): each puts back the ip_forward it found
trap 'kill ${GLPID:-} ${HBPID:-} 2>/dev/null || true; net_down; wlan_down' EXIT
trap 'exit 130' INT TERM
if [ "${NET:-1}" = 1 ] && [ -n "$NET_TUN" ]; then
    if net_up; then
        # incoming SMS for the virtual SIM: ./run.sh provision (the Internet access point)
        rm -f "$RUN/sms.fifo"; mkfifo -m 600 "$RUN/sms.fifo"
        ENVV="$ENVV HOST_NET_TUN=$NET_TUN HOST_NET_PHONE=$NET_PHONE HOST_NET_DNS=$NET_DNS HOST_SMS_FIFO=$RUN/sms.fifo"
        echo "qembian: packet data on $NET_TUN ($NET_HOST, phone $NET_PHONE, DNS ${NET_DNS:-none}, NAT $NET_FW)"
    else
        echo "run.sh: packet data set-up failed: the phone starts without it (NET=0 skips the attempt)"
        net_down
    fi
fi
cd "$RUN"
echo "qembian: $DEVICE starting; log $RUN/phone.log; window: $0 view"
env -i $ENVV "$B/t/kn_efile" > "$RUN/phone.log" 2>&1
'''


def keys_txt(device):
    """'name 0xscan' per key of the device's keymap (tools/device.py qemu_keymap lines 'host 0xscan   # name')"""
    sys.path.insert(0, os.path.join(ROOT, 'tools'))
    import device as devmodel
    lines = []
    for line in devmodel.qemu_keymap(devmodel.load(device)):
        m = re.match(r'\S+ (0x[0-9a-fA-F]+)\s+#\s*(\S+)', line)
        if m:
            lines.append('%s %s\n' % (m.group(2), m.group(1)))
    return ''.join(lines)


def bundle_variant(host):
    """platform/hosts/<host>.toml [bundle] rom_variant: the ROM variant this Linux phone runs (None: the default ROM).
    The Pixel's is `pixel`: the 808 with the host-bridge replacements that are opt-in in QEMU (docs/hostbridge/*.md)"""
    if not host:
        return None
    import tomllib
    p = os.path.join(ROOT, 'platform', 'hosts', host + '.toml')
    return tomllib.load(open(p, 'rb')).get('bundle', {}).get('rom_variant') if os.path.exists(p) else None


def host_env(host):
    """platform/hosts/<host>.toml [host] -> 'HOST_BACKLIGHT=/sys/... HOST_HAPTICS=...' (empty without --host)"""
    if not host:
        return ''
    import shlex, tomllib
    p = os.path.join(ROOT, 'platform', 'hosts', host + '.toml')
    if not os.path.exists(p):
        raise SystemExit('no host profile %s' % p)
    h = tomllib.load(open(p, 'rb')).get('host', {})
    return ' '.join('HOST_%s=%s' % (k.upper(), shlex.quote(str(v))) for k, v in sorted(h.items())
                    if k not in ('model',) and not k.startswith('net_') and k not in WLAN_DEFAULTS and v not in (None, ''))


NET_DEFAULTS = {'net_tun': '', 'net_host': '10.0.2.2/24', 'net_phone': '10.0.2.15', 'net_dns': ''}


def host_net(host):
    """platform/hosts/<host>.toml [host] net_* -> run.sh's NET_* values (run.sh sets up the TUN and passes HOST_NET_*
    to the kernel only when it worked; no net_tun = no packet data)"""
    h = {}
    if host:
        import tomllib
        h = tomllib.load(open(os.path.join(ROOT, 'platform', 'hosts', host + '.toml'), 'rb')).get('host', {})
    v = {k: str(h.get(k, d)) for k, d in NET_DEFAULTS.items()}
    if v['net_tun'] and not re.fullmatch(r'[A-Za-z0-9_.-]{1,15}', v['net_tun']):
        raise SystemExit('host profile: net_tun %r is not an interface name (1-15 characters)' % v['net_tun'])
    for k in ('net_phone', 'net_dns'):
        if v[k] and not re.fullmatch(r'(\d{1,3}\.){3}\d{1,3}', v[k]):
            raise SystemExit('host profile: %s %r is not a dotted IPv4 address' % (k, v[k]))
    if not re.fullmatch(r'(\d{1,3}\.){3}\d{1,3}/\d{1,2}', v['net_host']):
        raise SystemExit('host profile: net_host %r is not ADDRESS/PREFIX' % v['net_host'])
    return v


# the Wi-Fi data path's TUN (run.sh wlan_up; the bridge's wlan service: HOSTBRIDGE_WLAN_TUN/PHONE/GW/DNS). Its own
# interface and subnet: packet data's (net_*) can be up at the same time. Not HOST_* for the kernel (host_env)
WLAN_DEFAULTS = {'wlan_tun': '', 'wlan_host': '10.0.4.1/24', 'wlan_phone': '10.0.4.15', 'wlan_dns': ''}


def host_wlan(host):
    """platform/hosts/<host>.toml [host] wlan_tun/wlan_host/wlan_phone/wlan_dns -> run.sh's WLAN_* values (no wlan_tun
    = no Wi-Fi data path). Refuses what cannot work: a bad name or address, the phone outside Linux's subnet or on its
    address, the same interface or an overlapping subnet as packet data's TUN (both are routes on Linux)"""
    h = {}
    if host:
        import tomllib
        h = tomllib.load(open(os.path.join(ROOT, 'platform', 'hosts', host + '.toml'), 'rb')).get('host', {})
    return wlan_values(h, host_net(host))


def wlan_values(h, net):
    """host_wlan for a [host] table h and packet data's values net (host_net)"""
    import ipaddress
    v = {k: str(h.get(k, d)) for k, d in WLAN_DEFAULTS.items()}
    if not v['wlan_tun']:
        return v
    if not re.fullmatch(r'[A-Za-z0-9_.-]{1,15}', v['wlan_tun']):
        raise SystemExit('host profile: wlan_tun %r is not an interface name (1-15 characters)' % v['wlan_tun'])
    try:
        me = ipaddress.ip_interface(v['wlan_host'])
        phone = ipaddress.ip_address(v['wlan_phone'])
        if v['wlan_dns']:
            ipaddress.ip_address(v['wlan_dns'])
    except ValueError as e:
        raise SystemExit('host profile: wlan_*: %s' % e)
    if me.version != 4 or '/' not in v['wlan_host']:
        raise SystemExit('host profile: wlan_host %r is not IPv4 ADDRESS/PREFIX' % v['wlan_host'])
    if phone not in me.network or phone == me.ip or phone in (me.network.network_address,
                                                              me.network.broadcast_address):
        raise SystemExit('host profile: wlan_phone %s is not a host of wlan_host %s (other than Linux\'s end)'
                         % (phone, v['wlan_host']))
    if net['net_tun']:
        if net['net_tun'] == v['wlan_tun']:
            raise SystemExit('host profile: wlan_tun and net_tun are both %r: Wi-Fi and packet data need their own TUN'
                             % v['wlan_tun'])
        if ipaddress.ip_interface(net['net_host']).network.overlaps(me.network):
            raise SystemExit('host profile: wlan_host %s overlaps net_host %s: Linux could not route both TUNs'
                             % (v['wlan_host'], net['net_host']))
    return v


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--rom', default=os.environ.get('SYBORG_DEVICE', 'nokia-n95-8gb-rm320'))
    ap.add_argument('--host', help='host profile platform/hosts/<id>.toml (e.g. google-sargo): HOST_* env for the '
                                   'Linux device bridges (docs/hosted-eka2/phone-services.md)')
    ap.add_argument('--variant', help='ROM variant of the device profile (tools/device.py build --variant V first); '
                                      'default: the host profile\'s [bundle] rom_variant (google-sargo: pixel)')
    ap.add_argument('--out')
    ap.add_argument('--tar', help='also pack the bundle into this tar (sparse)')
    a = ap.parse_args()
    out = a.out or os.path.join(ROOT, 'build/hosted/bundle', a.rom)
    os.makedirs(out, exist_ok=True)
    # 1. the phone program, built for this device (htest's per-device build)
    r = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/hosted/htest.py'), '--rom', a.rom, '--build-only'],
                       capture_output=True, text=True)
    if r.returncode:
        sys.exit('device-bundle: build failed:\n' + r.stdout[-2000:] + r.stderr[-2000:])
    import htest
    exe = os.path.join(htest.OUT, 'dev', a.rom, 't', 'kn_efile')
    if not os.path.exists(exe):
        sys.exit('device-bundle: no %s' % exe)
    variant = a.variant if a.variant is not None else bundle_variant(a.host)
    share, args = htest.rom_setup(a.rom, variant)
    if not share:
        sys.exit('device-bundle: no composed ROM for %s%s (tools/device.py build %s%s)'
                 % (a.rom, ' variant ' + variant if variant else '', a.rom, ' --variant ' + variant if variant else ''))
    if variant:
        print('device-bundle: ROM variant %s' % variant)
    os.makedirs(os.path.join(out, 't'), exist_ok=True)
    shutil.copy2(exe, os.path.join(out, 't', 'kn_efile'))
    open(os.path.join(out, 't', 'nk_rom.args'), 'w').write(args)
    # 2. what the arguments name under /rom, and the drives
    for line in args.splitlines():
        for w in line.split()[1:]:
            if w.startswith('/rom/'):
                copy_sparse(os.path.join(share, w[5:]), os.path.join(out, 'rom', w[5:]))
            elif w.startswith('/seed/'):
                copy_sparse(os.path.join(htest.SEED_SHARE, w[6:]), os.path.join(out, 'seed', w[6:]))
    # the profile's [[board.seed_resets]] off the bundle's seed (808: clockserver's automatic-time switch left off by
    # our first boot; bug clock-not-opened-on-pixel 2026-12-01)
    if os.path.isdir(os.path.join(out, 'seed')):
        sys.path.insert(0, os.path.join(ROOT, 'tools'))
        import device as devmodel
        for img, paths in devmodel.seed_reset_dir(devmodel.load(a.rom), os.path.join(out, 'seed')).items():
            if paths:
                print('device-bundle: seed %s: removed %s' % (img, ', '.join(paths)))
    # 3. the GL server's sources and the flags the profile gives it (phones that compose on the GPU)
    env = dict(os.environ, SYBORG_DEVICE=a.rom)
    qa = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/device.py'), 'qemu-args'], env=env,
                        capture_output=True, text=True).stdout.split()
    gl = any(x.startswith('syborg-gl.identity=') for x in qa)      # the phone has the syborg-gl device
    glargs = []
    # the device's keys for the GL server's panel input (glserver --keys): "name 0xSCAN" from the keymap
    os.makedirs(os.path.join(out, 'gl'), exist_ok=True)
    open(os.path.join(out, 'gl', 'keys.txt'), 'w').write(keys_txt(a.rom))
    import host_panel           # the host's panel (glserver --panel/--idle-brightness/--backlight; lcd without --host)
    import host_buttons         # the host's buttons by evdev name (glserver --buttons; empty without --host)
    open(os.path.join(out, 'gl', 'buttons.txt'), 'w').write(host_buttons.buttons_txt(a.host, a.rom))
    for x in qa:
        for prop, opt in (('identity', '--identity'), ('egl-configs', '--egl-configs'),
                          ('gpu-memory-mb', '--gpu-memory-mb'), ('msaa', '--msaa')):
            if x.startswith('syborg-gl.%s=' % prop):
                v = x.split('=', 1)[1]
                if prop in ('identity', 'egl-configs'):         # files: into the bundle
                    copy_sparse(v, os.path.join(out, 'gl', os.path.basename(v)))
                    v = '"$B/gl/%s"' % os.path.basename(v)
                glargs += [opt, v]
    for d in ('src/hosted/glserver', 'src/syvg', 'src/hosted/include/board'):
        copy_tree(os.path.join(ROOT, d), os.path.join(out, d))
    if gl:
        # scripts/build-syvg.sh compiles the pinned OpenVG reference implementation and the Khronos headers;
        # without them `run.sh build-gl` on the device fails with
        # "cp: can't stat 'external/oss.FCL.sf.os.graphics/openvg/.../sfopenvg'" (bug 2026-11-14, Pixel 3a)
        g = 'external/oss.FCL.sf.os.graphics'
        for sub in ('openvg/openvgrefimplementation/sfopenvg',
                    'openvg/openvginterface/include',
                    'egl/eglinterface/include/1.4'):
            copy_tree(os.path.join(ROOT, g, sub), os.path.join(out, g, sub))
    os.makedirs(os.path.join(out, 'src/qemu-syborg/hw/arm'), exist_ok=True)
    hw = os.path.join(ROOT, 'src/qemu-syborg/hw/arm')
    for f in os.listdir(hw):
        if f.startswith('syborg_gl') or f in ('syborg.h', 'syvg.h', 'vg2_fn.h'):
            shutil.copy2(os.path.join(hw, f), os.path.join(out, 'src/qemu-syborg/hw/arm', f))
    os.makedirs(os.path.join(out, 'scripts'), exist_ok=True)
    for f in ('build-glserver.sh', 'build-syvg.sh'):
        shutil.copy2(os.path.join(ROOT, 'scripts', f), os.path.join(out, 'scripts', f))
    # 4. the window and the device profile it reads (text only)
    ign = shutil.ignore_patterns('__pycache__', '*.pyc', 'ghidra')
    copy_tree(os.path.join(ROOT, 'tools'), os.path.join(out, 'tools'), ignore=ign)
    copy_tree(os.path.join(ROOT, 'platform'), os.path.join(out, 'platform'), ignore=ign)
    copy_tree(os.path.join(ROOT, 'personalities'), os.path.join(out, 'personalities'), ignore=ign)
    model = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/device.py'), 'get', 'device.model'], env=env,
                           capture_output=True, text=True).stdout.strip()
    os.makedirs(os.path.join(out, 'models'), exist_ok=True)
    for f in os.listdir(os.path.join(ROOT, 'models')):
        src = os.path.join(ROOT, 'models', f)
        if os.path.isfile(src):
            shutil.copy2(src, os.path.join(out, 'models', f))
        elif os.path.isdir(src) and (f == model or a.rom.startswith(f)):
            copy_tree(src, os.path.join(out, 'models', f), ignore=ign)
    fbw = next((x.split('=', 1)[1] for x in qa if x.startswith('syborg-fb.width=')), '0')
    fbh = next((x.split('=', 1)[1] for x in qa if x.startswith('syborg-fb.height=')), '0')
    sh = RUN_SH.replace('@DEVICE@', a.rom).replace('@GL@', '1' if gl else '0').replace('@SCREEN@', '%sx%s' % (fbw, fbh)) \
               .replace('@GLARGS@', ' '.join(glargs)).replace('@HOSTENV@', host_env(a.host)) \
               .replace('@PANELARGS@', ' '.join(shlex.quote(x) for x in host_panel.glserver_args(a.host)))
    for k, v in list(host_net(a.host).items()) + list(host_wlan(a.host).items()):
        sh = sh.replace('@%s@' % k.upper(), shlex.quote(v) if v else '')
    open(os.path.join(out, 'run.sh'), 'w').write(sh)
    os.chmod(os.path.join(out, 'run.sh'), 0o755)
    du = subprocess.run(['du', '-sh', out], capture_output=True, text=True).stdout.split()[0]
    print('device-bundle: %s (%s on disk; GL server %s)' % (out, du, 'needed: run.sh build-gl' if gl else 'not needed'))
    if a.tar:
        subprocess.run(['tar', '--sparse', '-C', os.path.dirname(out), '-cf', a.tar, os.path.basename(out)], check=True)
        print('device-bundle: %s (%s)' % (a.tar, subprocess.run(['du', '-sh', a.tar], capture_output=True,
                                                               text=True).stdout.split()[0]))
    return 0


if __name__ == '__main__':
    sys.exit(main())
