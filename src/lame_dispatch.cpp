/* superlame-mt: engine selection + CPUID probe.
 *
 * Four libmp3lame builds are linked in, each with prefixed symbols:
 *   __zv5_*   -march=znver5  (Zen 5, AVX-512 + latest tuning)   [built, UNVERIFIED on Zen<5]
 *   __zv4_*   -march=znver4  (Zen 4, AVX-512)                   [built, UNVERIFIED on Zen<4]
 *   __l3v_*   -march=znver3  (Zen 3/2/1, AVX2/FMA/BMI2)         [tested]
 *   __lsse_*  -march=x86-64  (generic SSE2 fallback)            [tested]
 *
 * At startup we CPUID-probe and bind a table of function pointers to the best
 * engine the CPU can run. The frontend calls through SelectLameEngine().
 *
 * The four engines expose the same symbol set; to avoid writing 4x the extern
 * declarations and 4x the table initializers by hand, we drive both from one
 * X-macro list (LAME_SYMS) expanded once per prefix.
 */
#include "lame_dispatch.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(_MSC_VER)
#include <intrin.h>
static void cpuidex(int regs[4], int leaf, int sub) { __cpuidex(regs, leaf, sub); }
#else
#include <cpuid.h>
static void cpuidex(int regs[4], int leaf, int sub) {
    __cpuid_count(leaf, sub, regs[0], regs[1], regs[2], regs[3]);
}
#endif

/* Token paste helpers so a literal prefix token pastes onto each base name. */
#define CAT2(a, b) a ## b
#define CAT(a, b)  CAT2(a, b)

/* Block generator: for a given literal prefix, declare externs + a table.
 * The symbol list below (ENGINE_EXTERNS / ENGINE_INITS) is expanded once per
 * engine; field order MUST match the LameEngine struct in lame_dispatch.h. */
#define ENGINE_BLOCK(PFX, DISPLAYNAME, VARNAME) \
  extern "C" { \
    ENGINE_EXTERNS(PFX) \
  } \
  static const LameEngine VARNAME = { DISPLAYNAME, ENGINE_INITS(PFX) };

/* extern declarations for one prefix */
#define ENGINE_EXTERNS(PFX) \
  X_EXTERN(PFX, lame_t, lame_init, (void)) \
  X_EXTERN(PFX, int,    lame_set_in_samplerate, (lame_global_flags *, int)) \
  X_EXTERN(PFX, int,    lame_set_out_samplerate, (lame_global_flags *, int)) \
  X_EXTERN(PFX, int,    lame_get_out_samplerate, (const lame_global_flags *)) \
  X_EXTERN(PFX, int,    lame_set_num_channels, (lame_global_flags *, int)) \
  X_EXTERN(PFX, int,    lame_set_brate, (lame_global_flags *, int)) \
  X_EXTERN(PFX, int,    lame_set_quality, (lame_global_flags *, int)) \
  X_EXTERN(PFX, int,    lame_set_cbr_keep_bit_budget, (lame_global_flags *, int)) \
  X_EXTERN(PFX, int,    lame_set_mode, (lame_global_flags *, MPEG_mode)) \
  X_EXTERN(PFX, int,    lame_set_VBR, (lame_global_flags *, vbr_mode)) \
  X_EXTERN(PFX, int,    lame_set_VBR_mean_bitrate_kbps, (lame_global_flags *, int)) \
  X_EXTERN(PFX, int,    lame_set_VBR_quality, (lame_global_flags *, float)) \
  X_EXTERN(PFX, float,  lame_get_VBR_quality, (const lame_global_flags *)) \
  X_EXTERN(PFX, int,    lame_get_lowpassfreq, (const lame_global_flags *)) \
  X_EXTERN(PFX, int,    lame_set_lowpassfreq, (lame_global_flags *, int)) \
  X_EXTERN(PFX, int,    lame_init_params, (lame_global_flags *)) \
  X_EXTERN(PFX, int,    lame_get_framesize, (const lame_global_flags *)) \
  X_EXTERN(PFX, int,    lame_encode_buffer_interleaved, (lame_global_flags *, short[], int, unsigned char *, int)) \
  X_EXTERN(PFX, int,    lame_encode_buffer, (lame_global_flags *, const short[], const short[], int, unsigned char *, int)) \
  X_EXTERN(PFX, int,    lame_encode_buffer_interleaved_ieee_float, (lame_global_flags *, const float[], int, unsigned char *, int)) \
  X_EXTERN(PFX, int,    lame_encode_buffer_ieee_float, (lame_global_flags *, const float[], const float[], int, unsigned char *, int)) \
  X_EXTERN(PFX, int,    lame_encode_flush, (lame_global_flags *, unsigned char *, int)) \
  X_EXTERN(PFX, int,    lame_encode_flush_nogap, (lame_global_flags *, unsigned char *, int)) \
  X_EXTERN(PFX, size_t, lame_get_lametag_frame, (const lame_global_flags *, unsigned char *, size_t)) \
  X_EXTERN(PFX, int,    lame_close, (lame_global_flags *)) \
  X_EXTERN(PFX, void,   id3tag_init, (lame_global_flags *)) \
  X_EXTERN(PFX, void,   id3tag_add_v2, (lame_global_flags *)) \
  X_EXTERN(PFX, void,   id3tag_add_v2_4_UTF8, (lame_global_flags *)) \
  X_EXTERN(PFX, void,   id3tag_v2_only, (lame_global_flags *)) \
  X_EXTERN(PFX, void,   id3tag_set_title, (lame_global_flags *, const char *)) \
  X_EXTERN(PFX, void,   id3tag_set_artist, (lame_global_flags *, const char *)) \
  X_EXTERN(PFX, void,   id3tag_set_album, (lame_global_flags *, const char *)) \
  X_EXTERN(PFX, void,   id3tag_set_year, (lame_global_flags *, const char *)) \
  X_EXTERN(PFX, void,   id3tag_set_comment, (lame_global_flags *, const char *)) \
  X_EXTERN(PFX, int,    id3tag_set_track, (lame_global_flags *, const char *)) \
  X_EXTERN(PFX, int,    id3tag_set_genre, (lame_global_flags *, const char *)) \
  X_EXTERN(PFX, int,    id3tag_set_albumart, (lame_global_flags *, const char *, size_t)) \
  X_EXTERN(PFX, size_t, lame_get_id3v2_tag, (lame_global_flags *, unsigned char *, size_t)) \
  X_EXTERN(PFX, size_t, lame_get_id3v1_tag, (lame_global_flags *, unsigned char *, size_t))

