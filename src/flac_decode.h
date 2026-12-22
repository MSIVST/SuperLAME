/* superlame-mt: FLAC input decoding via dr_flac (MIT-0 / public domain).
 *
 * FLAC is a native input format here: the whole file is already in RAM (the
 * caller read it for the WAV/AIFF path), so we decode straight from memory into
 * the same interleaved +/-1.0 float buffer the WAV float path produces. That
 * feeds the existing resample -> SuperFast pipeline unchanged, and 24-bit /
 * hi-res FLAC keeps full precision (no early truncation to 16-bit).
 *
 * Multithreaded decode: FLAC frames are independently decodable and dr_flac can
 * seek by PCM frame, so we split the stream into N ranges and decode them
 * concurrently -- the same range-parallel shape the resampler uses -- keeping
 * decode off the critical path so the SuperFast encode speed-up isn't diluted.
 *
 * Metadata (Vorbis comments -> title/artist/... and the front-cover PICTURE
 * block -> album art) is captured during a cheap metadata-only open. CLI tags
 * always win over embedded ones; embedded art is used only when no --ti given.
 */
#ifndef SUPERLAME_FLAC_DECODE_H
#define SUPERLAME_FLAC_DECODE_H

#include "audiodata.h"
#include "tags.h"
#include <vector>
#include <string>
#include <thread>
#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstring>
#include <cstdio>

/* dr_flac: declaration here; exactly one TU defines DR_FLAC_IMPLEMENTATION. */
#include "../dr_flac/dr_flac.h"

/* Front-cover album art extracted from a FLAC PICTURE block (empty if none). */
struct FlacArt {
    std::vector<unsigned char> data;   /* raw image bytes (JPEG/PNG/...) */
    std::string                mime;   /* e.g. "image/jpeg" */
    int                        type = -1;  /* FLAC/ID3 picture type; 3 = front cover */
};

/* Case-insensitive prefix test for "KEY=" Vorbis comment keys. */
static inline bool flac_key_is(const char *comment, uint32_t len, const char *key) {
    size_t kl = strlen(key);
    if (len < kl + 1 || comment[kl] != '=') return false;
    for (size_t i = 0; i < kl; i++) {
        char a = comment[i], b = key[i];
        if (a >= 'a' && a <= 'z') a = (char) (a - 32);
        if (b >= 'a' && b <= 'z') b = (char) (b - 32);
        if (a != b) return false;
    }
    return true;
}

/* Collected during the metadata pass. */
struct FlacMeta {
    TagConfig tags;
    FlacArt   art;
    uint32_t maxFrameBytes = 0;
};

/* dr_flac metadata callback: pull Vorbis comments and the best PICTURE block. */
static inline void flac_on_meta(void *pUserData, drflac_metadata *m) {
    FlacMeta *fm = (FlacMeta *) pUserData;
    if (m->type == DRFLAC_METADATA_BLOCK_TYPE_STREAMINFO) {
        // Despite dr_flac's field name, STREAMINFO stores compressed bytes.
        fm->maxFrameBytes = m->data.streaminfo.maxFrameSizeInPCMFrames;
    } else if (m->type == DRFLAC_METADATA_BLOCK_TYPE_VORBIS_COMMENT) {
        drflac_vorbis_comment_iterator it;
        drflac_init_vorbis_comment_iterator(&it, m->data.vorbis_comment.commentCount,
                                            m->data.vorbis_comment.pComments);
        uint32_t clen = 0;
        const char *c;
        while ((c = drflac_next_vorbis_comment(&it, &clen)) != NULL) {
            auto val = [&](const char *key) -> std::string {
                size_t kl = strlen(key) + 1;               /* "KEY=" */
                return std::string(c + kl, clen - (uint32_t) kl);
            };
            if      (flac_key_is(c, clen, "TITLE"))       fm->tags.title   = val("TITLE");
            else if (flac_key_is(c, clen, "ARTIST"))      fm->tags.artist  = val("ARTIST");
            else if (flac_key_is(c, clen, "ALBUM"))       fm->tags.album   = val("ALBUM");
            else if (flac_key_is(c, clen, "DATE"))        fm->tags.year    = val("DATE");
            else if (flac_key_is(c, clen, "COMMENT"))     fm->tags.comment = val("COMMENT");
            else if (flac_key_is(c, clen, "TRACKNUMBER")) fm->tags.track   = val("TRACKNUMBER");
            else if (flac_key_is(c, clen, "GENRE"))       fm->tags.genre   = val("GENRE");
        }
        if (!fm->tags.title.empty() || !fm->tags.artist.empty() || !fm->tags.album.empty() ||
            !fm->tags.year.empty()  || !fm->tags.comment.empty() ||
            !fm->tags.track.empty() || !fm->tags.genre.empty())
            fm->tags.any = true;
    } else if (m->type == DRFLAC_METADATA_BLOCK_TYPE_PICTURE) {
        /* Prefer front cover (type 3); otherwise take the first picture seen.
         * pPictureData points to a temporary buffer -- copy it now. */
        int t = (int) m->data.picture.type;
        bool better = fm->art.data.empty() || (t == 3 && fm->art.type != 3);
        if (better && m->data.picture.pictureDataSize > 0 && m->data.picture.pPictureData) {
            fm->art.data.assign(m->data.picture.pPictureData,
                                m->data.picture.pPictureData + m->data.picture.pictureDataSize);
            fm->art.mime.assign(m->data.picture.mime ? m->data.picture.mime : "",
                                m->data.picture.mimeLength);
            fm->art.type = t;
        }
    }
}

