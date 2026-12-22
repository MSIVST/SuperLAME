#!/usr/bin/env bash
# Final link: frontend (+ dr_flac) + dispatch shim against all FOUR prefixed
# engines (znver5/znver4/znver3/x86-64) into one binary with CPUID selection.
#
# Paths derive from $ROOT (holds superlame-mt/ sources, lame-4.1/, mpg123-*/,
# r8brain/, and build/). Override by exporting ROOT. The frontend source dir is
# $MT (defaults to the repository src directory).
set -u
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="${ROOT:-$(cd "$SCRIPT_DIR/../.." && pwd)}"
MT="${MT:-$SCRIPT_DIR/../src}"
LAMEINC="$ROOT/lame-4.1/include"
MPG123LIB="$ROOT/build/mpg123-cmake/src/libmpg123/libmpg123.lib"
ZV5="$ROOT/build/dispatch/znver5/libmp3lame.a"
ZV4="$ROOT/build/dispatch/znver4/libmp3lame.a"
L3V="$ROOT/build/dispatch/znver3/libmp3lame.a"
LSSE="$ROOT/build/dispatch/sse2/libmp3lame.a"
OUT="$ROOT/build/final"; mkdir -p "$OUT"

MPG123INC="$ROOT/mpg123-1.34.1/src/include"
CRT="-D_DLL -D_MT -Xclang --dependent-lib=msvcrt"
# The frontend and dr_flac parse untrusted files, so they get stack cookies
# (/GS) and Control Flow Guard checks; the link marks the image CFG-aware.
# The engines only see PCM the frontend has read, and are left as they are.
HARDEN="-fstack-protector-strong -Xclang -cfguard"
# Use baseline x86-64 instructions in the frontend and dispatch code.
R8BRAIN="$ROOT/r8brain"
CXXFLAGS="-std=c++17 -O2 -march=x86-64 $CRT $HARDEN -I$MT -I$LAMEINC -I$MPG123INC -I$R8BRAIN -Wall -Wno-unused-parameter"

echo "=== Compiling frontend + dispatch ==="
fail=0
for s in mp3frame repacker worker main lame_dispatch; do
  if ! clang++ $CXXFLAGS -c "$MT/$s.cpp" -o "$OUT/$s.o" 2>"$OUT/$s.err"; then
    echo "FAILED: $s.cpp"; head -25 "$OUT/$s.err"; fail=1
  fi
done
# r8brain resampler: two -O3 TUs (SSE2 baseline + AVX2/FMA), dispatched by CPUID.
R8FLAGS="-std=c++17 -O3 $CRT $HARDEN -I$MT -I$LAMEINC -I$MPG123INC -I$R8BRAIN -Wall -Wno-unused-parameter"
if ! clang++ $R8FLAGS -march=x86-64 -c "$MT/resample_sse2.cpp" -o "$OUT/resample_sse2.o" 2>"$OUT/resample_sse2.err"; then
  echo "FAILED: resample_sse2.cpp"; head -25 "$OUT/resample_sse2.err"; fail=1
fi
if ! clang++ $R8FLAGS -march=x86-64 -mavx2 -mfma -c "$MT/resample_avx2.cpp" -o "$OUT/resample_avx2.o" 2>"$OUT/resample_avx2.err"; then
  echo "FAILED: resample_avx2.cpp"; head -25 "$OUT/resample_avx2.err"; fail=1
fi
[ $fail -eq 1 ] && { echo "compile failed"; exit 1; }

# dr_flac implementation: one C TU (~530KB header). Portable (runtime SIMD),
# so a single generic-arch object is fine.
CFLAGS_FLAC="-O2 -march=x86-64 $CRT $HARDEN -Wall -Wno-unused-function -Wno-unused-parameter"
if ! clang $CFLAGS_FLAC -c "$MT/dr_flac_impl.c" -o "$OUT/dr_flac_impl.o" 2>"$OUT/dr_flac_impl.err"; then
  echo "FAILED: dr_flac_impl.c"; head -25 "$OUT/dr_flac_impl.err"; exit 1
fi

# Windows resource: application icon + version info. llvm-rc emits a COFF .res;
# clang links it directly. Non-fatal if llvm-rc is missing (icon just omitted).
RESOBJ=""
if command -v llvm-rc >/dev/null 2>&1; then
  if llvm-rc -fo "$OUT/superlame.res" "$MT/res/superlame.rc" >"$OUT/rc.log" 2>&1; then
    RESOBJ="$OUT/superlame.res"
    echo "  [res] icon + version info compiled"
  else
    echo "  [res] WARNING: llvm-rc failed; building without icon"; cat "$OUT/rc.log" | head -5
  fi
else
  echo "  [res] llvm-rc not found; building without icon"
fi

EXENAME="SuperLAME-1.2.1.exe"
echo "=== Linking $EXENAME (four engines) ==="
# LAME 4.1's run-time CPU test (__builtin_cpu_supports) needs compiler-rt's __cpu_model.
RTLIB="$(clang --rtlib=compiler-rt -print-libgcc-file-name)"
SYSLIBS="-Xlinker /guard:cf -lshlwapi -lshell32 -Xlinker /nodefaultlib:libucrt.lib -Xlinker /nodefaultlib:libcmt.lib"
clang++ $CXXFLAGS "$OUT"/mp3frame.o "$OUT"/repacker.o "$OUT"/worker.o "$OUT"/main.o "$OUT"/lame_dispatch.o "$OUT"/resample_sse2.o "$OUT"/resample_avx2.o "$OUT"/dr_flac_impl.o $RESOBJ \
  "$ZV5" "$ZV4" "$L3V" "$LSSE" "$MPG123LIB" "$RTLIB" $SYSLIBS -o "$OUT/$EXENAME" 2>"$OUT/link.err" \
  && echo "LINK OK: $OUT/$EXENAME" \
  || { echo "LINK FAILED:"; grep -iE 'error|unresolved|multiply' "$OUT/link.err" | head -25; exit 1; }
# Keep a stable superlame-mt.exe name too (test harnesses reference it).
cp -f "$OUT/$EXENAME" "$OUT/superlame-mt.exe" 2>/dev/null || true
