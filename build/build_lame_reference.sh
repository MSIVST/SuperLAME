#!/usr/bin/env bash
# Build stock LAME 4.1's own command-line encoder from the same source, with the
# same flags as SuperLAME's x86-64 engine, into $ROOT/build/lame41-ref/lame.exe.
# tests/lame41_parity.ps1 checks that single-threaded SuperLAME on that engine
# writes the same MP3 frames as this lame.exe.
set -u
. "$(dirname "${BASH_SOURCE[0]}")/build_dispatch.sh"
OUT="$B/lame41-ref"
FRONTEND="lame_main main brhist console get_audio lametime parse timestatus"
MPG123LIB="$B/mpg123-cmake/src/libmpg123/libmpg123.lib"

echo "=== Building stock LAME 4.1 lame.exe @ -march=x86-64 ==="
compile_lame "$OUT" "x86-64" || exit 1
for s in $FRONTEND; do
  clang $LAME_CF -I"$SRC/frontend" -c "$SRC/frontend/$s.c" -o "$OUT/obj/frontend_$s.o" 2>"$OUT/obj/frontend_$s.err" \
    || { echo "  FAIL frontend/$s"; head -5 "$OUT/obj/frontend_$s.err"; exit 1; }
done
# 4.1's run-time CPU test (__builtin_cpu_supports) needs compiler-rt's __cpu_model.
RTLIB="$(clang --rtlib=compiler-rt -print-libgcc-file-name)"
clang $LAME_CF "$OUT"/obj/*.o "$MPG123LIB" "$RTLIB" -lshlwapi -lshell32 -o "$OUT/lame.exe" 2>"$OUT/link.err" \
  && echo "LINK OK: $OUT/lame.exe" \
  || { echo "LINK FAILED:"; grep -iE 'error|unresolved' "$OUT/link.err" | head -20; exit 1; }
