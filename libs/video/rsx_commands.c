/*
 * ps3recomp - RSX Command Buffer Processor
 *
 * Parses NV47xx GPU methods from the command buffer and updates RSX state.
 * Dispatches to the registered graphics backend for actual rendering.
 *
 * Command buffer format (NV47xx FIFO):
 *   Each command is a 32-bit header followed by N data words.
 *   Header format: [31:29] type | [28:18] count | [17:13] subchannel | [12:2] method | [1:0] flags
 *
 *   Type 0 (increasing): method, method+4, method+8, ... for each data word
 *   Type 2 (non-increasing): same method repeated for each data word
 *   Type 1 (jump): jump to address in data
 *   Type 3 (call/return): call/return from subroutine
 */

#include "rsx_commands.h"
#include "rsx_vertex_fetch.h"   /* rsx_inline_src, g_rsx_inline */
#include "ps3emu/milestone.h"   /* ps3_ms -- boot milestone log */
#include <stdio.h>
#include <stdlib.h>   /* getenv -- an implicit decl returns int, truncating the pointer */
#include <string.h>
#include "../../runtime/memory/vm.h"    /* VM_HLE_INJECT_BASE */
#include "ps3emu/log_first.h"

/* ---------------------------------------------------------------------------
 * Global backend
 * -----------------------------------------------------------------------*/

static rsx_backend* s_backend = NULL;
/* NV4097_INLINE_ARRAY: the words of the current BEGIN/END, in the PS3's byte
 * order. A full-screen pass sends a handful of vertices this way. */
#define RSX_INLINE_MAX (256u * 1024u)
static u8  s_inline_buf[RSX_INLINE_MAX];
static u32 s_inline_words;   /* INLINE_ARRAY words since the last BEGIN_END */

/* Bytes one component of a vertex array type takes (SET_VERTEX_DATA_ARRAY_FORMAT
 * [3:0]); CMP packs a whole vector in one word. */
static u32 rsx_inline_attr_bytes(const rsx_vertex_attrib* a)
{
    switch (a->type) {
    case 1: case 3: case 5: return 2u * a->size;   /* S1, SF, S32K */
    case 2:                 return 4u * a->size;   /* F */
    case 6:                 return 4u;             /* CMP */
    default:                return a->size;        /* UB, UB256 */
    }
}

/* Draw the batch: the enabled attributes are interleaved in index order, and
 * the arrays' common stride (when the title sets one) is the vertex size. */
static void rsx_inline_draw(rsx_state* state)
{
    rsx_inline_src src;
    memset(&src, 0, sizeof src);
    u32 size = 0, stride = 0;
    for (u32 a = 0; a < RSX_MAX_VERTEX_ATTRIBS && a < 16; a++) {
        const rsx_vertex_attrib* at = &state->vertex_attribs[a];
        if (!at->enabled) continue;
        src.off[a] = size;
        size += rsx_inline_attr_bytes(at);
        if (at->stride > stride) stride = at->stride;
    }
    if (stride < size) stride = size;
    const u32 bytes = s_inline_words * 4u;
    if (!stride || bytes < stride) return;
    src.base = s_inline_buf;
    src.stride = stride;
    src.count = bytes / stride;
    if (s_backend && s_backend->draw_arrays) {
        g_rsx_inline = &src;
        s_backend->draw_arrays(s_backend->userdata, state->primitive_type, 0, src.count);
        g_rsx_inline = NULL;
    }
}

/* Last NV406E_SET_REFERENCE value seen in the FIFO. The title writes a
 * reference then spins on the GCM control register's `ref` field until the RSX
 * reports it as reached; cellGcmSys mirrors this into the guest control
 * register after each drain so those waits (cellGcmFinish / wait-label) unblock. */
u32 g_rsx_last_reference = 0;

void rsx_set_backend(rsx_backend* backend)
{
    s_backend = backend;
}

rsx_backend* rsx_get_backend(void)
{
    return s_backend;
}

/* ---------------------------------------------------------------------------
 * State initialization
 * -----------------------------------------------------------------------*/

static u32 s_vc_gen;

void rsx_state_init(rsx_state* state)
{
    memset(state, 0, sizeof(rsx_state));
    state->vertex_constants_gen = ++s_vc_gen;
    /* RSX reset value for the constant vertex attributes is (0,0,0,1); a zeroed
     * struct would leave w at 0. */
    for (int _i = 0; _i < RSX_MAX_VERTEX_ATTRIBS; _i++)
        state->vertex_data4f[_i][3] = 1.0f;

    /* Default viewport */
    state->viewport_w = 1280;
    state->viewport_h = 720;
    state->clip_min = 0.0f;
    state->clip_max = 1.0f;

    /* Default scissor */
    state->scissor_w = 4096;
    state->scissor_h = 4096;

    /* Default depth */
    state->depth_func = 1; /* LESS */
    state->depth_mask = 1;
    state->depth_bounds_max = 0x3F800000u; /* 1.0 */
    /* As the system leaves it: what falls outside the depth range is clipped. A title may never
     * write the register (God of War Collection); from 0, a clamp, whatever the camera passed
     * through covered the screen. */
    state->zmin_max_control = 1;

    /* Default cull */
    state->cull_face = 0x0405;  /* BACK */
    state->front_face = 0x0901; /* CCW, as libgcm leaves it: a title may never set it (God of War Origins Collection) */

    /* Colour target A, as libgcm sets up. With 0 (NONE) a title that never
     * writes the register would look like it draws depth only. */
    state->color_target = 1;

    /* Default color mask: all channels writable (A|R|G|B) */
    state->color_mask = 0x01010101;

    /* Default stencil: sensible initial values */
    state->stencil_func = 0x0207; /* ALWAYS */
    state->stencil_ref = 0;
    state->stencil_mask = 0xFF;
    state->stencil_op_fail = 0x1E00;  /* KEEP */
    state->stencil_op_zfail = 0x1E00; /* KEEP */
    state->stencil_op_zpass = 0x1E00; /* KEEP */
    state->stencil_write_mask = 0xFF;
    state->back_stencil_func = 0x0207;
    state->back_stencil_mask = 0xFF;
    state->back_stencil_write_mask = 0xFF;
    state->back_stencil_op_fail = 0x1E00;
    state->back_stencil_op_zfail = 0x1E00;
    state->back_stencil_op_zpass = 0x1E00;

    /* Default alpha test */
    state->alpha_func = 0x0207; /* ALWAYS */
    state->alpha_ref = 0;

    /* Default shader control: 32-bit colour exports (r0..) -- matches every
     * title that never programs the register. */
    state->shader_control = CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS;

    /* Mark everything dirty */
    state->surface_dirty = 1;
    state->viewport_dirty = 1;
    state->blend_dirty = 1;
    state->depth_dirty = 1;
    state->stencil_dirty = 1;
    state->texture_dirty = 1;
    state->vertex_dirty = 1;
    state->color_mask_dirty = 1;
    state->alpha_dirty = 1;
    state->shader_dirty = 1;
}

