/*
 * ps3recomp - PPU <-> SPU lock-line coherence
 *
 * See spu_coherency.h for what this is for. The state here is deliberately
 * plain: a bit per 128-byte line, a small table of the SPU contexts that have
 * ever reserved one, and the lock-line spinlocks. Everything that WRITES it runs
 * with the line's lock held (the SPU's GETLLAR, the PPU's coherent store), and
 * the bitmap, whose bytes eight lines share, is written atomically. Only
 * spu_coh_is_reserved reads without the lock, which is the entire point: it is
 * on every PPU store. The one other unlocked path is a GETLLAR that re-reserves
 * a marked line (spu_coh_reserve_fast); its ordering argument is there.
 */

#include <stdlib.h>
#include "spu_coherency.h"
#include "spu_coh_bitmap.h"

#include <stdint.h>
#include <stdio.h>
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>   /* spu_coh_next_holder's scan */
#endif
#include "ps3emu/log_first.h"
#ifdef PS3_SPU_JOBCAP
#include "spu_jobcap.h"   /* SPU_JS_ADD: SPU_JOB_TIME's per-job counts */
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ===========================================================================
 * The lock-line lock
 *
 * Moved here from spu_channels.c, where it was a file-static and so could
 * serialize SPU against SPU but not SPU against PPU -- which left the PPU free
 * to write a line in the middle of a PUTLLC's compare-and-commit. Same
 * exclusion semantics, now shared. MSVC uses a bounded polite spin loop;
 * POSIX spins briefly and then parks on a mutex (see below).
 *
 * One lock per (line % 64), each on a cache line of its own. What it
 * serializes is per line: a PUTLLC's compare and commit, a locked GETLLAR, a
 * PPU or DMA store into a reserved line and its notify. Two lines never need
 * to exclude each other, and God of War: Ascension takes this lock some
 * 750,000 times a second, one acquisition in five finding it held.
 *
 * spu_lockline_lock_ea takes the stripes of a byte range, in ascending order.
 * spu_lockline_lock takes every stripe, in the same order, so no two holders
 * can deadlock; it is for what is not about one line, the rarer paths that
 * touch several, and whatever changes the registry below.
 *
 * SPU_LL_STRIPES=64 or 1 (read once) overrides SPU_LL_DEFAULT; 1 puts every
 * line on one stripe, the one lock this was.
 * ===========================================================================*/
#define SPU_LL_NSTRIPE 64u
#define SPU_LL_DEFAULT 64
/* One more lock past the stripes: spu_coh_reserve's, for the registry below. */
#define SPU_LL_REGISTRY SPU_LL_NSTRIPE

#if defined(_MSC_VER)
#include <intrin.h>
#include <windows.h>   /* SwitchToThread */
#pragma comment(lib, "Synchronization.lib")   /* WaitOnAddress, WakeByAddressSingle */
typedef struct { volatile long v; volatile long waiters; char pad_[64 - 2 * sizeof(long)]; } spu_ll_stripe;
static __declspec(align(64)) spu_ll_stripe g_ll[SPU_LL_NSTRIPE + 1];
/* Test-and-test-and-set: spin on a plain read (no cache-line ping-pong) with a
 * pause. The bare exchange loop let GH3's four idle job-policy pollers saturate
 * the line and delay every other SPU atomic -- FMOD's mixer task among them,
 * 25-40 ms at a time.
 *
 * Then park, as the pthread path below does: the owner is an ordinary host
 * thread, and with more busy threads than cores it can be preempted while it
 * holds the stripe. Spinning on (a yield every 4096 pauses) kept the waiters on
 * the cores the owner needed to run again: on a four-thread CPU God of War:
 * Ascension's audio worker sat in one run for 30-40 ms, its blocks played as
 * silence, and a higher priority for it changed nothing. So: some 2,000 pauses
 * (~10-30 us, far past a running owner's hold), then sleep in WaitOnAddress
 * until the stripe is released. The release wakes a sleeper only when one has
 * said it waits, so the uncontended path stays one exchange each way.
 * SPU_LL_PARK=0: spin only, as before. */
