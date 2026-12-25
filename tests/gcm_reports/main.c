/*
 * ps3recomp - tests/gcm_reports
 *
 * NV4097_SET_CONTEXT_DMA_REPORT (0x1A8) and NV4097_GET_REPORT (0x1800) through
 * the cellGcm FIFO walker. A small command ring is built in guest memory and
 * drained once with cellGcm_rsx_process_fifo; no graphics backend is involved.
 *
 *   - default context (0xFEED0000, local): the report lands in the host report
 *     area (cellGcmGetReportDataAddress); guest memory at that offset is not
 *     touched;
 *   - 0xFEED0001 (main memory): the report is 16 bytes, big-endian, at the
 *     guest address the IO offset maps to: u64 timestamp, u32 value (ZPASS,
 *     type 1, reads 0xFFFF "visible"; other types 0), u32 0;
 *   - timestamps rise strictly from one report to the next;
 *   - an offset with no IO mapping is skipped, and switching back to
 *     0xFEED0000 restores the local path;
 *   - cellGcm_zpass_expect: of two copies of a mesh the one whose counts are 0
 *     is left out, also when its reader comes before the GET_REPORT, and a
 *     count of the address's last report is not taken for the reader's.
 *
 * Exit code 0 when every check passes.
 */
#include "cellGcmSys.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void cellGcm_rsx_process_fifo(void);
extern void vm_write32(uint64_t addr, uint32_t v);
extern uint32_t vm_read32(uint64_t addr);
extern int cellGcm_zpass_expect(uint32_t report_ea, uint32_t key, uint32_t shape);
extern void cellGcm_zpass_watch(uint32_t report_ea, uint32_t key);
extern void cellGcm_zpass_view(int cut);
extern int cellGcm_zpass_hidden(uint32_t report_ea, uint32_t key);
extern int cellGcm_zpass_watched(uint32_t key, uint32_t* count);
extern void cellGcm_zpass_result(uint32_t value_ea, uint32_t count, uint32_t seq);
extern void (*cellGcm_zpass_observer)(int op, uint32_t a, uint32_t b);
extern uint32_t ppu_vm_size;
extern uint32_t ppu_hle_inject_base;

uint8_t* vm_base = NULL;

#define IO_ADDR    0x00100000u      /* command buffer + IO window, io 0 */
#define IO_SIZE    0x00200000u
#define CMD_SIZE   0x00010000u
#define HEAP_BASE  0x00400000u