/* ---------------------------------------------------------------------------
 * Method processing
 * -----------------------------------------------------------------------*/

/* Colour targets A and B's context DMA handles (SET_CONTEXT_DMA_COLOR_A/B):
 * rsx_state keys surfaces by offset, and the D3D12 backend writes a surface in
 * main memory back to it (rsx_d3d12_backend.c, "Colour surfaces in main
 * memory"). */
u32 rsx_color_dma[2];

static int process_surface_method(rsx_state* state, u32 method, u32 data)
{
    switch (method) {
    case NV4097_SET_SURFACE_FORMAT:
        state->surface_format = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_CLIP_HORIZONTAL:
        state->surface_clip_x = data & 0xFFFF;
        state->surface_clip_w = (data >> 16) & 0xFFFF;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_CLIP_VERTICAL:
        state->surface_clip_y = data & 0xFFFF;
        state->surface_clip_h = (data >> 16) & 0xFFFF;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_COLOR_AOFFSET:
        state->surface_color_offset[0] = data;
        { static int _s = -1; if (_s < 0) _s = getenv("SURFDBG") ? 1 : 0;
          static unsigned _seen[32]; static int _n = 0;
          if (_s) { int f = 0; for (int k = 0; k < _n; k++) if (_seen[k] == data) f = 1;
              if (!f && _n < 32) { _seen[_n++] = data;
                  fprintf(stderr, "[SURF] color offset -> 0x%08X%c", data, 10); } } }
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_COLOR_BOFFSET:
        state->surface_color_offset[1] = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_COLOR_COFFSET:
        state->surface_color_offset[2] = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_COLOR_DOFFSET:
        state->surface_color_offset[3] = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_ZETA_OFFSET:
        state->surface_zeta_offset = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_COLOR_TARGET:
        { static int _ct=0; if (PS3_LOG_FIRST(_ct, 24) && getenv("RTT_DUMP"))
            fprintf(stderr, "[RSXCT] color_target=0x%X offA=0x%X offB=0x%X offC=0x%X offD=0x%X%s",
                    data, state->surface_color_offset[0], state->surface_color_offset[1],
                    state->surface_color_offset[2], state->surface_color_offset[3], "\n"); }
        state->color_target = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_PITCH_A:
        state->surface_color_pitch[0] = data;
        return 0;
    case NV4097_SET_SURFACE_PITCH_B:
        state->surface_color_pitch[1] = data;
        return 0;
    case NV4097_SET_SURFACE_PITCH_C:
        state->surface_color_pitch[2] = data;
        return 0;
    case NV4097_SET_SURFACE_PITCH_D:
        state->surface_color_pitch[3] = data;
        return 0;
    case NV4097_SET_SURFACE_PITCH_Z:
        state->surface_zeta_pitch = data;
        return 0;
    default:
        return -1;
    }
}

/* ---------------------------------------------------------------------------
 * Texture method processing
 *
 * Texture registers are laid out in 16 units, each spanning 0x20 bytes:
 *   Unit 0: 0x1A00..0x1A1C
 *   Unit 1: 0x1A20..0x1A3C
 *   ...
 *   Unit N: 0x1A00 + N*0x20 .. 0x1A1C + N*0x20
 * -----------------------------------------------------------------------*/

static int process_texture_method(rsx_state* state, u32 method, u32 data)
{
    /* Compute texture unit index and register offset within the unit */
    u32 base = method - NV4097_SET_TEXTURE_OFFSET; /* 0x1A00 */
    u32 unit = base / 0x20;
    u32 reg  = base % 0x20;

    if (unit >= RSX_MAX_TEXTURES)
        return -1;

    rsx_texture_state* tex = &state->textures[unit];

    switch (reg) {
    case 0x00: /* TEXTURE_OFFSET */
        tex->offset = data & 0x7FFFFFFFu;   /* 31-bit offset; bit 31 is not an address bit */
        break;
    case 0x04: /* TEXTURE_FORMAT */
        tex->format = data;
        break;
    case 0x08: /* TEXTURE_ADDRESS (wrap S/T/R) */
        tex->address = data;
        break;
    case 0x0C: /* TEXTURE_CONTROL0 (enable, min/max LOD, max aniso) */
        tex->control0 = data;
        break;
    case 0x10: /* TEXTURE_CONTROL1 (remap) */
        tex->control1 = data;
        break;
    case 0x14: /* TEXTURE_FILTER (bias, min/mag filter) */
        tex->filter = data;
        break;
    case 0x18: /* TEXTURE_IMAGE_RECT (width << 16 | height) */
        tex->image_rect = data;
        break;
    case 0x1C: /* TEXTURE_BORDER_COLOR */
        tex->border_color = data;
        break;
    default:
        return -1;
    }

    tex->dirty = 1;
    state->texture_dirty = 1;
    return 0;
}

/* Vertex texture unit block: 0x0900 + unit*0x20, eight words. Same order as a
 * fragment unit's except at +0x10, which is CONTROL3 (the row pitch) rather
 * than CONTROL1 (the component crossbar) -- a vertex unit has no crossbar. */
static int process_vertex_texture_method(rsx_state* state, u32 method, u32 data)
{
    u32 base = method - NV4097_SET_VERTEX_TEXTURE_OFFSET;
    u32 unit = base / 0x20;
    u32 reg  = base % 0x20;

    if (unit >= RSX_MAX_VERTEX_TEXTURES)
        return -1;

    rsx_texture_state* tex = &state->vertex_textures[unit];

    switch (reg) {
    case 0x00: tex->offset       = data & 0x7FFFFFFFu; break;   /* 31-bit offset */
    case 0x04: tex->format       = data; break;
    case 0x08: tex->address      = data; break;
    case 0x0C: tex->control0     = data; break;
    case 0x10: tex->control3     = data; break;   /* CONTROL1's slot */
    case 0x14: tex->filter       = data; break;
    case 0x18: tex->image_rect   = data; break;
    case 0x1C: tex->border_color = data; break;
    default:
        return -1;
    }

    tex->dirty = 1;
    state->texture_dirty = 1;
    return 0;
}

/* SET_TEXTURE_CONTROL3: 0x1840 + unit*4, one word per unit rather than a slot
 * in the 0x20-byte unit block. */
static int process_texture_control3(rsx_state* state, u32 method, u32 data)
{
    u32 unit = (method - NV4097_SET_TEXTURE_CONTROL3) / 4;
    if (unit >= RSX_MAX_TEXTURES)
        return -1;
    state->textures[unit].control3 = data;
    state->textures[unit].dirty = 1;
    state->texture_dirty = 1;
    return 0;
}

/* ---------------------------------------------------------------------------
 * Vertex attribute method processing
 *
 * FORMAT registers: 0x1740 + attrib*4  (16 attributes)
 * OFFSET registers: 0x1680 + attrib*4  (16 attributes)
 * -----------------------------------------------------------------------*/