static int spu_ll_park_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("SPU_LL_PARK"); on = e && *e == '0' ? 0 : 1; }
    return on;
}
static inline void spu_ll_acquire(unsigned i)
{
    volatile long* l = &g_ll[i].v;
    unsigned spins = 0;
#ifdef PS3_SPU_JOBCAP
    unsigned long long paused = 0;
#endif
    while (_InterlockedExchange(l, 1)) {
        do {
            _mm_pause();
#ifdef PS3_SPU_JOBCAP
            paused++;
#endif
            if (++spins >= 2048 && spu_ll_park_on()) {
                _InterlockedIncrement(&g_ll[i].waiters);
                while (_InterlockedExchange(l, 1)) {
                    long held = 1;
                    WaitOnAddress((volatile void*)l, &held, sizeof held, 2);
                }
                _InterlockedDecrement(&g_ll[i].waiters);
                goto got;
            }
            if (spins >= 4096) { spins = 0; SwitchToThread(); }
        } while (*l);
    }
got:
#ifdef PS3_SPU_JOBCAP
    SPU_JS_ADD(SPU_JS_LOCK, 1);
    if (paused) { SPU_JS_ADD(SPU_JS_LOCK_WAIT, 1); SPU_JS_ADD(SPU_JS_LOCK_SPIN, paused); }
#endif
    ;
}
static inline void spu_ll_release(unsigned i)
{
    _InterlockedExchange(&g_ll[i].v, 0);
    if (g_ll[i].waiters) WakeByAddressSingle((void*)&g_ll[i].v);
}
#elif defined(_WIN32)
/* Non-MSVC Windows keeps the plain spin, without a pthread dependency. */
#include <stdatomic.h>
static atomic_flag g_ll[SPU_LL_NSTRIPE + 1];
static inline void spu_ll_acquire(unsigned i) { while (atomic_flag_test_and_set_explicit(&g_ll[i], memory_order_acquire)) { } }
static inline void spu_ll_release(unsigned i) { atomic_flag_clear_explicit(&g_ll[i], memory_order_release); }
#else
#include <pthread.h>
#include <time.h>
/* Every SPU reservation and every PPU coherent store takes one of these, so
 * they are acquired very often and held very briefly (a line copy and a short
 * list walk). But an owner is an ordinary host thread: with more guest
 * threads than cores it can be preempted while holding its stripe, and a bare
 * test-and-set loop then keeps every waiter spinning on a full core -- the
 * cores the owner needs to run again -- for the rest of its time slice.
 *
 * So: retry for up to 20 us, with exponentially spaced attempts so the
 * waiters do not keep pulling the lock's cache line away from its owner, and
 * then park on the mutex. A running owner releases well inside the spin; a
 * preempted one no longer costs the waiters their cores. The mutex keeps the
 * same non-recursive exclusion and acquire/release publication. */
static pthread_mutex_t g_ll[SPU_LL_NSTRIPE + 1] = { [0 ... SPU_LL_NSTRIPE] = PTHREAD_MUTEX_INITIALIZER };
static inline uint64_t spu_lockline_now_ns(void)
{
#if defined(__APPLE__)
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
#endif
}
static inline void spu_lockline_relax(void)
{
#if defined(__aarch64__)
    __asm__ __volatile__("yield");
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}
static void spu_ll_acquire(unsigned i)
{
    if (!pthread_mutex_trylock(&g_ll[i])) return;
    const uint64_t give_up = spu_lockline_now_ns() + 20000u;
    for (unsigned backoff = 16;; backoff = backoff < 1024u ? backoff * 2u : backoff) {
        for (unsigned k = 0; k < backoff; ++k) spu_lockline_relax();
        if (!pthread_mutex_trylock(&g_ll[i])) return;
        if (spu_lockline_now_ns() >= give_up) break;
    }
    if (pthread_mutex_lock(&g_ll[i])) abort();
}
static inline void spu_ll_release(unsigned i) { if (pthread_mutex_unlock(&g_ll[i])) abort(); }
#endif

/* The stripes in use, less one: 63 or 0. Every thread reads the same value, so
 * a race on the first read is harmless. */
static int s_ll_mask = -1;
static inline unsigned spu_ll_mask(void)
{
    int m = __atomic_load_n(&s_ll_mask, __ATOMIC_RELAXED);
    if (m < 0) {
        const char* e = getenv("SPU_LL_STRIPES");
        m = (e ? atoi(e) : SPU_LL_DEFAULT) == 64 ? (int)SPU_LL_NSTRIPE - 1 : 0;
        __atomic_store_n(&s_ll_mask, m, __ATOMIC_RELAXED);
    }
    return (unsigned)m;
}
static inline int spu_ll_one_line(uint32_t ea, uint32_t len)
{
    return (uint64_t)(ea & 127u) + (len ? len : 1u) <= 128u;
}

