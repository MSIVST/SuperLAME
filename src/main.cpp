/* superlame-mt: standalone SuperFast multithreaded LAME MP3 encoder.
 *
 * Orchestration ported from SuperFast lame.cpp (EncoderLAME), (C) 2007-2018
 * Robert Kausch, GPL v2+. Reads a PCM WAV, encodes via N parallel libmp3lame
 * instances on overlapping chunks, reassembles a bit-reservoir-correct MP3.
 */
#include "worker.h"
#include "repacker.h"
#include "iodriver.h"
#include "lame_dispatch.h"
#include "mp3frame.h"
#include "decode.h"
#include "resample.h"
#include "tags.h"
#include "flac_decode.h"

#include <lame.h>
#include <vector>
#include <string>
#include <cstdio>
#include <cstdlib>
#include <charconv>
#include <climits>
#include <cstring>
#include <cstdint>
#include <cmath>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <exception>
#include <algorithm>
#include <chrono>
#include <ctime>
#include <new>
#include <memory>
#include <system_error>

/* --------------------- Unicode-safe path handling ---------------------- *
 * On Windows the ANSI argv (main's char**) cannot represent characters
 * outside the active code page (e.g. the U+221E infinity in a filename), so
 * paths arrive corrupted. We instead take the original UTF-16 command line,
 * carry path args as UTF-8, and open files via _wfopen after converting back
 * to UTF-16. On non-Windows, fopen with the UTF-8 bytes is already correct. */
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX          /* keep windows.h from clobbering std::min/std::max */
#endif
#include <windows.h>
static std::wstring utf8_to_w(const char *s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    std::wstring w(n ? n - 1 : 0, L'\0');
    if (n) MultiByteToWideChar(CP_UTF8, 0, s, -1, &w[0], n);
    return w;
}
static std::string w_to_utf8(const wchar_t *w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n ? n - 1 : 0, '\0');
    if (n) WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    return s;
}
#include <io.h>
#include <fcntl.h>
static FILE *open_utf8(const char *path, const wchar_t *mode) {
    /* "-" means stdin (read) or stdout (write); use it in binary mode. */
    if (path[0] == '-' && path[1] == '\0') {
        bool reading = (mode[0] == L'r');
        FILE *f = reading ? stdin : stdout;
        _setmode(_fileno(f), _O_BINARY);
        return f;
    }
    return _wfopen(utf8_to_w(path).c_str(), mode);
}
#else
#include <sys/stat.h>
#include <unistd.h>
static FILE *open_utf8(const char *path, const char *mode) {
    if (path[0] == '-' && path[1] == '\0') return (mode[0] == 'r') ? stdin : stdout;
    return fopen(path, mode);
}
#endif

/* Compare the actual files before truncating the open destination. This also
 * covers hard links, symlinks, and stdin redirected from an ordinary file. */
struct FileIdentity {
    bool regular = false;
    uint64_t device = 0, index = 0;

    bool read(FILE *f) {
#ifdef _WIN32
        HANDLE h = (HANDLE) _get_osfhandle(_fileno(f));
        DWORD type = GetFileType(h);
        if (type != FILE_TYPE_DISK) return type == FILE_TYPE_PIPE || type == FILE_TYPE_CHAR;
        BY_HANDLE_FILE_INFORMATION info;
        if (!GetFileInformationByHandle(h, &info)) return false;
        device = info.dwVolumeSerialNumber;
        index = ((uint64_t) info.nFileIndexHigh << 32) | info.nFileIndexLow;
#else
        struct stat info;
        if (fstat(fileno(f), &info)) return false;
        if (!S_ISREG(info.st_mode)) return true;
        device = info.st_dev;
        index = info.st_ino;
#endif
        regular = true;
        return true;
    }
    bool matches(const FileIdentity &other) const {
        return regular && other.regular && device == other.device && index == other.index;
    }
};

static FILE *OpenOutput(const char *path, const FileIdentity &audio, const FileIdentity &cover) {
#ifdef _WIN32
    FILE *f = open_utf8(path, L"ab");
#else
    FILE *f = open_utf8(path, "ab");
#endif
    if (!f) return nullptr;
    FileIdentity dest;
    bool ok = dest.read(f);
    if (dest.matches(audio) || dest.matches(cover)) {
        fprintf(stderr, "output refers to an input file: %s\n", path);
        ok = false;
    }
    if (ok && f != stdout && dest.regular) {
#ifdef _WIN32
        ok = _chsize_s(_fileno(f), 0) == 0;
#else
        ok = ftruncate(fileno(f), 0) == 0;
#endif
    }
    if (ok) return f;
    if (f != stdout) fclose(f);
    return nullptr;
}

/* 64-bit file size via the current position (ftell overflows a 32-bit long on
 * Windows for files > 2 GB, which otherwise silently corrupts large reads). */
static int64_t FileSize64(FILE *f) {
#ifdef _WIN32
    if (_fseeki64(f, 0, SEEK_END) != 0) return -1;
    int64_t n = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    return n;
#else
    if (fseeko(f, 0, SEEK_END) != 0) return -1;
    int64_t n = (int64_t) ftello(f);
    fseeko(f, 0, SEEK_SET);
    return n;
#endif
}

/* Process CPU time (kernel+user, summed over all threads) in seconds. --bench
 * reports it next to wall time: play/cpu is the per-core figure comparable to
 * stock LAME's "x", and cpu/wall is the parallel efficiency that tells whether
 * added threads still buy anything. Granularity is the scheduler tick (~15.6 ms
 * on Windows) -- fine for whole-run deltas. std::clock() is process CPU time on
 * POSIX (and what LAME's own frontend uses). */
static double ProcessCpuSeconds() {
#ifdef _WIN32
    FILETIME crt, exit_, kern, user;
    if (GetProcessTimes(GetCurrentProcess(), &crt, &exit_, &kern, &user)) {
        auto ft = [](const FILETIME &t) {
            return (double) (((uint64_t) t.dwHighDateTime << 32) | t.dwLowDateTime) * 1e-7;
        };
        return ft(kern) + ft(user);
    }
#endif
    return (double) std::clock() / CLOCKS_PER_SEC;
}

/* ------------------------------ RAM guard ------------------------------- *
 * The encoder holds the whole input, its float expansion, the resampler
 * scratch, and the whole output MP3 in RAM. This estimates peak usage from the
 * input size and refuses (or warns) up front instead of crashing on bad_alloc. */
static uint64_t AvailablePhysicalRAM() {
#ifdef _WIN32
    MEMORYSTATUSEX ms; ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) return (uint64_t) ms.ullAvailPhys;
    return 0;
#else
    long pages = sysconf(_SC_AVPHYS_PAGES), ps = sysconf(_SC_PAGE_SIZE);
    return (pages > 0 && ps > 0) ? (uint64_t) pages * ps : 0;
#endif
}

/* Rough peak-RAM estimate for encoding an input of `fileBytes`, at `bits` depth.
 * Keep the conservative headroom for rate expansion and encoder buffers.
 * Resampler scratch itself is bounded independently of track length. */
static uint64_t EstimatePeakRAM(uint64_t fileBytes, int bits, bool willResample, bool streamedWav = false) {
    /* Seekable WAV/RF64/BW64/Wave64 streams directly from FILE* without a
     * full-file raw buffer; FLAC/AIFF/stdin hold the raw file in RAM during load. */
    double mult = streamedWav ? 0.0 : 1.0;
    if (bits > 16) {
        /* 24/32-bit -> float samples ~ (32/bits)x the packed data. */
        mult += (bits == 24) ? 4.0 / 3.0 : 1.0;   /* float buffer */
        if (willResample) mult += 1.25;           /* resampled float output */
    } else {
        mult += 1.0;                              /* short samples buffer */
        if (willResample) mult += 1.25;
    }
    mult += 0.35;                                 /* output MP3 (worst-case-ish) */
    return (uint64_t) (fileBytes * mult);
}

/* --------------------- output frame-chain validation ------------------- *
 * Walk the encoded MP3 frame by frame, following each frame's size to the
 * next. Return the coded audio frame count, excluding a leading Info/Xing
 * frame, or -1 for an incomplete or invalid chain. */
static int CountAudioFrames(const std::vector<unsigned char> &d) {
    int64_t sz = (int64_t) d.size();
    int64_t pos = 0;
    /* Skip an ID3v2 tag if present. */
    if (sz > 10 && d[0] == 'I' && d[1] == 'D' && d[2] == '3')
        pos = 10 + (((d[6] & 0x7F) << 21) | ((d[7] & 0x7F) << 14) | ((d[8] & 0x7F) << 7) | (d[9] & 0x7F));
    /* Find first sync. */
    while (pos + 4 < sz && !mp3::IsValidFrame(d.data() + pos)) pos++;
    if (pos + 4 >= sz) return -1;
    const int64_t first = pos;
    int frames = 0;
    while (pos + 4 <= sz) {
        const unsigned char *frame = d.data() + pos;
        if (!mp3::IsValidFrame(frame)) return -1;
        int fb = mp3::GetFrameSize(frame);
        if (pos + fb > sz) return -1;
        frames++;
        if (pos == first) {
            int off = mp3::GetHeaderLength(frame) + mp3::GetSideInfoLength(frame);
            if (off + 4 <= fb && (!memcmp(frame + off, "Info", 4) || !memcmp(frame + off, "Xing", 4)))
                frames--;
        }
        pos += fb;
    }
    return pos == sz ? frames : -1;
}

/* ------------------------------ WAV reader ------------------------------ */
/* WavData lives in audiodata.h (shared with flac_decode.h). */

static uint32_t rd32(const u8 *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t) p[3] << 24); }
static uint16_t rd16(const u8 *p) { return p[0] | (p[1] << 8); }

static uint64_t rd64(const u8 *p) { return rd32(p) | ((uint64_t) rd32(p + 4) << 32); }

static bool Wave64Id(const u8 *p, const char *id) {
    static const u8 tail[] = {0xf3,0xac,0xd3,0x11,0x8c,0xd1,0x00,0xc0,0x4f,0x8e,0xdb,0x8a};
    return !memcmp(p, id, 4) && !memcmp(p + 4, tail, sizeof tail);
}

/* Identify an image by magic bytes. Returns "image/jpeg" / "image/png" for the
 * two formats MP3 players actually render as APIC cover art, or nullptr for
 * anything else (WebP/JXL/GIF/BMP/...) which we deliberately refuse rather than
 * embed art no player will show. */
static const char *SniffCoverMime(const std::vector<unsigned char> &b) {
    if (b.size() >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF) return "image/jpeg";
    if (b.size() >= 8 && b[0] == 0x89 && b[1] == 0x50 && b[2] == 0x4E && b[3] == 0x47 &&
        b[4] == 0x0D && b[5] == 0x0A && b[6] == 0x1A && b[7] == 0x0A)  return "image/png";
    return nullptr;
}

/* Clamp a 32-bit value into 16-bit signed range. (Retained for reference.) */
[[maybe_unused]] static inline short clamp16(int32_t v) {
    if (v >  32767) return  32767;
    if (v < -32768) return -32768;
    return (short) v;
}

static bool ReadAiff(const std::vector<u8> &buf, WavData &w);   /* fwd decl */

/* FLAC decode is routed through ReadWav (same in-RAM buffer). ReadWav's
 * signature is fixed (used in the RAM-guard peek too), so the decode knobs and
 * the metadata/art it recovers are carried in file-scope state set/read by
 * main() around the call. */
static int      g_flacThreads = 1;      /* set before ReadWav; MT decode width */
static bool     g_flacQuiet   = false;
static FlacMeta g_flacMeta;             /* embedded tags + front-cover art */
static bool     g_inputWasFlac = false; /* true if the last ReadWav decoded FLAC */

/* LAME 4.1 refuses a float sample that is NaN, infinite, or more than 4096
 * times full scale (its MAX_INPUT_SCALE), but only once encoding reaches it.
 * Float input is screened here, with 4.1's message, so such a file is refused
 * before anything is encoded. */
static bool FloatSamplesEncodable(const FloatVec &s) {
    for (float v : s) {
        if (!std::isfinite(v) || v > 4096.0f || v < -4096.0f) {
            fprintf(stderr, "the input holds a sample that is not a number, is infinite, "
                            "or is more than 4096 times full scale\n");
            return false;
        }
    }
    return true;
}

static bool Seek64(FILE *f, uint64_t pos) {
#ifdef _WIN32
    return _fseeki64(f, (int64_t) pos, SEEK_SET) == 0;
#else
    return fseeko(f, (off_t) pos, SEEK_SET) == 0;
#endif
}

/* Stream a seekable WAV/RF64/BW64/Wave64 file directly from FILE* into WavData
 * without allocating a second full-file raw buffer in RAM. */
