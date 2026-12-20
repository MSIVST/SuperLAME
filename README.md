# SuperLAME

SuperLAME encodes WAV, RF64, BW64, Wave64, AIFF, and FLAC audio to MP3 on 64-bit Windows. It uses
LAME 4.1 and can encode one file with multiple CPU threads.
It also decodes MP3 to 16-bit PCM WAV with libmpg123 1.34.1.

## Install and encode

1. Download `SuperLAME-1.2.0-win64.zip` from the [1.2.0 release](https://github.com/MSIVST/SuperLAME/releases/tag/v1.2.0).
2. Extract the ZIP. Open a terminal in the directory containing the executable.
3. Encode a file at VBR quality 3.3. Supply a different filename for the output.

```powershell
.\SuperLAME-1.2.0.exe -V 3.3 -q 4 input.wav output.mp3
```

## What's in the box

- **Encoder:** LAME 4.1 with the upstream fix for bug #516 and CBR bit-budget
  preservation adapted from [FLAME](https://github.com/marcoarment/flame),
  Marco Arment's modified LAME for Forecast.
- **SuperFast MT:** parallel-instance encoding + bit-reservoir repacker
  (ported from fre:ac/BoCA, GPL), with a self-healing fallback that guarantees
  valid output.
- **CPU dispatch:** one fat binary containing four `libmp3lame` builds —
  `znver5`, `znver4` (AVX-512), `znver3` (AVX2/FMA) and generic `x86-64` (SSE2) —
  chosen at runtime by CPUID. (`znver4`/`znver5` are built but **unverified** —
  no Zen 4/5 host was available to test them; `znver3` and SSE2 are tested.)
  **Intel CPUs are supported:** the engines emit standard AVX-512 / AVX2+FMA+BMI2
  / SSE2 instructions (Intel's too), so an Intel chip runs the matching engine —
  AVX-512 Intel → the AVX-512 engine, mainstream Intel → the AVX2 engine, older →
  SSE2. The Zen 5-tuned engine is AMD-only by design and never selected on Intel.
  The engines are AMD-*tuned*, so on Intel they run correctly but a few percent
  below Intel-specific tuning. (Reasoned from the ISA + dispatch logic; not yet
  benchmarked on a physical Intel box — Intel reports welcome.)
- **Decoder:** MP3 → WAV via built-in libmpg123 (`--decode`).
- **Input:** WAV, RF64, BW64 and Sony Wave64 (.w64) (PCM 8/16/24/32-bit + 32/64-bit float), AIFF (16/24-bit), and
  FLAC (up to 24-bit, **multithreaded decode**), mono/stereo, any sample rate;
  `-` = stdin/stdout (all status output goes to stderr, so it never touches the
  piped stream). **Piping note:** legacy Windows PowerShell 5.x corrupts binary
  stdout redirected with `>`; use PowerShell 7+, cmd.exe, or a real output
  filename there. 24-bit, float and FLAC keep full precision through LAME's
  float pipeline (no early truncation).
- **Resampling:** non-MP3 rates (e.g. 96/88.2 kHz hi-res) resampled to the
  nearest legal rate with r8brain (high quality, linear phase), parallelized
  across cores. `--resample` forces a rate; low bitrates auto-downsample (LAME
  parity).
- **Tags:** ID3v1 + ID3v2 (UTF-8): `--tt/--ta/--tl/--ty/--tc/--tn/--tg`, plus
  album art (`--ti cover.jpg`, JPEG/PNG). FLAC inputs carry their own Vorbis
  comments and embedded cover art through automatically (CLI flags win).
- **Robustness:** graceful out-of-memory refusal, hardened WAV/AIFF/MP3/FLAC
  parsers (input-fuzzed + tested against the IETF FLAC conformance corpus;
  lying FLAC headers can't trigger runaway allocations).
- **Benchmarking:** `--bench[=N]` encodes fully in RAM and writes nothing,
  reporting a read/resample/encode stage split and both clocks, labeled:
  `play/wall` (honest multithreaded throughput), `play/cpu` (per-core figure
  comparable to stock LAME's "x") and `par-eff` (parallel efficiency).
  `--bench=N` repeats the encode and reports wall min/median/mean.

## Usage

```
SuperLAME-1.2.0 [options] <infile> [outfile.mp3]

  -b n            standard MP3 CBR bitrate (kbps)
  --abr n         ABR bitrate, 8..320 kbps
  -V n            VBR quality 0..9.999 (0=best, e.g. -V3.3)
  --preset p      medium / standard / extreme / insane, or 8..320 (ABR)
  --resample f    8, 11.025, 12, 16, 22.05, 24, 32, 44.1 or 48 kHz, or equivalent Hz
  -q n            encoder quality (0 through 9, default 3 for CBR/ABR)
  --no-cbr-keep-bit-budget  use stock LAME 4.1 CBR bit allocation
  -m mode         a=auto s=stereo m=mono j=joint
  -t n            worker threads (0 = all cores)
  --decode        decode to WAV using the first MP3 segment's rate and channel count
  --bench[=N]     benchmark: encode in RAM, no output (N = repeat runs)
  --tt/--ta/...   ID3 tags   |   --ti cover.jpg   album art (JPEG/PNG)
  -v / --quiet    verbose / silent
  --version --about --features --longhelp --license
```

Run `SuperLAME-1.2.0 --longhelp` for the full listing.

### foobar2000 custom encoder

1. In Converter Setup, open **Output format** and add a **Custom** encoder.
2. Set **Encoder** to `SuperLAME-1.2.0.exe` and **Extension** to `mp3`.
3. Set **Parameters** to `-V 3.3 -q 4 - %d`. The dash reads WAV from standard
   input. foobar2000 replaces `%d` with the output filename.
4. To pass a temporary WAV by filename, use `-V 3.3 -q 4 %s %d`.

Omit `-t` for automatic thread selection. If Windows cannot start all requested
workers in automatic mode, SuperLAME retries with fewer workers. Use `-t 10`
to request ten workers explicitly.

### CLI behavior

In PowerShell, use `-V 3.3` or quote the attached argument as `'-V3.3'` so
PowerShell passes the decimal value intact.

An explicit CBR or ABR bitrate must be available at the selected output sample
rate. For example, `-b144` is available at 24 kHz, and `-b320` at 44.1 kHz.

SuperLAME rejects extra filenames and output paths that refer to an input file,
including hard links. A parameter error returns a nonzero exit code.

`--decode` uses the first MP3 segment's sample rate and channel count for the
whole WAV. If a later segment changes format, the decoder converts it to that
format. `--id3v1-only` writes supported text fields and omits cover art.
Use `--id3v2-only` to write an ID3v2.4 tag with a JPEG or PNG cover.

SuperLAME checks declared WAV sizes and rejects incomplete sample frames.
For piped RIFF with unknown sizes, it reads to EOF. The decoder rejects an
MP3 that ends before its declared frame count. Without a reliable count,
a missing tail can be indistinguishable from a complete stream.
Decoded output remains 16-bit RIFF WAV with a 32-bit size limit.

## Using with FFmpeg

For WAV, RF64, BW64, Wave64, AIFF and FLAC sources, skip FFmpeg — SuperLAME reads them natively
(file or stdin). Use FFmpeg only for sources SuperLAME can't read (lossy
inputs, video soundtracks):

```sh
ffmpeg -i in.mkv -vn -f wav - | superlame -V2 -t0 - out.mp3
```

Two verified gotchas: FFmpeg's WAV muxer **silently downconverts 24-bit and
float sources to 16-bit** unless you pin the codec (`-c:a pcm_s24le` /
`-c:a pcm_f32le` before `-f wav -`), and its `speed=` statistic is meaningless
for a SuperLAME pipe (FFmpeg exits as soon as the pipe is filled — use
SuperLAME's own stderr summary or `--bench`). With the codec pinned, piped
input produces MP3s byte-identical to reading the file directly. The reverse
direction works too: SuperLAME's stdout feeds FFmpeg cleanly, with a complete
Xing/Info tag even on the pipe. Full verified list and command patterns:
[docs/FFMPEG-NOTES.md](docs/FFMPEG-NOTES.md).

## Building

Extract the source release. It includes the frontend, LAME 4.1 and the CBR patch,
libmpg123 1.34.1, the r8brain headers, and dr_flac. Build the decoder first,
then the four encoder libraries, then the Windows executable. Follow the
[Windows build and test instructions](docs/BUILDING.md).

## Performance and limits

- **Speed:** ~8× stock LAME in MT — measured on a Ryzen 7 5800X3D (v1.1.0,
  44-minute album, CBR 320): 13.8 s at 2 threads down to 3.9 s at 16
  (~680× realtime). Scaling keeps improving past 2 workers but with
  diminishing returns (parallel efficiency ~93% at t2, ~61% at t16) — the
  serial bit-reservoir repacker and the chunk-overlap tax are the remaining
  ceiling. `--bench` reports these numbers for your own machine; note that
  files under ~300 MB go cache-resident and flatten wall timings.
- **Memory:** RF64, BW64 and Wave64 support input larger than 4 GiB.
  SuperLAME buffers the whole file. Up to 2,147,483,647 interleaved samples
  are supported, subject to available RAM and resampling. Split larger inputs.
- In the 1.1.2 VBR comparison, 77 single-thread encodes matched the LAME
  reference byte for byte when LAME kept the input sample rate. Multithreaded
  encoding can produce different frame data at chunk boundaries.
- Any output that needs a lower sample rate (high `-V` levels, low CBR/ABR, or
  `--resample`) is resampled up-front with r8brain — LAME's own per-frame
  resampler never runs inside a worker, which keeps MT length exactly equal to
  single-thread.
- **FLAC limits:** use a constant sample rate and one or two channels at up
  to 24 bits per sample. A mid-stream rate change can produce incorrect audio.
  The decoder may accept an incorrect maximum frame size in the file header.
  Use a dedicated FLAC validator to check source integrity.

## Testing

`tests/` contains the validation harnesses:
- `regression.ps1` — encoding validity, thread and engine parity, frame counts,
  benchmarking, CLI validation, output protection, VBR mapping, cover tags,
  and joined MP3 decoding.
- `fuzz_input.ps1` — malformed WAV/RF64/BW64/Wave64/AIFF/MP3/FLAC input fuzzing.
- `flac_conformance.ps1` — the IETF CELLAR flac-test-files corpus.
- `odaq.ps1` — objective ST-vs-MT parity over the ODAQ reference corpus.
- `sqam.ps1` / `scaling.ps1` — EBU SQAM quality + core-scaling benchmarks.
- `lame41_parity.ps1` compares single-thread MP3 audio frames with stock LAME 4.1.
- `seam_stall.ps1` checks dispatch delays, block switching, sample counts,
  repeatability and errors against the source across the album and in short windows.

See `docs/` for measured results.

## Support

Provided **as-is, best-effort** — no warranty and no support guarantee. Bug
reports and PRs are welcome; please read [CONTRIBUTING.md](CONTRIBUTING.md) first
(it lists known/intentional limits worth checking before filing). If you have a
**Zen 4/5 or an Intel** CPU, reports are especially useful: the AVX-512 engines
are built but unverified, and Intel is supported-by-design but not yet
benchmarked on real hardware.

## License

**GPL v2 or later.** This combines
[LAME](https://lame.sourceforge.io/) (LGPL),
a CBR change adapted from [FLAME](https://github.com/marcoarment/flame) (LGPL v2+),
[mpg123](https://www.mpg123.de/) (LGPL),
[r8brain-free-src](https://github.com/avaneev/r8brain-free-src) (MIT),
[dr_flac](https://github.com/mackron/dr_libs) (public domain / MIT-0), and code
derived from [fre:ac / BoCA SuperFast](https://github.com/enzo1982/BoCA)
(GPL v2+); the combined work is GPL. See [LICENSE](LICENSE) and
[THIRD-PARTY.md](THIRD-PARTY.md) for full details and per-component license
texts (in [`licenses/`](licenses/)).