/* The stripes [ea, ea + len) touches, one bit each. */
static uint64_t spu_ll_set(uint32_t ea, uint32_t len, unsigned m)
{
    const uint64_t l0 = ea >> 7;
    const uint64_t l1 = ((uint64_t)ea + (len ? len : 1u) - 1u) >> 7;
    if (l1 - l0 >= m) return m ? ~0ull : 1ull;
    uint64_t s = 0;
    for (uint64_t l = l0; l <= l1; l++) s |= 1ull << (l & m);
    return s;
}
#if defined(_MSC_VER)
static inline unsigned spu_ll_ctz(uint64_t s) { unsigned long i; _BitScanForward64(&i, s); return (unsigned)i; }
#else
static inline unsigned spu_ll_ctz(uint64_t s) { return (unsigned)__builtin_ctzll(s); }
#endif

void spu_lockline_lock_ea(uint32_t ea, uint32_t len)
{
    const unsigned m = spu_ll_mask();
    if (spu_ll_one_line(ea, len)) { spu_ll_acquire((ea >> 7) & m); return; }
    for (uint64_t s = spu_ll_set(ea, len, m); s; s &= s - 1) spu_ll_acquire(spu_ll_ctz(s));
}
void spu_lockline_unlock_ea(uint32_t ea, uint32_t len)
{
    const unsigned m = spu_ll_mask();
    if (spu_ll_one_line(ea, len)) { spu_ll_release((ea >> 7) & m); return; }
    for (uint64_t s = spu_ll_set(ea, len, m); s; s &= s - 1) spu_ll_release(spu_ll_ctz(s));
}
void spu_lockline_lock(void)
{
    const unsigned m = spu_ll_mask();
    for (unsigned i = 0; i <= m; i++) spu_ll_acquire(i);
}
void spu_lockline_unlock(void)
{
    const unsigned m = spu_ll_mask();
    for (unsigned i = 0; i <= m; i++) spu_ll_release(i);
}

/* ===========================================================================
 * The reserved-line bitmap
 *
 * One bit per 128-byte line over the whole 32-bit guest address space: 4 MiB of
 * zero-initialized BSS, of which only the pages around addresses an SPU has
 * actually reserved are ever touched. The reference implementation scopes its
 * bitmap to the one window a single title's SPURS structures live in; this
 * runtime hands out guest memory from several disjoint regions (the ELF image,
 * the sys_memory window at 0x40000000, the raw-SPU local-store windows), and a
 * line outside a hardcoded window would be silently non-coherent, which is the
 * failure this whole file exists to remove.
 * ===========================================================================*/
#define SPU_COH_LINES       (1u << (32 - SPU_COH_LINE_SHIFT))   /* 2^25 lines */
#define SPU_COH_BITMAP_SZ   (SPU_COH_LINES / 8)                 /* 4 MiB */

static unsigned char s_coh_bitmap[SPU_COH_BITMAP_SZ];

/* g_spu_coh_bits (spu_coh_bitmap.h) stays NULL until the first GETLLAR
 * anywhere. That keeps the PPU fast path off the bitmap entirely for a title
 * that runs no SPU code, and keeps every existing test that stores through
 * vm_write* paying one compare against a hot global. Written under the lock;
 * read unlocked, where a stale NULL costs at most one missed event on the very
 * first reservation of the run. */

/* Every live virtual context may retain a reservation between scheduling
 * quanta; physical SPU count is not a bound on this set.
 *
 * A notifier walks the registry holding only its own line's stripe, so:
 *  - a context is added holding its line's stripe and the registry lock, one
 *    adder at a time, and published with a release store for walkers on other
 *    stripes;
 *  - a context is removed holding every stripe, so that no walker is left
 *    holding a pointer to it, and no adder is running.
 * Nodes are removed before their context's lifetime ends. */
typedef struct spu_coh_entry {
    spu_context* ctx;
    struct spu_coh_entry* next;
} spu_coh_entry;
static spu_coh_entry* s_coh_ctxs;
static spu_coh_watch* s_coh_watches;

/* The line each listed context reserved last, in one array the notifiers scan
 * instead of walking the list. In God of War: Ascension ~99 contexts are listed,
 * and each of ~400,000 notifies a second walked all of them -- every node and
 * every context, under the lock-line lock -- to find on average 0.13 holding
 * the written line. A hint: it is not cleared when a reservation ends, so a
 * notifier that finds its line here still asks the context (spu_coh_holds). It
 * never misses a reservation: a context stores the line before it takes one --
 * spu_coh_reserve under the lock, spu_coh_reserve_fast before its fence, the
 * same store-buffering argument as for resv_valid (below).
 *
 * A context gets a slot with its list node (coh_slot, 1-based); the slot is
 * freed with the node and reused. Slots and their owners change as the list
 * does (above); s_coh_hint is also stored by spu_coh_reserve_fast. Past SPU_COH_SLOTS
 * listed contexts the rest have no slot, and from then on the notifiers also
 * walk the list for those. */
