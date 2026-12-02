#!/bin/sh
# Apply a directory's *.patch files to a git tree, in name order, once (tools/hosted/n9/build-kernel.sh: the N9 kernel
# patches). They are a stack: a later patch may change lines an earlier one added, so "already applied?" cannot be
# asked per patch (the reverse check of an earlier one fails once a later one changed its lines). The newest patch
# already applied is found by reverse-applying from the top on a scratch copy of the index; only the ones after it
# are applied. Usage: apply-patches.sh SRC_TREE PATCH_DIR
set -eu
SRC=$1; DIR=$(cd "$2" && pwd)          # absolute: git -C runs in the tree
PATCHES=$(ls "$DIR"/*.patch 2>/dev/null || true)
[ -n "$PATCHES" ] || exit 0
n=$(echo "$PATCHES" | grep -c .)
TMPI=$(mktemp); cp "$(git -C "$SRC" rev-parse --absolute-git-dir)/index" "$TMPI"
applied=0; k=$n
for p in $(echo "$PATCHES" | tac); do
	if GIT_INDEX_FILE=$TMPI git -C "$SRC" apply --check -R "$p" 2>/dev/null; then applied=$k; break; fi
	k=$((k - 1))
done
rm -f "$TMPI"
i=0
for p in $PATCHES; do
	i=$((i + 1))
	[ $i -le $applied ] && continue
	git -C "$SRC" apply "$p" || { echo "patch failed: $p"; exit 1; }
done