/* table initializer list for one prefix (order matches the struct) */
#define ENGINE_INITS(PFX) \
  CAT(PFX, lame_init), CAT(PFX, lame_set_in_samplerate), \
  CAT(PFX, lame_set_out_samplerate), CAT(PFX, lame_get_out_samplerate), \
  CAT(PFX, lame_set_num_channels), \
  CAT(PFX, lame_set_brate), CAT(PFX, lame_set_quality), CAT(PFX, lame_set_cbr_keep_bit_budget), \
  CAT(PFX, lame_set_mode), \
  CAT(PFX, lame_set_VBR), CAT(PFX, lame_set_VBR_mean_bitrate_kbps), CAT(PFX, lame_set_VBR_quality), \
  CAT(PFX, lame_get_VBR_quality), CAT(PFX, lame_get_lowpassfreq), CAT(PFX, lame_set_lowpassfreq), \
  CAT(PFX, lame_init_params), CAT(PFX, lame_get_framesize), \
  CAT(PFX, lame_encode_buffer_interleaved), CAT(PFX, lame_encode_buffer), \
  CAT(PFX, lame_encode_buffer_interleaved_ieee_float), CAT(PFX, lame_encode_buffer_ieee_float), \
  CAT(PFX, lame_encode_flush), CAT(PFX, lame_encode_flush_nogap), \
  CAT(PFX, lame_get_lametag_frame), CAT(PFX, lame_close), \
  CAT(PFX, id3tag_init), CAT(PFX, id3tag_add_v2), CAT(PFX, id3tag_add_v2_4_UTF8), CAT(PFX, id3tag_v2_only), \
  CAT(PFX, id3tag_set_title), CAT(PFX, id3tag_set_artist), CAT(PFX, id3tag_set_album), \
  CAT(PFX, id3tag_set_year), CAT(PFX, id3tag_set_comment), \
  CAT(PFX, id3tag_set_track), CAT(PFX, id3tag_set_genre), CAT(PFX, id3tag_set_albumart), \
  CAT(PFX, lame_get_id3v2_tag), CAT(PFX, lame_get_id3v1_tag)

#define X_EXTERN(PFX, ret, name, params) ret CAT(PFX, name) params;

/* Instantiate the four engines. */
ENGINE_BLOCK(__zv5_,  "znver5 (AVX-512)",       kZnver5)
ENGINE_BLOCK(__zv4_,  "znver4 (AVX-512)",       kZnver4)
ENGINE_BLOCK(__l3v_,  "znver3 (AVX2/FMA)",      kZnver3)
ENGINE_BLOCK(__lsse_, "x86-64 (SSE2 fallback)", kSse2)