#define SPU_COH_SLOTS 4096u
static uint32_t s_coh_hint[SPU_COH_SLOTS];
static spu_context* s_coh_slot_ctx[SPU_COH_SLOTS];
static uint32_t s_coh_nslots;       /* slots [0, s_coh_nslots) may be in use */
static int s_coh_unslotted;         /* a context was listed without a slot */

/* Read before writing, as for the bitmap: the policy modules' contexts poll
 * the same few lines, their slots share cache lines, and a store of the same
 * line would take the line away from the other SPU threads on every GETLLAR.
 * A hint already equal to the line was stored before an earlier fence. */
static inline void spu_coh_hint_set(uint32_t slot, uint32_t ea)
{
    if (__atomic_load_n(&s_coh_hint[slot - 1], __ATOMIC_RELAXED) != (ea & ~127u))
        __atomic_store_n(&s_coh_hint[slot - 1], ea & ~127u, __ATOMIC_RELAXED);
}

/* ctx's slot, assigned if it has none, or a stale one (a context copied over
 * another, as the job replay does); 0 if all are taken. Under the registry lock. */
static uint32_t spu_coh_slot_of(spu_context* ctx)
{
    const uint32_t s = ctx->coh_slot;
    if (s && s <= s_coh_nslots && s_coh_slot_ctx[s - 1] == ctx) return s;
    uint32_t free_slot = 0;
    for (uint32_t i = 0; i < s_coh_nslots; i++) {
        if (s_coh_slot_ctx[i] == ctx) { ctx->coh_slot = i + 1; return i + 1; }
        if (!s_coh_slot_ctx[i] && !free_slot) free_slot = i + 1;
    }
    if (!free_slot && s_coh_nslots < SPU_COH_SLOTS) free_slot = s_coh_nslots + 1;
    if (free_slot) {
        __atomic_store_n(&s_coh_hint[free_slot - 1], 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&s_coh_slot_ctx[free_slot - 1], ctx, __ATOMIC_RELEASE);
        if (free_slot > s_coh_nslots) __atomic_store_n(&s_coh_nslots, free_slot, __ATOMIC_RELEASE);
    }
    ctx->coh_slot = free_slot;
    return free_slot;
}

/* Free every slot of ctx. Holding every stripe. */
static void spu_coh_slot_free(const spu_context* ctx)
{
    for (uint32_t i = 0; i < s_coh_nslots; i++) {
        if (s_coh_slot_ctx[i] != ctx) continue;
        s_coh_slot_ctx[i] = NULL;
        __atomic_store_n(&s_coh_hint[i], 0u, __ATOMIC_RELAXED);
    }
    while (s_coh_nslots && !s_coh_slot_ctx[s_coh_nslots - 1]) s_coh_nslots--;
}

unsigned long g_spu_lr_raise = 0;

