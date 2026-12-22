/* superlame-mt: sample-rate conversion via r8brain-free-src (MIT).
 *
 * MP3 can only store a fixed set of sample rates. When the input rate isn't one
 * of them, we resample to the nearest legal rate HERE, before SuperFast splits
 * the audio into chunks -- so every parallel encoder sees one clean rate and
 * LAME's own (per-frame, stateful) resampler never engages. That avoids the
 * chunk-boundary drift you get when resampling happens inside the workers.
 *
 * We use CDSPResampler24 at its defaults: ~207 dB stop-band, 2% transition band,
 * linear phase. That is reference-grade -- better than LAME's internal Blackman-
 * sinc, and transparent by a large margin *before* MP3 quantization, so the
 * encoder (not the resampler) is the quality bottleneck. See THIRD-PARTY.md
 * ("Resampling quality") for the full rationale and the linear-vs-minimum-phase
 * / 24-vs-16-bit trade-offs. */
#ifndef SUPERLAME_RESAMPLE_H
#define SUPERLAME_RESAMPLE_H

#include "audiodata.h"
#include "lame_dispatch.h"
#include <cstdint>

inline bool IsLegalMp3Rate(int r) {
    switch (r) {
        case 8000: case 11025: case 12000: case 16000:
        case 22050: case 24000: case 32000: case 44100: case 48000:
            return true;
        default: return false;
    }
}

/* Choose the output MP3 rate for an unsupported input rate. We're family-aware:
 * a 44.1k-family rate (88.2/176.4/...) maps to 44100, a 48k-family rate
 * (96/192/...) maps to 48000 -- these are clean integer ratios and keep the
 * audio in its native clock family (better than LAME's blind round-up, which
 * would send 88.2k to 48k, a non-integer 0.544x conversion). Other odd rates
 * fall back to the nearest supported rate. */
inline int NearestMp3Rate(int freq) {
    if (IsLegalMp3Rate(freq)) return freq;
    /* Integer multiples of the two base families. */
    if (freq % 44100 == 0) return 44100;
    if (freq % 48000 == 0) return 48000;
    if (freq % 22050 == 0) return (freq / 22050) % 2 == 0 ? 44100 : 22050;
    if (freq % 24000 == 0) return (freq / 24000) % 2 == 0 ? 48000 : 24000;
    /* Generic fallback: nearest supported rate by value. */
    static const int rates[] = { 8000,11025,12000,16000,22050,24000,32000,44100,48000 };
    int best = 48000, bestd = 1 << 30;
    for (int r : rates) { int dd = freq > r ? freq - r : r - freq; if (dd < bestd) { bestd = dd; best = r; } }
    return best;
}

/* Dispatched implementations compiled into separate TUs at -O3 (SSE2 vs AVX2/FMA). */
FloatVec Resample_SSE2(const WavData &wav, int dstRate, int nThreads);
FloatVec Resample_AVX2(const WavData &wav, int dstRate, int nThreads);

inline FloatVec Resample(const WavData &wav, int dstRate, int nThreads = 0) {
    return CpuSupportsAvx2Fma() ? Resample_AVX2(wav, dstRate, nThreads)
                                : Resample_SSE2(wav, dstRate, nThreads);
}

#ifdef SUPERLAME_RESAMPLE_FN
/* Pre-include all standard and platform headers before wrapping r8brain in an
 * anonymous namespace so the SSE2 and AVX2 TUs never collide via COMDAT/ODR. */
#include <future>
#include <vector>
#include <thread>
#include <algorithm>
#include <numeric>
#include <cmath>
#include <cstring>
#include <mutex>
#include <emmintrin.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <intrin.h>
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace {
#include "../r8brain/CDSPResampler.h"
}

/* Split the output grid into cache-line-aligned slices (one slice per worker
 * thread, covering all channels) to avoid false sharing between interleaved
 * channels. Each worker reuses one r8brain filter across channels and feeds
 * bounded blocks straight into the destination. */
FloatVec SUPERLAME_RESAMPLE_FN(const WavData &wav, int dstRate, int nThreads) {
    const int channels = wav.channels, srcRate = wav.rate;
    const long long inN = (long long) wav.count() / channels;
    const long long outN = inN * dstRate / srcRate;
    FloatVec out((size_t) outN * channels);
    const int hw = nThreads > 0 ? nThreads : (int) std::max(1u, std::thread::hardware_concurrency());
    const int chunks = inN < (1 << 18) ? 1 : std::max(1, hw);
    const long long guard = 8192;
    // Snap to the input grid to avoid fractional delays at non-integer ratios.
    const long long step = srcRate / std::gcd(srcRate, dstRate);
    // Bound the output scratch too, even for unusual upsampling ratios.
    const int block = (int) std::clamp(8192LL * srcRate / dstRate, 1LL, 8192LL);
    const bool useFloat = wav.useFloat;
    const float *srcF = useFloat ? wav.samplesF.data() : nullptr;
    const short *srcS = useFloat ? nullptr : wav.samples.data();
    float *dstBase = out.data();

    std::vector<std::future<void>> pool;
    pool.reserve(chunks);
    for (int k = 0; k < chunks; k++) {
        // Align interior slice boundaries to 16 frames (>= 64 bytes) so
        // adjacent workers never share a cache line in `out`.
        const long long o0 = (k == 0) ? 0 : ((outN * k / chunks) & ~15LL);
        const long long o1 = (k + 1 == chunks) ? outN : ((outN * (k + 1) / chunks) & ~15LL);
        if (o1 <= o0) continue;
        pool.emplace_back(std::async(std::launch::async, [&, o0, o1]() {
            long long iStart = std::max(0LL, o0 * srcRate / dstRate - guard);
            iStart -= iStart % step;
            const long long end = std::min(inN, o1 * srcRate / dstRate + guard);
            const long long oStart = iStart * dstRate / srcRate;
            r8b::CDSPResampler24 rs(srcRate, dstRate, block);
            std::vector<double> input(block);
            for (int c = 0; c < channels; c++) {
                if (c > 0) rs.clear();
                long long i = iStart;
                long long o = oStart;
                while (o < o1) {
                    int n = (int) std::min<long long>(block, end - i);
                    if (n == 0) {
                        // Flush filter latency, just as r8brain's oneshot does.
                        std::fill(input.begin(), input.end(), 0.0);
                        n = block;
                    } else if (useFloat) {
                        const float *p = srcF + (size_t) i * channels + c;
                        for (int j = 0; j < n; j++) input[j] = p[(size_t) j * channels];
                        i += n;
                    } else {
                        const short *p = srcS + (size_t) i * channels + c;
                        constexpr double inv32768 = 1.0 / 32768.0;
                        for (int j = 0; j < n; j++) input[j] = p[(size_t) j * channels] * inv32768;
                        i += n;
                    }
                    double *data;
                    const int produced = rs.process(input.data(), n, data);
                    int j = 0;
                    if (o < o0) {
                        long long skip = std::min<long long>(produced, o0 - o);
                        j = (int) skip;
                        o += skip;
                    }
                    float *dst = dstBase + (size_t) o * channels + c;
                    int take = (int) std::min<long long>(produced - j, o1 - o);
                    for (int t = 0; t < take; t++) {
                        double v = data[j + t];
                        if (v < -1.0) v = -1.0;
                        else if (v > 1.0) v = 1.0;
                        dst[(size_t) t * channels] = (float) v;
                    }
                    o += take;
                }
            }
        }));
    }
    for (auto &job : pool) job.get();
    return out;
}
#endif

#endif