extern "C" int superlame_flac_next_frame(drflac *p, size_t *maxBytes, int *damaged);
extern "C" size_t superlame_flac_byte_position(const drflac *p);

struct FlacFrameCheck {
    size_t maxBytes = 0;
    int damaged = 0;
    uint32_t changedRate = 0;
};

// A single dr_flac read can span many compressed frames. Limit each read
// to one frame so even a brief change inside a worker's range is visible.
static inline uint64_t flac_read_block(drflac *p, uint64_t want, float *dst, FlacFrameCheck &check) {
    uint64_t done = 0;
    while (done < want) {
        const auto &frame = p->currentFLACFrame;
        if (!frame.pcmFramesRemaining && !superlame_flac_next_frame(p, &check.maxBytes, &check.damaged)) break;
        // A zero rate code inherits STREAMINFO. A seek can leave a partial frame.
        if (frame.header.sampleRate && frame.header.sampleRate != p->sampleRate) {
            check.changedRate = frame.header.sampleRate;
            break;
        }
        uint64_t n = std::min<uint64_t>(want - done, frame.pcmFramesRemaining);
        if (!n || drflac_read_pcm_frames_f32(p, n, dst + done * p->channels) != n) break;
        done += n;
    }
    return done;
}

// Where a reader stands: the byte after its current frame, and the samples it
// has yet to take from that frame. Loads the next frame at a frame boundary, so
// one place in the stream has one value. Returns false at the end of the stream.
struct FlacPlace { size_t byte = 0; uint32_t left = 0; };

static inline bool flac_place(drflac *p, FlacPlace &place, FlacFrameCheck &check) {
    const auto &frame = p->currentFLACFrame;
    if (!frame.pcmFramesRemaining && !superlame_flac_next_frame(p, &check.maxBytes, &check.damaged)) return false;
    place.byte = superlame_flac_byte_position(p);
    place.left = frame.pcmFramesRemaining;
    return true;
}

/* Decode a FLAC file already loaded in `buf` into `w` (interleaved float).
 * Returns false on any decode error. Fills `meta` with embedded tags/art. */