static void gw32(uint32_t ea, uint32_t v)
{
    uint8_t* p = vm_base + ea;
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static uint32_t gr32(uint32_t ea)
{
    const uint8_t* p = vm_base + ea;
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static uint64_t gr64(uint32_t ea) { return ((uint64_t)gr32(ea) << 32) | gr32(ea + 4); }

static uint32_t g_heap = HEAP_BASE;
static u32 host_alloc(u32 size, u32 align)
{
    if (!align) align = 4;
    g_heap = (g_heap + align - 1u) & ~(align - 1u);
    u32 r = g_heap;
    g_heap += size;
    return r;
}
static void host_w32(u32 ea, u32 v) { gw32(ea, v); }

static uint32_t g_head;
static void emit_word(uint32_t v) { gw32(IO_ADDR + g_head, v); g_head += 4; }
static void emit(uint32_t m, uint32_t d) { emit_word((1u << 18) | (m & 0x1FFCu)); emit_word(d); }

static int g_fail;
#define CHECK(c, ...) do { if (c) printf("[PASS] " __VA_ARGS__); \
                           else { g_fail++; printf("[FAIL] " __VA_ARGS__); } printf("\n"); } while (0)

#define SENTINEL   0xA5A5A5A5u
#define LOCAL_OFF  0x07F0u          /* local report: host slot 0x7F */
#define MAIN_OFF1  0x50390u         /* main-memory reports, inside the IO window */
#define MAIN_OFF2  0x4D2A0u
#define MAIN_OFF3  0x4D2B0u         /* type 2: value 0 */
#define BAD_OFF    0xF00000u        /* IO page 15: not mapped (IO_SIZE is 2 MB) */
#define LOCAL_OFF2 0x0800u

/* Two copies of a mesh, SEEN and COPY, a report each. */
#define ZP_SEEN    0x52000u
#define ZP_COPY    0x52010u
#define KEY_SEEN   0x1000u
#define KEY_COPY   0x2000u
#define SHAPE      0x77u
#define KEY_HIDDEN 0x900000u

static uint32_t g_ctrl, g_cdata, g_seq_seen, g_seq_copy;
static void on_zpass(int op, uint32_t a, uint32_t b)
{
    if (op != 1) return;
    if (a == IO_ADDR + ZP_SEEN + 8) g_seq_seen = b;
    if (a == IO_ADDR + ZP_COPY + 8) g_seq_copy = b;
}
static void drain(void)
{
    gw32(g_cdata + 0x8, IO_ADDR + g_head);
    vm_write32(g_ctrl + 0, g_head);
    cellGcm_rsx_process_fifo();
}
static void ask(void)
{
    emit(0x01A8, 0xFEED0001u);
    emit(0x1800, (1u << 24) | ZP_SEEN);
    emit(0x1800, (1u << 24) | ZP_COPY);
    drain();
}
/* The title's marks for a report not yet asked for. */
static void mark(uint32_t off) { gw32(IO_ADDR + off + 8, 0xFFFFFFFFu); gw32(IO_ADDR + off + 12, 0xFFFFFFFFu); }

static void test_expect(void)
{
    const uint32_t seen = IO_ADDR + ZP_SEEN, copy = IO_ADDR + ZP_COPY;
    cellGcm_zpass_observer = on_zpass;
    ask();                                               /* some other object's reports */
    const uint32_t old = g_seq_copy;
    CHECK(old != 0, "zpass: the observer has the report's number");

    int hidden = 0;
    for (int i = 0; i < 4; i++) {                        /* the readers first, then GET_REPORT, then the counts */
        mark(ZP_SEEN); mark(ZP_COPY);
        hidden += cellGcm_zpass_expect(seen, KEY_SEEN, SHAPE);
        const int h = cellGcm_zpass_expect(copy, KEY_COPY, SHAPE);
        if (i < 2) hidden += h;
        if (i == 0) {                                    /* the other object's count comes late */
            cellGcm_zpass_result(copy + 8, 5000u, old);
        }
        if (i == 3) {
            CHECK(h == 1, "zpass: an early reader's copy is left out");
            CHECK(gr32(copy + 8) == 0u && gr32(copy + 12) == 0u,
                  "zpass: its report reads 0 in both words (0x%X, 0x%X)", gr32(copy + 8), gr32(copy + 12));
            CHECK(gr32(seen + 8) == 0xFFFFFFFFu, "zpass: the seen copy's report is left alone");
        }
        ask();
        cellGcm_zpass_result(seen + 8, 100u, g_seq_seen);
        cellGcm_zpass_result(copy + 8, 0u, g_seq_copy);
    }
    CHECK(hidden == 0, "zpass: nothing is left out before the counts say so");

    ask();                                               /* the usual order: GET_REPORT, then the readers */
    CHECK(cellGcm_zpass_expect(copy, KEY_COPY, SHAPE) == 1 && gr32(copy + 8) == 0u,
          "zpass: the copy is left out after GET_REPORT too");
    CHECK(cellGcm_zpass_expect(seen, KEY_SEEN, SHAPE) == 0 && gr32(seen + 8) == 0xFFFFu,
          "zpass: the seen copy stays visible");
    CHECK(cellGcm_zpass_expect(copy, KEY_COPY, SHAPE + 1u) == 0, "zpass: another shape at the address starts anew");

    /* parts with no other of their shape: next to the copy, next to the seen one, and far from both */
    const uint32_t part[3] = { KEY_COPY + 0x100u, KEY_SEEN - 0x100u, KEY_COPY + 0x100000u };
    int out[3] = { 0, 0, 0 };
    for (int i = 0; i < 100; i++) {
        ask();                                           /* the pair stays known */
        (void)cellGcm_zpass_expect(seen, KEY_SEEN, SHAPE);
        (void)cellGcm_zpass_expect(copy, KEY_COPY, SHAPE);
        cellGcm_zpass_result(seen + 8, 100u, g_seq_seen);
        cellGcm_zpass_result(copy + 8, 0u, g_seq_copy);
        for (int k = 0; k < 3; k++) {
            ask();
            out[k] = cellGcm_zpass_expect(copy, part[k], 0x100u + (uint32_t)k);
            cellGcm_zpass_result(copy + 8, 0u, g_seq_copy);
        }
    }
    CHECK(out[0] == 1, "zpass: a part among the copy's is left out with it");
    CHECK(out[1] == 0 && out[2] == 0, "zpass: a part near the seen one, or far away, is not (%d, %d)", out[1], out[2]);
    for (int i = 0; i < 2; i++) {
        ask();
        (void)cellGcm_zpass_expect(copy, part[0], 0x100u);
        cellGcm_zpass_result(copy + 8, 50u, g_seq_copy);
    }
    ask();
    CHECK(cellGcm_zpass_expect(copy, part[0], 0x100u) == 0, "zpass: once seen it is drawn again");
    int again = 0;
    for (int i = 0; i < 40; i++) {                       /* and seen once is not seen for good */
        ask();
        (void)cellGcm_zpass_expect(seen, KEY_SEEN, SHAPE);
        (void)cellGcm_zpass_expect(copy, KEY_COPY, SHAPE);
        cellGcm_zpass_result(seen + 8, 100u, g_seq_seen);
        cellGcm_zpass_result(copy + 8, 0u, g_seq_copy);
        ask();
        again = cellGcm_zpass_expect(copy, part[0], 0x100u);
        cellGcm_zpass_result(copy + 8, 0u, g_seq_copy);
    }
    CHECK(again == 0, "zpass: not before a few frames have passed");
    (void)cellGcmSetDisplayBuffer(0, 0, 1280 * 4, 1280, 720);
    for (int i = 0; i < 3; i++) (void)cellGcmSetPrepareFlip(NULL, 0);
    ask();
    again = cellGcm_zpass_expect(copy, part[0], 0x100u);
    CHECK(again == 1, "zpass: seen no more, it goes with the copy again");

    /* another model, its eyes of no common shape and far from its other parts: they go by the
     * distance between the two copies. A mesh a little off that distance does not. */
    const uint32_t a = 0x5000000u, b = a + 0x1DB900u, eye = 0x40000u;
    int first = -1, own = 0, off = 0;
    for (int i = 0; i < 90; i++) {
        const int in_view = i >= 50;                     /* it comes in through a door */
        (void)cellGcmSetPrepareFlip(NULL, 0);
        ask();
        (void)cellGcm_zpass_expect(seen, a, SHAPE + 7u);
        (void)cellGcm_zpass_expect(copy, b, SHAPE + 7u);
        cellGcm_zpass_result(seen + 8, in_view ? 100u : 0u, g_seq_seen);
        cellGcm_zpass_result(copy + 8, 0u, g_seq_copy);
        ask();
        own += cellGcm_zpass_expect(seen, a + eye, 0x201u);
        if (cellGcm_zpass_expect(copy, b + eye, 0x202u) && first < 0) first = i;
        cellGcm_zpass_result(seen + 8, in_view ? 20u : 0u, g_seq_seen);
        cellGcm_zpass_result(copy + 8, 0u, g_seq_copy);
        ask();
        off += cellGcm_zpass_expect(copy, b + eye + 0x10u, 0x203u);
        cellGcm_zpass_result(copy + 8, 0u, g_seq_copy);
    }
    CHECK(first >= 50 && first <= 60, "zpass: an eye goes with its copy from the first counts on (round %d)", first);
    CHECK(own == 0 && off == 0, "zpass: its other, and a mesh off the distance, do not (%d, %d)", own, off);
    cellGcm_zpass_observer = NULL;
}

/* cellGcm_zpass_hidden: left out while the last counts were 0 and the view goes on. */
static int hidden_round(int flips, uint32_t count, int cut)
{
    const uint32_t a = IO_ADDR + ZP_COPY;
    int h = 0;
    for (int i = 0; i < flips; i++) {
        (void)cellGcmSetPrepareFlip(NULL, 0);
        cellGcm_zpass_view(cut);
        ask();
        h = cellGcm_zpass_hidden(a, KEY_HIDDEN);
        cellGcm_zpass_result(a + 8, count, g_seq_copy);
    }
    return h;
}
static void test_hidden(void)
{
    const uint32_t a = IO_ADDR + ZP_COPY;
    cellGcm_zpass_observer = on_zpass;
    ask();
    CHECK(cellGcm_zpass_hidden(a, KEY_HIDDEN) == 0, "hidden: nothing before there is a view");
    CHECK(hidden_round(20, 50u, 0) == 0, "hidden: what is seen is drawn");
    CHECK(hidden_round(3, 0u, 0) == 0, "hidden: a few counts of 0 are not enough");
    CHECK(hidden_round(6, 0u, 0) == 1, "hidden: left out by its last counts");
    ask();
    CHECK(cellGcm_zpass_hidden(a, KEY_HIDDEN) == 1 && gr32(a + 8) == 0u, "hidden: the report reads 0");
    CHECK(cellGcm_zpass_hidden(a, KEY_HIDDEN + 0x40u) == 0 && gr32(a + 8) == 0xFFFFu,
          "hidden: another mesh is not, nor does it read the 0 made for the first");
    cellGcm_zpass_result(a + 8, 0u, g_seq_copy);
    CHECK(hidden_round(1, 9u, 0) == 1 && hidden_round(1, 9u, 0) == 0, "hidden: drawn again once a count says so");
    CHECK(hidden_round(200, 0u, 0) == 0, "hidden: seen when left out, so it is left alone for a while");
    CHECK(hidden_round(100, 0u, 0) == 1, "hidden: and left out again");
    CHECK(hidden_round(1, 0u, 1) == 0 && hidden_round(8, 0u, 0) == 0, "hidden: not after a cut");
    CHECK(hidden_round(1, 0u, 0) == 1, "hidden: until the counts are of the new view");
    for (int i = 0; i < 5; i++) {                        /* a cinematic: counts, but no word of the view */
        (void)cellGcmSetPrepareFlip(NULL, 0);
        ask();
        (void)cellGcm_zpass_hidden(a, KEY_HIDDEN);
        cellGcm_zpass_result(a + 8, 0u, g_seq_copy);
    }
    ask();
    CHECK(cellGcm_zpass_hidden(a, KEY_HIDDEN) == 0, "hidden: nothing without a view");
    (void)hidden_round(12, 0u, 0);
    ask();                                               /* in two places, and one's count never comes */
    (void)cellGcm_zpass_hidden(a, KEY_HIDDEN);
    ask();
    CHECK(cellGcm_zpass_hidden(a, KEY_HIDDEN) == 0, "hidden: a count that is lost may have been of what is seen");
    cellGcm_zpass_result(a + 8, 0u, g_seq_copy);
    ask();                                               /* two meshes, one report */
    (void)cellGcm_zpass_hidden(a, KEY_HIDDEN);
    (void)cellGcm_zpass_hidden(a, KEY_HIDDEN + 0x40u);
    cellGcm_zpass_result(a + 8, 0u, g_seq_copy);
    CHECK(hidden_round(400, 0u, 0) == 0, "hidden: the second time for twice as long");
    CHECK(hidden_round(200, 0u, 0) == 1, "hidden: and left out again after that");
    mark(ZP_COPY);
    CHECK(cellGcm_zpass_hidden(a, KEY_HIDDEN) == 1 && gr32(a + 8) == 0u && gr32(a + 12) == 0u,
          "hidden: an early reader gets 0 in both words");
    CHECK(cellGcm_zpass_hidden(a, KEY_HIDDEN + 0x80u) == 0 && gr32(a + 8) == 0xFFFFFFFFu && gr32(a + 12) != 0u,
          "hidden: and the next one the title's marks");
    cellGcm_zpass_observer = NULL;
}

/* cellGcm_zpass_watch: the title reads a count itself, and gets the last one of the same thing. */
static void test_watch(void)
{
    const uint32_t a = IO_ADDR + ZP_SEEN;
    uint32_t n = 7;
    cellGcm_zpass_observer = on_zpass;
    CHECK(cellGcm_zpass_watched(5u, &n) == 0 && n == 7u, "watch: nothing before the first count");
    cellGcm_zpass_watch(a, 5u);
    CHECK(cellGcm_zpass_watched(5u, &n) == 0, "watch: an order is no count");
    ask();
    const uint32_t first = g_seq_seen;
    cellGcm_zpass_watch(a, 6u);                          /* the place goes to another before the count is in */
    ask();
    cellGcm_zpass_result(a + 8, 40u, first);
    CHECK(cellGcm_zpass_watched(5u, &n) == 1 && n == 40u, "watch: a late count goes to its own (%u)", n);
    CHECK(cellGcm_zpass_watched(6u, &n) == 0, "watch: and not to the other");
    cellGcm_zpass_result(a + 8, 0u, g_seq_seen);
    CHECK(cellGcm_zpass_watched(6u, &n) == 1 && n == 0u, "watch: a count of 0 is a count");
    ask();                                               /* not ordered */
    cellGcm_zpass_result(a + 8, 9u, g_seq_seen);
    CHECK(cellGcm_zpass_watched(6u, &n) == 1 && n == 0u && cellGcm_zpass_watched(5u, &n) == 1 && n == 40u,
          "watch: a report nobody ordered changes nothing");
    cellGcm_zpass_observer = NULL;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    /* Up to the HLE inject window, where cellGcmSetupContext puts the control
     * register and the offset tables; calloc is lazy, so this costs address
     * space rather than memory. */
    const uint32_t vm_size = ppu_hle_inject_base + 0x10000u;
    vm_base = (uint8_t*)calloc(1, vm_size);
    if (!vm_base) { printf("[FAIL] guest VM alloc\n"); return 1; }
    ppu_vm_size = vm_size;

    u32 ctx_out = host_alloc(4, 4);
    u32 cdata = cellGcmSetupContext(ctx_out, CMD_SIZE, IO_SIZE, IO_ADDR, host_alloc, host_w32);
    uint32_t ctrl = (uint32_t)(uintptr_t)cellGcmGetControlRegister();

    const uint32_t offs[] = { LOCAL_OFF, MAIN_OFF1, MAIN_OFF2, MAIN_OFF3, LOCAL_OFF2, MAIN_OFF1 + 0x10 };
    for (unsigned i = 0; i < sizeof offs / sizeof offs[0]; i++)
        for (unsigned k = 0; k < 16; k += 4) gw32(IO_ADDR + offs[i] + k, SENTINEL);

    g_head = 0;
    emit(0x1800, (1u << 24) | LOCAL_OFF);               /* default context: local */
    emit(0x01A8, 0xFEED0001u);                           /* SET_CONTEXT_DMA_REPORT: main */
    emit(0x1800, (1u << 24) | MAIN_OFF1);
    emit(0x1800, (1u << 24) | MAIN_OFF2);
    emit(0x1800, (2u << 24) | MAIN_OFF3);
    emit(0x1800, (1u << 24) | BAD_OFF);
    emit(0x1800, (1u << 24) | (MAIN_OFF1 + 0x10));
    emit(0x01A8, 0xFEED0000u);                           /* back to local */
    emit(0x1800, (1u << 24) | LOCAL_OFF2);
    gw32(cdata + 0x8, IO_ADDR + g_head);                 /* context current */
    vm_write32(ctrl + 0, g_head);                        /* put */
    cellGcm_rsx_process_fifo();
    CHECK(vm_read32(ctrl + 4) == g_head, "walker drained the ring (get 0x%X, put 0x%X)",
          vm_read32(ctrl + 4), g_head);

    CellGcmReportData* r = cellGcmGetReportDataAddress(LOCAL_OFF / 16u);
    CHECK(r && r->value == 0xFFFFu && r->timestamp != 0, "local report: host slot 0x%X value 0x%X",
          LOCAL_OFF / 16u, r ? r->value : 0);
    CHECK(gr32(IO_ADDR + LOCAL_OFF) == SENTINEL && gr32(IO_ADDR + LOCAL_OFF + 8) == SENTINEL,
          "local report: guest memory at IO 0x%X untouched", LOCAL_OFF);

    uint64_t t1 = gr64(IO_ADDR + MAIN_OFF1), t2 = gr64(IO_ADDR + MAIN_OFF2), t3 = gr64(IO_ADDR + MAIN_OFF3);
    uint64_t t4 = gr64(IO_ADDR + MAIN_OFF1 + 0x10);
    const uint64_t untouched = (uint64_t)SENTINEL << 32 | SENTINEL;
    CHECK(gr32(IO_ADDR + MAIN_OFF1 + 8) == 0xFFFFu && gr32(IO_ADDR + MAIN_OFF1 + 12) == 0u &&
          t1 != 0 && t1 != untouched,
          "main report at IO 0x%X: value 0x%X pad 0x%X", MAIN_OFF1,
          gr32(IO_ADDR + MAIN_OFF1 + 8), gr32(IO_ADDR + MAIN_OFF1 + 12));
    CHECK(gr32(IO_ADDR + MAIN_OFF2 + 8) == 0xFFFFu && gr32(IO_ADDR + MAIN_OFF2 + 12) == 0u,
          "main report at IO 0x%X: value 0x%X (ZPASS visible)", MAIN_OFF2, gr32(IO_ADDR + MAIN_OFF2 + 8));
    CHECK(gr32(IO_ADDR + MAIN_OFF3 + 8) == 0u && gr32(IO_ADDR + MAIN_OFF3 + 12) == 0u,
          "main report at IO 0x%X: type 2 value 0x%X", MAIN_OFF3, gr32(IO_ADDR + MAIN_OFF3 + 8));
    CHECK(t1 != untouched && t1 < t2 && t2 < t3 && t3 < t4,
          "timestamps strictly rising: %llu < %llu < %llu < %llu",
          (unsigned long long)t1, (unsigned long long)t2, (unsigned long long)t3, (unsigned long long)t4);
    CHECK(cellGcmGetReportDataAddress(MAIN_OFF1 / 16u) == NULL ||
          cellGcmGetReportDataAddress(MAIN_OFF1 / 16u)->timestamp == 0,
          "main report left the host report area alone");
    r = cellGcmGetReportDataAddress(LOCAL_OFF2 / 16u);
    CHECK(r && r->value == 0xFFFFu && r->timestamp > t4 && gr32(IO_ADDR + LOCAL_OFF2) == SENTINEL,
          "back on 0xFEED0000: host slot 0x%X written after the main reports, guest untouched",
          LOCAL_OFF2 / 16u);

    g_ctrl = ctrl;
    g_cdata = cdata;
    test_expect();
    test_watch();
    test_hidden();

    printf("[gcm_reports] %s (%d failed)\n", g_fail ? "FAIL" : "PASS", g_fail);
    free(vm_base);
    return g_fail ? 1 : 0;
}
