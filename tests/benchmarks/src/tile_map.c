/* Render a 32 by 32 map of 8 by 8 tiles into Vector-06C screen RAM. */
#include "tile_payload.h"

int k_none(void) { return 0; }

int k_tile_map(void) {
    unsigned char plane, x, y, row;
    for (plane = 0; plane < 4; ++plane) {
        unsigned base = 0xe000u - ((unsigned)plane << 13);
        const unsigned char *cell = tile_map;
        for (y = 0; y < 32; ++y) {
            unsigned addr = base + 255 - y * 8;
            for (x = 0; x < 32; ++x) {
                unsigned char flags = *cell++;
                unsigned char mask = flags & 128 ? 255 : 0;
                unsigned char flip = flags & 64 ? 7 : 0;
                const unsigned char *src = tiles + (flags & 63) * 32 + plane * 8;
                for (row = 0; row < 8; ++row)
                    *(volatile unsigned char *)(addr - row) = src[row ^ flip] ^ mask;
                addr += 256;
            }
        }
    }
    return 0;
}

int main(void) { return KERNEL(); }