void spu_coh_reserve(spu_context* ctx, uint32_t ea)
{
    /* Read before writing. The kernel reserves the same few lines over and
     * over, and a store of the same value still takes the cache line away
     * from every other core: each PPU store then missed on the pointer and on
     * the bitmap byte. */
    uint32_t line = ea >> SPU_COH_LINE_SHIFT;
    const unsigned char bit = (unsigned char)(1u << (line & 7));
    /* Atomic: the caller holds only its own line's stripe, and eight lines
     * share a byte. A lost bit would leave a reserved line PPU stores do not see. */
    if (!(__atomic_load_n(&s_coh_bitmap[line >> 3], __ATOMIC_RELAXED) & bit))
        __atomic_fetch_or(&s_coh_bitmap[line >> 3], bit, __ATOMIC_SEQ_CST);
    if (!g_spu_coh_bits)
        g_spu_coh_bits = s_coh_bitmap;

    if (!ctx) return;
    /* Already listed, in a slot of its own: only the hint. No other thread adds
     * or removes this context while it is reserving. */
    if (__atomic_load_n(&ctx->coh_listed, __ATOMIC_RELAXED)) {
        const uint32_t own = ctx->coh_slot;
        if (own && own <= SPU_COH_SLOTS &&
            __atomic_load_n(&s_coh_slot_ctx[own - 1], __ATOMIC_RELAXED) == ctx) {
            spu_coh_hint_set(own, ea);
            return;
        }
    }
    spu_ll_acquire(SPU_LL_REGISTRY);
    int listed = 0;
    for (spu_coh_entry* entry = s_coh_ctxs; entry; entry = entry->next)
        if (entry->ctx == ctx) { listed = 1; break; }
    if (!listed) {
        spu_coh_entry* entry = (spu_coh_entry*)malloc(sizeof(*entry));
        if (!entry) {
            fprintf(stderr, "[spu-coh] cannot register reservation holder %p\n", (void*)ctx);
            fflush(stderr);
            abort(); /* A missed holder loses invalidation events, including ABA. */
        }
        entry->ctx = ctx;
        entry->next = s_coh_ctxs;
        __atomic_store_n(&s_coh_ctxs, entry, __ATOMIC_RELEASE);
    }
    /* The line goes into the slot the notifiers scan before the caller takes
     * the reservation; it holds the lock until then. */
    const uint32_t slot = spu_coh_slot_of(ctx);
    if (slot) {
        spu_coh_hint_set(slot, ea);
    } else if (!s_coh_unslotted) {
        s_coh_unslotted = 1;
        fprintf(stderr, "[spu-coh] more than %u reservation holders: the rest are walked\n",
                SPU_COH_SLOTS);
    }
    __atomic_store_n(&ctx->coh_listed, 1, __ATOMIC_RELAXED);
    spu_ll_release(SPU_LL_REGISTRY);
}

void spu_coh_watch_add(spu_coh_watch* watch, uint32_t ea,
                       void (*wake)(void*), void* opaque)
{
    /* Arming the existing bitmap makes PPU stores/CAS and MFC writes use
     * the same serialized commit/notify path as SPU reservations. */
    spu_coh_reserve(NULL, ea);
    watch->line = ea & ~127u;
    watch->wake = wake;
    watch->opaque = opaque;
    watch->next = s_coh_watches;
    s_coh_watches = watch;
}

void spu_coh_watch_remove(spu_coh_watch* watch)
{
    for (spu_coh_watch** link = &s_coh_watches; *link; link = &(*link)->next) {
        if (*link != watch) continue;
        *link = watch->next;
        watch->next = NULL;
        return;
    }
}

static void spu_coh_wake_watches(uint32_t line)
{
    for (spu_coh_watch* w = s_coh_watches; w; w = w->next)
        if (w->line == line) w->wake(w->opaque);
}

/* Drop a context from the reserving set.
 *
 * There was no way to do this, and the contexts that most need it are
 * TRANSIENT: spu_run_lifted_job_abi runs each job on a STACK-LOCAL
 * spu_context, which registered itself here on its first reservation and then
 * returned. The entry outlived the object, so spu_coh_notify_write walked a
 * dangling pointer -- reading resv_valid, writing event_status and calling
 * spu_ch_wake on reclaimed stack. Undefined behaviour, and observable: Guitar
 * Hero III showed THREE live-looking contexts for one dispatch, stealing each
 * other`s reservations, with every PUTLLC failing "no reservation". */
void spu_coh_unregister(spu_context* ctx)
{
    if (!ctx) return;
    /* Holding every stripe: a walker of s_coh_ctxs holds its line's, and a
     * notifier that loaded this pointer just before removal would
     * otherwise go on dereferencing it after the job returned and its stack
     * (or its whole async thread) was gone. GH3 at -O2 crashed that way in
     * spu_coh_notify_write, reading a freed thread stack. */
    spu_lockline_lock();
    for (spu_coh_entry** link = &s_coh_ctxs; *link; link = &(*link)->next) {
        if ((*link)->ctx != ctx) continue;
        spu_coh_entry* entry = *link;
        *link = entry->next;
        free(entry);
        break;
    }
    spu_coh_slot_free(ctx);
    ctx->coh_slot = 0;
    __atomic_store_n(&ctx->coh_listed, 0, __ATOMIC_RELAXED);
    spu_lockline_unlock();
}

/* Drop every registered context that lies in [lo, hi) -- a host thread's
 * stack, called as that thread exits. A stack-local context still registered
 * then has leaked past its unregister; the next walker would read an unmapped
 * stack (GH3 at the end of a Havok task: spu_coh_notify_write faulting).
 * ponytail: safety net that also names the leak; find the path that skips
 * spu_coh_unregister if it keeps firing. */