static bool ReadWavFromFile(FILE *f, uint64_t fileSize, const u8 *hdr, size_t hdrLen, WavData &w) {
    const bool w64 = hdrLen >= 40 && !memcmp(hdr, "riff\x2e\x91\xcf\x11\xa5\xd6\x28\xdb\x04\xc1\x00\x00", 16)
                     && Wave64Id(hdr + 24, "wave");
    const bool rf64 = hdrLen >= 12 && (!memcmp(hdr, "RF64", 4) || !memcmp(hdr, "BW64", 4));
    if (!w64 && (hdrLen < 12 || (!rf64 && memcmp(hdr, "RIFF", 4)) || memcmp(hdr + 8, "WAVE", 4))) {
        fprintf(stderr, "expected WAV, RF64, BW64, Wave64, AIFF or FLAC input\n"); return false;
    }

    int fmtTag = 0, bits = 0;
    bool isFloat = false, haveFmt = false;
    uint64_t usz = fileSize, p = w64 ? 40 : 12;
    uint64_t dataSize = 0;
    uint32_t entries = 0, nextEntry = 0;
    std::vector<u8> ds64;
    auto invalid = []() { fprintf(stderr, "truncated or invalid WAV container\n"); return false; };
    uint64_t extent = 0;
    if (rf64) {
        if (usz < 48) return invalid();
        u8 dsh[8];
        if (!Seek64(f, 12) || fread(dsh, 1, 8, f) != 8 || memcmp(dsh, "ds64", 4)) return invalid();
        uint64_t len = rd32(dsh + 4);
        if (len < 28 || len > usz - 20 || len > (64u << 20)) return invalid();
        ds64.resize((size_t) len);
        if (fread(ds64.data(), 1, (size_t) len, f) != (size_t) len) return invalid();
        entries = rd32(ds64.data() + 24);
        if (entries > (len - 28) / 12) return invalid();
        extent   = rd64(ds64.data() + 0);
        dataSize = rd64(ds64.data() + 8);
        p = 20 + len + (len & 1);
    } else {
        extent = w64 ? rd64(hdr + 16) : rd32(hdr + 4);
    }
    if (w64 || rf64 || (extent && extent != UINT32_MAX)) {
        uint64_t prefix = w64 ? 0 : 8;
        if (extent > usz - prefix) return invalid();
        usz = extent + prefix;
    }

    const unsigned header = w64 ? 24 : 8;
    while (p + header <= usz) {
        u8 ck[24];
        if (!Seek64(f, p) || fread(ck, 1, header, f) != header) return invalid();
        const bool data = w64 ? Wave64Id(ck, "data") : !memcmp(ck, "data", 4);
        uint64_t cksz = w64 ? rd64(ck + 16) : rd32(ck + 4);
        uint64_t body = p + header;
        if (w64) {
            if (cksz < header) return invalid();
            cksz -= header;
        } else if (rf64 && cksz == UINT32_MAX) {
            if (data) cksz = dataSize;
            else {
                if (nextEntry >= entries) return invalid();
                const u8 *entry = ds64.data() + 28 + 12ULL * nextEntry++;
                if (memcmp(entry, ck, 4)) return invalid();
                cksz = rd64(entry + 4);
            }
        } else if (!rf64 && data && (cksz == UINT32_MAX || (!cksz && !extent))) {
            cksz = usz - body;
        }
        if (cksz > usz - body) return invalid();

        if (w64 ? Wave64Id(ck, "fmt ") : !memcmp(ck, "fmt ", 4)) {
            if (cksz < 16) { fprintf(stderr, "WAV: short fmt chunk\n"); return false; }
            u8 payload[40];
            size_t want = (size_t) std::min<uint64_t>(cksz, sizeof payload);
            if (fread(payload, 1, want, f) != want) return invalid();
            fmtTag     = rd16(payload);
            w.channels = rd16(payload + 2);
            w.rate     = rd32(payload + 4);
            bits       = rd16(payload + 14);
            if (fmtTag == 0xFFFE && want >= 26) fmtTag = rd16(payload + 24);
            isFloat = (fmtTag == 3);
            haveFmt = true;
            w.bits  = bits;
        } else if (data) {
            if (!haveFmt) { fprintf(stderr, "WAV has no fmt chunk\n"); return false; }
            if (fmtTag != 1 && fmtTag != 3) {
                fprintf(stderr, "unsupported WAV encoding (format tag %d); only PCM and IEEE float\n", fmtTag);
                return false;
            }
            if (w.channels < 1 || w.channels > 2) {
                fprintf(stderr, "unsupported channel count %d (mono or stereo only)\n", w.channels);
                return false;
            }
            if (w.rate < 1 || w.rate > 384000) {
                fprintf(stderr, "unsupported sample rate %d\n", w.rate);
                return false;
            }
            int bytesPerSample = bits / 8;
            if (bytesPerSample < 1) { fprintf(stderr, "bad bit depth %d\n", bits); return false; }
            if (cksz % (uint64_t) (bytesPerSample * w.channels)) return invalid();
            uint64_t nSamples64 = cksz / bytesPerSample;
            if (nSamples64 > (uint64_t) INT_MAX) {
                fprintf(stderr, "too many input samples; split the file into shorter pieces\n"); return false;
            }
            size_t nSamples = (size_t) nSamples64;
            size_t dataBytes = (size_t) cksz;

            if (!isFloat && (bits == 8 || bits == 16)) {
                w.useFloat = false;
                w.samples.resize(nSamples);
                if (bits == 16) {
                    if (dataBytes > 0 && fread(w.samples.data(), 1, dataBytes, f) != dataBytes) return invalid();
                } else {
                    u8 buf[65536];
                    size_t done = 0;
                    while (done < nSamples) {
                        size_t chunk = std::min<size_t>(sizeof buf, nSamples - done);
                        if (fread(buf, 1, chunk, f) != chunk) return invalid();
                        for (size_t i = 0; i < chunk; i++)
                            w.samples[done + i] = (short) (((int) buf[i] - 128) << 8);
                        done += chunk;
                    }
                }
            } else {
                w.useFloat = true;
                w.samplesF.resize(nSamples);
                if (!isFloat && bits == 24) {
                    u8 buf[3 * 21845]; /* ~64 KB, exact multiple of 3 */
                    size_t done = 0;
                    while (done < nSamples) {
                        size_t chunk = std::min<size_t>(21845, nSamples - done);
                        if (fread(buf, 1, chunk * 3, f) != chunk * 3) return invalid();
                        for (size_t i = 0; i < chunk; i++) {
                            const u8 *s = buf + i * 3;
                            int32_t v = (s[0] << 8) | (s[1] << 16) | ((int32_t)(int8_t) s[2] << 24);
                            w.samplesF[done + i] = (float) v / 2147483648.0f;
                        }
                        done += chunk;
                    }
                } else if (!isFloat && bits == 32) {
                    u8 buf[65536];
                    size_t done = 0;
                    while (done < nSamples) {
                        size_t chunk = std::min<size_t>(sizeof buf / 4, nSamples - done);
                        if (fread(buf, 1, chunk * 4, f) != chunk * 4) return invalid();
                        for (size_t i = 0; i < chunk; i++)
                            w.samplesF[done + i] = (float) ((int32_t) rd32(buf + i * 4)) / 2147483648.0f;
                        done += chunk;
                    }
                } else if (isFloat && bits == 32) {
                    if (dataBytes > 0 && fread(w.samplesF.data(), 1, dataBytes, f) != dataBytes) return invalid();
                } else if (isFloat && bits == 64) {
                    u8 buf[65536];
                    size_t done = 0;
                    while (done < nSamples) {
                        size_t chunk = std::min<size_t>(sizeof buf / 8, nSamples - done);
                        if (fread(buf, 1, chunk * 8, f) != chunk * 8) return invalid();
                        for (size_t i = 0; i < chunk; i++) {
                            double dv; memcpy(&dv, buf + i * 8, 8);
                            w.samplesF[done + i] = (float) dv;
                        }
                        done += chunk;
                    }
                } else {
                    fprintf(stderr, "unsupported WAV: %d-bit %s\n", bits, isFloat ? "float" : "PCM");
                    return false;
                }
                if (isFloat && !FloatSamplesEncodable(w.samplesF)) return false;
            }
            return true;
        }
        const unsigned mask = w64 ? 7 : 1;
        p = body + ((cksz + mask) & ~(uint64_t) mask);
    }
    fprintf(stderr, "no data chunk\n");
    return false;
}

/* WAV reader accepting 8/16/24/32-bit integer PCM and 32/64-bit IEEE float,
 * including WAVE_FORMAT_EXTENSIBLE, any sample rate, mono or stereo. Everything
 * is converted to 16-bit signed interleaved samples (what the encoder takes).
 * 16-bit PCM is copied verbatim so that path stays bit-identical to before.
 * Also transparently dispatches to the AIFF parser for FORM/AIFF input. */
static bool ReadWav(const char *path, WavData &w, FileIdentity &source) {
#ifdef _WIN32
    FILE *f = open_utf8(path, L"rb");
#else
    FILE *f = open_utf8(path, "rb");
#endif
    if (!f) { fprintf(stderr, "cannot open input: %s\n", path); return false; }
    bool isStdin = (path[0] == '-' && path[1] == '\0');
    if (!source.read(f)) {
        fprintf(stderr, "cannot identify input: %s\n", path);
        if (!isStdin) fclose(f);
        return false;
    }
    std::vector<u8> buf;
    int64_t sz2 = isStdin ? -1 : FileSize64(f);
    if (!isStdin && sz2 >= 0) {
        u8 hdr[40];
        size_t hdrLen = (size_t) std::min<int64_t>(sz2, (int64_t) sizeof hdr);
        if (hdrLen > 0 && fread(hdr, 1, hdrLen, f) != hdrLen) { fclose(f); return false; }
        bool isAiff = hdrLen >= 12 && !memcmp(hdr, "FORM", 4) && !memcmp(hdr + 8, "AIFF", 4);
        bool isFlac = hdrLen >= 4  && !memcmp(hdr, "fLaC", 4);
        if (!isAiff && !isFlac) {
            bool ok = ReadWavFromFile(f, (uint64_t) sz2, hdr, hdrLen, w);
            fclose(f);
            return ok;
        }
        buf.resize((size_t) sz2);
        if (hdrLen > 0) memcpy(buf.data(), hdr, hdrLen);
        if ((size_t) sz2 > hdrLen &&
            fread(buf.data() + hdrLen, 1, (size_t) sz2 - hdrLen, f) != (size_t) sz2 - hdrLen) {
            fclose(f); return false;
        }
        fclose(f);
    } else {
        /* Non-seekable (stdin/pipe): read to EOF. */
        unsigned char chunk[64 * 1024];
        size_t r;
        while ((r = fread(chunk, 1, sizeof chunk, f)) > 0) buf.insert(buf.end(), chunk, chunk + r);
        if (!isStdin) fclose(f);
    }
    int64_t sz = (int64_t) buf.size();

    /* AIFF (big-endian) is handled by a separate parser on the same bytes. */
    if (sz >= 12 && memcmp(buf.data(), "FORM", 4) == 0 && memcmp(buf.data() + 8, "AIFF", 4) == 0)
        return ReadAiff(buf, w);

    /* FLAC: "fLaC" magic. Decode from the in-RAM buffer into the float path. */
    if (sz >= 4 && memcmp(buf.data(), "fLaC", 4) == 0) {
        g_flacMeta = FlacMeta{};
        bool ok = DecodeFlac(buf, w, g_flacMeta, g_flacThreads, g_flacQuiet);
        g_inputWasFlac = ok;
        return ok;
    }

    const u8 *base = buf.data();
    const bool w64 = sz >= 40 && !memcmp(base, "riff\x2e\x91\xcf\x11\xa5\xd6\x28\xdb\x04\xc1\x00\x00", 16)
                     && Wave64Id(base + 24, "wave");
    const bool rf64 = sz >= 12 && (!memcmp(base, "RF64", 4) || !memcmp(base, "BW64", 4));
    if (!w64 && (sz < 12 || (!rf64 && memcmp(base, "RIFF", 4)) || memcmp(base + 8, "WAVE", 4))) {
        fprintf(stderr, "expected WAV, RF64, BW64, Wave64, AIFF or FLAC input\n"); return false;
    }

    int fmtTag = 0, bits = 0;
    bool isFloat = false, haveFmt = false;
    uint64_t usz = buf.size(), p = w64 ? 40 : 12;
    uint64_t dataSize = 0;
    uint32_t entries = 0, nextEntry = 0;
    auto invalid = []() { fprintf(stderr, "truncated or invalid WAV container\n"); return false; };
    if (rf64) {
        // ds64 precedes all chunks whose sizes may need a 64-bit override.
        if (usz < 48 || memcmp(base + 12, "ds64", 4)) return invalid();
        uint64_t len = rd32(base + 16);
        entries = rd32(base + 44);
        if (len < 28 || len > usz - 20 || entries > (len - 28) / 12) return invalid();
        dataSize = rd64(base + 28);
        p = 20 + len + (len & 1);
    }
    uint64_t extent = w64 ? rd64(base + 16) : rf64 ? rd64(base + 20) : rd32(base + 4);
    // Unseekable RIFF writers cannot backfill the file and data sizes.
    if (w64 || rf64 || (extent && extent != UINT32_MAX)) {
        uint64_t prefix = w64 ? 0 : 8;
        if (extent > usz - prefix) return invalid();
        usz = extent + prefix;
    }

    const unsigned header = w64 ? 24 : 8;
    while (p + header <= usz) {
        const u8 *ck = base + p;
        const bool data = w64 ? Wave64Id(ck, "data") : !memcmp(ck, "data", 4);
        uint64_t cksz = w64 ? rd64(ck + 16) : rd32(ck + 4);
        uint64_t body = p + header;
        if (w64) {
            if (cksz < header) return invalid();
            cksz -= header;
        } else if (rf64 && cksz == UINT32_MAX) {
            if (data) cksz = dataSize;
            else {
                if (nextEntry >= entries) return invalid();
                const u8 *entry = base + 48 + 12ULL * nextEntry++;
                if (memcmp(entry, ck, 4)) return invalid();
                cksz = rd64(entry + 4);
            }
        } else if (!rf64 && data && (cksz == UINT32_MAX || (!cksz && !extent))) {
            cksz = usz - body;
        }
        if (cksz > usz - body) return invalid();
        const u8 *payload = base + body;
        if (w64 ? Wave64Id(ck, "fmt ") : !memcmp(ck, "fmt ", 4)) {
            if (cksz < 16) { fprintf(stderr, "WAV: short fmt chunk\n"); return false; }
            fmtTag     = rd16(payload);
            w.channels = rd16(payload + 2);
            w.rate     = rd32(payload + 4);
            bits       = rd16(payload + 14);
            /* WAVE_FORMAT_EXTENSIBLE: real format is the SubFormat GUID's first
             * 2 bytes (at fmt+24); only read it if the chunk is that long. */
            if (fmtTag == 0xFFFE && cksz >= 26) fmtTag = rd16(payload + 24);
            isFloat = (fmtTag == 3);
            haveFmt = true;
            w.bits  = bits;

        } else if (data) {
            if (!haveFmt) { fprintf(stderr, "WAV has no fmt chunk\n"); return false; }
            if (fmtTag != 1 && fmtTag != 3) {
                fprintf(stderr, "unsupported WAV encoding (format tag %d); only PCM and IEEE float\n", fmtTag);
                return false;
            }
            if (w.channels < 1 || w.channels > 2) {
                fprintf(stderr, "unsupported channel count %d (mono or stereo only)\n", w.channels);
                return false;
            }
            if (w.rate < 1 || w.rate > 384000) {
                fprintf(stderr, "unsupported sample rate %d\n", w.rate);
                return false;
            }

            const u8 *d = payload;
            size_t dataBytes = (size_t) cksz;
            int bytesPerSample = bits / 8;
            if (bytesPerSample < 1) { fprintf(stderr, "bad bit depth %d\n", bits); return false; }
            if (dataBytes % (bytesPerSample * w.channels)) return invalid();
            size_t nSamples = dataBytes / bytesPerSample;
            if (nSamples > INT_MAX) {
                fprintf(stderr, "too many input samples; split the file into shorter pieces\n"); return false;
            }

            /* 8 and 16-bit sources fit losslessly in 16-bit shorts -> short path,
             * which stays byte-for-byte identical to the original reader/encoder.
             * 24/32-bit and float carry more than 16 bits, so they go through the
             * full-precision normalized-float path (LAME's ieee_float encoder),
             * preserving resolution all the way to MP3 quantization. */
            if (!isFloat && (bits == 8 || bits == 16)) {
                w.useFloat = false;
                w.samples.resize(nSamples);
                if (bits == 16) {
                    memcpy(w.samples.data(), d, nSamples * 2);          /* exact */
                } else {
                    for (size_t i = 0; i < nSamples; i++)               /* u8, centred 128 */
                        w.samples[i] = (short) (((int) d[i] - 128) << 8);
                }
            } else {
                w.useFloat = true;
                w.samplesF.resize(nSamples);
                if (!isFloat && bits == 24) {
                    for (size_t i = 0; i < nSamples; i++) {
                        const u8 *s = d + i * 3;
                        int32_t v = (s[0] << 8) | (s[1] << 16) | ((int32_t)(int8_t) s[2] << 24);
                        w.samplesF[i] = (float) v / 2147483648.0f;     /* /2^31 -> +/-1 */
                    }
                } else if (!isFloat && bits == 32) {
                    for (size_t i = 0; i < nSamples; i++)
                        w.samplesF[i] = (float) ((int32_t) rd32(d + i * 4)) / 2147483648.0f;
                } else if (isFloat && bits == 32) {
                    memcpy(w.samplesF.data(), d, nSamples * 4);        /* already +/-1 float */
                } else if (isFloat && bits == 64) {
                    for (size_t i = 0; i < nSamples; i++) {
                        double dv; memcpy(&dv, d + i * 8, 8);
                        w.samplesF[i] = (float) dv;
                    }
                } else {
                    fprintf(stderr, "unsupported WAV: %d-bit %s\n", bits, isFloat ? "float" : "PCM");
                    return false;
                }
                if (isFloat && !FloatSamplesEncodable(w.samplesF)) return false;
            }
            return true;
        }
        const unsigned mask = w64 ? 7 : 1;
        p = body + ((cksz + mask) & ~(uint64_t) mask);
    }
    fprintf(stderr, "no data chunk\n");
    return false;
}

