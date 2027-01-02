/*
 * ps3recomp - a DXT texture's levels against each other (rsx_tex_check.h)
 *
 *   gcc -std=gnu17 -Wall -Wextra -I include -I libs/video -o /tmp/test_rsx_tex_check \
 *       libs/video/tests/test_rsx_tex_check.c libs/video/rsx_texture_layout.c
 */
#include "rsx_tex_check.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures;

#define CHECK(cond, ...)                                                      \
    do {                                                                      \
        if (cond) {                                                           \
            printf("[PASS] " __VA_ARGS__); printf("\n");                      \
        } else {                                                              \
            printf("[FAIL] " __VA_ARGS__);                                    \
            printf("   (%s:%d)\n", __FILE__, __LINE__);                       \
            g_failures++;                                                     \
        }                                                                     \
    } while (0)

/* A picture of 4x4 flat fields, so that every level has blocks of one colour: field f of the picture `pic`. */
static u16 colour(int pic, u32 f)
{
    u32 v = (f + 1u) * 2654435761u ^ (u32)pic * 40503u * 65537u;
    v ^= v >> 15;
    return (u16)v;
}

static void fill(u8* dst, const rsx_tex_level* lv, u32 nlev, u32 bsz, int pic)
{
    for (u32 l = 0; l < nlev; l++) {
        const u32 bw = (lv[l].w + 3u) / 4u, bh = (lv[l].h + 3u) / 4u;
        for (u32 y = 0; y < bh; y++)
            for (u32 x = 0; x < bw; x++) {
                u8* b = dst + lv[l].offset + (y * bw + x) * bsz;
                const u16 c = colour(pic, (y * 4u / bh) * 4u + x * 4u / bw);
                memset(b, 0xA5, bsz - 8u);          /* DXT5's alpha: not looked at */
                b += bsz - 8u;
                b[0] = b[2] = (u8)c; b[1] = b[3] = (u8)(c >> 8);
                memset(b + 4, 0, 4);
            }
    }
}

static void run(u32 fmt, u32 bsz, const char* name)
{
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    rsx_tex_check c;
    const u32 nlev = rsx_texture_mip_chain(fmt, 256, 256, 9, 0, lv);
    const u32 size = lv[nlev - 1].offset + lv[nlev - 1].tl.face_bytes;
    u8* a = malloc(size);
    u8* other = malloc(size);
    fill(a, lv, nlev, bsz, 1);
    fill(other, lv, nlev, bsz, 2);

    CHECK(rsx_tex_check_chain(a, lv, nlev, 0, &c) == 0 && c.compared >= 3, "%s: a whole chain matches", name);

    /* The small levels another picture's, as after a copy that took the wrong bytes. */
    memcpy(a + lv[2].offset, other + lv[2].offset, size - lv[2].offset);
    CHECK(rsx_tex_check_chain(a, lv, nlev, 0, &c) == 1 && c.level == 2 && c.bad == c.rows && c.rows == 16,
          "%s: levels from 2 on of another picture: level 2, every row", name);
    CHECK(rsx_tex_check_chain(a, lv, nlev, 2, &c) == 0, "%s: from level 2 on they match each other", name);

    /* A band of it in level 1, rows 8 to 11 of 32. */
    fill(a, lv, nlev, bsz, 1);
    const u32 row = lv[1].tl.face_bytes / 32u;
    memcpy(a + lv[1].offset + 8 * row, other + lv[1].offset + 8 * row, 4 * row);
    CHECK(rsx_tex_check_chain(a, lv, nlev, 0, &c) == 1 && c.level == 1 && c.bad == 4 && c.first == 8 && c.last == 11,
          "%s: a band in level 1: its rows", name);

    /* A top level that is not loaded: wrong, and not looked at where the draw does not read it. */
    fill(a, lv, nlev, bsz, 1);
    memset(a, 0, lv[1].offset);
    CHECK(rsx_tex_check_chain(a, lv, nlev, 0, &c) == 1 && c.level == 1, "%s: an empty level 0 is seen", name);
    CHECK(rsx_tex_check_chain(a, lv, nlev, 1, &c) == 0, "%s: and not asked for from level 1 on", name);
    free(a);
    free(other);
}

int main(void)
{
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    rsx_tex_check c;
    run(0x86, 8, "DXT1");
    run(0x88, 16, "DXT5");
    const u32 n = rsx_texture_mip_chain(0x85, 64, 64, 7, 0, lv);
    static u8 px[64 * 64 * 8];
    CHECK(rsx_tex_check_chain(px, lv, n, 0, &c) == -1, "A8R8G8B8 is not compared");
    CHECK(rsx_tex_check_chain(px, lv, 0, 0, &c) == -1, "no chain is not compared");
    printf(g_failures ? "%d failed\n" : "all passed\n", g_failures);
    return g_failures != 0;
}
