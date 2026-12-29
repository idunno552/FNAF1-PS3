#ifndef SCARE_PALETTE_H
#define SCARE_PALETTE_H
#include <stdint.h>
#include <string.h>

/* Kept in sync with indexed.fcg. Both planes have 128-byte aligned sizes. */
enum {
    INDEX_PIXELS = 960 * 432, INDEX_BYTES = INDEX_PIXELS * 2,
    PALETTE_SIZE = 256 * 152, INDEX_FRAME_BYTES = INDEX_BYTES + PALETTE_SIZE * 4,
    INDEX_LOCAL_BYTES = 27 * INDEX_FRAME_BYTES, INDEX_HOST_BYTES = 31 * INDEX_FRAME_BYTES
};
typedef struct {
    uint32_t pairs[INDEX_PIXELS / 2], palette[PALETTE_SIZE];
} IndexedFrame;

/* Open addressing with zero reserved for an unused slot. No quantization.
 * Use staging RAM for random palette reads, never read back from local RSX. */
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("O2")))
#endif
static int pack_scare(IndexedFrame *out, uint16_t *slots, const unsigned char *rgba) {
    unsigned used = 0, even = 0;
    memset(slots, 0, 65536 * sizeof(*slots));
    for (unsigned i = 0; i < INDEX_PIXELS; ++i, rgba += 4) {
        uint32_t color = ((uint32_t)rgba[3] << 24) | ((uint32_t)rgba[0] << 16) |
                         ((uint32_t)rgba[1] << 8) | rgba[2];
        unsigned h = (color * 2654435761u) >> 16;
        while (slots[h] && out->palette[slots[h] - 1] != color)
            h = (h + 1) & 65535u;
        if (!slots[h]) {
            if (used == PALETTE_SIZE) return 0;
            out->palette[used++] = color;
            slots[h] = (uint16_t)used;
        }
        unsigned index = slots[h] - 1;
        if (!(i & 1)) even = index;
        else out->pairs[i / 2] = ((index >> 8) << 24) | ((even & 255) << 16) |
                                 ((even >> 8) << 8) | (index & 255);
    }
    return (int)used;
}
#endif