/* Big-endian readers for AIFF. */
static uint32_t rd32be(const u8 *p) { return ((uint32_t) p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
static uint16_t rd16be(const u8 *p) { return (p[0] << 8) | p[1]; }

/* Decode an 80-bit IEEE-754 extended float (AIFF sample rate field) to int. */
static long aiffRate(const u8 *p) {
    if (p[0] & 0x80) return 0; /* negative rate */
    int rawExp = ((p[0] & 0x7F) << 8) | p[1];
    if (rawExp == 0 || rawExp == 0x7FFF) return 0; /* zero, subnormal, Inf/NaN */
    int expo = rawExp - 16383 - 63;
    if (expo > 0 || expo < -128) return 0; /* wildly out of audio range */
    uint64_t mant = 0;
    for (int i = 0; i < 8; i++) mant = (mant << 8) | p[2 + i];
    double v = ldexp((double) mant, expo);
    if (!std::isfinite(v) || v < 1.0 || v > 1e9) return 0;
    return (long) (v + 0.5);
}

/* AIFF reader (16/24-bit big-endian PCM, mono/stereo). Converts to the same
 * WavData as ReadWav: 16-bit -> short path, 24-bit -> full-precision float. */
static bool ReadAiff(const std::vector<u8> &buf, WavData &w) {
    uint64_t sz = buf.size();
    if (sz < 12 || memcmp(buf.data(), "FORM", 4) != 0 || memcmp(buf.data() + 8, "AIFF", 4) != 0)
        return false;
    auto invalid = []() { fprintf(stderr, "truncated or invalid AIFF container\n"); return false; };
    uint64_t formSize = rd32be(buf.data() + 4);
    if (formSize < 4 || formSize > sz - 8) return invalid();
    sz = 8 + formSize;

    int bits = 0; bool haveComm = false;
    uint64_t p = 12;
    while (p + 8 <= sz) {
        const u8 *ck = buf.data() + p;
        uint64_t cksz = rd32be(ck + 4);
        uint64_t body = p + 8;                       /* offset of chunk body */
        if (cksz > sz - body) return invalid();

        if (memcmp(ck, "COMM", 4) == 0) {
            if (cksz < 18) { fprintf(stderr, "AIFF: short COMM chunk\n"); return false; }
            w.channels = rd16be(ck + 8);
            bits       = rd16be(ck + 8 + 6);
            w.rate     = (int) aiffRate(ck + 8 + 8);
            w.bits     = bits;
            if (w.rate < 1 || w.rate > 384000) { fprintf(stderr, "AIFF: bad sample rate %d\n", w.rate); return false; }
            haveComm = true;
        } else if (memcmp(ck, "SSND", 4) == 0) {
            if (!haveComm) { fprintf(stderr, "AIFF: no COMM chunk\n"); return false; }
            if (w.channels < 1 || w.channels > 2) { fprintf(stderr, "AIFF: only mono/stereo\n"); return false; }
            if (cksz < 8) { fprintf(stderr, "AIFF: short SSND chunk\n"); return false; }
            uint64_t soff = rd32be(ck + 8);          /* offset to first sample frame */
            if (soff > cksz - 8) { fprintf(stderr, "AIFF: bad SSND offset\n"); return false; }
            const u8 *d = ck + 8 + 8 + soff;
            uint64_t dataBytes = cksz - 8 - soff;    /* now guaranteed non-negative */
            int bps = bits / 8;
            if (bps < 1) { fprintf(stderr, "AIFF: bad bit depth %d\n", bits); return false; }
            if (dataBytes % (uint64_t) (bps * w.channels)) return invalid();
            uint64_t n64 = dataBytes / bps;
            if (n64 > (uint64_t) INT_MAX) {
                fprintf(stderr, "too many input samples; split the file into shorter pieces\n"); return false;
            }
            size_t n = (size_t) n64;
            if (bits == 16) {
                w.useFloat = false; w.samples.resize(n);
                for (size_t i = 0; i < n; i++) w.samples[i] = (short) rd16be(d + i * 2);
            } else if (bits == 24) {
                w.useFloat = true; w.samplesF.resize(n);
                for (size_t i = 0; i < n; i++) {
                    const u8 *s = d + i * 3;
                    int32_t v = ((int32_t)(int8_t) s[0] << 24) | (s[1] << 16) | (s[2] << 8); /* BE, sign-extended */
                    w.samplesF[i] = (float) v / 2147483648.0f;
                }
            } else {
                fprintf(stderr, "AIFF: unsupported %d-bit (16/24 only)\n", bits); return false;
            }
            return true;
        }
        /* Advance by the chunk plus AIFF's pad byte, guarding overflow. */
        uint64_t adv = 8 + cksz + (cksz & 1);
        if (adv < 8) break;                          /* paranoia */
        p += adv;
    }
    fprintf(stderr, "AIFF: no SSND chunk\n");
    return false;
}

/* --------------------------- Encoder orchestrator ---------------------- */
/* Seam statistics of the last EncodeAudio(), for --bench: how many seam
 * re-encodes the repacker needed, and how long the dispatching thread waited
 * on repacking (full queue, or the final drain) instead of feeding workers. */
struct SeamStats { int reencodes = 0; double dispatchWait = 0; };
static SeamStats g_seamStats;

/* A LAME encode or flush call failed (negative result). It ends the encode:
 * nothing is written. The messages are LAME 4.1's frontend's. */
struct LameEncodeError { int code; };
static const char *LameEncodeErrorText(int code) {
    switch (code) {
    case -1:                 return "the output buffer is too small";
    case -2:                 return "the encoder is out of memory";
    case -3:                 return "the encoder is not set up";
    case -4:                 return "the psychoacoustic model failed";
    case LAME_BADINPUTDATA:  return "the input holds a sample that is not a number, is infinite, "
                                    "or is more than 4096 times full scale";
    case LAME_INTERNALERROR: return "the encoder could not fit a frame into its bits";
    default:                 return "the encoder failed";
    }
}

class SuperEncoder {
    EncoderConfig             config;
    MemDriver                *driver;
    std::vector<std::unique_ptr<SuperWorker>> workers;
    std::vector<bool>         workerResultsSeen;
    SuperRepacker            *repacker = nullptr;

    /* Repacking runs off the dispatching thread. Finished blocks wait in
     * `queue` in stream order; the repack thread splices them onto the stream
     * and runs any seam re-encode on the repair worker, so the dispatcher keeps
     * the workers fed meanwhile. (A re-encode on the dispatching thread held up
     * all dispatch: a third of the wall time on a loud album at 320 kbps.) */
    struct BlockResult {
        const unsigned char       *samplePtr = nullptr;
        size_t                     sampleBytesLen = 0;
        std::vector<unsigned char> packets;
        std::vector<int>           sizes;
        bool first = false, final = false, noInfoSlot = false;
    };
    struct WorkerSlice { const unsigned char *ptr = nullptr; size_t bytes = 0; };
    std::vector<WorkerSlice>                  workerSlices;
    std::vector<unsigned char>                repackPackets;
    std::vector<int>                          repackSizes;
    std::unique_ptr<SuperWorker>              repairWorker;
    bool                                      repairPrimed = false;   // repack thread only
    std::deque<std::unique_ptr<BlockResult>>  queue;   // collected, not yet repacked
    std::vector<std::unique_ptr<BlockResult>> spare;   // repacked; buffers kept for reuse
    size_t                    maxQueued   = 0;
    bool                      queueClosed = false;
    std::exception_ptr        repackError;
    std::mutex                queueMutex;
    std::condition_variable   queueCV;
    std::thread               repackThread;

    int   frameSize    = 0;
    int   blockSize    = 128;
    int   overlap      = 4;

    int   sampleBytes = 2;                    // 2 (short) or 4 (float) per sample

    void ProcessPackets(const std::vector<unsigned char> &data, const std::vector<int> &chunkSizes,
                        bool first, int skipFrames, int &processed, bool &complete);
    void ProcessResults(BlockResult &result);
    void CollectResults(SuperWorker *worker, int workerIndex, bool first);
    void RepackLoop();
    void CloseQueue();

public:
    SuperEncoder(const EncoderConfig &cfg, MemDriver *drv, int numThreads);
    ~SuperEncoder();

    void Encode(const WavData &wav);
};

SuperEncoder::SuperEncoder(const EncoderConfig &cfg, MemDriver *drv, int numThreads) {
    config = cfg;
    driver = drv;
    sampleBytes = cfg.useFloat ? (int) sizeof(float) : (int) sizeof(short);

    for (int i = 0; i < numThreads; i++) workers.push_back(std::make_unique<SuperWorker>(config, numThreads > 1));
    frameSize = workers.front()->GetFrameSize();
    overlap = numThreads == 1 ? 0 : 4 * 1152 / frameSize;
    workerResultsSeen.resize(workers.size(), false);
    workerSlices.resize(workers.size());
    for (auto &w : workers) w->Start();
    if (numThreads > 1) {
        repairWorker = std::make_unique<SuperWorker>(config, true);
        repairWorker->Start();
#ifdef _WIN32
        /* Seam repair is the one serial step: let it run ahead of the workers
         * for CPU time, so a burst of repairs does not hold up the encode. */
        SetThreadPriority((HANDLE) repairWorker->NativeHandle(), THREAD_PRIORITY_ABOVE_NORMAL);
#endif
    }
    /* Room for the blocks finished while seams are repaired. Queued blocks
     * borrow pointers into `wav` instead of copying PCM, so each entry only
     * holds its compressed MP3 packets. */
    maxQueued = std::max(workers.size(), 12 * workers.size());

    repacker = new SuperRepacker(driver);
    repacker->EnableRateControl(8000, 320000);
    if (numThreads > 1) {
        try {
            repackThread = std::thread(&SuperEncoder::RepackLoop, this);
        } catch (...) {
            delete repacker;
            repacker = nullptr;
            throw;
        }
    }
}

SuperEncoder::~SuperEncoder() {
    CloseQueue();   /* stops the repack thread if Finish() did not */
    delete repacker;
}

void SuperEncoder::CloseQueue() {
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        queueClosed = true;
    }
    queueCV.notify_all();
    if (repackThread.joinable()) repackThread.join();
}

/* Dispatching thread: take a worker's finished block and queue it for the
 * repack thread, waiting only while the queue is full. */
void SuperEncoder::CollectResults(SuperWorker *worker, int workerIndex, bool first) {
    if (worker->LameError()) throw LameEncodeError{ worker->LameError() };
    if (workers.size() == 1) {
        /* One worker: no seams to repair, so write the block out here. Handing
         * it to a repack thread made single-threaded encodes ~10% slower. */
        int  processed = 0;
        bool complete  = false;
        ProcessPackets(worker->GetPackets(), worker->GetPacketSizes(), first, 0, processed, complete);
        return;
    }

    std::unique_ptr<BlockResult> result;
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        if (!spare.empty()) { result = std::move(spare.back()); spare.pop_back(); }
    }
    if (!result) result = std::make_unique<BlockResult>();

    result->first = first;
    result->final = worker->IsFinalResult();
    result->samplePtr = workerSlices[workerIndex].ptr;
    result->sampleBytesLen = workerSlices[workerIndex].bytes;

    /* Every worker normally starts with a dummy Info frame, which is included
     * in the overlap skipped at its first seam. At small MPEG-2/2.5 CBR frame
     * sizes the tag does not fit and LAME omits it; skipping the full overlap
     * then drops one real audio frame per additional worker. Query the actual
     * worker tag instead of duplicating LAME's frame-size rules. */
    result->noInfoSlot = false;
    if (!first && !workerResultsSeen[workerIndex]) {
        std::vector<unsigned char> tag;
        worker->GetInfoTag(tag);
        result->noInfoSlot = tag.empty();
    }
    workerResultsSeen[workerIndex] = true;
    worker->TakeResults(result->packets, result->sizes);

    auto t0 = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> lock(queueMutex);
    queueCV.wait(lock, [this] { return queue.size() < maxQueued || repackError; });
    g_seamStats.dispatchWait += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (repackError) std::rethrow_exception(repackError);
    queue.push_back(std::move(result));
    lock.unlock();
    queueCV.notify_all();
}

