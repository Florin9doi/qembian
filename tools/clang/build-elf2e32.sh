#!/usr/bin/env bash
# Builds elf2e32_next for tools/clang/symbian-clang.sh: the commit pinned in sources.lock with
# patches/elf2e32_next/*.patch (0003: ld.lld output), as a plain make of the Code::Blocks project's sources.
# Output: build/tools/elf2e32/elf2e32_next (rebuilt when a patch is newer).
#   tools/clang/build-elf2e32.sh [GITDIR]   (a clone of github.com/fedor4ever/elf2e32_next: $ELF2E32_SRC,
#                                            else ~/work/elf2e32_next; else cloned into build/tools/elf2e32)
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
COMMIT=6a1d311f54098d2e41e43c2117bfbfe08ba00f11      # sources.lock
URL=https://github.com/fedor4ever/elf2e32_next.git
OUT="$ROOT/build/tools/elf2e32"
GIT="${1:-${ELF2E32_SRC:-$HOME/work/elf2e32_next}}"
mkdir -p "$OUT"
if ! git -C "$GIT" cat-file -e "$COMMIT^{commit}" 2>/dev/null; then
  GIT="$OUT/clone"; [ -d "$GIT/.git" ] || git clone -q "$URL" "$GIT"
  git -C "$GIT" cat-file -e "$COMMIT^{commit}" || git -C "$GIT" fetch -q origin
fi
SRC="$OUT/src"
rm -rf "$SRC"; mkdir -p "$SRC"
git -C "$GIT" archive "$COMMIT" | tar -x -C "$SRC"
for p in "$ROOT"/patches/elf2e32_next/*.patch; do patch -s -p1 -d "$SRC" < "$p"; done
FLAGS=(-std=c++14 -O2 -D__EABI__ -fexceptions -fpermissive -include cstdint -w
       -I"$SRC/include" -I"$SRC/lib/e32" -I"$SRC/lib/elf" -I"$SRC/lib/getopt" -I"$SRC/src")
rm -rf "$OUT/o"; mkdir -p "$OUT/o"
objs=(); pids=()
for f in $(cd "$SRC" && find src lib -name '*.cpp' | sort); do
  o="$OUT/o/$(echo "$f" | tr / _).o"; objs+=("$o")
  c++ "${FLAGS[@]}" -c "$SRC/$f" -o "$o" & pids+=($!)
done
cc -O2 -I"$SRC/lib/elf" -I"$SRC/include" -c "$SRC/lib/elf/elf_hash.c" -o "$OUT/o/elf_hash.o"; objs+=("$OUT/o/elf_hash.o")
for p in "${pids[@]}"; do wait "$p"; done
c++ -static-libstdc++ -static-libgcc -o "$OUT/elf2e32_next" "${objs[@]}"
echo "$OUT/elf2e32_next"
