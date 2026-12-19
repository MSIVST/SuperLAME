# LAME 4.1 ALIGNMENT — what moving SuperLAME from r6531 to LAME 4.1 involves

**Status (2026-12-18):** done on branch `lame41-alignment`; see §9 for what was changed
and the results. `build/build_dispatch.sh` builds the four engines from `lame-4.1/`.
Sections 1-8 are the research and plan that led there; their "today" columns describe
SuperLAME 1.1.2 on r6531.
**Scope:** the libmp3lame engines (all four), the frontend text and behaviour that mirror
stock `lame` 4.1, the build flags, the tests and the docs.
**Decision already made:** #516 is handled the way 4.1 handles it (Variant A). SuperLAME's
own Variant B clamp goes.

## 1. What upstream shipped

LAME is maintained again (aleidinger, SVN at SourceForge): 3.101 (2026-07-09), 4.0
(2026-07-11), 4.1 (2026-12-09). There are about 655 commits since r6531.
`lame-4.1/doc/html/history.html` is the authoritative list. Upstream's policy
(`lame-4.1/AGENTS.md`) is that the ABI stays compatible and that a change not meant to
alter the sound leaves the MP3 output byte-identical. So the output changes are the ones
history.html lists:

| Change | Affects | SuperLAME today |
|---|---|---|
| #516: noise-shaping amplification off for CBR/ABR (Variant A) | CBR/ABR at -q0..3 | Variant B: -q clamped to 4 |
| Outer loop records the accepted candidate's bit count | CBR/ABR output, and its **speed** (see §2) | old behaviour |
| New vector routines (quantize, Huffman table search, VBR noise) | last bits may differ | n/a |
| #490: VBR scalefactor kept above the band minimum | bit-starved VBR granules only; assert abort before | exposed (asserts are live) |
| Samples that are NaN, infinite, or above 4096x full scale: LAME_BADINPUTDATA (-14) | float input | **fixed in the frontend** (see §5) |
| ATH-only, free-format, MPEG-2 8 kbps CRC, --strictly-enforce-ISO | options SuperLAME doesn't expose | n/a |

## 2. Measurements (Ryzen 7 5800X3D, clang 22.1.6, single thread, library only)

Harness: `bench_engine.c` (scratch) calls each prefixed znver3 engine directly with
SuperLAME's worker settings, in-memory 16-bit PCM, best of 7 runs. Inputs: 240 s rock
(Static-X) / 240 s orchestral (Goldenthal) excerpts. Seconds, lower is better.
Differences of about ±5% between cells are noise.

| Mode | r6531 (today) | 4.1, SuperLAME flags | 4.1, plain C (`none`) | 4.1, upstream flags (`-ffast-math`) | 4.1 + revert of the bit-count change |
|---|---|---|---|---|---|
| CBR 320 `-q 4` (identical settings) | 2.15 / 2.12 | 2.52* / 2.61 | 2.83 / 2.85 | 2.54 / 2.47 | **1.79 / 1.74** |
| CBR 128, default q (B: q4 vs A: q3) | 1.85 / 1.95 | 2.04 / 2.01 | 2.18 / 2.14 | 1.90 / 1.91 | 1.70 / 1.82 |
| VBR `-V 2` | 1.62 / 1.59 | 1.58 / 1.51 | 1.60 / 1.56 | **1.50 / 1.45** | 1.58 / 1.52 |
| VBR `-V 0` | 1.85 / 1.64 | 1.69 / 1.54 | 1.76 / 1.60 | **1.61 / 1.47** | 1.67 / 1.54 |

\* That cell measured 3.29 s in the matrix run. Six separate re-runs gave 2.52-2.59 s.

Read as: **4.1 is 17-23% slower than r6531 for CBR at identical settings, and 2-9% faster
for VBR.** Upstream's flags add about 3-7%. The vector routines are worth 6-11% (CBR) and
1-4% (VBR) over 4.1's own C path, which clang `-march=znver3` already auto-vectorizes
well. Hashes confirm upstream's notes: the revert leaves VBR output byte-identical to
stock 4.1, and with the revert CBR is faster than r6531. 4.1's VBR output differs from
r6531's by at most a few bytes per file.