/* Repack thread: splice queued blocks onto the stream, in order. */
void SuperEncoder::RepackLoop() {
    try {
        for (;;) {
            std::unique_ptr<BlockResult> result;
            {
                std::unique_lock<std::mutex> lock(queueMutex);
                queueCV.wait(lock, [this] { return !queue.empty() || queueClosed; });
                if (queue.empty()) return;
                result = std::move(queue.front());
                queue.pop_front();
            }
            queueCV.notify_all();   /* room for the dispatcher */
            ProcessResults(*result);
            std::lock_guard<std::mutex> lock(queueMutex);
            spare.push_back(std::move(result));
        }
    } catch (...) {
        /* Hand the failure (out of memory, say) to the dispatching thread. */
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            repackError = std::current_exception();
        }
        queueCV.notify_all();
    }
}

void SuperEncoder::Encode(const WavData &wav) {
    // Each worker copies its own block before returning. The input stays
    // alive through the drain, so the dispatcher needs no second PCM buffer.
    const auto *data = static_cast<const unsigned char *>(wav.data());
    const int count = (int) wav.count();
    const int samplesPerFrame = frameSize * config.channels;
    const int blockSamples = blockSize * samplesPerFrame;
    int nextWorker = 0;
    for (int offset = 0; ; offset += (blockSize - overlap) * samplesPerFrame) {
        // An exact block still needs a final flush with just the overlap
        // (zero samples in single-threaded mode).
        const int left = count - offset;
        const bool last = left < blockSamples;
        int workerIndex = nextWorker % workers.size();
        SuperWorker *worker = workers[workerIndex].get();
        worker->WaitUntilReady();
        worker->Lock();
        if (!worker->GetPacketSizes().empty())
            CollectResults(worker, workerIndex, nextWorker == (int) workers.size());
        const int len = last ? left : blockSamples;
        workerSlices[workerIndex] = { data + (size_t) offset * sampleBytes, (size_t) len * sampleBytes };
        worker->EncodeRef(data, offset, len, last);
        worker->Release();
        nextWorker++;
        if (last) break;
    }

    /* Drain remaining workers. */
    for (int i = 0; i < (int) workers.size(); i++) {
        int workerIndex = nextWorker % workers.size();
        SuperWorker *workerToUse = workers[workerIndex].get();
        workerToUse->WaitUntilReady();
        workerToUse->Lock();
        if (workerToUse->GetPacketSizes().size() != 0)
            CollectResults(workerToUse, workerIndex, nextWorker == (int) workers.size());
        workerToUse->Release();
        nextWorker++;
    }

    /* Let the repack thread splice everything collected, then stop it. A
     * backlog of seam repairs left at the end is waiting on repair, too. */
    auto t0 = std::chrono::steady_clock::now();
    CloseQueue();
    g_seamStats.dispatchWait += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (repackError) std::rethrow_exception(repackError);
    repacker->Flush();

    /* Write Xing/Info header. */
    std::vector<unsigned char> tag;
    workers.front()->GetInfoTag(tag);
    if (workers.size() > 1) repacker->UpdateInfoTag(tag, count / config.channels);

    driver->Seek(0);
    driver->WriteData(tag.data(), (int) tag.size());

    for (auto &w : workers) w->Quit();
    for (auto &w : workers) w->Wait();
}

/* Repack thread: splice one block onto the stream. */
void SuperEncoder::ProcessResults(BlockResult &result) {
    int  processed = 0;
    bool complete  = false;

    /* The no-Info correction is for a worker's first block only: a re-encode
     * is continuation output. */
    int  seamOverlap = overlap;   /* reduced below if re-encodes keep failing */
    bool retry = false;
    const std::vector<unsigned char> *packets = &result.packets;
    const std::vector<int>           *sizes   = &result.sizes;
    for (int round = 0; !complete; round++) {
        bool missingInfoSlot = result.noInfoSlot && !retry;
        int skipFrames = std::max(0, seamOverlap - (missingInfoSlot ? 1 : 0));
        ProcessPackets(*packets, *sizes, result.first, skipFrames, processed, complete);

        /* At full warm-up, retry with 0 to 3 dummy frames, which shift the bit
         * counts a little. Then give up warm-up, trying each length once: more
         * dummies there do not bring the output closer to the source overall,
         * and each retry costs a block. */
        if ((round & 4 || (retry && seamOverlap < overlap)) && seamOverlap > 0) { round = 0; seamOverlap--; processed++; }
        if (!complete) {
            /* The block's own worker has moved on: re-encode on the repair worker. */
            if (!retry) {
                if (!repairPrimed) {
                    /* A fresh LAME encoder holds a shorter delay buffer and emits
                     * the Info frame first, so its first re-encode would come out
                     * one frame short. One discarded block brings it to the state
                     * of a worker that has finished a block, as ReEncode expects. */
                    std::vector<unsigned char> silence((size_t) blockSize * frameSize * config.channels * sampleBytes, 0);
                    repairWorker->Encode(silence.data(), 0, (int) (silence.size() / sampleBytes), false);
                    repairPrimed = true;
                }
                repairWorker->WaitUntilReady();
                repairWorker->LoadBlock(result.samplePtr, result.sampleBytesLen);
            }
            retry = true;
            repairWorker->Lock();
            /* Fewer frames of warm-up restart the bit reservoir closer to the
             * splice, but the encoder still hears all `overlap` frames before it:
             * the ones taken from the warm-up come first as lead-in. Without
             * them, the spliced frame could get a block type that cannot follow
             * the stream's last granule, or carry the end of the dummy signal. */
            repairWorker->ReEncode(processed, round, overlap - seamOverlap);
            repairWorker->Release();
            if (repairWorker->LameError()) throw LameEncodeError{ repairWorker->LameError() };
            packets = &repairWorker->GetPackets();
            sizes   = &repairWorker->GetPacketSizes();
            g_seamStats.reencodes++;
        }
    }

    /* A re-encoded last block still lacks its final partial frame and LAME's
     * end-of-file flush. They follow a reservoir restart, so they always fit. */
    if (retry && result.final) {
        repairWorker->Lock();
        repairWorker->FinishBlock();
        repairWorker->Release();
        if (repairWorker->LameError()) throw LameEncodeError{ repairWorker->LameError() };
        ProcessPackets(repairWorker->GetPackets(), repairWorker->GetPacketSizes(), false, 0, processed, complete);
        if (!complete) throw LameEncodeError{ LAME_INTERNALERROR };
    }
}

void SuperEncoder::ProcessPackets(const std::vector<unsigned char> &data, const std::vector<int> &chunkSizes,
                                  bool first, int skipFrames, int &processed, bool &complete) {
    if (workers.size() == 1) { driver->WriteData(data.data(), (int) data.size()); return; }

    repacker->UnpackFrames(data, repackPackets, repackSizes);

    int offset = 0;
    if (!first) for (int i = 0; i < skipFrames; i++) offset += repackSizes[i];

    processed = 0;
    complete  = false;

    for (int i = 0; i < (int) repackSizes.size(); i++) {
        if (i < skipFrames && !first) continue;
        if (repackSizes[i] == 0)   continue;

        if (!repacker->WriteFrame(repackPackets.data() + offset, repackSizes[i])) return;

        processed++;
        offset += repackSizes[i];
    }

    complete = true;
}

static bool EncodeAudio(const EncoderConfig &cfg, MemDriver &output, const WavData &wav,
                        int &threads, bool autoThreads) {
    g_seamStats = SeamStats();
    std::unique_ptr<SuperEncoder> encoder;
    while (!encoder) {
        try {
            encoder = std::make_unique<SuperEncoder>(cfg, &output, threads);
        } catch (const std::system_error &e) {
            if (!autoThreads || threads == 1 || e.code() != std::errc::resource_unavailable_try_again) {
                fprintf(stderr, "error: could not start encoder with %d worker(s): %s\n", threads, e.what());
                return false;
            }
            int reduced = threads / 2;
            fprintf(stderr, "could not start %d encoder workers; retrying with %d\n", threads, reduced);
            threads = reduced;
        }
    }
    try {
        encoder->Encode(wav);
    } catch (const LameEncodeError &e) {
        fprintf(stderr, "error: %s (error %d)\n", LameEncodeErrorText(e.code), e.code);
        return false;
    }
    return true;
}

/* Ask LAME which output sample rate it would choose for this exact encoder
 * configuration and input rate. LAME auto-downsamples in several cases -- most
 * importantly the high VBR levels (-V7..-V9 drop to 22050/11025 Hz) and low
 * CBR/ABR bitrates -- via its internal per-frame resampler. In SuperFast MT that
 * internal resampler is fatal: the overlap accounting assumes 1 input frame == 1
 * output frame, so any in-worker rate change silently drops ~overlap frames per
 * chunk. We probe LAME here so we can pre-resample with r8brain to the SAME rate
 * LAME would have picked, keeping the 1:1 invariant intact (and getting HQ
 * resampling for free). Returns the chosen out rate, or inRate on any failure. */
static int ProbeLameOutRate(EncoderConfig &cfg, int inRate) {
    const LameEngine &e = SelectLameEngine();
    lame_t p = e.init();
    if (!p) return inRate;
    e.set_in_samplerate(p, inRate);
    e.set_num_channels(p, cfg.channels > 0 ? cfg.channels : 2);
    e.set_mode(p, cfg.stereoMode);
    if (cfg.vbrMode == vbr_off) {
        e.set_brate(p, cfg.bitrate);
    } else if (cfg.vbrMode == vbr_abr) {
        e.set_VBR(p, vbr_abr);
        e.set_VBR_mean_bitrate_kbps(p, cfg.abrBitrate);
    } else { /* vbr_mtrh */
        e.set_VBR(p, vbr_mtrh);
        e.set_VBR_quality(p, cfg.vbrQuality);
    }
    if (cfg.quality >= 0) e.set_quality(p, cfg.quality);
    int out = inRate;
    if (e.init_params(p) >= 0) {
        int r = e.get_out_samplerate(p);
        if (r > 0) {
            out = r;
            if (cfg.vbrMode == vbr_mtrh) {
                /* Forcing the worker rate bypasses LAME's automatic VBR
                 * quality and filter selection. Carry both decisions over. */
                cfg.vbrQuality = e.get_VBR_quality(p);
                cfg.lowpass = e.get_lowpassfreq(p);
            }
        }
    }
    e.close(p);
    return out;
}