static int process_vertex_attrib_method(rsx_state* state, u32 method, u32 data)
{
    if (method >= NV4097_SET_VERTEX_DATA_ARRAY_FORMAT &&
        method < NV4097_SET_VERTEX_DATA_ARRAY_FORMAT + RSX_MAX_VERTEX_ATTRIBS * 4) {
        u32 index = (method - NV4097_SET_VERTEX_DATA_ARRAY_FORMAT) / 4;
        rsx_vertex_attrib* attr = &state->vertex_attribs[index];

        /*
         * Format register layout:
         *   [3:0]   type   (float, half, ubyte, short, etc.)
         *   [7:4]   size   (number of components: 1-4)
         *   [15:8]  stride (bytes between consecutive elements)
         *   [16]    enable
         */
        attr->type      = data & 0xF;
        attr->size      = (data >> 4) & 0xF;
        attr->stride    = (data >> 8) & 0xFF;
        attr->frequency = (data >> 16) & 0xFFFF;   /* instancing divisor */
        /* SIZE (the component count) is what enables the attribute: NV4097 uses
         * size == 0 to mean "this array is off". Keying off `type` instead marked
         * every unused slot enabled-with-zero-components, because PSGL writes a
         * bare type (e.g. 0x00000002 = float32, size 0, stride 0) into the slots
         * it is NOT using -- so the input layout was built from 16 attributes of
         * which most were degenerate, and the draws rasterized nothing. */
        attr->enabled   = (attr->size != 0);
        attr->format    = data;
        state->vertex_dirty = 1;
        return 0;
    }

    if (method >= NV4097_SET_VERTEX_DATA_ARRAY_OFFSET &&
        method < NV4097_SET_VERTEX_DATA_ARRAY_OFFSET + RSX_MAX_VERTEX_ATTRIBS * 4) {
        u32 index = (method - NV4097_SET_VERTEX_DATA_ARRAY_OFFSET) / 4;
        state->vertex_attribs[index].offset = data;
        state->vertex_dirty = 1;
        return 0;
    }

    return -1;
}

/* ---------------------------------------------------------------------------
 * Main method dispatch
 * -----------------------------------------------------------------------*/

/* NV4097_SET_TRANSFORM_PROGRAM[i]: one microcode word at the write cursor. */
static inline void rsx_vp_ucode_word(rsx_state* state, u32 data)
{
    u32 w = state->vp_ucode_write;
    if (w + 4 <= sizeof(state->vp_ucode)) {
        /* data is host-endian already; store as little-endian bytes. */
        /* Titles upload a draw's program before every draw, mostly the
         * one already there. Only a changed word changes the program
         * (vp_dirty lets the backend skip looking it up again). */
        const u8 b[4] = { (u8)data, (u8)(data >> 8), (u8)(data >> 16), (u8)(data >> 24) };
        if (memcmp(&state->vp_ucode[w], b, 4) != 0) {
            memcpy(&state->vp_ucode[w], b, 4);
            state->vp_dirty = 1;
        }
        state->vp_ucode_write = w + 4;
        if (w + 4 > state->vp_ucode_bytes) { state->vp_ucode_bytes = w + 4; state->vp_dirty = 1; }
    }
}

/* NV4097_SET_TRANSFORM_CONSTANT[reg_offset]: one lane of a vertex constant. */
static inline void rsx_vp_const_word(rsx_state* state, u32 reg_offset, u32 data)
{
    u32 slot = state->transform_constant_load + (reg_offset >> 2);
    u32 lane = reg_offset & 3;
    if (slot < RSX_MAX_VERTEX_CONSTANTS) {
        float f;
        memcpy(&f, &data, 4);
        { static int _en=-1; if(_en<0){const char*e=getenv("TCONST_DBG");_en=e?1:0;}
          static int _n=0;
          static int _max=-1; if(_max<0){const char*m=getenv("TCONST_MAX");_max=m?atoi(m):64;}
          int _hit = _en && (getenv("TCONST_ALL") ? (_n<_max) : (slot>=12 && slot<=30 && _n<400));
          if(_hit){ _n++; fprintf(stderr,"[TCONST] load=%u slot=%u lane=%u = %.4f\n", state->transform_constant_load, slot, lane, f); } }
        { u32 old; memcpy(&old, &state->vertex_constants[slot][lane], 4);
          if (old != data) { state->vertex_constants[slot][lane] = f; state->vertex_constants_gen = ++s_vc_gen; } }
        { static int _sq=0, _e=-1; if (_e < 0) _e = getenv("SEQ_DBG") ? 1 : 0; if (_e && slot==256 && lane==0 && PS3_LOG_FIRST(_sq, 500))
            fprintf(stderr, "[SEQ] upload c256.x=%.4f (load=%u)\n", f, state->transform_constant_load); }
        if (!state->vertex_constants_dirty) {
            state->vertex_constants_lo = slot;
            state->vertex_constants_hi = slot;
            state->vertex_constants_dirty = 1;
        } else {
            if (slot < state->vertex_constants_lo) state->vertex_constants_lo = slot;
            if (slot > state->vertex_constants_hi) state->vertex_constants_hi = slot;
        }
    }
}

/* An incrementing run of `count` data words from guest memory (big-endian,
 * `src` at the first) for methods `method`, `method` + 4, ... Vertex-program
 * microcode and constants are most of a frame's words, and every one of them
 * was a call through the FIFO walker and another into rsx_process_method:
 * God of War HD re-uploads each draw's program and constants, about five
 * million microcode words a second. Runs that stay inside the microcode or
 * the constant window (a constant run may open with the load slot) are
 * handled here in one call. Returns 0, having done nothing, for any other run
 * and while RSX_TRACE is on. */
/* A draw's DRAW_INDEX_ARRAY words, 256 indexes each, wait here while they follow one another in the
 * index array (God of War: Ascension's EDGE draws: four words a draw, 130,000 a second), and go to
 * the backend as one draw at the next other method, the END at the latest. Triangles only: a
 * backend's other primitives take their batches as they come. RSX_DRAW_RUN=0: word by word. */
#define RSX_DRAW_RUN_MAX 65536u
static void rsx_draw_run_flush(rsx_state* state)
{
    const u32 first = state->draw_run_first, count = state->draw_run_count;
    state->draw_run_count = 0;
    if (s_backend && s_backend->draw_indexed)
        s_backend->draw_indexed(s_backend->userdata, state->primitive_type, first, count);
}

int rsx_process_vp_run(rsx_state* state, u32 method, const u8* src, u32 count)
{
    static int tr = -1;
    if (tr < 0) tr = getenv("RSX_TRACE") ? 1 : 0;
    if (tr || !count) return 0;
    if (state->draw_run_count) rsx_draw_run_flush(state);
    const u32 end = method + count * 4;
    if (method >= NV4097_SET_TRANSFORM_PROGRAM && end <= NV4097_SET_TRANSFORM_PROGRAM + 32 * 4) {
        for (u32 i = 0; i < count; i++) {
            u32 v; memcpy(&v, src + i * 4, 4);
            rsx_vp_ucode_word(state, __builtin_bswap32(v));
        }
        return 1;
    }
    if (method >= NV4097_SET_TRANSFORM_CONSTANT_LOAD &&
        end <= NV4097_SET_TRANSFORM_CONSTANT + NV4097_SET_TRANSFORM_CONSTANT_DWORDS * 4) {
        u32 i = 0;
        if (method == NV4097_SET_TRANSFORM_CONSTANT_LOAD) {
            u32 v; memcpy(&v, src, 4);
            rsx_process_method(state, method, __builtin_bswap32(v));   /* the load slot */
            i = 1;
        } else if (method < NV4097_SET_TRANSFORM_CONSTANT) {
            return 0;
        }
        for (; i < count; i++) {
            u32 v; memcpy(&v, src + i * 4, 4);
            rsx_vp_const_word(state, (method + i * 4 - NV4097_SET_TRANSFORM_CONSTANT) / 4, __builtin_bswap32(v));
        }
        return 1;
    }
    return 0;
}

