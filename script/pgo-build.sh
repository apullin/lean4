#!/usr/bin/env bash
# Build a profile-guided (PGO) and ThinLTO-optimized stage 1 Lean toolchain.
#
# usage: script/pgo-build.sh <build-root> <training-command> [cmake args...]
#
# 1. configures and builds an instrumented stage 1 in `<build-root>/pgo-gen`,
# 2. runs `<training-command>` (with `bash -c`) with `LEAN_PGO_BIN` set to the instrumented
#    `bin/lean`, collecting profiles in `<build-root>/pgo-profiles`,
# 3. merges the profiles into `<build-root>/lean.profdata`,
# 4. configures and builds the optimized stage 1 in `<build-root>/pgo-use`,
# 5. with `BOLT=1`: instruments `libleanshared.so` of the optimized stage 1 with `llvm-bolt`, runs the
#    training command again, and replaces the library with the result of `llvm-bolt` (the original is
#    kept as `libleanshared.so.prebolt`).
#
# The training command should elaborate a representative workload using `$LEAN_PGO_BIN` (e.g.
# `lake env $LEAN_PGO_BIN ...` on a set of files of a downstream project); it is run with the
# instrumented toolchain's library directory in `LEAN_PGO_LIBDIR`. Every C/C++ translation unit of
# stage 1 is instrumented and optimized: the runtime and kernel (C++), the generated C code of the
# compiler and standard library, and mimalloc.
#
# Requirements: a clang-based build (`clang`/`clang++`, see `CMAKE_C_COMPILER`/`CMAKE_CXX_COMPILER`),
# `lld`, and the `llvm-profdata` of the same LLVM version (`PROFDATA`, default: next to `clang` on
# `PATH`; with `BOLT=1` also `llvm-bolt` and `merge-fdata`, see `BOLT_BIN`). Extra arguments are
# passed to both `cmake` invocations. As the script sets
# `LEAN_EXTRA_LINKER_FLAGS` itself, pass any additional linker flags in the environment variable
# `EXTRA_LINKER_FLAGS` instead of as a `cmake` argument.
set -euo pipefail

if [[ $# -lt 2 ]]; then
  sed -n '2,27p' "$0"
  exit 1
fi

ROOT=$(realpath -m "$1")
TRAIN=$2
shift 2
SRC=$(cd "$(dirname "$0")/.." && pwd)
PROFDATA=${PROFDATA:-$(dirname "$(command -v clang)")/llvm-profdata}
BOLT=${BOLT:-0}
BOLT_BIN=${BOLT_BIN:-$(dirname "$(command -v clang)")}
EXTRA_LINKER_FLAGS=${EXTRA_LINKER_FLAGS:-}
JOBS=${JOBS:-$(nproc)}
LTO_JOBS=${LTO_JOBS:-$JOBS}

RAW=$ROOT/pgo-profiles
PROF=$ROOT/lean.profdata
mkdir -p "$ROOT"

# Profile mismatch warnings are expected for code not covered by the training workload.
PGO_WARN="-Wno-profile-instr-out-of-date -Wno-profile-instr-unprofiled"

configure() {
  local dir=$1 cflags=$2 ldflags=$3
  shift 3
  cmake -S "$SRC" -B "$dir" --preset release \
    -DLEAN_EXTRA_CXX_FLAGS="$cflags" \
    -DLEANC_EXTRA_CC_FLAGS="$cflags" \
    -DLEAN_EXTRA_LINKER_FLAGS="-fuse-ld=lld $ldflags $EXTRA_LINKER_FLAGS" \
    "$@"
}

echo "== [1/4] instrumented build in $ROOT/pgo-gen"
rm -rf "$RAW"
mkdir -p "$RAW"
configure "$ROOT/pgo-gen" "-fprofile-generate=$RAW" "-fprofile-generate=$RAW" "$@"
make -C "$ROOT/pgo-gen" -j"$JOBS"

echo "== [2/4] training: $TRAIN"
LEAN_PGO_BIN=$ROOT/pgo-gen/stage1/bin/lean \
LEAN_PGO_LIBDIR=$ROOT/pgo-gen/stage1/lib/lean \
LLVM_PROFILE_FILE="$RAW/lean-%m.profraw" \
  bash -c "$TRAIN"

echo "== [3/4] merging profiles into $PROF"
"$PROFDATA" merge -o "$PROF" "$RAW"/*.profraw

echo "== [4/4] optimized build in $ROOT/pgo-use"
LTO_LDFLAGS="-flto=thin -Wl,--lto-O3 -Wl,--thinlto-jobs=$LTO_JOBS"
# BOLT needs the relocations in the output to rearrange functions
[[ "$BOLT" == 1 ]] && LTO_LDFLAGS="$LTO_LDFLAGS -Wl,--emit-relocs"
configure "$ROOT/pgo-use" "-fprofile-use=$PROF $PGO_WARN -flto=thin" "$LTO_LDFLAGS" "$@"
make -C "$ROOT/pgo-use" -j"$JOBS"

if [[ "$BOLT" == 1 ]]; then
  echo "== [5/5] BOLT"
  LIB=$ROOT/pgo-use/stage1/lib/lean/libleanshared.so
  FDATA=$ROOT/bolt-profiles
  rm -rf "$FDATA"
  mkdir -p "$FDATA"
  [[ -f "$LIB.prebolt" ]] || cp "$LIB" "$LIB.prebolt"
  "$BOLT_BIN/llvm-bolt" "$LIB.prebolt" -o "$LIB.inst" -instrument \
    -instrumentation-file="$FDATA/prof" -instrumentation-file-append-pid
  # train with the instrumented library in place, restoring the original afterwards
  trap 'cp "$LIB.prebolt" "$LIB"' EXIT
  cp "$LIB.inst" "$LIB"
  LEAN_PGO_BIN=$ROOT/pgo-use/stage1/bin/lean \
  LEAN_PGO_LIBDIR=$ROOT/pgo-use/stage1/lib/lean \
    bash -c "$TRAIN"
  cp "$LIB.prebolt" "$LIB"
  trap - EXIT
  "$BOLT_BIN/merge-fdata" "$FDATA"/prof.*.fdata > "$ROOT/bolt.fdata"
  "$BOLT_BIN/llvm-bolt" "$LIB.prebolt" -o "$LIB.bolt" -data="$ROOT/bolt.fdata" \
    -reorder-blocks=ext-tsp -reorder-functions=cdsort -split-functions -split-all-cold -split-eh \
    -icf=safe -use-gnu-stack
  mv "$LIB.bolt" "$LIB"
  rm -f "$LIB.inst"
fi
echo "== optimized toolchain: $ROOT/pgo-use/stage1"