static inline bool DecodeFlac(const std::vector<unsigned char> &buf, WavData &w,
                              FlacMeta &meta, int nThreads, bool quiet) {
    /* --- metadata + stream info (single open over the whole file) --- */
    drflac *pf = drflac_open_memory_with_metadata(buf.data(), buf.size(),
                                                  flac_on_meta, &meta, NULL);
    if (!pf) {
        fprintf(stderr, "FLAC: could not open/parse stream\n");
        return false;
    }
    int      rate    = (int) pf->sampleRate;
    int      ch      = (int) pf->channels;
    int      bits    = (int) pf->bitsPerSample;
    uint64_t frames  = pf->totalPCMFrameCount;   /* per-channel frame count (0 = unknown) */
    drflac_close(pf);

    if (ch < 1 || ch > 2) { fprintf(stderr, "FLAC: only mono/stereo (%d ch)\n", ch); return false; }
    if (rate < 1 || rate > 384000) { fprintf(stderr, "FLAC: bad sample rate %d\n", rate); return false; }
    /* 32-bit-per-sample FLAC (a recent, rare format addition) is not decodable
     * by the bundled dr_flac -- both its f32 and s32 readers return no samples.
     * Refuse cleanly with an honest reason rather than emitting silence. */
    if (bits > 24) {
        fprintf(stderr, "FLAC: %d-bit-per-sample streams are not supported "
                "(the bundled decoder handles up to 24-bit).\n", bits);
        return false;
    }

    /* STREAMINFO's sample count is untrusted input: a corrupt header can claim
     * billions of frames for a tiny file, and sizing the output buffer from
     * that claim is an allocation bomb (fuzzing found a ~10 KB file demanding
     * ~30 GB, which thrashes instead of failing). Real FLAC cannot store more
     * than ~420 samples per byte even for constant silence (a 4608-sample
     * frame needs ~11 bytes), so a claim past 512x the file size is a lie:
     * treat the length as unknown and take the streaming path, which sizes
     * buffers by what actually decodes. */
    if (frames > (uint64_t) buf.size() * 512) {
        if (!quiet)
            fprintf(stderr, "FLAC: header claims %llu frames -- implausible for a "
                    "%zu-byte file; treating length as unknown\n",
                    (unsigned long long) frames, buf.size());
        frames = 0;
    }
    if (frames > (uint64_t) INT_MAX / (uint64_t) ch) {
        fprintf(stderr, "FLAC: input has %llu samples; this build supports at most %d.\n"
                "Split the input into shorter pieces.\n",
                (unsigned long long) frames * (uint64_t) ch, INT_MAX);
        return false;
    }

    auto validRate = [&](const FlacFrameCheck &check) {
        if (!check.changedRate) return true;
        fprintf(stderr, "FLAC: sample rate changes from %d to %u Hz; variable-rate input is unsupported\n",
                rate, check.changedRate);
        return false;
    };
    auto warnSize = [&](size_t observed) {
        // Zero means unspecified. A wrong maximum alone does not invalidate PCM.
        if (meta.maxFrameBytes && observed > meta.maxFrameBytes)
            fprintf(stderr, "FLAC warning: STREAMINFO maximum frame size is %u bytes, observed %zu bytes\n",
                    meta.maxFrameBytes, observed);
    };

    w.rate = rate; w.channels = ch; w.bits = bits;
    w.useFloat = true;
    w.samples.clear();

    /* Decide the decode strategy:
     *  - known total AND <=24-bit  -> multithreaded range-parallel (fast path)
     *  - unknown total, or >24-bit -> single-threaded streaming (robust path)
     * The streaming path also covers files where STREAMINFO omits the sample
     * count (a legal FLAC), which we must NOT reject. */
    bool canMT = (frames > 0) && (bits <= 24) && (nThreads > 1);

    if (canMT) {
        /* --- multithreaded range-parallel decode (known length, <=24-bit) --- *
         * Each thread opens its OWN drflac over the same (immutable) memory buffer,
         * seeks to its start frame, and decodes its slice into the shared output.
         * Threads write disjoint regions, so no locking is needed.
         * Seeking trusts the frame numbers, which are wrong in files cut or
         * joined without re-encoding. So each slice must begin exactly where
         * the one before it ended, and the last must end with the stream. */
        /* Resize without single-threaded zero-fill (NoInitAlloc) so OS page
         * faults happen in parallel across the worker threads. */
        w.samplesF.resize((size_t) frames * ch);
        int workers = std::max(1, nThreads);
        const uint64_t MIN_PER_THREAD = 1u << 16;      /* 64k frames */
        if (frames / (uint64_t) workers < MIN_PER_THREAD)
            workers = (int) std::max<uint64_t>(1, frames / MIN_PER_THREAD);
        if (workers < 1) workers = 1;

        std::vector<std::thread> pool;
        std::vector<int> ok(workers, 1);
        std::vector<FlacFrameCheck> checks(workers);
        std::vector<FlacPlace> begins(workers), ends(workers);
        for (int k = 0; k < workers; k++) {
            uint64_t f0 = frames *  (uint64_t) k      / (uint64_t) workers;
            uint64_t f1 = frames * ((uint64_t) k + 1) / (uint64_t) workers;
            if (f1 <= f0) continue;
            pool.emplace_back([&, k, f0, f1]() {
                drflac *p = drflac_open_memory(buf.data(), buf.size(), NULL);
                if (!p) { ok[k] = 0; return; }
                if ((f0 != 0 && !drflac_seek_to_pcm_frame(p, f0)) || !flac_place(p, begins[k], checks[k])) {
                    drflac_close(p); ok[k] = 0; return;
                }
                uint64_t want = f1 - f0;
                float   *dst  = w.samplesF.data() + (size_t) f0 * ch;
                uint64_t got  = flac_read_block(p, want, dst, checks[k]);
                if (got != want || checks[k].damaged) ok[k] = 0;   /* decode error/desync */
                FlacFrameCheck next;
                if (flac_place(p, ends[k], next) == (f1 == frames)) ok[k] = 0;
                drflac_close(p);
            });
        }
        for (auto &t : pool) t.join();
        for (int k = 1; k < workers; k++)
            if (begins[k].byte != ends[k - 1].byte || begins[k].left != ends[k - 1].left) ok[k] = 0;
        size_t largest = 0;
        for (const auto &check : checks) {
            if (!validRate(check)) return false;
            largest = std::max(largest, check.maxBytes);
        }

        const int failed = (int) (std::find(ok.begin(), ok.end(), 0) - ok.begin());
        if (failed == workers) {
            warnSize(largest);
            if (!quiet)
                fprintf(stderr, "decoded FLAC: %d Hz %d-bit %s, %.2f s (%d thread%s)\n",
                        rate, bits, ch == 1 ? "mono" : "stereo",
                        (double) frames / rate, workers, workers == 1 ? "" : "s");
            return true;
        }
        /* A failed segment may be a seek/desync on an odd file. Reading straight
         * through is more tolerant, and settles whether any audio is missing. */
        if (!quiet) fprintf(stderr, "FLAC: MT segment %d failed; retrying single-threaded...\n", failed);
        w.samplesF.clear();
    }

    /* --- single-threaded streaming decode --- */
    drflac *p = drflac_open_memory(buf.data(), buf.size(), NULL);
    if (!p) { fprintf(stderr, "FLAC: could not open stream for decode\n"); return false; }
    FlacFrameCheck check;
    const uint64_t CHUNK = 1u << 16;                 /* frames per read */
    if (frames > 0) w.samplesF.reserve((size_t) frames * ch);
    std::vector<float> tmp((size_t) CHUNK * ch);
    uint64_t total = 0;
    for (;;) {
        uint64_t got = flac_read_block(p, CHUNK, tmp.data(), check);
        if (!got || check.changedRate) break;
        if (got > (uint64_t) INT_MAX / (uint64_t) ch - total) {
            drflac_close(p);
            fprintf(stderr, "FLAC: input exceeds %d samples; split the input into shorter pieces.\n", INT_MAX);
            return false;
        }
        w.samplesF.insert(w.samplesF.end(), tmp.begin(), tmp.begin() + (size_t) got * ch);
        total += got;
    }
    drflac_close(p);
    if (!validRate(check)) return false;
    if (total == 0) { fprintf(stderr, "FLAC: no audio decoded\n"); return false; }
    /* Never encode part of a file as if it were whole. STREAMINFO's total
     * settles it; without one, any sign of a lost frame does. */
    if (frames ? total < frames : check.damaged != 0) {
        if (frames)
            fprintf(stderr, "FLAC: input is damaged, truncated or uses an unsupported feature (decoded %llu of %llu samples)\n",
                    (unsigned long long) total, (unsigned long long) frames);
        else
            fprintf(stderr, "FLAC: input is damaged, truncated or uses an unsupported feature (decoded %llu samples)\n",
                    (unsigned long long) total);
        return false;
    }
    warnSize(check.maxBytes);
    if (!quiet)
        fprintf(stderr, "decoded FLAC: %d Hz %d-bit %s, %.2f s (1 thread%s)\n",
                rate, bits, ch == 1 ? "mono" : "stereo", (double) total / rate, canMT ? ", fallback" : "");
    return true;
}

#endif