/* --------------------------------- main -------------------------------- */
#define SUPERLAME_VERSION   "1.2.1"
#define SUPERLAME_LAME_VER  "4.1"
/* Asked of the linked libmpg123, so it always names the decoder that is built in. */
#define SUPERLAME_MPG123    mpg123_distversion(nullptr, nullptr, nullptr)

/* One-line banner printed at the top of every run. Shows SuperLAME's own
 * version prominently, with the underlying LAME lineage in parentheses. (LAME's
 * own version string is kept intact everywhere it matters -- the MP3 Xing/Info
 * tag still reports LAME %s so players and analysers see the true encoder.) */
/* Help/info commands print it to stdout; at encode time it goes to stderr so
 * the MP3 stream can own stdout (same split as stock LAME). */
static void banner(FILE *f = stdout) {
    fprintf(f, "SuperLAME %s 64bits (SuperFast LAME %s + libmpg123 %s)\n",
            SUPERLAME_VERSION, SUPERLAME_LAME_VER, SUPERLAME_MPG123);
}

/* Requested help (-h/--longhelp) goes to stdout; the missing-argument error
 * path prints it to stderr instead (same split as stock LAME), so a piped
 * stdout never receives help text. */
static void usage(const char *prog, FILE *f = stdout) {
    banner(f);
    fprintf(f, "\n");
    fprintf(f, "usage: %s [options] <infile> [outfile.mp3]\n", prog);
    fprintf(f, "\n");
    fprintf(f, "    <infile> is WAV/RF64/BW64/Wave64 (PCM 8/16/24/32-bit or 32/64-bit float), AIFF\n");
    fprintf(f, "    (16/24-bit) or FLAC (any bit depth, multithreaded decode), mono or\n");
    fprintf(f, "    stereo, any sample rate. Use \"-\" for stdin/stdout.\n");
    fprintf(f, "\n");
    fprintf(f, "RECOMMENDED:\n");
    fprintf(f, "    %s -V2 -t0 input.wav output.mp3      (VBR, all cores)\n", prog);
    fprintf(f, "\n");
    fprintf(f, "OPTIONS:\n");
    fprintf(f, "    -b n            CBR bitrate in kbps (default 192)\n");
    fprintf(f, "    --abr n         ABR (average) bitrate in kbps, 8..320\n");
    fprintf(f, "    -V n            VBR quality 0..9.999 (0=best, decimals accepted)\n");
    fprintf(f, "    --preset p      medium / standard / extreme / insane, or 8..320 (ABR)\n");
    fprintf(f, "    --resample f    output sample rate in kHz or Hz (default: automatic)\n");
    fprintf(f, "    -q n            encoder quality 0..9 (slow..fast)\n");
    fprintf(f, "    --no-cbr-keep-bit-budget\n");
    fprintf(f, "                    CBR: pad frames as stock LAME 4.1 does\n");
    fprintf(f, "    -m mode         stereo mode: a=auto  s=stereo  m=mono  j=joint\n");
    fprintf(f, "    -t n            worker threads (0 or omitted = all CPU threads)\n");
    fprintf(f, "    -v, --verbose   print encoding configuration and a timing summary\n");
    fprintf(f, "    --quiet         suppress the banner and progress output\n");
    fprintf(f, "    --bench[=N]     benchmark: encode in RAM, write nothing (outfile\n");
    fprintf(f, "                    optional); N>=2 repeats the encode, reports min/med/mean\n");
    fprintf(f, "\n");
    fprintf(f, "    --decode        decode an MP3 to WAV (input=mp3, output=wav)\n");
    fprintf(f, "\n");
    fprintf(f, "  ID3 tags:\n");
    fprintf(f, "    --tt title      --ta artist     --tl album\n");
    fprintf(f, "    --ty year       --tc comment    --tn track[/total]\n");
    fprintf(f, "    --tg genre      --ti file.jpg   (album art: JPEG/PNG)\n");
    fprintf(f, "    --id3v1-only    --id3v2-only\n");
    fprintf(f, "\n");
    fprintf(f, "    --about         what this build is and what's in it\n");
    fprintf(f, "    --features      feature/capability list\n");
    fprintf(f, "    --longhelp      full option and notes listing\n");
    fprintf(f, "    --license       licensing information\n");
    fprintf(f, "    --version       version and component lineage\n");
    fprintf(f, "    -h, --help      this help\n");
}

static void longhelp(const char *prog) {
    usage(prog);
    printf("\n");
    printf("RATE CONTROL (pick one; VBR recommended):\n");
    printf("    VBR  -V0..-V9.999  variable bitrate, e.g. -V3.3 (modern psymodel)\n");
    printf("    CBR  -b n        standard MP3 bitrate (8..320 kbps across MPEG versions)\n");
    printf("    ABR  --abr n     average bitrate, VBR-like quality at a size target\n");
    printf("\n");
    printf("SAMPLE RATE:\n");
    printf("    MP3 stores a fixed set of rates. Inputs at other rates (e.g. 96/88.2\n");
    printf("    kHz hi-res) are resampled to the nearest legal rate with r8brain\n");
    printf("    (high quality, linear phase), parallelized across cores, BEFORE the\n");
    printf("    encode split. 88.2/176.4 kHz map to 44.1; 96/192 kHz map to 48.\n");
    printf("    --resample accepts 8, 11.025, 12, 16, 22.05, 24, 32, 44.1 or 48 kHz,\n");
    printf("    or the equivalent in Hz. Automatic mode can lower the rate at low bitrates.\n");
    printf("\n");
    printf("MULTITHREADING (SuperFast):\n");
    printf("    Audio is split into overlapping chunks encoded by N parallel LAME\n");
    printf("    instances, then reassembled into one bit-reservoir-correct MP3.\n");
    printf("    -t0 uses every hardware thread. Single-thread (-t1) output is\n");
    printf("    bit-identical to stock LAME (CBR: with --no-cbr-keep-bit-budget);\n");
    printf("    multi-thread differs only by inaudible (<-45 dB) reservoir\n");
    printf("    reconciliation at chunk seams.\n");
    printf("    The repacker carries the full set of fre:ac/BoCA reservoir fixes.\n");
    printf("    As a final safety net the output frame chain is verified, and if it\n");
    printf("    were ever broken the file is transparently re-encoded single-threaded\n");
    printf("    so output is always valid.\n");
    printf("\n");
    printf("STDIN / STDOUT (\"-\"):\n");
    printf("    Use \"-\" as infile and/or outfile to pipe. All status output goes to\n");
    printf("    stderr, so it stays visible and can never corrupt the piped stream.\n");
    printf("    The whole input is read, and the whole MP3 assembled, in memory\n");
    printf("    before anything is written, so the Xing/Info tag is complete even on\n");
    printf("    stdout (stock LAME can't finalize it there).\n");
    printf("    NOTE: legacy Windows PowerShell 5.x corrupts binary \">\" redirection;\n");
    printf("    use PowerShell 7+, cmd.exe, or a real output filename there.\n");
    printf("\n");
    printf("BENCHMARKING (--bench):\n");
    printf("    --bench encodes fully in RAM and writes no file (give an outfile\n");
    printf("    anyway to keep the result). It reports a stage split (read /\n");
    printf("    resample / encode) and one line carrying BOTH clocks, labeled:\n");
    printf("      play/wall  audio-secs per wall-sec -- honest MT throughput\n");
    printf("      play/cpu   audio-secs per CPU-sec  -- comparable to LAME's \"x\"\n");
    printf("      par-eff    cpu/wall vs threads     -- parallel efficiency\n");
    printf("    --bench=N repeats the encode N times on the in-RAM audio and\n");
    printf("    reports wall min/med/mean (run 1 is warmup, discarded; CPU figures\n");
    printf("    come from the fastest run). Read time from a pipe is labeled n/a\n");
    printf("    (it measures the upstream producer, not this encoder).\n");
    printf("\n");
    printf("CPU ENGINE:\n");
    printf("    One binary contains four libmp3lame builds, chosen by CPUID:\n");
    printf("      znver5 (AVX-512)   -- AMD Zen 5\n");
    printf("      znver4 (AVX-512)   -- AMD Zen 4, and any other AVX-512 CPU (e.g. Intel)\n");
    printf("      znver3 (AVX2/FMA)  -- AMD Zen 1-3 and any AVX2+FMA+BMI2 CPU\n");
    printf("      x86-64 (SSE2)      -- generic fallback for older CPUs\n");
    printf("    The choice follows the actual CPU features (plus AMD family for\n");
    printf("    znver5), so Intel CPUs simply get the closest engine. --version and\n");
    printf("    -v show the detected CPU and the engine chosen for it.\n");
    printf("    Override for testing: set env  SUPERLAME_ENGINE=sse2|znver3|znver4|znver5\n");
    printf("\n");
    printf("CBR/ABR QUALITY (LAME bug #516):\n");
    printf("    Amplified noise shaping made CBR/ABR at -q 0..3 sound worse than at\n");
    printf("    -q 4. LAME 4.1 fixes it upstream (maikmerten's Variant A): CBR and ABR\n");
    printf("    leave the amplification off at every -q. VBR is unaffected.\n");
    printf("\n");
    printf("CBR BIT BUDGET (--no-cbr-keep-bit-budget):\n");
    printf("    LAME 4.1's CBR search can settle on fewer bits than each frame holds,\n");
    printf("    and the rest goes out as padding. SuperLAME keeps the search limit\n");
    printf("    LAME 3.100 used, so CBR spends the bits it is given.\n");
    printf("    --no-cbr-keep-bit-budget turns this off, so CBR matches stock LAME\n");
    printf("    4.1. VBR and ABR are unaffected.\n");
}

static void about() {
    banner();
    printf("\n");
    printf("SuperLAME is a custom MP3 encoder that combines:\n");
    printf("\n");
    printf("  * LAME %s -- the encoder core, the de-facto best MP3 encoder.\n", SUPERLAME_LAME_VER);
    printf("  * FLAME -- Marco Arment's modified LAME for Forecast. SuperLAME's CBR\n");
    printf("    bit-budget preservation is adapted from it.\n");
    printf("  * libmpg123 %s -- built in as the MPEG decoder (the --decode path).\n", SUPERLAME_MPG123);
    printf("  * SuperFast multithreading -- Robert Kausch's (fre:ac) technique of\n");
    printf("    running many encoder instances in parallel and repacking the MP3\n");
    printf("    bit reservoir, ported here as a standalone tool.\n");
    printf("  * r8brain-free-src -- Aleksey Vaneev's high-quality sample-rate\n");
    printf("    converter. Hi-res input (e.g. 96/88.2 kHz) is resampled to a legal\n");
    printf("    MP3 rate with a linear-phase, ~200 dB-stopband filter -- cleaner\n");
    printf("    than LAME's internal resampler -- and the conversion is split\n");
    printf("    across CPU cores (per-channel + chunked), so it adds little to the\n");
    printf("    total time even on long hi-res files.\n");
    printf("\n");
    printf("  Built with clang/LLVM, with a runtime CPU-dispatch fat binary tuned\n");
    printf("  for AMD Zen 5/4/3 (znver5/4/3) and a generic SSE2 fallback.\n");
    printf("\n");
    printf("  Active CPU engine right now: %s  [CPU: %s]\n",
           SelectLameEngine().name, CpuDescription());
}

static void features() {
    banner();
    printf("\n");
    printf("FEATURES:\n");
    printf("  [x] CBR, ABR and VBR encoding (MPEG-1 Layer III)\n");
    printf("  [x] Multithreaded SuperFast encoding (near-linear speedup)\n");
    printf("  [x] Bit-reservoir-correct output (decodes cleanly everywhere)\n");
    printf("  [x] LAME/Xing info tag (frame count, TOC, length, CRC)\n");
    printf("  [x] LAME 4.1's CBR/ABR quality fix (bug #516, Variant A)\n");
    printf("  [x] Runtime CPU dispatch: znver5 / znver4 / znver3 / x86-64 (CPUID)\n");
    printf("  [x] MP3 -> WAV decoding (--decode, via libmpg123)\n");
    printf("  [x] WAV/RF64/BW64/Wave64 + AIFF + FLAC input (FLAC = multithreaded decode)\n");
    printf("  [x] WAV: PCM 8/16/24/32-bit + 32/64-bit float; any rate; stdin/stdout\n");
    printf("  [x] full-precision float pipeline for >16-bit sources (no early truncation)\n");
    printf("  [x] high-quality parallel resampling (r8brain); --resample + low-bitrate auto\n");
    printf("  [x] mono / stereo / joint-stereo\n");
    printf("  [x] ID3v1 + ID3v2 tagging (--tt/--ta/--tl/--ty/--tc/--tn/--tg), UTF-8\n");
    printf("  [x] album art (--ti, JPEG/PNG APIC); FLAC tags + cover imported auto\n");
    printf("  [x] LAME --preset aliases; UTF-8 console output\n");
    printf("  [ ] raw headerless PCM input (-r) not yet supported\n");
}