**End to end (SuperLAME `--bench=6`, warm-up discarded, best of 5; same frontend, only the
engines differ).** Wall seconds, r6531 → 4.1:

| | `-t 16`, full 44-min album | CPU s (`-t 16`) | `-t 1`, 240 s excerpt |
|---|---|---|---|
| `-b 320` | 3.70 → 3.38 (−9%) | 37.1 → 44.8 (+21%) | 2.13 → 2.60 (+22%) |
| `-b 128` | 2.47 → 2.61 (+6%) | 30.5 → 34.8 (+14%) | 1.82 → 2.05 (+13%)† |
| `-V 2` | 2.29 → 2.09 (−9%) | 27.2 → 27.1 | 1.64 → 1.58 (−4%) |
| `-V 0` | 2.69 → 2.41 (−10%) | 31.9 → 29.2 (−9%) | 1.92 → 1.69 (−12%) |

† Re-checked by interleaving harness and SuperLAME runs. The first pass measured +25%,
which was noise.

**Why 4.1 is faster at `-t 16 -b 320` despite doing more work: seam re-encodes.**
(This replaces an earlier, wrong explanation that blamed the repacker itself.) The main
thread hands out 128-frame blocks round-robin. It splices each result onto the stream with
the bit-reservoir repacker. If the first frame of a block does not fit at the seam,
`ProcessResults` has that worker re-encode the block (`SuperWorker::ReEncode`) and waits
for it, about 25 ms each. During that wait no new blocks are handed out, so other workers
go idle once their current block is done. I measured this with a counter-instrumented
scratch build on the 44-min album (814 blocks, best of 3):

| `-t 16 -b 320` | r6531 | 4.1 | 4.1 + revert (D1 b) |
|---|---|---|---|
| seams that failed / re-encodes | 23 / 51 | 0 / 0 | 23 / 51 |
| main thread blocked in re-encodes, per run | 1.28 s | 0 | 1.06 s |
| actual repacking time, per run | 0.13 s | 0.13 s | 0.12 s |
| wall | 3.80 s | 3.29 s | 3.14 s |

At `-b 128` the failures are 6 / 1 / 6 (0.15 / 0.03 / 0.15 s), and at `-V 0` they are the
same on both engines.

The cause is the D1 line (see the next paragraph). With r6531's stale bound, the CBR
encoder fills nearly every frame: on this album, 99.8% of the 320 kbps capacity carries
audio data, and the median `main_data_begin` is 483 of a possible 511 bytes. Every frame
leans on an almost-full reservoir with no slack. So when a block is spliced onto a
predecessor it was not encoded after, its first frame often needs more carried-over
bytes than the stream holds. At 320 kbps CBR there is no larger frame to fall back to.
4.1 fills 88.4% (LAME pads out the rest), frames start further forward (median 360), and
every seam fits.

The machine is a 5800X3D, 8 cores / 16 threads, so `-t 16` puts two threads on each core.
The `-t 16` CPU column is thread time on shared cores; it overstates the work done. The
`-t 1` column is the clean per-encode cost, and batch users running one process per core
will see it. The stall is a frontend behaviour, independent of the engine. Any engine that
fills frames tightly triggers it.

**Fixed in the frontend (2026-12-18, uncommitted).** Repacking now runs on its own thread,
and seam re-encodes run on a dedicated encoder while the workers continue (see
`CHANGELOG.md`, "Unreleased"). With the r6531 engines, `-t 16 -b 320` on the album went
from 3.68 s to 2.86 s. Seam repair now holds up dispatch for 0.00 s (it was 1.32 s).
The `-t 16` figures in the table above predate this fix; they compare the engines through
the old frontend. `tests/seam_stall.ps1` guards the fix.