void spu_coh_forget_range(uintptr_t lo, uintptr_t hi)
{
    spu_lockline_lock();
    for (spu_coh_entry** link = &s_coh_ctxs; *link;) {
        spu_coh_entry* entry = *link;
        uintptr_t c = (uintptr_t)entry->ctx;
        if (c >= lo && c < hi) {
            static int _n = 0;
            if (PS3_LOG_FIRST(_n, 16))
                fprintf(stderr, "[spu-coh] leaked ctx %p (img=%d) dropped at thread exit\n",
                        (void*)c, entry->ctx->image_id);
            *link = entry->next;
            free(entry);
        } else {
            link = &entry->next;
        }
    }
    for (uint32_t i = 0; i < s_coh_nslots; i++) {
        const uintptr_t c = (uintptr_t)s_coh_slot_ctx[i];
        if (c >= lo && c < hi) spu_coh_slot_free((const spu_context*)c);
    }
    spu_lockline_unlock();
}

int spu_coh_is_reserved(uint32_t addr)
{
    return spu_coh_line_reserved(addr);
}

/* The bitmap, published from now on, for code that keeps its address (PPU_MM_LEAN). */
const unsigned char* spu_coh_bits_publish(void)
{
    g_spu_coh_bits = s_coh_bitmap;
    return s_coh_bitmap;
}

/* A DMA PUT is issued BY an SPU, and hardware does not take that SPU's own
 * reservation away for its own MFC write -- the MFC is part of the same SPE.
 * Our notify had no way to say "everyone but me", so an SPU that reserved a
 * line and then DMA'd a buffer overlapping it killed its own reservation and
 * its next PUTLLC could never succeed. Guitar Hero III's job policy module
 * livelocks exactly there: 16 million atomic ops on one line, every PUTLLC
 * failing for "no reservation", 600k of them self-inflicted.
 *
 * The PUTLLC path already guards this case by dropping its own reservation
 * before notifying; this gives the DMA path the same ability. */
/* ppu_loader.cpp, when linked. The loader is compiled per game, so the host,
 * the fixtures and any build without it have no PPU reservations to break.
 * POSIX: a weak no-op definition the loader's overrides (a weak undefined
 * reference is not enough: ld64 only lets those stay unresolved for dylib
 * symbols). link.exe/lld-link: the linker's own default (see ppu_gcm_pump in
 * ppu_loader.cpp). */
#if defined(_MSC_VER)
void ppu_resv_break_line(uint32_t ea);
void ppu_resv_break_line_absent(uint32_t ea) { (void)ea; }
#pragma comment(linker, "/alternatename:ppu_resv_break_line=ppu_resv_break_line_absent")
#else
__attribute__((weak)) void ppu_resv_break_line(uint32_t ea) { (void)ea; }
#endif

/* ===========================================================================
 * GETLLAR without the lock-line lock
 *
 * Every SPURS policy module polls its workload lines with GETLLAR, so taking
 * the one global lock for each poll serialized every SPU on a 128-byte copy.
 * A poll is almost always a context that already holds a node in s_coh_ctxs
 * re-reading a line that is already marked, and for that case the lock buys
 * nothing the reservation itself does not:
 *
 *   reader (spu_coh_reserve_fast + caller)    writer (any notifier caller)
 *     resv_valid = 0, resv_ea = ea,             store the new line data
 *     resv_valid = 1                            spu_coh_writer_fence()
 *     seq_cst fence                             load resv_valid / resv_ea
 *     copy the line                             if they cover the line:
 *                                                 LR, resv_valid = 0
 *
 * This is the store-buffering (Dekker) shape: with a seq_cst fence between the
 * store and the load on both sides, the two fences are ordered, so at least
 * one side sees the other. Either the reader's copy already holds the write
 * (an ordinary GETLLAR after the store), or the writer sees the reservation
 * and ends it -- the reader may then hold a stale or torn copy, but its
 * PUTLLC fails and it has SPU_EVENT_LR, exactly as for a write landing just
 * after a locked GETLLAR. A writer that loads stale resv_valid/resv_ea is one
 * whose fence came first, so the copy already holds its data; at worst it
 * ends the new reservation spuriously. What the reader gives up is a copy
 * atomic against a writer's multi-store critical section, but such a copy is
 * always followed by that writer's notify, so the reservation is ended.
 *
 * Two preconditions keep every writer of the line on that right-hand side:
 *  - the line is already marked. Marks are never cleared, so every store path
 *    that checks spu_coh_is_reserved takes the notifier for this line.
 *  - ctx is already in s_coh_ctxs (coh_listed). The node and its slot were
 *    published by an earlier GETLLAR of this same thread, before this one's
 *    fence, so any writer whose fence comes after it finds them.
 * Anything else takes the lock and spu_coh_reserve as before.
 *
 * Writers still hold the line's stripe, so they stay serialized with each
 * other and with PUTLLC's compare-and-commit; only the reader stopped
 * waiting. resv_valid and resv_ea are accessed atomically on both sides of
 * the race; everything else about a reservation is still only touched by the
 * owning thread or under the lock.
 * ===========================================================================*/
