#!/usr/bin/env bash
# tools/hosted/pixel/deploy.sh: build the 808 bundle for the Pixel 3a and deploy + start it over USB ssh (from the PC).
#
#   tools/hosted/pixel/deploy.sh                 preflight, build, sync, build-gl, restart, wait for the home screen
#   tools/hosted/pixel/deploy.sh --check         preflight only (what the phone has: python3, rsync, power_supply...)
#   tools/hosted/pixel/deploy.sh --no-build      deploy the bundle already built
#   tools/hosted/pixel/deploy.sh --no-gl         skip the glserver rebuild on the phone
#
# The phone keeps its own drives (run.sh's PERSIST state dir): only the bundle (kernel, ROM, tools) is replaced.
# Phone access: docs/hosted-eka2/pixel-3a.md (USB network; PHONE / KEY override the defaults below).
# Manual test checklist after a deploy: docs/hosted-eka2/phone-services.md "Manual test checklist".
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
PHONE="${PHONE:-user@172.16.42.1}"
KEY="${KEY:-$HOME/.ssh/pixel3a}"
ROM="${ROM:-nokia-808-rm807}"
HOSTP="${HOSTP:-google-sargo}"
BUNDLE="$ROOT/build/hosted/bundle/$ROM"
DEST="/opt/qembian/$ROM"
SSH=(ssh -i "$KEY" -o ConnectTimeout=5 -o BatchMode=yes "$PHONE")
CHECK=0; BUILD=1; GL=1
for a in "$@"; do
    case "$a" in
    --check) CHECK=1 ;; --no-build) BUILD=0 ;; --no-gl) GL=0 ;;
    -h|--help) sed -n 2,13p "$0"; exit 0 ;;
    *) echo "deploy: unknown option $a"; exit 2 ;;
    esac
done

say() { printf '\n== %s\n' "$*"; }

say "phone reachable ($PHONE)"
"${SSH[@]}" true || { echo "deploy: no ssh to $PHONE (USB cable? docs/hosted-eka2/pixel-3a.md)"; exit 1; }

say "preflight on the phone"
"${SSH[@]}" 'sh -s' <<'EOF'
ok() { printf '  %-28s %s\n' "$1" "$2"; }
ok python3 "$(command -v python3 || echo 'MISSING: sudo apk add python3 (hostbridged: battery service)')"
ok rsync "$(command -v rsync || echo 'missing (sparse copies slower): sudo apk add rsync')"
ok "g++ pkgconf patch" "$(for t in g++ pkgconf patch; do command -v $t >/dev/null || printf '%s ' "MISSING:$t"; done; echo '(needed by run.sh build-gl)')"
ok qembian.service "$(systemctl is-enabled qembian 2>/dev/null)/$(systemctl is-active qembian 2>/dev/null) (install: tools/hosted/pixel/install.sh)"
ok backlight "$(ls /sys/class/backlight 2>/dev/null | tr '\n' ' ')"
echo "  power_supply:"
for p in /sys/class/power_supply/*; do
    [ -e "$p" ] || continue
    printf '    %-26s type=%s status=%s capacity=%s online=%s\n' "$(basename $p)" "$(cat $p/type 2>/dev/null)" \
        "$(cat $p/status 2>/dev/null)" "$(cat $p/capacity 2>/dev/null)" "$(cat $p/online 2>/dev/null)"
done
ok haptics "$(grep -l 'drv2624' /sys/class/input/event*/device/name 2>/dev/null | head -1 || echo 'drv2624 not found')"
grep -A6 'drv2624' /proc/bus/input/devices 2>/dev/null | grep -E '^B: FF=' | sed 's/^/    /'
EOF
echo "  (host profile: $ROOT/platform/hosts/$HOSTP.toml; fix battery/charger there if the names above differ)"
[ "$CHECK" = 1 ] && exit 0

if [ "$BUILD" = 1 ]; then
    say "build the bundle ($ROM, host $HOSTP)"
    python3 "$ROOT/tools/hosted/device-bundle.py" --rom "$ROM" --host "$HOSTP" --out "$BUNDLE"
fi
[ -x "$BUNDLE/run.sh" ] || { echo "deploy: no bundle at $BUNDLE"; exit 1; }

say "sync the bundle to $DEST (sparse; the phone's drives in the state dir stay)"
"${SSH[@]}" "sudo mkdir -p $DEST && sudo chown \$(id -u):\$(id -g) $DEST"
# The seed drives (~9 GB sparse) are only read by run.sh when the phone's state dir has no drives yet: skip them
# when it has (bug 2026-11-29: every deploy to a new directory sent the whole 8 GB seed again). SEED=1 forces them.
EXCL=()
if [ "${SEED:-0}" != 1 ] && "${SSH[@]}" "sudo sh -c 'ls /var/lib/qembian/$ROM/nvmemory*.img' >/dev/null 2>&1"; then
    EXCL=(--exclude /seed/); echo "  the phone has its drives (/var/lib/qembian/$ROM): seed/ not sent"
fi
if "${SSH[@]}" 'command -v rsync >/dev/null'; then
    # the phone's own products are not the bundle's: build/ (run.sh build-gl, as root) and Python caches; excluded, so
    # --delete keeps them (bug 2026-12-01: every deploy after the first build-gl failed with rsync code 23, Permission denied)
    rsync -aS --delete --exclude /build/ --exclude __pycache__/ "${EXCL[@]}" -e "ssh -i $KEY -o BatchMode=yes" "$BUNDLE/" "$PHONE:$DEST/"
else
    tar -C "$BUNDLE" --sparse ${EXCL:+--exclude=./seed} -cf - . | "${SSH[@]}" "tar -C $DEST -xf -"
fi
"${SSH[@]}" "sudo ln -sfn $DEST /opt/qembian/current && readlink /opt/qembian/current"

say "the services' Linux packages (camera: libcamera, GStreamer; installed when missing)"
# bug camera-pkgs-never-installed: they were only in install.sh, which a deploy never ran
"${SSH[@]}" "sudo sh $DEST/tools/hosted/pixel/host-packages.sh" | sed 's/^/  /'

if [ "$GL" = 1 ]; then
    say "rebuild the GL server on the phone (glserver changed: panel power)"
    "${SSH[@]}" "cd $DEST && sudo ./run.sh build-gl" | tail -5
fi

say "restart the phone"
"${SSH[@]}" 'sudo systemctl daemon-reload; if systemctl is-enabled qembian >/dev/null 2>&1; then sudo systemctl restart qembian; else sudo /usr/local/bin/qembian-mode symbian; fi'

say "wait for the home screen (up to 150 s)"
"${SSH[@]}" 'sh -s' <<'EOF'
for i in $(seq 150); do
    if sudo grep -a -q -E "101f8766/0*46 = (104|110)" /run/qembian/phone.log 2>/dev/null; then
        echo "  home screen after ${i}s"; break; fi
    if ! systemctl is-active qembian >/dev/null; then echo "  qembian.service stopped"; break; fi
    sleep 1
done
echo "  deaths so far:"; sudo grep -a -E 'Panic|Killed' /run/qembian/phone.log 2>/dev/null | tail -6 | sed 's/^/    /'
echo "  host-bridge:"; sudo tail -5 /run/qembian/hostbridge.log 2>/dev/null | sed 's/^/    /'
echo "  logs on the phone: /run/qembian/phone.log, gl.log, hostbridge.log"
EOF
echo
echo "deploy: done. Manual checks: docs/hosted-eka2/phone-services.md \"Manual test checklist\"."