static void license() {
    banner();
    printf("\n");
    printf("LICENSE:\n");
    printf("  This build combines LAME (LGPL), a CBR change adapted from FLAME\n");
    printf("  (LGPL v2+), mpg123 (LGPL), r8brain-free-src (MIT), dr_flac (public\n");
    printf("  domain / MIT-0) and code derived from fre:ac/BoCA SuperFast\n");
    printf("  (GPL v2+). The combined work is therefore\n");
    printf("  distributed under the GNU General Public License, version 2 or later.\n");
    printf("\n");
    printf("  There is NO WARRANTY, to the extent permitted by law.\n");
    printf("\n");
    printf("  Components:\n");
    printf("    LAME      https://lame.sourceforge.io/\n");
    printf("    FLAME     https://github.com/marcoarment/flame\n");
    printf("    mpg123    https://www.mpg123.de/\n");
    printf("    SuperFast https://www.freac.org/  (github.com/enzo1982/BoCA)\n");
    printf("    r8brain   https://github.com/avaneev/r8brain-free-src\n");
    printf("    dr_flac   https://github.com/mackron/dr_libs\n");
}

static void version() {
    banner();
    printf("\n");
    printf("  SuperLAME  : %s\n", SUPERLAME_VERSION);
    printf("  encoder    : LAME %s\n", SUPERLAME_LAME_VER);
    printf("               (the MP3 Xing/Info tag reports this LAME version, so\n");
    printf("                players and analysers see the true encoder lineage.)\n");
    printf("  decoder    : libmpg123 %s (built-in)\n", SUPERLAME_MPG123);
    printf("  resampler  : r8brain-free-src (linear-phase, parallelized)\n");
    printf("  quality    : LAME 4.1's CBR/ABR fix for bug #516 (Variant A)\n");
    printf("  parallel   : SuperFast chunk-split + bit-reservoir repack (R. Kausch)\n");
    printf("  engines    : znver5 / znver4 / znver3 / x86-64 (CPUID-selected)\n");
    printf("  cpu        : %s\n", CpuDescription());
    printf("  active     : %s\n", SelectLameEngine().name);
}

static const char *modeName(int vbrMode) {
    return vbrMode == vbr_off ? "CBR" : vbrMode == vbr_abr ? "ABR" : "VBR";
}
static const char *stereoName(MPEG_mode m) {
    return m == MONO ? "mono" : m == STEREO ? "stereo" : m == JOINT_STEREO ? "joint stereo" : "auto (joint stereo)";
}

template<typename T>
static bool ParseNumber(const char *s, T lo, T hi, T &out) {
    if (!s) return false;
    const char *end = s + strlen(s);
    if (*s == '+') ++s;
    if (s == end || *s == '-' || *s == '+') return false;
    T value;
    auto result = std::from_chars(s, end, value);
    if (result.ec != std::errc{} || result.ptr != end || !(value >= lo && value <= hi)) return false;
    out = value;
    return true;
}

static bool StandardBitrate(int rate, int version) {
    for (int bps : mp3::bitrates[version])
        if (bps == rate * 1000) return true;
    return false;
}