static inline void spu_coh_writer_fence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

static inline int spu_coh_holds(const spu_context* c, uint32_t line)
{
    return __atomic_load_n(&c->resv_valid, __ATOMIC_RELAXED) &&
           (__atomic_load_n(&c->resv_ea, __ATOMIC_RELAXED) & ~127u) == line;
}

/* The next context that holds a reservation on line, or NULL: the slots from
 * *i whose hint is the line, then (only if some context has no slot) the
 * listed contexts without one, from *e. Holding the line's stripe. */
static inline spu_context* spu_coh_next_holder(uint32_t line, uint32_t* i, spu_coh_entry** e)
{
    const uint32_t n = __atomic_load_n(&s_coh_nslots, __ATOMIC_ACQUIRE);
#if defined(__SSE2__) || defined(_M_X64)
    /* Four hints a compare: ~99 slots in God of War: Ascension, scanned at each of ~400,000 notifies a
     * second, 1.2% of EDGE's samples one at a time. Each 4-byte hint is read whole, as the relaxed load
     * below reads it. With the runtime's switches off by turns (g_spu_rt_turn), one at a time. */
    if (spu_rt_on(SPU_RT_COH)) {
        const __m128i want = _mm_set1_epi32((int)line);
        while (*i < n) {
            const uint32_t k = *i;
            if (k + 4u > n) {
                *i = k + 1u;
                if (__atomic_load_n(&s_coh_hint[k], __ATOMIC_RELAXED) != line) continue;
                spu_context* c = __atomic_load_n(&s_coh_slot_ctx[k], __ATOMIC_ACQUIRE);
                if (c && spu_coh_holds(c, line)) return c;
                continue;
            }
            unsigned m = (unsigned)_mm_movemask_ps(_mm_castsi128_ps(
                _mm_cmpeq_epi32(_mm_loadu_si128((const __m128i*)&s_coh_hint[k]), want)));
            *i = k + 4u;
            while (m) {
                const unsigned j = (unsigned)__builtin_ctz(m);
                m &= m - 1u;
                spu_context* c = __atomic_load_n(&s_coh_slot_ctx[k + j], __ATOMIC_ACQUIRE);
                if (c && spu_coh_holds(c, line)) { *i = k + j + 1u; return c; }
            }
        }
    }
#endif
    while (*i < n) {
        const uint32_t k = (*i)++;
        if (__atomic_load_n(&s_coh_hint[k], __ATOMIC_RELAXED) != line) continue;
        spu_context* c = __atomic_load_n(&s_coh_slot_ctx[k], __ATOMIC_ACQUIRE);
        if (c && spu_coh_holds(c, line)) return c;
    }
    if (!s_coh_unslotted) return NULL;
    while (*e) {
        spu_context* c = (*e)->ctx;
        *e = (*e)->next;
        if (c && !c->coh_slot && spu_coh_holds(c, line)) return c;
    }
    return NULL;
}