int rsx_process_method(rsx_state* state, u32 method, u32 data)
{
    if (state->draw_run_count && method != NV4097_DRAW_INDEX_ARRAY) rsx_draw_run_flush(state);
    /* RSX_TRACE=<N>: trace the first N methods (bare "1" keeps the old 250).
     * The fixed 250 was spent entirely on boot-time setup, so the methods around
     * the first real draw -- exactly the ones worth seeing -- were never traced. */
    { static int _rt=-1; if(_rt<0){ const char* e=getenv("RSX_TRACE");
        _rt = e ? (atoi(e) > 1 ? atoi(e) : 250) : 0; }
      if(_rt){ static int _m=0; if(PS3_LOG_FIRST(_m, _rt)) fprintf(stderr,"[rsxm] method=0x%04X data=0x%08X\n", method, data); } }
    /* Vertex-program constants and microcode are most of a frame's method
     * stream (God of War HD: about 140k constant vec4s and 70k microcode
     * headers a second), and their handlers sat behind every check below.
     * None of those checks matches these methods, so they go first. */
    if (method == NV4097_SET_TRANSFORM_PROGRAM_LOAD) {
        /* Vertex program load slot — instruction index (each = 16 bytes).
         * Following NV4097_SET_TRANSFORM_PROGRAM words fill from here. */
        state->transform_program_load = data;
        state->vp_ucode_write = data * 16;
        state->shader_dirty = 1;
        return 0;
    }
    /* NV4097_SET_TRANSFORM_PROGRAM[0..31] — a run of 32-bit vertex-program
     * microcode words appended at the current write cursor. Capture them so the
     * backend can decompile the real VP (4 words = one NV40 instruction). */
    if (method >= NV4097_SET_TRANSFORM_PROGRAM &&
        method <  NV4097_SET_TRANSFORM_PROGRAM + 32 * 4) {
        rsx_vp_ucode_word(state, data);
        return 0;
    }
    if (method == NV4097_SET_TRANSFORM_CONSTANT_LOAD) {
        { static int _n=0, _e=-1; if (_e < 0) _e = getenv("LOAD_DBG") ? 1 : 0; if (_e && PS3_LOG_FIRST(_n, 200))
            fprintf(stderr, "[LOAD] transform_constant_load = %u\n", data); }
        state->transform_constant_load = data;
        return 0;
    }
    /* NV4097_SET_TRANSFORM_CONSTANT[0..31] — up to 32 dwords (8 vec4s) per
     * command, 0x1F00..0x1F7C. Each register slot writes to a lane of one
     * vertex constant vec4: vec_index = LOAD + (reg_offset/4), lane = reg_offset%4.
     * The data arrives as a host-endian u32; reinterpret the bits as float
     * because the game's intent is "these 32 bits are a float". The hardware
     * does NOT auto-advance LOAD between commands — games re-issue
     * SET_TRANSFORM_CONSTANT_LOAD before each block. */
    if (method >= NV4097_SET_TRANSFORM_CONSTANT &&
        method <  NV4097_SET_TRANSFORM_CONSTANT + NV4097_SET_TRANSFORM_CONSTANT_DWORDS * 4) {
        rsx_vp_const_word(state, (method - NV4097_SET_TRANSFORM_CONSTANT) / 4, data);
        return 0;
    }
    /* Back-end write label / semaphore (cellGcmSetWriteBackEndLabel): the RSX
     * writes a value to a report/label the CPU polls for CPU<->RSX sync (double
     * buffering). Real hardware DOES this; without it the game's frame-fence
     * loop (func_0006E6E0 polling label 0x41 @ 0x03000410) spins forever and
     * never reaches render. NV4097_SET_SEMAPHORE_OFFSET(0x1D6C)=offset (index*0x10
     * into the GCM label window @0x03000000); NV4097_BACK_END_WRITE_SEMAPHORE_
     * RELEASE(0x1D70)=value. Also NV406E semaphore release (0x0010 offset/0x0014
     * value) for the sub-channel path. */
    /* NV4097_SET_FREQUENCY_DIVIDER_OPERATION: per-attribute modulo/divide mask
     * for the frequency divisor (instancing). Captured for read_vp_vertex. */
    if (method == 0x00001FC0) { state->frequency_divider_op = data; return 0; }

    /* The most frequent methods outside the vertex-program runs above go
     * straight to their handlers, which sit at the end of the chain below,
     * past ~150 tests none of which matches them (God of War: Ascension's
     * first level, GCM_METHOD_HIST, a second: NO_OPERATION ~500k,
     * DRAW_INDEX_ARRAY ~127k, SET_BEGIN_END ~88k, INLINE_ARRAY ~80k,
     * INVALIDATE_VERTEX_CACHE_FILE ~70k, each scissor word ~33k). Nothing
     * below handles 0x0100 or 0x1714; they end at the -1 at the bottom. Nor
     * the others here that no test below takes, the most frequent at the gate
     * with shadows on (RSX_CENSUS, 10 s): 0x0B00-0x0B64 ~2.1M, 0x1D00-0x1D3C
     * ~0.7M, the reports 0x1800 and 0x17C8 ~0.47M (the walker takes them after
     * the -1), 0x0300, 0x0374, 0x147C, 0x1EF8 ~0.5M. Not 0x018C or 0x0194:
     * the chain sets the colour DMAs from them and goes on to the -1.
     * RSX_METHOD_FAST=0 walks the chain for them as before. */
    { static int fast = -1;
      if (fast < 0) { const char* e = getenv("RSX_METHOD_FAST"); fast = e ? atoi(e) : 1; }
      if (fast) switch (method) {
      case 0x0100u: case 0x1714u:
      case 0x0B00u ... 0x0B64u: case 0x1D00u ... 0x1D3Cu:
      case 0x1800u: case 0x17C8u: case 0x17CCu:
      case 0x0300u: case 0x0374u: case 0x147Cu: case 0x1EF8u:
                                             return -1;
      case NV4097_SET_BEGIN_END:             goto m_begin_end;
      case 0x1818u:                          goto m_inline_array;
      case NV4097_DRAW_INDEX_ARRAY:          goto m_draw_index_array;
      case NV4097_SET_SCISSOR_HORIZONTAL:
      case NV4097_SET_SCISSOR_VERTICAL:      goto m_scissor;
      default: break;
      } }

    /* NV4097_SET_CONTEXT_DMA_SEMAPHORE (0x01A4) picks where the semaphore
     * offset points. CELL_GCM_CONTEXT_DMA_MEMORY_HOST_BUFFER (0xFEED0001) is
     * main memory by IO offset: Edge-style SPU geometry jobs release ring
     * segments that way, and their producer polls that very word -- written
     * into the label window instead, the read index never moved and every
     * job spun until the DMA repeat limiter killed it. */
    /* NV4097_SET_CONTEXT_DMA_NOTIFIES (0x0180) / NV4097_NOTIFY (0x0104): write
     * {timestamp, 0} to notify slot (ctx & 7) ^ 7 in IO page 0xF1, for the
     * CELL_GCM_CONTEXT_DMA_NOTIFY_MAIN_n objects (cellGcmGetNotifyDataAddress). */
    { static u32 s_notify_ctx = 0;
      if (method == 0x0180) s_notify_ctx = data;
      if (method == 0x0104) {
          if ((s_notify_ctx & ~7u) == (0x6660420Fu & ~7u)) {
              extern void vm_write32(uint32_t a, uint32_t v);
              extern u32 gcm_io_offset_to_ea(u32 io);
              extern unsigned long long ps3_ms_now(void);
              u32 ea = gcm_io_offset_to_ea(0x0F100000u + ((s_notify_ctx & 7u) ^ 7u) * 0x40u);
              { static int n = 0; if (n++ < 4)   /* TEMP */
                  fprintf(stderr, "[RSX] NOTIFY slot %u -> ea 0x%08X\n", (s_notify_ctx & 7u) ^ 7u, ea); }
              if (ea) {
                  unsigned long long ts = ps3_ms_now() * 1000000ull;
                  vm_write32(ea, (u32)(ts >> 32)); vm_write32(ea + 4, (u32)ts);
                  vm_write32(ea + 8, 0); vm_write32(ea + 12, 0);
              }
          }
          return 0;
      } }
    { static u32 s_sem_off = 0, s_sem_ctx = 0;
      if (method == 0x01A4) {
          if (data != s_sem_ctx) { static int _l = 0; if (_l++ < 8)
              fprintf(stderr, "[RSX] semaphore context dma = 0x%08X\n", data); }
          s_sem_ctx = data;
      }
      if (method == 0x1D6C) { s_sem_off = data; return 0; }
      if ((method == 0x1D70 || method == 0x1D74) && s_sem_ctx == 0xFEED0001u) {
        extern void vm_write32(uint32_t a, uint32_t v);
        extern u32 gcm_io_offset_to_ea(u32 io);
        u32 ea = gcm_io_offset_to_ea(s_sem_off);
        u32 val = method == 0x1D74 ? data
                : (data & 0xff00ff00u) | ((data >> 16) & 0xffu) | ((data & 0xffu) << 16);
        if (ea) vm_write32(ea, val);
        return 0;
      }
      if (method == 0x1D70) {
        extern void vm_write32(uint32_t a, uint32_t v);
        /* The RSX back-end semaphore write swaps bytes 0<->2 of the value (hw
         * quirk); libgcm's cellGcmSetWriteBackEndLabel PRE-swaps to compensate
         * (SDK gcm_implementation_sub.h: "// swap byte 0 and 2"). Writing the
         * FIFO value verbatim left the label byte-swapped, so gcmutil's
         * cellGcmUtilFinish poll (label 255 == sLabelVal, starts at 1) compared
         * 0x00010000 != 1 and spun forever (gcm/cube sample hang after init).
         * Apply the same swap the hardware does so the pre-swap cancels out. */
        u32 val = (data & 0xff00ff00u) | ((data >> 16) & 0xffu) | ((data & 0xffu) << 16);
        vm_write32(VM_HLE_INJECT_BASE + (s_sem_off & 0x00FFFFFFu), val);
        { static u32 seen[64]; static int ns = 0; int k = 0;   /* TEMP: distinct release offsets */
          for (; k < ns; k++) if (seen[k] == s_sem_off) break;
          if (k == ns && ns < 64) { seen[ns++] = s_sem_off;
              fprintf(stderr, "[RSX] first back-end release @off 0x%X val 0x%08X\n", s_sem_off, val); } }
        { static int _l=0; if(PS3_LOG_FIRST(_l, 8)) fprintf(stderr,"[RSX] label write @0x%08X = 0x%08X (sync fence, raw 0x%08X)\n", VM_HLE_INJECT_BASE+(s_sem_off&0xFFFFFF), val, data); }
        return 0;
      }
      if (method == 0x1D74) {
        extern void vm_write32(uint32_t a, uint32_t v);
        vm_write32(VM_HLE_INJECT_BASE + (s_sem_off & 0x00FFFFFFu), data);
        return 0;
      } }
    if (method == NV4097_SET_CONTEXT_DMA_COLOR_A) rsx_color_dma[0] = data;
    if (method == NV4097_SET_CONTEXT_DMA_COLOR_B) rsx_color_dma[1] = data;
    if ((method >= 0x200 && method <= 0x23C) ||
        (method >= 0x280 && method <= 0x28C))
        return process_surface_method(state, method, data);

    /* Texture methods: 0x1A00..0x1A00 + 16*0x20 - 1 */
    if (method >= 0x1A00 && method < 0x1A00 + RSX_MAX_TEXTURES * 0x20)
        return process_texture_method(state, method, data);

    /* Texture CONTROL3: 0x1840..0x187C */
    if (method >= NV4097_SET_TEXTURE_CONTROL3 &&
        method < NV4097_SET_TEXTURE_CONTROL3 + RSX_MAX_TEXTURES * 4)
        return process_texture_control3(state, method, data);

    /* Vertex texture units: 0x0900..0x097C */
    if (method >= NV4097_SET_VERTEX_TEXTURE_OFFSET &&
        method < NV4097_SET_VERTEX_TEXTURE_OFFSET + RSX_MAX_VERTEX_TEXTURES * 0x20)
        return process_vertex_texture_method(state, method, data);

    /* Vertex attribute FORMAT: 0x1740..0x177C */
    if (method >= 0x1740 && method < 0x1740 + RSX_MAX_VERTEX_ATTRIBS * 4)
        return process_vertex_attrib_method(state, method, data);

    /* Vertex attribute OFFSET: 0x1680..0x16BC */
    if (method >= 0x1680 && method < 0x1680 + RSX_MAX_VERTEX_ATTRIBS * 4)
        return process_vertex_attrib_method(state, method, data);

    /* Viewport */
    /* Viewport transform: window = ndc*scale + offset. The z lane is the
     * GL->[0,1] depth remap (offset.z=0.5/scale.z=0.5); without honoring it,
     * GL-convention projections (SDK gcm samples) get their near-camera
     * geometry clipped by D3D's 0<=z<=w rule (gcm/cube: missing polygons). */
    if (method >= 0x0A20 && method < 0x0A30) {
        u32 f = data; float v; memcpy(&v, &f, 4);
        state->viewport_offset[(method - 0x0A20) >> 2] = v;
        return 0;
    }
    if (method >= 0x0A30 && method < 0x0A40) {
        u32 f = data; float v; memcpy(&v, &f, 4);
        state->viewport_scale[(method - 0x0A30) >> 2] = v;
        return 0;
    }

    if (method == NV4097_SET_VIEWPORT_HORIZONTAL) {
        state->viewport_x = data & 0xFFFF;
        state->viewport_w = (data >> 16) & 0xFFFF;
        state->viewport_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_VIEWPORT_VERTICAL) {
        state->viewport_y = data & 0xFFFF;
        state->viewport_h = (data >> 16) & 0xFFFF;
        state->viewport_dirty = 1;
        return 0;
    }

    /* Color mask */
    if (method == NV4097_SET_COLOR_MASK) {
        state->color_mask = data;
        state->color_mask_dirty = 1;
        return 0;
    }

    /* Alpha test */
    if (method == NV4097_SET_ALPHA_TEST_ENABLE) {
        state->alpha_test_enable = data ? 1 : 0;
        state->alpha_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_ALPHA_FUNC) {
        state->alpha_func = data;
        state->alpha_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_ALPHA_REF) {
        state->alpha_ref = data;
        state->alpha_dirty = 1;
        return 0;
    }

    /* Clear */
    if (method == NV4097_SET_COLOR_CLEAR_VALUE) {
        state->color_clear_value = data;
        return 0;
    }
    if (method == NV4097_SET_ZSTENCIL_CLEAR_VALUE) {
        state->zstencil_clear_value = data;
        return 0;
    }
    if (method == NV4097_CLEAR_SURFACE) {
        { static int _c=0; int _first = PS3_LOG_FIRST(_c, 12); if (_first) fprintf(stderr, "[RSX] CLEAR_SURFACE mask=0x%X color=0x%08X\n", data, state->color_clear_value);
          /* Each distinct mask once more, however late: a depth-only clear
           * first shows up long after the boot screens used up the 12. */
          static u32 seen[16]; static int ns = 0; int k = 0;
          while (k < ns && seen[k] != data) k++;
          if (k == ns && ns < 16) { seen[ns++] = data;
              if (!_first) fprintf(stderr, "[RSX] CLEAR_SURFACE new mask=0x%X color=0x%08X\n",
                                   data, state->color_clear_value); } }
        if (s_backend && s_backend->clear) {
            float depth = (float)(state->zstencil_clear_value >> 8) / (float)0xFFFFFF;
            u8 stencil = state->zstencil_clear_value & 0xFF;
            s_backend->clear(s_backend->userdata, data,
                           state->color_clear_value, depth, stencil);
        }
        return 0;
    }

    /* Blend */
    if (method == NV4097_SET_BLEND_ENABLE) {
        state->blend_enable = data ? 1 : 0;
        state->blend_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_BLEND_FUNC_SFACTOR) {
        state->blend_sfactor = data;
        state->blend_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_BLEND_FUNC_DFACTOR) {
        state->blend_dfactor = data;
        state->blend_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_BLEND_EQUATION) {
        state->blend_equation = data;
        state->blend_dirty = 1;
        return 0;
    }

    /* Depth */
    if (method == NV4097_SET_DEPTH_TEST_ENABLE) {
        state->depth_test_enable = data ? 1 : 0;
        state->depth_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_DEPTH_FUNC) {
        state->depth_func = data;
        state->depth_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_DEPTH_MASK) {
        state->depth_mask = data ? 1 : 0;
        state->depth_dirty = 1;
        return 0;
    }
    /* Blend colour, MRT blending and masks, depth bounds, depth range, z min/max
     * and anti-aliasing control: kept for the backend, which draws without
     * whichever it does not use. */
    if (method == NV4097_SET_BLEND_COLOR)      { state->blend_color = data;      state->blend_dirty = 1; return 0; }
    if (method == NV4097_SET_BLEND_COLOR2)     { state->blend_color2 = data;     state->blend_dirty = 1; return 0; }
    if (method == NV4097_SET_BLEND_ENABLE_MRT) { state->blend_enable_mrt = data; state->blend_dirty = 1; return 0; }
    if (method == NV4097_SET_COLOR_MASK_MRT)   { state->color_mask_mrt = data;   state->blend_dirty = 1; return 0; }
    if (method == NV4097_SET_DEPTH_BOUNDS_TEST_ENABLE) { state->depth_bounds_enable = data ? 1 : 0; state->depth_dirty = 1; return 0; }
    if (method == NV4097_SET_DEPTH_BOUNDS_MIN) { state->depth_bounds_min = data; state->depth_dirty = 1; return 0; }
    if (method == NV4097_SET_DEPTH_BOUNDS_MAX) { state->depth_bounds_max = data; state->depth_dirty = 1; return 0; }
    if (method == NV4097_SET_CLIP_MIN) { memcpy(&state->clip_min, &data, sizeof data); state->viewport_dirty = 1; return 0; }
    if (method == NV4097_SET_CLIP_MAX) { memcpy(&state->clip_max, &data, sizeof data); state->viewport_dirty = 1; return 0; }
    if (method == NV4097_SET_ZMIN_MAX_CONTROL) { state->zmin_max_control = data; state->depth_dirty = 1; return 0; }
    if (method == NV4097_SET_ANTI_ALIASING_CONTROL) { state->aa_control = data; state->blend_dirty = 1; return 0; }
    if (method == NV4097_SET_POLY_OFFSET_FILL_ENABLE) {
        state->poly_offset_fill = data ? 1 : 0;
        state->depth_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_POLYGON_OFFSET_SCALE_FACTOR) {
        state->poly_offset_factor = data;
        state->depth_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_POLYGON_OFFSET_BIAS) {
        state->poly_offset_bias = data;
        state->depth_dirty = 1;
        return 0;
    }

    /* Stencil */
    if (method == NV4097_SET_STENCIL_TEST_ENABLE) {
        state->stencil_test_enable = data ? 1 : 0;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_FUNC) {
        state->stencil_func = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_FUNC_REF) {
        state->stencil_ref = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_FUNC_MASK) {
        state->stencil_mask = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_OP_FAIL) {
        state->stencil_op_fail = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_OP_ZFAIL) {
        state->stencil_op_zfail = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_OP_ZPASS) {
        state->stencil_op_zpass = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_MASK) {
        state->stencil_write_mask = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_TWO_SIDED_STENCIL_TEST_ENABLE) {
        state->two_sided_stencil = data ? 1 : 0;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method >= NV4097_SET_BACK_STENCIL_MASK && method <= NV4097_SET_BACK_STENCIL_OP_ZPASS) {
        u32* const back[] = {
            &state->back_stencil_write_mask, &state->back_stencil_func,
            &state->back_stencil_ref, &state->back_stencil_mask,
            &state->back_stencil_op_fail, &state->back_stencil_op_zfail,
            &state->back_stencil_op_zpass,
        };
        *back[(method - NV4097_SET_BACK_STENCIL_MASK) / 4] = data;
        state->stencil_dirty = 1;
        return 0;
    }

    /* Culling */
    if (method == NV4097_SET_CULL_FACE_ENABLE) {
        state->cull_face_enable = data ? 1 : 0;
        return 0;
    }
    if (method == NV4097_SET_CULL_FACE) {
        state->cull_face = data;
        return 0;
    }
    if (method == NV4097_SET_FRONT_FACE) {
        state->front_face = data;
        return 0;
    }

    /* Shader programs */
    if (method == NV4097_SET_SHADER_PROGRAM) {
        /*
         * Fragment program address register:
         *   [1:0]  location (0 = local, 1 = main)
         *   [31:2] offset (4-byte aligned)
         */
        state->shader_program = data;
        state->fragment_program_addr = data & ~0x3u;
        state->shader_dirty = 1;
        return 0;
    }

    if (method == NV4097_SET_TRANSFORM_PROGRAM_START) {
        if (state->transform_program_start != data) state->vp_dirty = 1;
        state->transform_program_start = data;
        state->shader_dirty = 1;
        return 0;
    }

    if (method == NV4097_SET_VERTEX_ATTRIB_OUTPUT_MASK) {
        state->vertex_attrib_output_mask = data;
        return 0;
    }
    /* NV4097_SET_VERTEX_DATA4F_M (0x1C00): the constant/"current" value for each
     * vertex attribute, 16 attributes x 4 floats. The hardware feeds this to
     * every vertex when the attribute's ARRAY is disabled -- it is not zero.
     *
     * Rubber Ducky leaves attribute 3 (diffuse colour) disabled and sets it here
     * instead; its duck shader computes (lighting * col0) * texture + spec, so a
     * zero col0 multiplies the texture away and the ducks rendered as a dim grey
     * specular term only -- present in the framebuffer, invisible on screen.
     * SET_VERTEX_DATA2F/4UB/2S/4S are the other encodings of the same register
     * file; add them if a title needs them. */
    if (method >= 0x1C00u && method < 0x1C00u + RSX_MAX_VERTEX_ATTRIBS * 16u) {
        u32 idx  = (method - 0x1C00u) >> 4;         /* attribute */
        u32 lane = ((method - 0x1C00u) >> 2) & 3;   /* x/y/z/w   */
        float f; memcpy(&f, &data, 4);
        state->vertex_data4f[idx][lane] = f;
        { static int _d = -1; if (_d < 0) _d = getenv("VDATA_DBG") ? 1 : 0;
          static int _n = 0;
          if (_d && _n < 400) { _n++;
            fprintf(stderr, "[VDATA4F] attr=%u lane=%u = %.4f%c", idx, lane, f, 10); } }
        return 0;
    }


    /* Registers that sit right after the 32-dword constant window. Taken as
     * constants c(load+8..15) they overwrite whatever was uploaded there. */
    if (method == NV4097_SET_VERTEX_ATTRIB_INPUT_MASK) {
        state->vertex_attrib_input_mask = data;
        return 0;
    }
    if (method == NV4097_SET_TRANSFORM_BRANCH_BITS) {
        if (state->transform_branch_bits != data) {
            state->transform_branch_bits = data;
            state->vp_dirty = 1;   /* the bits choose the program's variant */
        }
        return 0;
    }
    if (method == NV4097_INVALIDATE_L2) {
        /* Post-transform/L2 cache invalidate: the host keeps no such cache,
         * nothing to drop. Counted: a backend may take it as the point a
         * target drawn into becomes visible to its texture reads. */
        state->l2_invalidates++;
        return 0;
    }


    /* Draw */
m_begin_end:
    if (method == NV4097_SET_BEGIN_END) {
        if (data != 0) {
            state->primitive_type = data;
            state->in_begin_end = 1;
            state->begin_epoch++;

            /* Flush dirty state to backend before drawing */
            if (s_backend) {
                if (state->surface_dirty && s_backend->set_render_target)
                    s_backend->set_render_target(s_backend->userdata, state);
                if (state->viewport_dirty && s_backend->set_viewport)
                    s_backend->set_viewport(s_backend->userdata, state);
                if (state->blend_dirty && s_backend->set_blend)
                    s_backend->set_blend(s_backend->userdata, state);
                if ((state->depth_dirty || state->stencil_dirty) && s_backend->set_depth_stencil)
                    s_backend->set_depth_stencil(s_backend->userdata, state);
                if (state->color_mask_dirty && s_backend->set_color_mask)
                    s_backend->set_color_mask(s_backend->userdata, state);
                if (state->alpha_dirty && s_backend->set_alpha_test)
                    s_backend->set_alpha_test(s_backend->userdata, state);
                if (state->shader_dirty && s_backend->set_shader)
                    s_backend->set_shader(s_backend->userdata, state);
                if (state->vertex_dirty && s_backend->set_vertex_attribs)
                    s_backend->set_vertex_attribs(s_backend->userdata, state);

                /* Bind dirty textures */
                if (state->texture_dirty && s_backend->bind_texture) {
                    for (u32 i = 0; i < RSX_MAX_TEXTURES; i++) {
                        if (state->textures[i].dirty) {
                            s_backend->bind_texture(s_backend->userdata, i, &state->textures[i]);
                            state->textures[i].dirty = 0;
                        }
                    }
                }

                state->surface_dirty = 0;
                state->viewport_dirty = 0;
                state->blend_dirty = 0;
                state->depth_dirty = 0;
                state->stencil_dirty = 0;
                state->color_mask_dirty = 0;
                state->alpha_dirty = 0;
                state->shader_dirty = 0;
                state->vertex_dirty = 0;
                state->texture_dirty = 0;
            }
        } else {
            state->in_begin_end = 0;
            /* INLINE_DBG=1: the INLINE_ARRAY batches (first 32): primitive,
             * words, program, target and the enabled array formats. */
            if (s_inline_words) {
                static int on = -1, n = 0;
                if (on < 0) on = getenv("INLINE_DBG") ? 1 : 0;
                if (on && n < 32) {
                    n++;
                    fprintf(stderr, "[INLINE] prim=%u words=%u fp=0x%08X rt=0x%X fmts:",
                            state->primitive_type, s_inline_words, state->shader_program,
                            state->surface_color_offset[0]);
                    for (u32 a = 0; a < RSX_MAX_VERTEX_ATTRIBS; a++)
                        if (state->vertex_attribs[a].enabled)
                            fprintf(stderr, " %u:0x%X", a, state->vertex_attribs[a].format);
                    fprintf(stderr, "%c", 10);
                }
                rsx_inline_draw(state);
                s_inline_words = 0;
            }
        }
        return 0;
    }
m_inline_array:
    if (method == 0x1818u) {   /* NV4097_INLINE_ARRAY: one word of vertex data */
        if (s_inline_words < RSX_INLINE_MAX / 4u) {
            u8* q = s_inline_buf + s_inline_words * 4u;
            q[0] = (u8)(data >> 24); q[1] = (u8)(data >> 16);
            q[2] = (u8)(data >> 8);  q[3] = (u8)data;
            s_inline_words++;
        }
        return 0;
    }

    if (method == NV4097_DRAW_ARRAYS) {
        u32 first = data & 0xFFFFFF;
        u32 count = ((data >> 24) & 0xFF) + 1;
        { static int _d=0; if (PS3_LOG_FIRST(_d, 32)) fprintf(stderr, "[RSX] DRAW_ARRAYS prim=%u first=%u count=%u\n", state->primitive_type, first, count); }
        { static int _sq=0, _e=-1; if (_e < 0) _e = getenv("SEQ_DBG") ? 1 : 0; if (_e && PS3_LOG_FIRST(_sq, 500))
            fprintf(stderr, "[SEQ] DRAW surf0=0x%X c256.x=%.4f c257.y=%.4f\n",
                    state->surface_color_offset[0], state->vertex_constants[256][0],
                    state->vertex_constants[257][1]); }
        /* MVPDBG: dump every non-zero vertex-constant slot the FIRST time a
         * G-buffer draw (surf0=0xCC0000) is dispatched -- the true MVP the GPU
         * will use, read live (no snapshot/parity indirection). */
        static int s_mvp = -1; if (s_mvp < 0) s_mvp = getenv("MVPDBG") ? 1 : 0;
        if (s_mvp && state->surface_color_offset[0] == 0xCC0000) {
            static int _once = 0;
            if (!_once) { _once = 1;
                for (int s = 0; s < RSX_MAX_VERTEX_CONSTANTS; s++) {
                    float* v = state->vertex_constants[s];
                    if (v[0]||v[1]||v[2]||v[3])
                        fprintf(stderr, "[MVP] c[%3d] = %10.4f %10.4f %10.4f %10.4f\n",
                                s, v[0], v[1], v[2], v[3]);
                }
            }
        }
        ps3_ms("rsx:draw_arrays");
        if (s_backend && s_backend->draw_arrays)
            s_backend->draw_arrays(s_backend->userdata, state->primitive_type, first, count);
        return 0;
    }

    if (method == NV4097_SET_SHADER_PACKER) {
        state->shader_packer = data;
        return 0;
    }
    if (method == NV4097_SET_SHADER_WINDOW) {
        state->shader_window = data;
        return 0;
    }
    if (method == NV4097_SET_SHADER_CONTROL) {
        { static int _sc=0; if (PS3_LOG_FIRST(_sc, 12) && getenv("RTT_DUMP"))
            fprintf(stderr, "[RSXSC] shader_control=0x%X\n", data); }
        state->shader_control = data;
        state->shader_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_INDEX_ARRAY_ADDRESS) {
        state->index_array_offset = data;
        return 0;
    }
    if (method == NV4097_SET_INDEX_ARRAY_DMA) {
        state->index_array_dma = data;
        return 0;
    }
m_draw_index_array:
    if (method == NV4097_DRAW_INDEX_ARRAY) {
        /* [23:0] first index, [31:24] count-1 (same packing as DRAW_ARRAYS). */
        u32 first = data & 0xFFFFFF;
        u32 count = ((data >> 24) & 0xFF) + 1;
        { static int _d=0; if (PS3_LOG_FIRST(_d, 8)) fprintf(stderr, "[RSX] DRAW_INDEX_ARRAY prim=%u first=%u count=%u idxoff=0x%X dma=0x%X\n", state->primitive_type, first, count, state->index_array_offset, state->index_array_dma); }
        ps3_ms("rsx:draw_indexed");
        static int run = -1;
        if (run < 0) { const char* e = getenv("RSX_DRAW_RUN"); run = !(e && e[0] == '0'); }
        if (run && state->primitive_type == RSX_PRIMITIVE_TRIANGLES) {
            if (state->draw_run_count && (first != state->draw_run_first + state->draw_run_count ||
                                          state->draw_run_count + count > RSX_DRAW_RUN_MAX))
                rsx_draw_run_flush(state);
            if (!state->draw_run_count) state->draw_run_first = first;
            state->draw_run_count += count;
            return 0;
        }
        if (s_backend && s_backend->draw_indexed)
            s_backend->draw_indexed(s_backend->userdata, state->primitive_type,
                                    first, count);
        return 0;
    }

    /* Scissor */
m_scissor:
    if (method == NV4097_SET_SCISSOR_HORIZONTAL) {
        state->scissor_x = data & 0xFFFF;
        state->scissor_w = (data >> 16) & 0xFFFF;
        return 0;
    }
    if (method == NV4097_SET_SCISSOR_VERTICAL) {
        state->scissor_y = data & 0xFFFF;
        state->scissor_h = (data >> 16) & 0xFFFF;
        return 0;
    }

    /* NV406E_SET_REFERENCE (0x0050): the title writes a reference value it then
     * spins on (cellGcmFinish / cellGcmSetWaitLabel). Record the latest so the
     * GCM control register can report completion back to the guest and unblock
     * the spin. Class 0 (software) method, no subchannel state needed here. */
    if (method == 0x0050) {
        g_rsx_last_reference = data;
        return 0;
    }

    /* GCM_FLIP_HEAD (0xE920/0xE924): immediate display flip from the FIFO.
     * The draw engine handles the actual present; suppress the unknown log. */
    if (method == 0xE920 || method == 0xE924) return 0;

    /* Unrecognized method -- log in debug builds */
#ifndef NDEBUG
    static int s_unknown_count = 0;
    if (s_unknown_count < 50) {
        printf("[RSX] unknown method 0x%04X = 0x%08X\n", method, data);
        s_unknown_count++;
    }
#endif

    return -1;
}

