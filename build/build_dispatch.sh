#!/usr/bin/env bash
# Build the four prefixed libmp3lame engines for the CPUID-dispatch fat binary:
#   znver5 __zv5_ / znver4 __zv4_ (AVX-512) / znver3 __l3v_ (AVX2) / x86-64 __lsse_ (SSE2)
# A CPUID check at startup selects which engine the workers use.
#
# Paths are derived from $ROOT (the directory that holds lame-4.1/, mpg123-*/,
# r8brain/, and the build/ output dir). Override by exporting ROOT, e.g.:
#   ROOT=/path/to/deps bash build/build_dispatch.sh
#
# LAME 4.1 carries its own vector routines (SSE2 / AVX2 / AVX-512) and picks one
# at run time; configure would define HAVE_{SSE2,AVX2,AVX512}_INTRINSICS, so they
# are added to config.h here. The routines mark their functions with
# __attribute__((target(...))) only under __GNUC__, which clang targeting MSVC
# does not define, so each vector file gets its ISA as a per-file flag instead:
# the fallback 4.1's configure uses itself (VECTOR_*_FLAGS). Those files hold
# nothing but vector code and are only called after the run-time CPU test.
#
# build_lame_reference.sh sources this file for compile_lame, so the stock lame
# it builds for the parity test is compiled exactly like an engine.
set -u
# Default ROOT to the repo's parent (deps sit alongside the checkout); override
# by exporting ROOT to wherever lame-4.1/, mpg123-*/, r8brain/ and build/ live.
ROOT="${ROOT:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
SRC="$ROOT/lame-4.1"
MPG123INC="$ROOT/mpg123-1.34.1/src/include"
B="$ROOT/build"
CRT="-D_DLL -D_MT -Xclang --dependent-lib=msvcrt"
SOURCES="VbrTag bitstream encoder fft gain_analysis id3tag lame newmdct presets psymodel quantize quantize_pvt reservoir set_get tables takehiro util vbrquantize version mpglib_interface"
VEC_SSE2="xmm_quantize_sub xmm_choose_table xmm_quantize_lines xmm_calc_sfb_noise"
VEC_AVX2="avx2_choose_table avx2_quantize_lines"
VEC_AVX512="avx512_quantize_lines"
VECDEF="#define HAVE_SSE2_INTRINSICS 1
#define HAVE_AVX2_INTRINSICS 1
#define HAVE_AVX512_INTRINSICS 1"

# compile_lame OUT MARCH: config.h in OUT, libmp3lame objects in OUT/obj.
# LAME_CF holds the C flags used, for compiling further sources the same way.
compile_lame () {
  local OUT="$1" march="$2"
  rm -rf "$OUT/obj"; mkdir -p "$OUT/obj"
  cp "$(dirname "${BASH_SOURCE[0]}")/lame-config.h" "$OUT/config.h" || return 1
  echo "$VECDEF" >> "$OUT/config.h"
  local INC="-I$OUT -I$SRC -I$SRC/include -I$SRC/libmp3lame -I$SRC/mpglib -I$MPG123INC"
  # -ffast-math as in upstream's gcc/clang release flags; 4.1's NaN/infinity
  # tests read the bits through a volatile so the compiler keeps them.
  # (-fomit-frame-pointer, upstream's other flag, is already this target's default.)
  LAME_CF="-O3 -ffast-math -march=$march $CRT -DHAVE_CONFIG_H -DSTDC_HEADERS -Wno-implicit-function-declaration -Wno-deprecated-non-prototype -Wno-pointer-sign -Wno-error=incompatible-pointer-types $INC"
  local s isa
  for s in $SOURCES; do
    clang $LAME_CF -c "$SRC/libmp3lame/$s.c" -o "$OUT/obj/$s.o" 2>"$OUT/obj/$s.err" || { echo "  FAIL $s"; head -5 "$OUT/obj/$s.err"; return 1; }
  done
  for isa in "-msse2:$VEC_SSE2" "-mavx2:$VEC_AVX2" "-mavx512f -mavx512vl -mavx512bw -mavx512dq:$VEC_AVX512"; do
    for s in ${isa#*:}; do
      clang $LAME_CF ${isa%%:*} -c "$SRC/libmp3lame/vector/$s.c" -o "$OUT/obj/$s.o" 2>"$OUT/obj/$s.err" || { echo "  FAIL vector/$s"; head -5 "$OUT/obj/$s.err"; return 1; }
    done
  done
}

build_engine () {
  local name="$1" march="$2" prefix="$3"
  local OUT="$D/$name"
  echo "  [$name] compiling @ -march=$march"
  compile_lame "$OUT" "$march" || return 1
  # Build ONE global rename map of every symbol DEFINED anywhere in this engine
  # (LAME's own funcs + data), then apply that SAME map to EVERY object. This
  # renames both definitions and internal cross-references consistently, while
  # leaving undefined CRT/mpg123 imports untouched (they're not in the map).
  for o in "$OUT"/obj/*.o; do
    llvm-nm --defined-only "$o" 2>/dev/null | awk '{print $NF}'
  done | sort -u | awk -v p="$prefix" 'NF{print $0" "p$0}' > "$OUT/rename.map"
  echo "  [$name] rename map: $(wc -l < "$OUT/rename.map") symbols"
  for o in "$OUT"/obj/*.o; do
    llvm-objcopy --redefine-syms="$OUT/rename.map" "$o"
  done
  rm -f "$OUT/libmp3lame.a"
  llvm-ar rcs "$OUT/libmp3lame.a" "$OUT"/obj/*.o
  echo "  [$name] lib: $(ls -la $OUT/libmp3lame.a|awk '{print $5}') bytes (prefix $prefix)"
}

[ "${BASH_SOURCE[0]}" = "$0" ] || return 0   # sourced: compile_lame only

# The engines carry one patch on LAME 4.1: --cbr-keep-bit-budget, off unless the
# frontend sets it. The stock lame.exe for the parity test is built from $SRC
# as it is (build_lame_reference.sh returns above), so parity still means stock.
P="$B/lame-4.1-superlame"
rm -rf "$P" && cp -a "$SRC" "$P" \
  && patch -d "$P" -p1 --quiet < "$(dirname "${BASH_SOURCE[0]}")/../patches/lame41-cbr-keep-bit-budget.diff" \
  || { echo "could not patch LAME 4.1 in $P"; exit 1; }
SRC="$P"

D="$B/dispatch"; mkdir -p "$D"
echo "=== Building four LAME 4.1 engines (znver5 / znver4 / znver3 / sse2) ==="
build_engine "znver5" "znver5" "__zv5_"  || exit 1
build_engine "znver4" "znver4" "__zv4_"  || exit 1
build_engine "znver3" "znver3" "__l3v_"  || exit 1
build_engine "sse2"   "x86-64" "__lsse_" || exit 1
echo "=== engines built ==="
