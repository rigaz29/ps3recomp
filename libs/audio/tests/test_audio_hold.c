/* AUDIO_HOLD: a ring read dry, with a title that takes read index == its own write position for a full ring (God of
 * War: Ascension's does). Without a device or a thread. On Windows (from the root of the repository):
 *   clang -std=gnu17 -I include libs/audio/tests/test_audio_hold.c -lole32 -lavrt -luser32 -o test_audio_hold.exe
 */
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "../cellAudio.c"
#undef NDEBUG
#include <assert.h>

uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
void spu_lockline_lock_ea(uint32_t ea, uint32_t len) { (void)ea; (void)len; }
void spu_lockline_unlock_ea(uint32_t ea, uint32_t len) { (void)ea; (void)len; }
uint32_t sys_event_find_queue_by_key(uint64_t key) { (void)key; return 0; }
int sys_event_queue_push_by_id(uint32_t q, uint64_t s, uint64_t a, uint64_t b, uint64_t c)
{ (void)q; (void)s; (void)a; (void)b; (void)c; return 0; }
uint32_t sys_event_queue_create_direct(uint64_t key, int32_t size) { (void)key; (void)size; return 0; }
int spurs_wid_now(u32 wid, u32* us, int* asked) { (void)wid; *us = 0; *asked = 0; return 1; }
void spurs_lane_core_tick(unsigned long long late) { (void)late; }
int ps3_settings_bool(const char* s, const char* k, const char* e, int d) { (void)s; (void)k; (void)e; return d; }
void spurs_wid_load(u32 wid, unsigned long long* busy, long long* cpu, int* own) { (void)wid; *busy = 0; *cpu = -1; *own = 0; }

#define N 8
#define BLOCK (CELL_AUDIO_BLOCK_SAMPLES * 8)
#define IDX 16

static AudioPortSlot* port;
static u32 w;            /* the title's write position */

/* The title: fills up to `most` blocks, none when the read index is at its write position. */
static u32 title_writes(u32 most, float v)
{
    u32 n = 0;
    while (n < most && (u32)vm_read64(IDX) != w % N) {
        union { float f; u32 u; } x = { v };
        const u32 be = (x.u >> 24) | ((x.u >> 8) & 0xFF00u) | ((x.u << 8) & 0xFF0000u) | (x.u << 24);
        for (u32 i = 0; i < BLOCK; i++) ((u32*)port->buffer)[(w % N) * BLOCK + i] = be;
        w++;
        n++;
    }
    return n;
}

/* One turn of the mixing thread. 1: a block of the ring, 0: one held. */
static int mixer_takes(void)
{
    audio_ring_watch();
    if (audio_hold_block()) return 0;
    audio_mix_one_block();
    audio_hold_end();
    return 1;
}

int main(void)
{
#ifdef _WIN32
    _putenv("AUDIO_HOLD=6");
#else
    setenv("AUDIO_HOLD", "6", 1);
#endif
    vm_base = calloc(1, 4096);
    assert(vm_base);
    mutex_init(&s_audio_mutex);
    port = &s_ports[0];
    port->in_use = port->running = 1;
    port->param.nChannel = 8;
    port->param.nBlock = N;
    port->param.level = 1.0f;
    port->read_idx_addr = IDX;
    port->buffer = calloc(N * BLOCK, sizeof(float));
    assert(port->buffer);

    /* Kept up: every block in its order. */
    w = N - 1;
    for (int i = 0; i < 40; i++) {
        assert(mixer_takes());
        assert(title_writes(1, 0.25f) == 1);
    }
    assert(!s_gap_n);

    /* Read dry: the index stays a block behind the title, which so has room, and nothing is passed over. */
    int taken = 0;
    while (mixer_takes()) taken++;
    assert(taken == N - 1);
    assert(vm_read64(IDX) != w % N);
    assert(port->read_index == w);
    assert(!mixer_takes());
    assert(title_writes(2, 0.25f) == 2);
    assert(mixer_takes());
    assert(s_gap_n == 1 && s_gap_blocks == 2);
    assert(s_mix_buffer[0] == 0.0f && s_mix_buffer[(CELL_AUDIO_BLOCK_SAMPLES - 1) * s_out_ch] > 0.0f);

    /* Silence the title writes is not lateness. */
    assert(title_writes(3, 0.0f) == 3);
    for (int i = 0; i < 4; i++) assert(mixer_takes());
    assert(s_gap_n == 1);

    /* It starts again two blocks ahead: the hole is left out. */
    assert(!mixer_takes());
    w += 2;
    assert(title_writes(1, 0.25f) == 1);
    assert(mixer_takes());
    assert(port->read_index == w && s_gap_n == 2);

    /* It stops: held as long as asked for, then passed over as before, and no gap counted. */
    int held = 0;
    while (!mixer_takes()) held++;
    assert(held == 6);
    for (int i = 0; i < 20; i++) assert(mixer_takes());
    assert(s_gap_n == 2);
    puts("audio hold: passed");
    return 0;
}
