/* Single translation unit that compiles the dr_flac implementation.
 * Everywhere else includes ../dr_flac/dr_flac.h as a plain header (decls only).
 * dr_flac auto-selects SSE2/etc. at runtime, so this one object is portable. */
#define DR_FLAC_IMPLEMENTATION
#include "../dr_flac/dr_flac.h"

/* For native FLAC opened from memory, subtract the unread cache from the
 * physical cursor. At a frame boundary the bit reader is byte aligned. */
size_t superlame_flac_byte_position(const drflac *p)
{
    const drflac_bs *bs = &p->bs;
    return p->memoryStream.currentReadPos - bs->unalignedByteCount
        - DRFLAC_CACHE_L2_LINES_REMAINING(bs) * sizeof(bs->cache)
        - DRFLAC_CACHE_L1_BITS_REMAINING(bs) / 8;
}

/* Sync code, two bytes of codes, sample number, block size, rate and CRC. */
#define FLAC_MAX_HEADER_BYTES 16

/* Decode the next frame, stopping before sample conversion so the caller can
 * check its header. Returns 0 when there is no further frame to decode.
 *
 * dr_flac's own reader resumes at the next good frame after a bad one, or
 * reports a frame it cannot handle as the end of the stream. Set *damaged
 * whenever frames may have been passed over, so the caller can tell. */
int superlame_flac_next_frame(drflac *p, size_t *maxBytes, int *damaged)
{
    size_t start = superlame_flac_byte_position(p);
    size_t body, end;
    if (!drflac__read_next_flac_frame_header(&p->bs, p->bitsPerSample, &p->currentFLACFrame.header)) {
        /* At a true end the search for a header has used up the file. */
        if (superlame_flac_byte_position(p) + FLAC_MAX_HEADER_BYTES < p->memoryStream.dataSize) *damaged = 1;
        return 0;
    }
    body = superlame_flac_byte_position(p);
    if (body - start > FLAC_MAX_HEADER_BYTES) *damaged = 1;   /* searched past other bytes */
    if (drflac__decode_flac_frame(p) != DRFLAC_SUCCESS) {
        *damaged = 1;
        return 0;
    }
    end = superlame_flac_byte_position(p);
    if (body - start <= FLAC_MAX_HEADER_BYTES && end - start > *maxBytes) *maxBytes = end - start;
    return 1;
}