**Root cause of the CBR slowdown.** I profiled with a sampling profiler and a
fixed-base map file. 4.1 spends about twice as long in `calc_noise`, quantization and
`fast_log2`. Each call is faster, but the noise-shaping search in `outer_loop` runs about
twice as many iterations. The cause is a single upstream change (quantize.c, 2026-07-17,
"record the accepted quantization's own bit count as the best"). In r6531, inside
`if (better)`, `best_part2_3_length = cod_info->part2_3_length;` runs before
`*cod_info = cod_info_w;`, so it records the *previous* best's bits. That value is one step
stale and near the full budget. Once noise is under the masking threshold
(`over_count == 0`), later candidates are capped at `best_part2_3_length`. 4.1's cap is
therefore tighter: the search keeps looking for cheaper quantizations, so
`raise_gain_until_fits` and `calc_noise` run more often, and the result uses fewer bits.
Reverting only that line (`best_part2_3_length = best_huffman.part2_3_length;`) makes 4.1
faster than r6531 (the "41-revertfix" row). Upstream says the change is "VBR output
unchanged; CBR and ABR output changes, with no measurable difference in perceived
quality". Their CBR speed claims (+16-22%) compare 4.1's vector routines against 4.1's
own C path. Both of those already include this change, so the cost doesn't show up in
their numbers.

## 3. Decisions needed

- **D1: the outer-loop bit-count change.** (a) Take 4.1 as it is: same output as stock
  4.1, CBR/ABR slower. (b) Carry a one-line revert: faster than r6531, but CBR/ABR output
  then differs from stock 4.1. Aligning with 4.1 means (a). The cost is worth reporting
  upstream either way. What the line also decides: with (a), 320 kbps CBR on the test album
  carries audio in 88.4% of each frame and pads the rest; with (b) or r6531, 99.8%. Upstream
  calls the difference inaudible, because the noise is already under the masking threshold.
  With (b), the seam re-encodes in §2 come back. Since the frontend fix they no longer
  stall dispatch, but they still cost CPU time. (b) had the fastest wall time through the
  old frontend (3.14 s vs 3.29 s at `-t 16 -b 320`; 2.23 s vs 2.53 s at `-b 128`).
  **Decided 2026-12-18: (a), match stock 4.1.**
