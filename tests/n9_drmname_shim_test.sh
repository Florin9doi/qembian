#!/bin/sh
# tools/hosted/n9/drmname-shim.c built for the PC and preloaded into a probe: opens of /dev/dma_heap/system go to
# /dev/dma_heap/$DMAHEAP_AS (N9 2026-12-02: TI's SGX user space allocated scattered pages the OMAP3 display cannot
# scan out; the CMA heap is contiguous), other paths and an unset DMAHEAP_AS are untouched. Skips without libdrm.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd); D=$(mktemp -d); trap 'rm -rf "$D"' EXIT
cc -shared -fPIC -O2 -I/usr/include/libdrm "$ROOT/tools/hosted/n9/drmname-shim.c" -o "$D/shim.so" -ldl -ldrm 2>"$D/err" ||
	{ echo "SKIP: no libdrm to build the shim"; cat "$D/err"; exit 77; }
cat > "$D/probe.c" <<'C'
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
/* the path the shim really opened: /proc/self/fd/N, or the errno when it failed */
int main(int argc, char **argv)
{
    int fd = open(argv[1], O_RDONLY);
    if (fd < 0) { printf("errno %d\n", errno); return 0; }
    char l[64], t[256] = "";
    snprintf(l, sizeof(l), "/proc/self/fd/%d", fd);
    ssize_t n = readlink(l, t, sizeof(t) - 1);
    t[n > 0 ? n : 0] = 0;
    printf("%s\n", t);
    return 0;
}
C
cc -O2 "$D/probe.c" -o "$D/probe"
fail=0
check() { if [ "$1" = "$2" ]; then echo "  ok $3"; else echo "  FAIL $3: got '$1' want '$2'"; fail=1; fi; }
# a path that is not the system heap is not touched
check "$(LD_PRELOAD=$D/shim.so DMAHEAP_AS=x "$D/probe" /dev/null)" /dev/null "other paths pass through"
if [ -d /dev/dma_heap ]; then
	# DMAHEAP_AS=../null: the redirect is visible as /dev/null being opened
	check "$(LD_PRELOAD=$D/shim.so DMAHEAP_AS=../null "$D/probe" /dev/dma_heap/system)" /dev/null "system heap -> DMAHEAP_AS"
	want=$("$D/probe" /dev/dma_heap/system)
	check "$(LD_PRELOAD=$D/shim.so "$D/probe" /dev/dma_heap/system)" "$want" "no DMAHEAP_AS: the system heap itself"
else
	echo "  SKIP redirect checks: no /dev/dma_heap here"
fi
[ $fail = 0 ] && echo "n9_drmname_shim_test: PASS" || { echo "n9_drmname_shim_test: FAILED"; exit 1; }