/* --------------------------- CPU feature probe --------------------------- */
struct CpuInfo {
    bool sse42 = false, popcnt = false, movbe = false, f16c = false;
    bool avx2 = false, fma = false, bmi1 = false, bmi2 = false, lzcnt = false, adx = false;
    bool avx512f = false, avx512dq = false, avx512cd = false, avx512bw = false, avx512vl = false;
    bool avx512vbmi = false, avx512vbmi2 = false, avx512vnni = false, avx512bitalg = false;
    bool avx512vpopcntdq = false, avx512bf16 = false;
    unsigned family = 0, model = 0;
    bool isAMD = false;
    char vendor[13] = {0};

    bool hasZnver3Isa() const {
        return sse42 && popcnt && movbe && f16c && avx2 && fma && bmi1 && bmi2 && lzcnt && adx;
    }
    bool hasZnver4Isa() const {
        return hasZnver3Isa() && avx512f && avx512dq && avx512cd && avx512bw && avx512vl &&
               avx512vbmi && avx512vbmi2 && avx512vnni && avx512bitalg && avx512vpopcntdq && avx512bf16;
    }
};

/* XCR0 = which register state the OS saves/restores (xgetbv leaf 0). Only
 * callable when CPUID reports OSXSAVE. */
static unsigned long long Xcr0() {
#if defined(_MSC_VER)
    return _xgetbv(0);
#else
    unsigned lo, hi;
    __asm__("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    return ((unsigned long long) hi << 32) | lo;
#endif
}

static CpuInfo ProbeCpu() {
    CpuInfo ci;
    int r[4];
    cpuidex(r, 0, 0);
    int maxLeaf = r[0];
    memcpy(ci.vendor + 0, &r[1], 4);
    memcpy(ci.vendor + 4, &r[3], 4);
    memcpy(ci.vendor + 8, &r[2], 4);
    ci.isAMD = (strcmp(ci.vendor, "AuthenticAMD") == 0);

    if (maxLeaf < 1) return ci;
    cpuidex(r, 1, 0);
    unsigned eax = (unsigned) r[0];
    unsigned base_family = (eax >> 8)  & 0xf;
    unsigned ext_family  = (eax >> 20) & 0xff;
    unsigned base_model  = (eax >> 4)  & 0xf;
    unsigned ext_model   = (eax >> 16) & 0xf;
    ci.family = base_family + ((base_family == 0xf) ? ext_family : 0);
    ci.model  = base_model  + ((base_family == 0xf || base_family == 0x6) ? (ext_model << 4) : 0);

    bool osxsave = (r[2] >> 27) & 1;
    bool avx     = (r[2] >> 28) & 1;
    ci.fma       = (r[2] >> 12) & 1;
    ci.sse42     = (r[2] >> 20) & 1;
    ci.movbe     = (r[2] >> 22) & 1;
    ci.popcnt    = (r[2] >> 23) & 1;
    ci.f16c      = (r[2] >> 29) & 1;
    /* CPUID feature bits say what the CPU has; XCR0 says what register state
     * the OS actually saves. Using AVX/AVX-512 without the matching XCR0 bits
     * faults, so gate each tier on both. */
    unsigned long long xcr0 = osxsave ? Xcr0() : 0;
    bool osYMM = osxsave && avx && (xcr0 & 0x06) == 0x06;   /* XMM+YMM state  */
    bool osZMM = osYMM && (xcr0 & 0xE0) == 0xE0;            /* opmask+ZMM state */

    if (maxLeaf >= 7) {
        cpuidex(r, 7, 0);
        int maxSubleaf = r[0];
        ci.bmi1          =          ((r[1] >> 3)  & 1);
        ci.avx2          = osYMM && ((r[1] >> 5)  & 1);
        ci.bmi2          =          ((r[1] >> 8)  & 1);
        ci.avx512f       = osZMM && ((r[1] >> 16) & 1);
        ci.avx512dq      = osZMM && ((r[1] >> 17) & 1);
        ci.adx           =          ((r[1] >> 19) & 1);
        ci.avx512cd      = osZMM && ((r[1] >> 28) & 1);
        ci.avx512bw      = osZMM && ((r[1] >> 30) & 1);
        ci.avx512vl      = osZMM && ((unsigned) (r[1] >> 31) & 1);
        ci.avx512vbmi    = osZMM && ((r[2] >> 1)  & 1);
        ci.avx512vbmi2   = osZMM && ((r[2] >> 6)  & 1);
        ci.avx512vnni    = osZMM && ((r[2] >> 11) & 1);
        ci.avx512bitalg  = osZMM && ((r[2] >> 12) & 1);
        ci.avx512vpopcntdq = osZMM && ((r[2] >> 14) & 1);
        if (maxSubleaf >= 1) {
            cpuidex(r, 7, 1);
            ci.avx512bf16 = osZMM && ((r[0] >> 5) & 1);
        }
    }

    cpuidex(r, (int) 0x80000000u, 0);
    if ((unsigned) r[0] >= 0x80000001u) {
        cpuidex(r, (int) 0x80000001u, 0);
        ci.lzcnt = (r[2] >> 5) & 1;
    }
    return ci;
}

/* Generation is inferred from vendor + family; within AMD family 0x19 the
 * usable-AVX-512 split identifies Zen 4 vs Zen 3. If a hypervisor masks
 * AVX-512 on a Zen 4 we report (and use) what is actually available, so the
 * description always matches the engine choice. */
const char *CpuDescription() {
    static char buf[96] = {0};
    if (buf[0]) return buf;
    CpuInfo ci = ProbeCpu();
    bool avx512 = ci.avx512f && ci.avx512bw && ci.avx512vl;
    const char *isa = avx512 ? "AVX-512"
                    : (ci.avx2 && ci.fma && ci.bmi2) ? "AVX2/FMA" : "SSE2";
    if (ci.isAMD) {
        const char *gen =
            ci.family >  0x1A ? "newer than Zen 5" :
            ci.family == 0x1A ? "Zen 5" :
            ci.family == 0x19 ? (avx512 ? "Zen 4" : "Zen 3") :
            ci.family == 0x17 ? "Zen 1/2" : "pre-Zen";
        snprintf(buf, sizeof buf, "AMD %s (family 0x%X, %s)", gen, ci.family, isa);
    } else if (strcmp(ci.vendor, "GenuineIntel") == 0) {
        snprintf(buf, sizeof buf, "Intel (%s)", isa);
    } else {
        snprintf(buf, sizeof buf, "%s (%s)", ci.vendor[0] ? ci.vendor : "unknown CPU", isa);
    }
    return buf;
}

/* One-time selection. SUPERLAME_ENGINE env var overrides the CPUID probe:
 *   "sse2" | "znver3" | "znver4" | "znver5"  force that engine.
 * Otherwise pick the best the CPU can actually run:
 *   full Zen 4 AVX-512 ISA and AMD family >= 0x1A (Zen 5) -> znver5
 *   full Zen 4 AVX-512 ISA                                -> znver4
 *   full Zen 3 AVX2/FMA/BMI/ADX ISA                       -> znver3
 *   otherwise                                             -> sse2
 * Gating on the full ISA emitted by -march=znver3/znver4 prevents SIGILL on
 * older Intel AVX2 (e.g. Haswell without ADX) or AVX-512 (e.g. Skylake-X
 * without VBMI2/BF16) CPUs. NOTE: znver4/5 are built but UNVERIFIED here. */
static const LameEngine &Choose() {
    CpuInfo ci = ProbeCpu();
    bool zv4ok  = ci.hasZnver4Isa();
    bool zv3ok  = ci.hasZnver3Isa();

    const char *force = getenv("SUPERLAME_ENGINE");
    if (force) {
        /* Honor the override, but never hand back an engine the CPU can't run
         * (that would SIGILL). If the forced engine needs an ISA we lack, warn
         * and fall through to normal auto-selection. */
        const LameEngine *want = nullptr;
        bool runnable = true;
        if      (strcmp(force, "sse2")   == 0) { want = &kSse2; }
        else if (strcmp(force, "znver3") == 0) { want = &kZnver3; runnable = zv3ok; }
        else if (strcmp(force, "znver4") == 0) { want = &kZnver4; runnable = zv4ok; }
        else if (strcmp(force, "znver5") == 0) { want = &kZnver5; runnable = zv4ok && ci.isAMD && ci.family >= 0x1A; }
        if (want && runnable) return *want;
        if (want && !runnable)
            fprintf(stderr, "warning: SUPERLAME_ENGINE=%s needs CPU features this "
                    "machine lacks; using auto-selected engine instead.\n", force);
    }

    if (zv4ok && ci.isAMD && ci.family >= 0x1A) return kZnver5;
    if (zv4ok)                                  return kZnver4;
    if (zv3ok)                                  return kZnver3;
    return kSse2;
}

const LameEngine &SelectLameEngine() {
    static const LameEngine &chosen = Choose();
    return chosen;
}

bool CpuSupportsAvx2Fma() {
    static const bool supported = []() {
        CpuInfo ci = ProbeCpu();
        return ci.avx2 && ci.fma;
    }();
    return supported;
}