- **D2: compiler flags.** Upstream's gcc/clang release flags are `-O3 -fomit-frame-pointer
  -ffast-math`. SuperLAME's engines use `-O3` alone. -ffast-math is worth about 3% here and
  changes the last bits. (Upstream's float checks are written to survive -ffast-math, and
  SuperLAME's own frontend check is compiled without it.)
- **D3: hardening.** 4.1 enables it by default: `-fstack-protector-strong`,
  `-fcf-protection=full`, and `/guard:cf /GS /DYNAMICBASE /NXCOMPAT` on MSVC. Upstream
  says it costs 1-2%. lld-link already defaults to /DYNAMICBASE and /NXCOMPAT. /GS and
  Control Flow Guard would be new.
- **D4: assertions.** Keep them on (no `-DNDEBUG`). That is what upstream's autotools
  release build does ("they check for issues which should also be rejected in a release
  build"). Only upstream's MSVC build defines NDEBUG.
- **D5: engine scheme.** 4.1 picks SSE2, AVX2 or AVX-512 at run time inside each engine, so
  the four `-march` engines now mostly buy whole-program tuning. Keeping all four costs
  nothing at run time. Collapsing to fewer engines is possible, but measure it first.
- **D2-D5 as built (2026-12-18):**
  - D2: engines built with `-ffast-math` (`-fomit-frame-pointer` is already this target's
    default). Single-threaded, Zen 3 engine, best of 5: `-b 320` 2.55 -> 2.47 s, `-b 128`
    1.97 -> 1.88 s, `-V 2` 1.56 -> 1.50 s, `-V 0` 1.67 -> 1.60 s; about 2% at 16 threads.
    Output differs in the last bits (-63 to -77 dB between the two builds), and the coding
    noise against the source is the same to within 0.0004 dB. The final link adds no
    fast-math startup code, so the process does not flush denormals to zero.
  - D3: the frontend, dr_flac and libmpg123 get `-fstack-protector-strong` (the MSVC
    `/GS` cookie) and `-Xclang -cfguard`, and the link `/guard:cf` (`-mguard=cf` is
    MinGW-only). The engines stay unhardened: they only see PCM and are the hot path.
    Unhardened objects (the engines) are accepted as CFG call targets; every encode,
    decode, resample and cover path runs, and output is byte-identical to the
    unhardened build. Cost: none measurable on encoding, resampling or FLAC decoding;
    MP3 decoding 2.155 -> 2.187 s on a 44-minute album (+1.5%). CET shadow stacks
    (`-fcf-protection`, `/CETCOMPAT`) are not enabled.
  - D4: assertions stay on. D5: all four engines stay; on Zen 3 the znver3 engine is 11%
    faster than the x86-64 one at VBR and 2% at CBR, so 4.1's run-time SIMD selection
    does not replace them.

## 4. Engine/library changes (all required)

1. Source tree: `lame-4.1/` replaces `lame-r6531/` in `build_dispatch.sh` (SRC) and
   `build_final.sh` (LAMEINC).
2. Vector files: compile `vector/xmm_{quantize_sub,choose_table,quantize_lines,calc_sfb_noise}.c`
   (-msse2), `vector/avx2_{choose_table,quantize_lines}.c` (-mavx2) and
   `vector/avx512_quantize_lines.c` (-mavx512f -mavx512vl -mavx512bw -mavx512dq). Per-file
   flags are needed because `lame_intrin.h` only emits `__attribute__((target))` under
   `__GNUC__`, and clang targeting MSVC doesn't define that. This is the fallback 4.1's
   configure uses itself.
3. config.h: add `HAVE_SSE2_INTRINSICS`, `HAVE_AVX2_INTRINSICS`, `HAVE_AVX512_INTRINSICS`.
   Drop `HAVE_XMMINTRIN_H` and `MIN_ARCH_SSE` (unused in 4.1).
4. Link `clang_rt.builtins-x86_64.lib` (located by clang at build time).
   4.1's run-time CPU test uses `__builtin_cpu_supports`, which needs `__cpu_model`. I
   verified that the x86-64 engine picks AVX2 on Zen 3, so the run-time test works in this
   build.
5. Drop both patches: `maikmerten-*-quality-settings-clamp.diff` (Variant B) and
   `superlame-id3v24-synchsafe-frame-size.diff` (4.1 writes synchsafe v2.4 frame sizes
   itself). `q_clamped_from` goes away with Variant B.
6. `lameerror.h` no longer exists. Error codes are in `lame.h`
   (`LAME_INTERNALERROR` = -13, `LAME_BADINPUTDATA` = -14).

## 5. Frontend changes

Required:
- `worker.cpp`: handle negative encode/flush returns. Today
  `packetBuffer.resize(size - maxPacketSize + dataLength)` with a negative `dataLength`
  cuts into frames already encoded. 4.1 returns -13 (sticky: every later call fails too)
  and -14 for data conditions. A failure must end the encode with an error and no output
  file.
- #516 text (main.cpp): remove the clamp display (`effQ` / "clamped to 4"). The default
  CBR/ABR display becomes `qval=3`. Rewrite the `-q` usage note, the longhelp "THE q4
  QUALITY FIX" block, the `--about` credit, the `--features` line, the bug link and the
  `--version` "quality" line to say: Variant A, as in LAME 4.1.
- Version strings: `SUPERLAME_LAME_VER` (main.cpp:791) and `ProductVersion` in
  `res/superlame.rc`. The LAME tag will read `LAME4.1 ` (space, then NUL; a
  9-byte field), not `LAME3.101`. Upstream writes the `r` marker only from patch level 1.
  I verified this on the experimental build.

Behaviour of stock `lame` 4.1 worth mirroring (frontend only):
- Done: a float sample that is NaN, infinite, or above 4096x full scale is refused with
  4.1's message (regression section M). Difference: 4.1 encodes up to the bad sample and
  exits non-zero. SuperLAME refuses before encoding and keeps the destination file, as it
  does for other bad input.
- #512: count float samples above full scale and warn ("N input sample(s) are above full
  scale ... clip when played back at full volume"). SuperLAME passes them silently today.
- #513: input that ends early, a truncated data chunk or a partial sample frame, makes
  4.1 encode what it has and exit non-zero. SuperLAME clamps the chunk size and exits 0.
  Careful: streamed WAVs legitimately declare size 0 or 0xFFFFFFFF, and 4.1 treats those
  as unknown length.
- `--vector none|sse2|avx2|avx512`: one dispatch-table entry
  (`lame_set_vector_routines`). The verbose output would then name the routines in use
  (`lame_get_vector_routines`).
- `--preserve-modtime` (#79/#81).

Pre-existing gaps (not new in 4.1, listed for completeness):
- ReplayGain: stock lame runs `--replaygain-fast` by default and stores track gain in the
  LAME tag. SuperLAME never enables it. With MT, each worker sees only its chunk, so the
  analysis would have to run once over the whole PCM. Its API is internal (gain_analysis.c),
  so this is a larger piece of work. `--replaygain-id3v2` depends on it.
- 4.1 reads float WAV at 32 bit only. SuperLAME also reads 64-bit float. That's a superset;
  keep it.

## 6. Tests

- `regression.ps1` section L looks for `'LAME3.'` in the LAME tag. It becomes `'LAME4.'`.
  The "r6531 maps 3.3 to 2.01882339 on 22.05 kHz" test still passes on 4.1, so the
  mapping is unchanged; only its comment needs to name 4.1.
- Anything else that breaks against the 4.1 build is listed in §7.
- New: a parity test (single-thread SuperLAME == stock 4.1 `lame` built from the same
  source with the same flags). It needs a clang build of the 4.1 frontend, which doesn't
  exist yet.
- Re-run SQAM (350), ODAQ, fuzz_input and the FLAC conformance suite against the 4.1
  engines before any release.

## 7. Regression suite against the experimental 4.1 build

I ran the full `tests/regression.ps1` (108 checks, including the new section M) against
`build/final/SuperLAME-dev-lame41.exe`: identical frontend, all four engines from 4.1.

**107 passed, 1 failed.** The failure is "22.05 kHz automatic V8.75 keeps LAME's disabled
low-pass". The test searches for `'LAME3.'`, and 4.1 writes `LAME4.1 `. I checked the
property it actually tests by hand: the low-pass byte after the version field is 0 on
4.1, as it should be. So that test only needs its search string changed.

Everything else passes on 4.1, including:
- MT validity in every mode
- ST/MT equivalence
- znver3/sse2 engine parity
- Info tags, sample counts, tiny-input MT, resample seams, channel-aware rate decisions
- `--bench`, foobar2000 VBR parameters, invalid-setting protection, VBR mapping, cover
  selection, joined-MP3 decoding
- the NaN/Inf/4096x checks

Not run yet against 4.1: SQAM 350, ODAQ (PEAQ), fuzz_input, FLAC conformance.

## 8. Docs to update

README (4 mentions), BUILDING.md (fetch 4.1 instead of the r6531 snapshot), THIRD-PARTY.md,
PROJECT_REPORT.md, COMPARISON_REPORT.md, CHANGELOG.md, and the `--license` / `--about`
texts.

## 9. Done (2026-12-18, branch `lame41-alignment`)

Decision D1 was (a), match stock 4.1, and the seam-repair stall was fixed first
(commit "Repair multithreaded seams without stalling the workers").

D1 follow-up: FLAME (https://github.com/marcoarment/flame), Forecast's modified LAME 4.1,
found the same outer-loop change and added `cbr_keep_bit_budget`, which keeps the
previous best's bit count as the limit (r6531's behaviour, through
`best_noise_info.bits`). SuperLAME applies it through
`patches/lame41-cbr-keep-bit-budget.diff` on the engines only; the parity test's
`lame.exe` stays stock. It was first an opt-in `--cbr-keep-bit-budget`; the same day it
became the default, and `--no-cbr-keep-bit-budget` gives stock 4.1's CBR, which the
parity test uses. Measured on the Ryzen 7 5800X3D:

| | r6531 | 4.1 | 4.1 + patch (default) |
|---|---|---|---|
| Album fill, `-b 320` / `256` / `192` / `128` | 99.7 / 99.7 / 99.5 / 99.2% | 88.3 / 94.1 / 94.3 / 97.9% | 99.7 / 99.7 / 99.5 / 99.2% |
| Album error vs source, `-b 320` / `128` | -30.3 / -16.4 dB | -26.8 / -15.7 dB | -30.3 / -16.4 dB |
| `-t 1` rock240, `-b 320` / `256` / `192` / `128` (best s) | 1.83 / 1.93 / 1.87 / 1.81 | 2.48 / 2.27 / 2.39 / 2.00 | 1.65 / 1.74 / 1.75 / 1.61 |
| `-t 16` album, `-b 320` / `128` (s; seam re-encodes) | 3.02 / 2.31 (52 / 7) | 3.29 / 2.48 (0 / 1) | 2.45 / 2.13 (53 / 7) |
| SQAM mean fill, `-b 320` / `128` (`-t 1`) | | 70.6 / 77.7% | 80.3 / 81.8% |

r6531 is SuperLAME 1.1.2 (`-t 16`: r6531 with the seam-repair fix), built without
-ffast-math. FLAME retries a frame that would leave its last, tiny granule in the final
four bytes, where mpg123 reads ahead. SQAM at `-b 320` has 4 such frames with the option
and 20 without it; the album has none. libmpg123 1.34.1 and FFmpeg decode all 292 files to the
same length and within 1 LSB, with no decoder messages.

With the patch on, `seam_stall.ps1`'s 16-thread and single-threaded CBR 256 encodes are
-41.0 dB apart, as with r6531 (stock 4.1: -51.3 dB): a block that starts with a different
bit reservoir than the continuous encode had stays different, and only 54% of frames come
out the same (91% with stock 4.1's padding). That was the level the check read as a
shifted block, so it now measures each encode against the source instead: -36.75 dB
multithreaded, -36.82 dB single-threaded, and one block shifted by a frame adds 1.8 to
5.7 dB on that album.

Seam repair and block switching (same day). In 1.1.2's `-b 192` album file, libmpg123
and FFmpeg disagree by up to 4110 LSB in one granule. Frame 57933 there is a seam
re-encode whose first granule is SHORT straight after a NORMAL one, which ISO 11172-3
does not allow: the windows' aliasing no longer cancels, and FFmpeg's `compute_imdct`
overwrites overlap slots 12-17 before adding them where libmpg123 adds all 18 (the
same in legal streams, where those slots are zero). In instrumented encodes, 6 of the 9
re-encoded splices made at 2 frames of warm-up broke the rule, and none of the 1122 at
3 or 4. Each re-encode ends its dummy encode with `lame_encode_flush_nogap`, which
empties the bit reservoir but keeps LAME's look-ahead samples and psychoacoustic state,
so fewer frames of warm-up left the encoder less of the music before the splice and
more of the dummy signal. Stock `lame.exe`, too, needs two frames of audio before such
a frame to choose START. With no warm-up, the spliced frame holds the end of the dummy
signal. The fix feeds the frames taken from the warm-up to the re-encoder after the
dummy and before the flush (`ReEncode`'s `leadFrames`), so it always hears `overlap`
frames before the splice. A check that refused illegal splices and retried was tried
first: alone, it pushed two splices down to no warm-up and the dummy signal, 30-47 dB
worse than single-threaded in that window; with the lead-in it never fired, so it was
left out.

| 124 encodes: 4 albums x 8 settings x `-t 8`/`16` (znver3), 2 albums x 6 settings x `-t 6`-`14` (x86-64) | before | after |
|---|---|---|
| Illegal granules | 12 (6 seams in 5 encodes) | 0 |
| Worst 2304-sample window vs single-threaded, at those seams | 6.0 to 21.1 dB | that of an ordinary seam |
| Worst window anywhere in the 24 changed encodes | 21.1 dB | 7.3 dB, also there before |
| Byte-identical to before | | 100; the 24 others have a splice below full warm-up |

`seam_stall.ps1` checks block switching in every multithreaded output, adds the x86-64
engine at 6 threads (an illegal splice at frame 58155 before), and compares each
encode's worst 2304-sample window with single-threaded's (limit 8 dB; ordinary seams
reach 5.1 dB there, the illegal splice 9.8 dB, the check alone 30.1 dB). **19/19**.

| Best of 5, s (seam re-encodes) | before | after |
|---|---|---|
| American Head Charge, `-t 16 -b 256` | 2.07 (10) | 2.08 (10) |
| American Head Charge, `-t 16 -V 0` | 1.98 (8) | 2.01 (15) |
| Static-X, `-t 8 -V 0` | 3.12 (16) | 3.09 (17) |
| American Head Charge, x86-64 engine, `-t 6 -b 256` | 3.70 (20) | 3.67 (28) |
| Static-X, x86-64 engine, `-t 12 -b 320` | 2.72 (56) | 2.89 (72) |

In the last row two seams now step down to no warm-up, 17 re-encodes each where the old
code took 9 and spliced an illegal frame at warm-up 2, and seam repair holds up dispatch
for 0.16 s (5-6% of wall; 0 before). The shorter retry schedule below removes this.

All suites pass on this build: seam_stall 19/19, parity 42/42, regression 115/115, SQAM
350 encodes with 0 desyncs, fuzzing 920 cases with 0 crashes, ODAQ -61.781 dB, FLAC
conformance with the two known exceptions.

Repairing the last block (2026-12-19). Forcing a misfit at the last block in a scratch
build showed that every such repair, at any warm-up, lost a frame and played the block
928 samples early. `ReEncode` ended both its dummy encode and the re-encode with
`lame_encode_flush` when the block was the last one. That leaves 752 samples in LAME's
buffer, and `lame_encode_flush_nogap` 1680, so whatever was encoded next came out 928
early. The lost frame also makes the LAME tag's padding wrong, up to wrapping round, so
up to 4111 samples are missing from the end. 1.1.2 does the same. Re-encodes now always
use the flush between blocks, and once the last block fits, `FinishBlock` encodes its
partial frame and ends the file. The reservoir restarts there, about two frames before
the end: in one of four test signals those frames had 1.4 and 4 dB more noise.

| | before | after |
|---|---|---|
| 900 excerpts that stop mid-song (2 albums, `-b 320`/`-b 256`/`-V 0`, `-t 4`): last block repaired / wrong length | 10 / 10 | 10 / 0 |
| The 889 of them with no last-block or short-warm-up repair | | byte-identical |
| 1017 forced repairs (last and middle block; 8 to 48 kHz, mono and stereo, 16, 24 and 32-bit float; last blocks from 4 frames up; `-t 2`/`4`/`16`): wrong frame count, length or timing | | 0 |

Retry schedule. Below full warm-up, each length is now tried once, not with 0 to 3 dummy
frames: at most 8 re-encodes a seam instead of 17 (12 instead of 33 for MPEG-2). In the
24 encodes of the sweep above with such seams, the changed passages are 1.1 dB further
from the source to 3.7 dB closer, each file's worst window against single-threaded is the
same within 0.1 dB, the whole-file error is the same within 0.001 dB, and no granule is
illegal. Static-X on the x86-64 engine at `-t 12 -b 320` takes 2.82 s instead of 3.05 s
(54 re-encodes instead of 72), with dispatch never held up; the other four settings are
within 1.5%.

`seam_stall.ps1` adds two excerpts whose last block is repaired (**27/27**; the build
before fails 6 of the 8 new checks). The other suites give the same results as above.

What changed:
- `build/build_dispatch.sh` compiles the four engines from `lame-4.1/` (§4,
  items 1-4). Its compile step is the function `compile_lame`, which
  `build/build_lame_reference.sh` reuses to build stock `lame.exe` with the x86-64 engine's
  flags into `build/lame41-ref/`. `build/build_final.sh` uses 4.1's headers and links
  compiler-rt. The r6531 engines were kept in `$ROOT/build/dispatch-r6531/`.
- Frontend (§5, required): Variant A wording in `-q` usage, longhelp, `--about`,
  `--features`, `--license` and `--version`; `-v` prints the `-q` LAME uses (3 by default
  for CBR/ABR), with no clamp notice; `SUPERLAME_LAME_VER` and the resource's
  ProductVersion say 4.1. `worker.cpp` records a negative encode or flush result and stops
  the block; the encoder then ends with LAME 4.1's message for that code, exit 1, and the
  destination untouched. No input reaches a negative result through the command line:
  float input is screened, and resampled audio is clamped to full scale. I checked the
  path with a scratch fault-injection build (a forced -13 on single-threaded, dispatcher
  and seam-repair encodes: all exit 1 with the message, destination kept, no hang).
- Not done (optional items in §5): #512 above-full-scale warning, #513 truncated-input
  exit code, `--vector`, `--preserve-modtime`, ReplayGain.

Tests:
- New `tests/lame41_parity.ps1`: `-t 1 --no-cbr-keep-bit-budget` on the x86-64 engine vs
  stock 4.1 `lame.exe`, compared by MD5 of the audio frames (ffmpeg drops tags and the
  Info frame). 5 signals x 10 settings (CBR at default, -q 0/2/7; ABR; VBR 0/2/4.5/6),
  plus a 22.05 kHz source. 0/42 on r6531, **42/42** on 4.1. Settings where LAME lowers the
  sample rate (-V 6.5 and up at 44.1 kHz) are left out: stock lame resamples inside the
  encoder, SuperLAME with r8brain beforehand.
- `regression.ps1`: section L finds the LAME tag by `LAME4.`; new section N checks that
  the tag names LAME 4.1 and that CBR -q 0 differs from -q 4 (both fail on r6531).
  **110/110**.
- `seam_stall.ps1` now uses American Head Charge, *The Feeding* at `-b 256` and `-V 0`
  (22 re-encodes on 4.1; the Static-X album needs at most 5). The old frontend on 4.1
  engines fails it (11.8% and 8.6% of wall time waiting); the fixed one passes **13/13**.
- SQAM: 350 encodes, 0 desyncs, low-bitrate lengths 8/8. Input fuzzing: 920 cases, 0
  crashes. ODAQ: 132 encodes, worst ST-vs-MT difference -61.8 dB. FLAC conformance:
  0 crashes, with the two documented uncommon-stream exceptions (identical on r6531).

Speed, same frontend, Ryzen 7 5800X3D (best of 5, seconds):

| | r6531 | 4.1 |
|---|---|---|
| `-t 1 -b 320` (rock, 240 s) | 2.06 | 2.55 |
| `-t 1 -b 128` | 1.75 | 1.97 |
| `-t 1 -V 2` | 1.64 | 1.60 |
| `-t 1 -V 0` | 1.80 | 1.71 |
| `-t 16 -b 320` (44-min album) | 3.01 | 3.33 |
| `-t 16 -b 128` | 2.30 | 2.54 |
| `-t 16 -V 2` | 2.15 | 2.09 |
| `-t 16 -V 0` | 2.53 | 2.40 |

4.1 at `-q 4` is as slow as at its default `-q 3`, so the CBR cost is the outer-loop change
(§2), not the end of the clamp.

For the final 1.2.0 changes, see [the changelog](CHANGELOG.md).