int main(int argc, char **argv) {
    EncoderConfig cfg;
    int numThreads = 0;
    bool verbose = false, quiet = false, decode = false;
    bool explicitBitrate = false;
    int  benchRuns = 0;       /* --bench[=N]: 0 = off, N = encode repetitions */
    int  resampleTo = 0;      /* --resample: explicit output rate (Hz), 0 = auto */
    TagConfig tag;
    const char *coverPath = nullptr;   /* --ti: album-art image file (0 = none) */
    const char *inPath = nullptr, *outPath = nullptr;
    const char *prog = "SuperLAME";
    std::string info;
    FileIdentity audioFile, coverFile;

#ifdef _WIN32
    /* Render our UTF-8 output correctly in the console. Without this the UTF-8
     * bytes we print (filenames with umlauts / accents / U+221E etc.) show as
     * mojibake -- the file was always written correctly, but watching the CLI
     * clobber the text was confusing. Setting the console output code page to
     * UTF-8 makes printf/fprintf bytes display as the intended glyphs (on a
     * modern console with a Unicode-capable font). Saved+restored is overkill
     * for a one-shot CLI, so we just set it for the process's lifetime. */
    UINT prevCP = GetConsoleOutputCP();
    SetConsoleOutputCP(CP_UTF8);
    (void) prevCP;

    /* main()'s ANSI argv loses characters outside the code page (e.g. the
     * infinity in a filename). Re-acquire the real UTF-16 command line and
     * re-express every argument as UTF-8 so paths survive intact. */
    std::vector<std::string> wargs;
    std::vector<char *>      wargv;
    {
        int wc = 0;
        LPWSTR *wv = CommandLineToArgvW(GetCommandLineW(), &wc);
        if (wv) {
            wargs.reserve(wc);
            for (int i = 0; i < wc; i++) wargs.push_back(w_to_utf8(wv[i]));
            LocalFree(wv);
            for (auto &s : wargs) wargv.push_back(&s[0]);
            argc = (int) wargv.size();
            argv = wargv.data();
        }
    }
#endif

    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];

        /* For a short flag `-X`, accept both the attached form (`-X2`) and the
         * spaced form (`-X 2`), like stock LAME. Returns the value string or
         * nullptr if none is available. `flag` is e.g. "-V". */
        auto optval = [&](const char *flag) -> const char * {
            size_t fl = strlen(flag);
            if (a.size() > fl) return argv[i] + fl;          // attached: -V2
            if (i + 1 < argc)  return argv[++i];             // spaced:   -V 2
            return nullptr;
        };
        auto is = [&](const char *flag) {
            size_t fl = strlen(flag);
            return a.compare(0, fl, flag) == 0;
        };
        auto needval = [&](const char *flag) -> const char * {
            if (i + 1 < argc) return argv[++i];
            fprintf(stderr, "missing argument for %s\n", flag);
            return nullptr;
        };

        const char *val;
        if      (a == "-v" || a == "--verbose"){ verbose = true; }
        else if (a == "--decode")              { decode = true; }
        else if (a == "--quiet")               { quiet = true; }
        else if (a == "--bench")               { benchRuns = 1; }
        else if (a == "--no-cbr-keep-bit-budget") { cfg.cbrKeepBitBudget = false; }
        else if (a.compare(0, 8, "--bench=") == 0) {
            if (!ParseNumber(a.c_str() + 8, 1, 1000, benchRuns)) {
                fprintf(stderr, "--bench=N: N must be 1..1000\n"); return 1;
            }
        }
        else if (a == "--resample") {
            /* Accept kHz (e.g. 44.1) or Hz (e.g. 44100), like LAME. */
            const char *rate = needval("--resample");
            if (!rate) return 1;
            double v;
            resampleTo = 0;
            if (ParseNumber(rate, 8.0, 48000.0, v)) {
                int hz = (int) std::round(v < 1000 ? v * 1000 : v);
                if (IsLegalMp3Rate(hz) && (v == hz || v == hz / 1000.0)) resampleTo = hz;
            }
            if (!resampleTo) {
                fprintf(stderr, "invalid --resample rate '%s': expected an MP3 sample rate in Hz or kHz\n", rate);
                return 1;
            }
        }
        /* ID3 tag fields (LAME-compatible flags). */
        else if (a == "--tt") { val = needval("--tt"); if (!val) return 1; tag.title   = val; tag.any = true; }
        else if (a == "--ta") { val = needval("--ta"); if (!val) return 1; tag.artist  = val; tag.any = true; }
        else if (a == "--tl") { val = needval("--tl"); if (!val) return 1; tag.album   = val; tag.any = true; }
        else if (a == "--ty") { val = needval("--ty"); if (!val) return 1; tag.year    = val; tag.any = true; }
        else if (a == "--tc") { val = needval("--tc"); if (!val) return 1; tag.comment = val; tag.any = true; }
        else if (a == "--tn") { val = needval("--tn"); if (!val) return 1; tag.track   = val; tag.any = true; }
        else if (a == "--tg") { val = needval("--tg"); if (!val) return 1; tag.genre   = val; tag.any = true; }
        else if (a == "--ti") { val = needval("--ti"); if (!val) return 1; coverPath   = val; }   /* album art */
        else if (a == "--id3v1-only")          { tag.v1 = true; tag.v2 = false; }
        else if (a == "--id3v2-only")          { tag.v1 = false; tag.v2 = true; }
        else if (a == "--add-id3v2")           { tag.v2 = true;  }
        /* LAME-compatible presets (map to our VBR/CBR/ABR config). */
        else if (a == "--preset") {
            val = needval("--preset");
            if (!val) return 1;
            std::string ps = val;
            if      (ps == "medium")   { cfg.vbrMode = vbr_mtrh; cfg.vbrQuality = 4; }
            else if (ps == "standard") { cfg.vbrMode = vbr_mtrh; cfg.vbrQuality = 2; }
            else if (ps == "extreme")  { cfg.vbrMode = vbr_mtrh; cfg.vbrQuality = 0;  }
            else if (ps == "insane")   { cfg.vbrMode = vbr_off;  cfg.bitrate    = 320; explicitBitrate = true; }
            else {
                int br;
                if (ParseNumber(ps.c_str(), 8, 320, br)) { cfg.vbrMode = vbr_abr; cfg.abrBitrate = br; explicitBitrate = true; }
                else { fprintf(stderr, "unknown --preset '%s' (medium/standard/extreme/insane or 8..320)\n", ps.c_str()); return 1; }
            }
        }
        else if (a == "-h" || a == "--help" || a == "--longhelp" || a == "--about" ||
                 a == "--features" || a == "--license" || a == "--version") { if (info.empty()) info = a; }
        else if (a == "--abr") {
            if (!ParseNumber(optval("--abr"), 8, 320, cfg.abrBitrate)) {
                fprintf(stderr, "invalid --abr bitrate: expected an integer from 8 to 320\n"); return 1;
            }
            cfg.vbrMode = vbr_abr;
            explicitBitrate = true;
        }
        else if (is("-b")) {
            if (!ParseNumber(optval("-b"), 8, 320, cfg.bitrate) ||
                !(StandardBitrate(cfg.bitrate, 2) || StandardBitrate(cfg.bitrate, 3))) {
                fprintf(stderr, "invalid -b bitrate: expected a standard MP3 bitrate in kbps\n"); return 1;
            }
            cfg.vbrMode = vbr_off;
            explicitBitrate = true;
        }
        else if (is("-V")) {
            val = optval("-V");
            double quality;
            if (!ParseNumber(val, 0.0, 9.999, quality)) {
                fprintf(stderr, "invalid -V quality '%s': expected a number from 0 to 9.999\n", val ? val : "");
                return 1;
            }
            cfg.vbrMode = vbr_mtrh;
            cfg.vbrQuality = (float) quality;
        }
        else if (is("-q")) {
            if (!ParseNumber(optval("-q"), 0, 9, cfg.quality)) {
                fprintf(stderr, "invalid -q quality: expected an integer from 0 to 9\n"); return 1;
            }
        }
        else if (is("-t")) {
            if (!ParseNumber(optval("-t"), 0, INT_MAX, numThreads)) {
                fprintf(stderr, "invalid -t thread count: expected a nonnegative integer\n"); return 1;
            }
        }
        else if (is("-m")) {
            val = optval("-m");
            if (!val || strlen(val) != 1 || !strchr("amsj", *val)) {
                fprintf(stderr, "invalid -m mode: expected a, m, s, or j\n"); return 1;
            }
            cfg.stereoMode = *val=='m'?MONO:*val=='s'?STEREO:*val=='j'?JOINT_STEREO:NOT_SET;
        }
        else if (a.size() && a[0] == '-' && a != "-") {
            fprintf(stderr, "unknown option: %s  (try --help)\n", argv[i]);
            return 1;
        }
        else if (!inPath)  inPath  = argv[i];
        else if (!outPath) outPath = argv[i];
        else { fprintf(stderr, "unexpected extra filename: %s\n", argv[i]); return 1; }
    }

    if (!info.empty()) {
        if (info == "--longhelp") longhelp(prog);
        else if (info == "--about") about();
        else if (info == "--features") features();
        else if (info == "--license") license();
        else if (info == "--version") version();
        else usage(prog);
        return 0;
    }
    /* --bench makes the output file optional (default: encode in RAM, write
     * nothing). If one IS given, it's honored -- bench-and-keep. */
    if (!inPath || (!outPath && benchRuns == 0)) { usage(prog, stderr); return 1; }
    if (decode && benchRuns > 0) {
        fprintf(stderr, "--bench is an encoder benchmark; it cannot be combined with --decode.\n");
        return 1;
    }
    const bool autoThreads = numThreads <= 0;
    if (autoThreads) numThreads = (int) std::max(1u, std::thread::hardware_concurrency());

    /* All run-time status output goes to stderr (like stock LAME), so it stays
     * visible -- and can't corrupt the stream -- when the MP3 rides stdout. */
    if (!quiet) banner(stderr);

    /* --decode: MP3 -> WAV via the built-in libmpg123. */
    if (decode) {
#ifdef _WIN32
        FILE *mf = open_utf8(inPath, L"rb");
#else
        FILE *mf = open_utf8(inPath, "rb");
#endif
        if (!mf) { fprintf(stderr, "cannot open input: %s\n", inPath); return 1; }
        bool mp3IsStdin = (inPath[0] == '-' && inPath[1] == '\0');
        if (!audioFile.read(mf)) {
            if (!mp3IsStdin) fclose(mf);
            fprintf(stderr, "cannot identify input: %s\n", inPath); return 1;
        }
        std::vector<unsigned char> mp3;
        if (!mp3IsStdin) {
            int64_t msz = FileSize64(mf);
            mp3.resize(msz > 0 ? (size_t) msz : 0);
            if (msz > 0 && fread(mp3.data(), 1, (size_t) msz, mf) != (size_t) msz) { fclose(mf); fprintf(stderr, "read failed\n"); return 1; }
            fclose(mf);
        } else {
            /* Piped stdin: sizing by seek is unreliable on Windows pipes (it can
             * "succeed" with a bogus small size => silently truncated decode),
             * so read to EOF exactly like ReadWav does for encode input. */
            unsigned char chunk[64 * 1024];
            size_t r;
            while ((r = fread(chunk, 1, sizeof chunk, mf)) > 0) mp3.insert(mp3.end(), chunk, chunk + r);
        }

        /* Reject obvious non-MP3 input (e.g. a WAV), so libmpg123 doesn't
         * "decode" false syncs in raw PCM into garbage. Accept an ID3v2 tag
         * ("ID3") or an MPEG audio sync (0xFFEx). RIFF/WAVE is rejected. */
        if (mp3.size() >= 12 && memcmp(mp3.data(), "RIFF", 4) == 0 && memcmp(mp3.data() + 8, "WAVE", 4) == 0) {
            fprintf(stderr, "input is a WAV, not an MP3 (did you mean to encode?)\n"); return 1;
        }
        {
            bool id3 = mp3.size() >= 3 && memcmp(mp3.data(), "ID3", 3) == 0;
            bool sync = mp3.size() >= 2 && mp3[0] == 0xFF && (mp3[1] & 0xE0) == 0xE0;
            if (!id3 && !sync) { fprintf(stderr, "input does not look like an MP3\n"); return 1; }
        }

        std::vector<short> pcm; long rate = 0; int channels = 0;
        auto td0 = std::chrono::steady_clock::now();
        if (!DecodeMp3(mp3, pcm, rate, channels)) { fprintf(stderr, "decode failed (not an MP3?)\n"); return 1; }
        auto td1 = std::chrono::steady_clock::now();

        FILE *wf = OpenOutput(outPath, audioFile, coverFile);
        bool toStdout = (outPath[0] == '-' && outPath[1] == '\0');
        bool wrote = false;
        if (wf) {
            wrote = WriteWav(wf, pcm, rate, channels);
            if (toStdout) wrote = wrote && fflush(wf) == 0;
            else          wrote = (fclose(wf) == 0) && wrote;
        }
        if (!wrote) { fprintf(stderr, "write failed: %s\n", outPath); return 1; }

        if (!quiet) {
            double secs  = std::chrono::duration<double>(td1 - td0).count();
            double audio = channels ? (double) (pcm.size() / channels) / rate : 0.0;
            fprintf(stderr, "Decoded %s -> %s : %ld Hz, %d ch, %.2f s%s\n",
                    inPath, outPath, rate, channels, audio,
                    secs > 0 ? "" : "");
            if (verbose)
                fprintf(stderr, "  %zu samples, decode time %.2f s (%.0fx realtime)\n",
                        pcm.size(), secs, secs > 0 ? audio / secs : 0.0);
        }
        return 0;
    }

    /* RAM preflight: estimate peak usage from the input file size and the
     * available physical RAM, and refuse (or warn) before allocating. Skipped
     * for stdin (unknown size up front). */
    bool inIsStdin = (inPath[0] == '-' && inPath[1] == '\0');
    if (!inIsStdin) {
#ifdef _WIN32
        FILE *sf = open_utf8(inPath, L"rb");
#else
        FILE *sf = open_utf8(inPath, "rb");
#endif
        if (sf) {
            int64_t fsz = FileSize64(sf);
            u8 magic[12] = {0};
            size_t mlen = (fsz > 0) ? fread(magic, 1, sizeof magic, sf) : 0;
            fclose(sf);
            if (fsz > 0) {
                bool isAiff = mlen >= 12 && !memcmp(magic, "FORM", 4) && !memcmp(magic + 8, "AIFF", 4);
                bool isFlac = mlen >= 4  && !memcmp(magic, "fLaC", 4);
                bool streamedWav = !isAiff && !isFlac;
                uint64_t avail = AvailablePhysicalRAM();
                uint64_t est   = EstimatePeakRAM((uint64_t) fsz, 24, true, streamedWav);
                if (avail > 0 && est > avail) {
                    fprintf(stderr,
                        "error: input is %.1f GB; estimated peak memory ~%.1f GB exceeds "
                        "available RAM ~%.1f GB.\n"
                        "This encoder loads the whole file into memory. Use a smaller file, "
                        "free up RAM, or split the input.\n",
                        fsz / 1e9, est / 1e9, avail / 1e9);
                    return 1;
                }
                if (avail > 0 && est > avail * 3 / 4 && !quiet) {
                    fprintf(stderr,
                        "warning: estimated peak memory ~%.1f GB is a large fraction of "
                        "available RAM ~%.1f GB; encoding may be slow or fail.\n",
                        est / 1e9, avail / 1e9);
                }
            }
        }
    }

    WavData wav;
    g_flacThreads = numThreads;      /* MT width for FLAC decode (if input is FLAC) */
    g_flacQuiet   = quiet;
    g_inputWasFlac = false;
    auto tRead0 = std::chrono::steady_clock::now();
    try {
        if (!ReadWav(inPath, wav, audioFile)) return 1;
    } catch (const std::bad_alloc &) {
        fprintf(stderr, "error: out of memory reading input (file too large for available RAM).\n");
        return 1;
    }
    /* Includes container parse + any FLAC decode; for a pipe it also includes
     * waiting on the producer, so --bench labels it n/a there. */
    double benchReadSecs = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - tRead0).count();

    /* FLAC carries its own metadata: fill any tag field the user did NOT set on
     * the CLI (explicit --tt/--ta/... always win). Embedded front-cover art is
     * used only if no --ti was given (handled in Phase B where art is wired). */
    if (g_inputWasFlac && g_flacMeta.tags.any) {
        const TagConfig &ft = g_flacMeta.tags;
        if (tag.title.empty()   && !ft.title.empty())   tag.title   = ft.title;
        if (tag.artist.empty()  && !ft.artist.empty())  tag.artist  = ft.artist;
        if (tag.album.empty()   && !ft.album.empty())   tag.album   = ft.album;
        if (tag.year.empty()    && !ft.year.empty())    tag.year    = ft.year;
        if (tag.comment.empty() && !ft.comment.empty()) tag.comment = ft.comment;
        if (tag.track.empty()   && !ft.track.empty())   tag.track   = ft.track;
        if (tag.genre.empty()   && !ft.genre.empty())   tag.genre   = ft.genre;
        if (!tag.title.empty() || !tag.artist.empty() || !tag.album.empty() ||
            !tag.year.empty()  || !tag.comment.empty() ||
            !tag.track.empty() || !tag.genre.empty())
            tag.any = true;
    }

    /* Album art (APIC). Priority: --ti <file> (explicit) beats FLAC-embedded art.
     * We accept only JPEG/PNG (what players render); anything else is refused
     * with a clear message. Only an enabled ID3v2 tag can carry artwork. */
    {
        std::vector<unsigned char> art;
        const char *artSource = nullptr;
        if (coverPath) {
#ifdef _WIN32
            FILE *cf = open_utf8(coverPath, L"rb");
#else
            FILE *cf = open_utf8(coverPath, "rb");
#endif
            if (!cf) { fprintf(stderr, "cannot open album-art file: %s\n", coverPath); return 1; }
            bool artIsStdin = (coverPath[0] == '-' && coverPath[1] == '\0');
            if (!coverFile.read(cf)) {
                if (!artIsStdin) fclose(cf);
                fprintf(stderr, "cannot identify album-art file: %s\n", coverPath); return 1;
            }
            if (!artIsStdin) {
                int64_t asz = FileSize64(cf);
                if (asz > 0) { art.resize((size_t) asz);
                    if (fread(art.data(), 1, (size_t) asz, cf) != (size_t) asz) art.clear(); }
                fclose(cf);
            } else {
                /* "--ti -": sizing a pipe by seek is unreliable on Windows, so
                 * read to EOF (same as the audio readers). Only possible when
                 * the audio input isn't also stdin -- that read got there first
                 * and left EOF, which lands in the empty-art error below. */
                unsigned char chunk[64 * 1024];
                size_t r;
                while ((r = fread(chunk, 1, sizeof chunk, cf)) > 0) art.insert(art.end(), chunk, chunk + r);
            }
            if (art.empty()) { fprintf(stderr, "album-art file is empty or unreadable: %s\n", coverPath); return 1; }
            artSource = coverPath;
        } else if (tag.v2 && g_inputWasFlac && !g_flacMeta.art.data.empty()) {
            art = g_flacMeta.art.data;             /* embedded front cover */
            artSource = "embedded FLAC cover";
        }
        if (tag.v2 && !art.empty()) {
            const char *mime = SniffCoverMime(art);
            if (!mime) {
                fprintf(stderr, "album art: %s is not JPEG or PNG; skipping "
                        "(MP3 players only display JPEG/PNG cover art).\n", artSource);
            } else {
                /* Large images require ID3v2.4 (LAME caps APIC at 128K under
                 * v2.3). We already emit v2.4+UTF8 in RenderTags, so this is
                 * covered; just note it for the user on very large art. */
                if (art.size() > 512 * 1024 && !quiet)
                    fprintf(stderr, "note: embedding a %.0f KB %s cover (ID3v2.4).\n",
                            art.size() / 1024.0, mime + 6);
                tag.art = std::move(art);
            }
        }
    }

    /* Decide the output sample rate, then (if it differs from the input)
     * resample HERE -- before SuperFast chunking -- so every worker sees one
     * clean rate and LAME's own per-frame resampler never runs. r8brain, HQ.
     *
     * Rate is chosen by (in priority):
     *   1. --resample <freq>            explicit user request
     *   2. low-bitrate auto-downsample  matches LAME: at low CBR/ABR rates a
     *      lower sample rate sounds better than a bandwidth-starved high rate
     *   3. illegal input rate           nearest legal MP3 rate
     * Otherwise the input rate is kept as-is. */
    /* Bind the probe to the REAL channel count first: LAME's auto-downsample
     * decision differs sharply between mono and stereo (e.g. CBR 96 kbps:
     * stereo -> 32 kHz, mono -> 44.1 kHz). Probing with the default stereo
     * config needlessly downsampled mono files. */
    cfg.channels = wav.channels;

    const float requestedVbrQuality = cfg.vbrQuality;
    int dstRate = wav.rate;
    if (resampleTo > 0) {
        dstRate = resampleTo;
    } else {
        /* Ask LAME what output rate it would use for this config. This inherits
         * LAME's exact auto-downsample decision -- for CBR/ABR *and* VBR (the
         * high -V levels drop the rate) -- instead of approximating it. Doing the
         * resample up-front with r8brain guarantees the SuperFast MT overlap
         * invariant (1 input frame == 1 output frame in every worker). */
        int lameRate = ProbeLameOutRate(cfg, wav.rate);
        if (lameRate > 0 && lameRate != wav.rate) dstRate = NearestMp3Rate(lameRate);
        else if (!IsLegalMp3Rate(wav.rate))       dstRate = NearestMp3Rate(wav.rate);
    }

    /* LAME silently rounds/clamps bitrates outside the output MPEG version's
     * limits. Preserve its automatic default, but honor explicit requests. */
    if (explicitBitrate && cfg.vbrMode != vbr_mtrh) {
        bool cbr = cfg.vbrMode == vbr_off;
        int bitrate = cbr ? cfg.bitrate : cfg.abrBitrate;
        int min = dstRate >= 32000 ? 32 : 8;
        int max = dstRate >= 32000 ? 320 : dstRate >= 16000 ? 160 : 64;
        if (bitrate < min || bitrate > max || (cbr && !StandardBitrate(bitrate, dstRate >= 32000 ? 3 : 2))) {
            fprintf(stderr, "%s %d kbps is unavailable at %d Hz; choose another bitrate or --resample rate\n",
                    cbr ? "CBR" : "ABR", bitrate, dstRate);
            return 1;
        }
    }

    double benchResampleSecs = 0.0;
    if (dstRate != wav.rate) {
      auto tRes0 = std::chrono::steady_clock::now();
      try {
        if (wav.count() / wav.channels * (uint64_t) dstRate / wav.rate > (uint64_t) INT_MAX / wav.channels) {
            fprintf(stderr, "too many resampled samples; split the file into shorter pieces\n");
            return 1;
        }
        if (!quiet)
            fprintf(stderr, "resampling %d Hz -> %d Hz (r8brain)...\n", wav.rate, dstRate);
        wav.samplesF = Resample(wav, dstRate, numThreads);
        std::vector<short>().swap(wav.samples);
        wav.useFloat = true;
        wav.rate = dstRate;
      } catch (const std::system_error &e) {
        fprintf(stderr, "error: resampling worker failed: %s\n", e.what());
        return 1;
      } catch (const std::bad_alloc &) {
        fprintf(stderr, "error: out of memory during resampling (file too large for available RAM).\n");
        return 1;
      }
      benchResampleSecs = std::chrono::duration<double>(
          std::chrono::steady_clock::now() - tRes0).count();
    }

    cfg.rate     = wav.rate;
    cfg.channels = wav.channels;
    cfg.useFloat = wav.useFloat;

    // Report the effective default after LAME caps it for MPEG-2 or 2.5.
    const int displayCbr = std::min(cfg.bitrate, cfg.rate < 16000 ? 64 : cfg.rate < 32000 ? 160 : 320);
    const char *channelMode = stereoName(cfg.channels == 1 ? MONO : cfg.stereoMode);
    const char *outDisp = outPath ? outPath : "(bench: no output)";

    if (verbose && !quiet) {
        const int spf = cfg.rate >= 32000 ? 1152 : 576;
        const char *mpeg = cfg.rate >= 32000 ? "MPEG-1" : cfg.rate >= 16000 ? "MPEG-2" : "MPEG-2.5";
        double ratio = (double) cfg.rate * cfg.channels * 16
                     / ((cfg.vbrMode == vbr_off ? displayCbr : cfg.abrBitrate) * 1000.0);
        fprintf(stderr, "\n");
        fprintf(stderr, "Encoding %s\n", inPath);
        fprintf(stderr, "      to %s\n", outDisp);
        fprintf(stderr, "Engine: %s   CPU: %s   Threads: %d\n",
                SelectLameEngine().name, CpuDescription(), numThreads);
        if (cfg.vbrMode == vbr_mtrh)
            fprintf(stderr, "Encoding as %.3g kHz %s %s Layer III  VBR -V%g\n",
                    cfg.rate / 1000.0, channelMode, mpeg, requestedVbrQuality);
        else
            fprintf(stderr, "Encoding as %.3g kHz %s %s Layer III (%.1fx) %s %d kbps qval=%d%s\n",
                    cfg.rate / 1000.0, channelMode, mpeg, ratio, modeName(cfg.vbrMode),
                    cfg.vbrMode == vbr_off ? displayCbr : cfg.abrBitrate,
                    cfg.quality < 0 ? 3 : cfg.quality,   /* LAME's default for CBR/ABR */
                    cfg.vbrMode == vbr_off && cfg.cbrKeepBitBudget ? "  keep bit budget" : "");
        fprintf(stderr, "Frame size: %d samples   Input: %d samples (%.2f s)%s\n",
                spf, (int) wav.count() / cfg.channels,
                (double) (wav.count() / cfg.channels) / cfg.rate,
                wav.useFloat ? "  [full-precision float input]" : "");
        fprintf(stderr, "\n");
    } else if (!quiet) {
        char rate[32];
        if (cfg.vbrMode == vbr_mtrh)      snprintf(rate, sizeof rate, "VBR -V%g", requestedVbrQuality);
        else if (cfg.vbrMode == vbr_abr)  snprintf(rate, sizeof rate, "ABR %d kbps", cfg.abrBitrate);
        else                              snprintf(rate, sizeof rate, "CBR %d kbps%s", displayCbr,
                                                   cfg.cbrKeepBitBudget ? " (keep bit budget)" : "");
        fprintf(stderr, "Encoding %s -> %s : %.3g kHz %s, %s, %d thread(s), %s\n",
                inPath, outDisp, cfg.rate / 1000.0, channelMode,
                rate, numThreads, SelectLameEngine().name);
    }

    /* The encoder API carries sample counts as int; a >2^31-sample input (a
     * very long FLAC/float source on a big-RAM machine) would overflow the
     * casts below and abort inside vector::resize without a message. */
    if (wav.count() > (size_t) INT_MAX) {
        fprintf(stderr, "error: input has %zu samples; this build supports at most %d.\n"
                "Split the input into shorter pieces.\n", wav.count(), INT_MAX);
        return 1;
    }

    /* --bench=N repeats the encode on the already-in-RAM PCM: iterations are
     * pure encode+repack with zero I/O, so min-of-N isolates steady-state
     * speed. Without --bench this loop runs exactly once (unchanged behavior). */
    struct BenchRun { double wall, cpu; bool stFallback; int threads; SeamStats seams; };
    std::vector<BenchRun> benchRun;
    int totalRuns = benchRuns > 0 ? benchRuns : 1;

    const double estAudioSecs = (double) (wav.count() / cfg.channels) / cfg.rate;
    const int estKbps = (cfg.vbrMode == vbr_off) ? displayCbr
                      : (cfg.vbrMode == vbr_abr) ? cfg.abrBitrate : 256;
    const size_t estOutBytes = std::min<size_t>(
        (size_t) (estAudioSecs * estKbps * 135.0) + 65536, (size_t) 512 << 20);

    MemDriver driver;
    for (int run = 0; run < totalRuns; run++) {
        MemDriver d;
        d.Reserve(estOutBytes);
        auto   t0 = std::chrono::steady_clock::now();
        double c0 = ProcessCpuSeconds();
        bool   stFallback = false;
        try {
            if (!EncodeAudio(cfg, d, wav, numThreads, autoThreads)) return 1;
        } catch (const std::bad_alloc &) {
            fprintf(stderr, "error: out of memory during encoding (file too large for available RAM).\n");
            return 1;
        }
        SeamStats seams = g_seamStats;   /* the MT encode's, not a fallback's */

        /* Self-heal: the parallel bit-reservoir repacker has a rare corner case on
         * pathological dynamics where one frame's chaining is left inconsistent. If
         * the assembled stream's frame chain is broken anywhere, transparently
         * re-encode single-threaded (always correct) and use that instead. */
        if (numThreads > 1 && CountAudioFrames(d.Bytes()) < 0) {
            /* Always report on stderr (even with --quiet): a desync is a real event
             * worth surfacing, and lets test harnesses detect it without decoding. */
            fprintf(stderr, "note: repacker produced an invalid frame; re-encoding single-threaded for a clean stream...\n");
            stFallback = true;
            try {
                MemDriver clean;
                int threads = 1;
                if (!EncodeAudio(cfg, clean, wav, threads, false)) return 1;
                d = std::move(clean);
            } catch (const std::bad_alloc &) {
                fprintf(stderr, "error: out of memory during encoding (file too large for available RAM).\n");
                return 1;
            }
        }
        benchRun.push_back({ std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(),
                            ProcessCpuSeconds() - c0, stFallback, numThreads, seams });
        driver = std::move(d);
    }

    /* --bench report. Prints even under --quiet (a silent benchmark is
     * useless). Guardrail: both clocks always appear, both labeled --
     * play/wall is the honest MT throughput; play/cpu is the per-core figure
     * comparable to stock LAME's "x" (which would overstate an MT encode by
     * the thread count if printed bare). */
    if (benchRuns > 0) {
        double    audio  = (double) (wav.count() / cfg.channels) / cfg.rate;
        long long frames = CountAudioFrames(driver.Bytes());
        double    kbps   = driver.GetSize() * 8.0 / 1000.0 / (audio > 0 ? audio : 1);

        /* Aggregate set: warmup (run 1) discarded when N>=2; single-threaded
         * fallback runs excluded (they contain a second full ST encode). If
         * nothing survives, report the last run and label it. */
        /* Engine token only ("znver3", not "znver3 (AVX2/FMA)") -- a space
         * inside a value would break key=value parsing of the bench line. */
        char engine[32];
        snprintf(engine, sizeof engine, "%s", SelectLameEngine().name);
        if (char *sp = strchr(engine, ' ')) *sp = '\0';

        bool reportIsFallback = false;
        std::vector<BenchRun> valid;
        for (size_t i = 0; i < benchRun.size(); i++) {
            if (benchRun[i].stFallback || benchRun[i].threads != numThreads) continue;
            if (totalRuns > 1 && i == 0)  continue;
            valid.push_back(benchRun[i]);
        }
        if (valid.empty()) {
            valid.push_back(benchRun.back());
            reportIsFallback = benchRun.back().stFallback;
        }
        const BenchRun *best = &valid[0];
        for (const auto &r : valid) if (r.wall < best->wall) best = &r;

        /* Stage split: the serial fixed floor vs the (parallel) encode. */
        char readStr[32];
        if (inIsStdin) snprintf(readStr, sizeof readStr, "n/a (pipe)");
        else           snprintf(readStr, sizeof readStr, "%.2fs", benchReadSecs);
        fprintf(stderr, "bench: stages  %s=%s  resample=%.2fs  encode%s=%.2fs  total=%.2fs\n",
                g_inputWasFlac ? "read+decode" : "read", readStr,
                benchResampleSecs,
                totalRuns > 1 ? "(best)" : "", best->wall,
                (inIsStdin ? 0.0 : benchReadSecs) + benchResampleSecs + best->wall);

        if (totalRuns == 1) {
            const BenchRun &r = valid[0];
            fprintf(stderr, "bench: frames=%lld wall=%.2f cpu=%.2f play/wall=%.0fx play/cpu=%.1fx "
                    "kbps=%.0f threads=%d engine=%s par-eff=%.1fx/%dt (%.0f%%)%s\n",
                    frames, r.wall, r.cpu,
                    r.wall > 0 ? audio / r.wall : 0.0,
                    r.cpu  > 0 ? audio / r.cpu  : 0.0,
                    kbps, numThreads, engine,
                    r.wall > 0 ? r.cpu / r.wall : 0.0, numThreads,
                    r.wall > 0 ? 100.0 * r.cpu / r.wall / numThreads : 0.0,
                    reportIsFallback ? "  [ST fallback -- not representative of MT]" : "");
        } else {
            for (size_t i = 0; i < benchRun.size(); i++)
                fprintf(stderr, "bench: run %zu/%d  wall=%.2f  cpu=%.2f%s%s\n",
                        i + 1, totalRuns, benchRun[i].wall, benchRun[i].cpu,
                        i == 0 ? "  (warmup, discarded)" : "",
                        benchRun[i].stFallback ? "  (ST fallback, excluded)" : "");

            std::vector<double> walls;
            double wallSum = 0;
            for (const auto &r : valid) { walls.push_back(r.wall); wallSum += r.wall; }
            std::sort(walls.begin(), walls.end());
            size_t n = walls.size();
            double wmed = (walls[(n - 1) / 2] + walls[n / 2]) / 2;

            /* Rank by wall, carry CPU: the cpu/play-cpu/par-eff figures all
             * belong to the best (min-wall) run -- independently-minned
             * columns would describe a run that never happened. */
            fprintf(stderr, "bench: runs=%zu  wall[min %.2f med %.2f mean %.2f]  best-run cpu=%.2fs "
                    "play/wall=%.0fx play/cpu=%.1fx  par-eff=%.1fx/%dt (%.0f%%)%s\n",
                    n, walls.front(), wmed, wallSum / n, best->cpu,
                    best->wall > 0 ? audio / best->wall : 0.0,
                    best->cpu  > 0 ? audio / best->cpu  : 0.0,
                    best->wall > 0 ? best->cpu / best->wall : 0.0, numThreads,
                    best->wall > 0 ? 100.0 * best->cpu / best->wall / numThreads : 0.0,
                    reportIsFallback ? "  [ST fallback -- not representative of MT]" : "");
            fprintf(stderr, "bench: frames=%lld kbps=%.0f threads=%d engine=%s\n",
                    frames, kbps, numThreads, engine);
        }
        /* Seam repair of the reported run: re-encodes, and how long they held
         * up the dispatching thread (while held, idle workers get no blocks). */
        fprintf(stderr, "bench: seams re-encodes=%d seam-wait=%.2fs (%.1f%% of wall)\n",
                best->seams.reencodes, best->seams.dispatchWait,
                best->wall > 0 ? 100.0 * best->seams.dispatchWait / best->wall : 0.0);
    }

    if (outPath) {
    /* Render ID3 tags (frontend writes v2 before / v1 after the MP3 stream). */
    std::vector<unsigned char> id3v2, id3v1;
    if (tag.hasContent()) RenderTags(SelectLameEngine(), tag, id3v2, id3v1);

    FILE *of = OpenOutput(outPath, audioFile, coverFile);
    bool toStdout = (outPath[0] == '-' && outPath[1] == '\0');
    bool wrote = false;
    if (of) {
        wrote = true;
        if (!id3v2.empty()) wrote = wrote && fwrite(id3v2.data(), 1, id3v2.size(), of) == id3v2.size();
        wrote = wrote && driver.WriteToFILE(of);
        if (!id3v1.empty()) wrote = wrote && fwrite(id3v1.data(), 1, id3v1.size(), of) == id3v1.size();
        /* A full disk can surface only at the final flush/close. */
        if (toStdout) wrote = wrote && fflush(of) == 0;
        else          wrote = wrote && fclose(of) == 0;
    }
    if (!wrote) { fprintf(stderr, "write failed: %s\n", outPath); return 1; }
    }

    if (!quiet && outPath) {
        double secs  = benchRun.back().wall;
        double audio = (double) (wav.count() / cfg.channels) / cfg.rate;
        long long bytes = driver.GetSize();
        if (verbose) {
            fprintf(stderr, "Done.\n");
            fprintf(stderr, "  output     : %s (%lld bytes, %.1f KiB)\n", outPath, bytes, bytes / 1024.0);
            fprintf(stderr, "  encode time: %.2f s   audio: %.2f s   speed: %.1fx realtime\n",
                    secs, audio, secs > 0 ? audio / secs : 0.0);
            fprintf(stderr, "  avg bitrate: %.0f kbps\n", bytes * 8.0 / 1000.0 / (audio > 0 ? audio : 1));
        } else {
            fprintf(stderr, "wrote %s (%lld bytes, %.1fx realtime)\n",
                    outPath, bytes, secs > 0 ? audio / secs : 0.0);
        }
    }
    return 0;
}
