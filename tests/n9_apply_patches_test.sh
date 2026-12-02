#!/bin/sh
# tools/hosted/n9/apply-patches.sh on a scratch git tree. Regression (N9 2026-12-02): patch 0004 changed lines 0002
# added, so 0002's "already applied?" reverse check failed and the build tried to apply it again ("patch failed").
# Checked: a stack of two patches touching the same line applies from nothing, again with no change (idempotent), and
# from a tree with only the first one applied.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd); T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
A=$ROOT/tools/hosted/n9/apply-patches.sh
mk() { rm -rf "$T/src"; mkdir -p "$T/src"; git -C "$T/src" init -q; printf 'one\ntwo\nthree\n' > "$T/src/f"; git -C "$T/src" add f; git -C "$T/src" -c user.name=t -c user.email=t@t commit -qm base; }
mk; P=$T/p; mkdir -p $P
printf 'one\ntwo A\nthree\n' > "$T/src/f"; git -C "$T/src" diff > $P/0001-a.patch
printf 'one\ntwo A B\nthree\n' > "$T/src/f"; git -C "$T/src" diff > $P/0002-b.tmp
git -C "$T/src" checkout -q f
# 0002 as a patch on top of 0001
git -C "$T/src" apply $P/0001-a.patch; git -C "$T/src" add f; git -C "$T/src" -c user.name=t -c user.email=t@t commit -qm a
printf 'one\ntwo A B\nthree\n' > "$T/src/f"; git -C "$T/src" diff > $P/0002-b.patch; rm $P/0002-b.tmp
want='one
two A B
three'
fails=0
check() { if [ "$(cat "$T/src/f")" = "$want" ]; then echo "  ok $1"; else echo "  FAIL $1: $(cat "$T/src/f" | tr '\n' '|')"; fails=$((fails+1)); fi; }
mk; sh $A "$T/src" $P >/dev/null; check "from nothing: both applied"
sh $A "$T/src" $P >/dev/null 2>&1 || { echo "  FAIL second run errors"; fails=$((fails+1)); }; check "again: nothing re-applied"
mk; git -C "$T/src" apply $P/0001-a.patch; sh $A "$T/src" $P >/dev/null; check "with the first applied: only the second"
mk; (cd "$T" && sh $A src p >/dev/null); check "relative paths (git -C runs in the tree)"
[ $fails = 0 ] && echo "n9_apply_patches_test: PASS" || { echo "n9_apply_patches_test: $fails FAILED"; exit 1; }