/* ---------------------------------------------------------------------------
 * Command buffer parsing
 * -----------------------------------------------------------------------*/

int rsx_process_command_buffer(rsx_state* state, const u32* buf, u32 size)
{
    int methods_processed = 0;
    u32 pos = 0;
    u32 count = size / 4; /* size in dwords */

    { static int _c=0; if (count && PS3_LOG_FIRST(_c, 16)) fprintf(stderr, "[RSX] process_cmd_buffer words=%u first_hdr=0x%08X\n", count, buf[0]); }
    while (pos < count) {
        u32 header = buf[pos++];
        u32 type = (header >> 29) & 0x7;

        if (type == 0 || type == 2) {
            /* Increasing or non-increasing method */
            u32 method = (header >> 2) & 0x7FF;
            method <<= 2; /* method addresses are dword-aligned */
            u32 num_data = (header >> 18) & 0x7FF;
            int increasing = (type == 0);

            for (u32 i = 0; i < num_data && pos < count; i++) {
                u32 data = buf[pos++];
                u32 m = increasing ? (method + i * 4) : method;
                rsx_process_method(state, m, data);
                methods_processed++;
            }
        } else if (type == 1) {
            /* Jump — change command buffer read position */
            /* In recomp context, this is handled by the caller */
            break;
        } else {
            /* Unknown type, skip */
            break;
        }
    }
    if (state->draw_run_count) rsx_draw_run_flush(state);

    return methods_processed;
}
