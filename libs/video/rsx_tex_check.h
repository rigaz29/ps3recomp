/*
 * ps3recomp - a DXT texture's levels against each other
 *
 * A level of a mip chain is the one above at half the size, so a block of it has the mean colour of the four blocks it
 * covers there. Where it has not, one of the two holds something else: bytes of another texture, or a level read from
 * the wrong place. This needs no reference to compare with, only the bytes of the chain as the title holds them.
 */
#ifndef RSX_TEX_CHECK_H
#define RSX_TEX_CHECK_H

#include "rsx_texture_layout.h"

typedef struct {
    u32 level;          /* the first level that does not match the one above it, 0 = all match */
    u32 rows, bad;      /* its rows of blocks, and those that do not match */
    u32 first, last;    /* the first and the last of them */
    u32 diff;           /* the mean difference of the whole level, 0..255 */
    u32 compared;       /* levels compared */
} rsx_tex_check;

/* A row of blocks whose mean colours differ by more than this, of 255, is not the picture of the level above. */
#define RSX_TEX_CHECK_ROW 28u
/* Fewer blocks than this in such rows say nothing: a 64x256 texture of God of War: Ascension has one row of four blocks
 * in a small level that its maker did not scale down like the rest. */
#define RSX_TEX_CHECK_LEAST 16u

/* One DXT colour block's sum over its 16 texels, per channel in 0..255: out[0..2] = R, G, B. */
static inline void rsx_tex_check_block(const u8* b, int bc1, u32 out[3])
{
    const u32 c0 = b[0] | (u32)b[1] << 8, c1 = b[2] | (u32)b[3] << 8;
    u32 bits = b[4] | (u32)b[5] << 8 | (u32)b[6] << 16 | (u32)b[7] << 24;
    u32 n[4] = { 0, 0, 0, 0 };
    for (int i = 0; i < 16; i++, bits >>= 2) n[bits & 3u]++;
    const u32 p0[3] = { (c0 >> 11) * 255u / 31u, ((c0 >> 5) & 63u) * 255u / 63u, (c0 & 31u) * 255u / 31u };
    const u32 p1[3] = { (c1 >> 11) * 255u / 31u, ((c1 >> 5) & 63u) * 255u / 63u, (c1 & 31u) * 255u / 31u };
    for (int k = 0; k < 3; k++) {
        out[k] = n[0] * p0[k] + n[1] * p1[k];
        if (!bc1 || c0 > c1) out[k] += (n[2] * (2u * p0[k] + p1[k]) + n[3] * (p0[k] + 2u * p1[k])) / 3u;
        else                 out[k] += n[2] * (p0[k] + p1[k]) / 2u;   /* the fourth is black */
    }
}

/* The levels of a DXT chain at src, lv as rsx_texture_mip_chain() gives it, from level `from` on (the ones above it may
 * not be loaded), each against the one above while it is at least four blocks each way. Returns 1 with a level that does
 * not match in out, 0 with none, -1 for a chain that cannot be compared. */
static inline int rsx_tex_check_chain(const u8* src, const rsx_tex_level* lv, u32 nlev, u32 from, rsx_tex_check* out)
{
    out->level = out->rows = out->bad = out->first = out->last = out->diff = out->compared = 0;
    if (!nlev || !lv[0].tl.compressed) return -1;
    const int bc1 = lv[0].tl.fmt == RSX_TEXFMT_BC1;
    const u32 bsz = bc1 ? 8u : 16u, col = bc1 ? 0u : 8u;
    for (u32 l = from + 1; l < nlev; l++) {
        const u32 bw = lv[l].w / 4u, bh = lv[l].h / 4u, pw = (lv[l - 1].w + 3u) / 4u;
        if (bw < 4u || bh < 4u || lv[l - 1].w != lv[l].w * 2u || lv[l - 1].h != lv[l].h * 2u) break;
        const u8* const a = src + lv[l - 1].offset;
        const u8* const c = src + lv[l].offset;
        u64 all = 0;
        u32 bad = 0, first = 0, last = 0;
        for (u32 y = 0; y < bh; y++) {
            u64 row = 0;
            for (u32 x = 0; x < bw; x++) {
                u32 m[3], s[3] = { 0, 0, 0 };
                rsx_tex_check_block(c + ((u64)y * bw + x) * bsz + col, bc1, m);
                for (u32 q = 0; q < 4u; q++) {
                    u32 t[3];
                    rsx_tex_check_block(a + ((u64)(2u * y + (q >> 1)) * pw + 2u * x + (q & 1u)) * bsz + col, bc1, t);
                    for (int k = 0; k < 3; k++) s[k] += t[k];
                }
                for (int k = 0; k < 3; k++) { const u32 u = s[k] / 4u; row += u > m[k] ? u - m[k] : m[k] - u; }
            }
            all += row;
            if (row > (u64)RSX_TEX_CHECK_ROW * 48u * bw) { if (!bad++) first = y; last = y; }
        }
        out->compared++;
        if (bad * bw >= RSX_TEX_CHECK_LEAST) {
            out->level = l; out->rows = bh; out->bad = bad; out->first = first; out->last = last;
            out->diff = (u32)(all / ((u64)48u * bw * bh));
            return 1;
        }
    }
    return out->compared ? 0 : -1;
}

#endif /* RSX_TEX_CHECK_H */
