/* superlame-mt: the in-memory decoded-audio buffer shared by the input readers
 * (WAV/AIFF/FLAC) and the encode pipeline. A source is either 16-bit short
 * (16/8-bit PCM, kept bit-identical) or normalized +/-1.0 float (24/32-bit,
 * float, and all resampled/decoded paths -- full precision, no truncation). */
#ifndef SUPERLAME_AUDIODATA_H
#define SUPERLAME_AUDIODATA_H

#include <vector>
#include <cstddef>
#include <memory>
#include <utility>

/* Default-initialization allocator for large float audio buffers so resize(n)
 * does not single-threadedly zero-fill/page-fault hundreds of MB right before
 * parallel FLAC/resampler threads overwrite every sample. */
template <typename T>
struct NoInitAlloc : std::allocator<T> {
    using std::allocator<T>::allocator;
    template <typename U> struct rebind { using other = NoInitAlloc<U>; };
    template <typename U> void construct(U *) noexcept {}
    template <typename U, typename... Args>
    void construct(U *p, Args &&...args) { ::new ((void *) p) U(std::forward<Args>(args)...); }
};

using FloatVec = std::vector<float, NoInitAlloc<float>>;

struct WavData {
    int  rate = 0, channels = 0, bits = 0;
    bool useFloat = false;              // true => samplesF holds normalized +/-1.0 float
    std::vector<short> samples;        // interleaved 16-bit (16/8-bit sources)
    FloatVec           samplesF;       // interleaved float  (24/32-bit/float sources)
    /* element count + raw pointer, regardless of type */
    size_t count() const { return useFloat ? samplesF.size() : samples.size(); }
    const void *data() const { return useFloat ? (const void *) samplesF.data() : (const void *) samples.data(); }
};

#endif
