/*
 * ps3recomp - pictures in place of the shapes a title draws
 *
 * rsx_tex_replace.h puts a port's picture in a texture's place. What a title draws as bare triangles in one colour -- a
 * button's cross, its disc, a letter of a font's sheet -- has no texture of its own to replace. The backend names such a
 * draw by an id: a hash of its first corners, the same from run to run and wherever the mesh lies. The port's hook sees
 * the draws in order, and may leave one out, take back the ones before it (a button is a shadow, a disc and a sign: known
 * for sure at the last) and have a picture of its own drawn there: one quad through the draw's own vertex and fragment
 * programs and state, so it moves, fades and is scaled as the title's was.
 *
 * Only triangle lists, the kind an interface is made of.
 */
#ifndef PS3RECOMP_RSX_SHAPE_HOOK_H
#define PS3RECOMP_RSX_SHAPE_HOOK_H

#include "ps3emu/ps3types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The corners an id is made from, the first ones of a draw. */
#define RSX_SHAPE_CORNERS 12
/* The most draws a hook can take back at once. */
#define RSX_SHAPE_UNDO 4

typedef struct {
    /* XXH64 (rsx_tex_xxh64), seeded with the number of corners, of x, y, u, v as little-endian floats for each of the
     * first RSX_SHAPE_CORNERS corners: attribute 0's x and y, attribute 8's u and v (0 where the draw has none). */
    u64 id;
    u32 corners;
    /* Its place among what is drawn: two draws with the same batch and records one apart came one after the other. */
    u32 record, batch;
    u32 back;                       /* so many records before it can be taken back; mostly RSX_SHAPE_UNDO or more, fewer
                                     * where the batch has just begun or its records had to be read early */
    const float (*constants)[4];    /* the vertex program's */
} rsx_shape;

typedef struct {
    u32 undo;                       /* so many records before this draw are taken back */
    int draw;                       /* 1: the picture below is drawn; 0: nothing */
    float x0, y0, x1, y1;           /* the quad in the draw's own space: the picture's top left corner and bottom right */
    u32 tex, w, h;                  /* its texture: a guest address, A8R8G8B8 swizzled, w x h (rsx_tex_replace.h may have a
                                     * larger picture for it) */
    u32 nset;                       /* the vertex program's constants to change for it */
    struct { u32 reg; float v[4]; } set[8];
} rsx_shape_picture;

typedef struct {
    /* Which draws to ask about: bit n of word n / 32 for those of n corners, up to 256. Of a draw sent in several batches
     * (more than 256 corners) the first one is asked about, by its own corners, and the rest goes with it. */
    u32 corners[9];
    /* Not 0: the title's draw is left out, and out says what is done instead. On the thread that records the draws. */
    int (*shape)(const rsx_shape* s, rsx_shape_picture* out);
} rsx_shape_hooks;

/* The port's hook, set before the first frame; NULL: none. */
void rsx_d3d12_backend_shape_hooks(const rsx_shape_hooks* hooks);

#ifdef __cplusplus
}
#endif

#endif