int spu_coh_reserve_fast(spu_context* ctx, uint32_t ea)
{
    if (!ctx || !__atomic_load_n(&ctx->coh_listed, __ATOMIC_RELAXED) ||
        !spu_coh_is_reserved(ea))
        return 0;
    /* A context copied over another (the job replay) can carry a slot that is
     * not its own; the lock path gives it one. */
    const uint32_t slot = ctx->coh_slot;
    if (!slot || slot > SPU_COH_SLOTS || s_coh_slot_ctx[slot - 1] != ctx)
        return 0;
    /* Retire any older reservation before retargeting it. The fence is what
     * the argument above rests on; the line goes into the notifiers' hint
     * array before it. */
    __atomic_store_n(&ctx->resv_valid, 0, __ATOMIC_RELAXED);
    spu_coh_hint_set(slot, ea);
    __atomic_store_n(&ctx->resv_ea, ea, __ATOMIC_RELAXED);
    __atomic_store_n(&ctx->resv_valid, 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return 1;
}

void spu_coh_notify_write_except(uint32_t ea, const void* self)
{
    uint32_t line = ea & ~127u;
    ppu_resv_break_line(ea);
    spu_coh_writer_fence();
    spu_coh_wake_watches(line);
    uint32_t ci = 0;
    spu_coh_entry* ce = __atomic_load_n(&s_coh_ctxs, __ATOMIC_ACQUIRE);
    for (spu_context* c; (c = spu_coh_next_holder(line, &ci, &ce)) != NULL;) {
        if ((const void*)c == self) continue;
        SPU_EVENT_SET(c, SPU_EVENT_LR);
        __atomic_store_n(&c->resv_valid, 0, __ATOMIC_RELAXED);
        g_spu_lr_raise++;
        spu_ch_wake(c);
    }
}

/* SPU_COH_STATS=1: what a notify's walk finds, every 2^20 notifies -- the
 * contexts walked, how many hold a reservation on any line, how many on the
 * written one, and the lines written most. Under the lock-line lock, as the
 * walk is. To size a cheaper walk; off, it costs one test. */
static int s_coh_stats = -1;
static SPU_NOINLINE_COLD void spu_coh_stats(uint32_t line)
{
    static unsigned long long n, walked, holding, matched;
    enum { TOP = 64 };
    static uint32_t top_line[TOP]; static unsigned long long top_n[TOP];
    n++;
    for (spu_coh_entry* e = s_coh_ctxs; e; e = e->next) {
        if (!e->ctx) continue;
        walked++;
        if (__atomic_load_n(&e->ctx->resv_valid, __ATOMIC_RELAXED)) holding++;
        if (spu_coh_holds(e->ctx, line)) matched++;
    }
    int k = (int)((line >> 7) % TOP);
    if (top_line[k] != line && top_n[k]) { if (--top_n[k] == 0) top_line[k] = line; }
    else { top_line[k] = line; top_n[k]++; }
    if ((n & ((1ull << 20) - 1)) == 0) {
        fprintf(stderr, "[spu-coh] %llu notifies: %.1f contexts walked, %.2f holding a reservation, "
                "%.3f on the written line; hot lines:", n, (double)walked / (double)n,
                (double)holding / (double)n, (double)matched / (double)n);
        for (int r = 0; r < 6; r++) {
            int b = -1; for (int i = 0; i < TOP; i++) if (top_n[i] && (b < 0 || top_n[i] > top_n[b])) b = i;
            if (b < 0) break;
            fprintf(stderr, " 0x%08X", top_line[b]); top_n[b] = 0;
        }
        fprintf(stderr, "\n");
        n = walked = holding = matched = 0;
    }
}

void spu_coh_notify_write(uint32_t ea)
{
    uint32_t line = ea & ~127u;
    ppu_resv_break_line(ea);
    spu_coh_writer_fence();
    spu_coh_wake_watches(line);
    if (__builtin_expect(s_coh_stats != 0, 0)) {
        if (s_coh_stats < 0) s_coh_stats = getenv("SPU_COH_STATS") ? 1 : 0;
        if (s_coh_stats) spu_coh_stats(line);
    }
    uint32_t ci = 0;
    spu_coh_entry* ce = __atomic_load_n(&s_coh_ctxs, __ATOMIC_ACQUIRE);
    for (spu_context* c; (c = spu_coh_next_holder(line, &ci, &ce)) != NULL;) {
        {
            SPU_EVENT_SET(c, SPU_EVENT_LR);
            __atomic_store_n(&c->resv_valid, 0, __ATOMIC_RELAXED);   /* reservation lost, PUTLLC must fail */
            /* SPU_PUTLLC_WHY=1: name the agent that killed it. A PUTLLC that
             * always fails for "no reservation" is useless without knowing who
             * took it away -- a peer SPU, or the PPU committing to the line. */
            { static int s_w = -1;
              if (s_w < 0) s_w = getenv("SPU_PUTLLC_WHY") ? 1 : 0;
              if (s_w) { static unsigned long long n;
                  if ((++n % 200000) == 1)
                      fprintf(stderr, "[resv-lost] %llu: line 0x%08X taken from img=%d ctx=%p\n",
                              n, line, c->image_id, (void*)c); } }
            g_spu_lr_raise++;
            /* The event_status store has to be visible before the wake. The
             * waiter re-polls its predicate on a timeout as well, so a
             * straggling store costs latency and not the wakeup itself. */
            spu_ch_wake(c);
        }
    }
}

#ifdef __cplusplus
}
#endif
