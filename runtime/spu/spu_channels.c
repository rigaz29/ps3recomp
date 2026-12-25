/*
 * ps3recomp - SPU channel + indirect-branch runtime glue
 *
 * Implements the externs the SPU lifter (tools/spu_lifter.py) emits:
 *   - spu_rdch / spu_rchcnt / spu_wrch : SPU channel access. MFC channels are
 *     routed to the DMA engine (spu_dma.h); mailboxes, signal notification,
 *     events and the decrementer use the spu_context channel fields.
 *   - spu_indirect_branch : resolves ctx->pc to a lifted spu_func_* via a
 *     registry that generated code populates by calling spu_recomp_register().
 *
 * The MFC engine state is kept per spu_context here (spu_context.h does not
 * embed one), in a small lazily-populated registry.
 */

#include "spu_dma.h"
#include "spu_jobcap.h"     /* SPU_JOB_CAPTURE / SPU_JOB_REPLAY */
#include "spu_coherency.h" /* lock-line lock + PPU-write coherence bitmap */
#include "spu_helpers.h"   /* spu_splat_u32 / spu_ls_read128 (SMC microstep) */
#include "spu_lockstep.h"
#include "spu_interp.h"    /* spu_lifted_fn / spu_lifted_lookup -- defined below */
#include "ps3emu/ps3_ftrace.h"
#include "ps3emu/commit_hooks.h"
#include "spu_overlay_residency.h"
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <setjmp.h>
/* setjmp/longjmp also save and restore the signal mask on POSIX: one
 * sigprocmask system call per halt, stack reset or task resume. These frames
 * never cross a signal handler, so the mask is the same at both ends. */
#if defined(_WIN32)
#define SPU_SETJMP(env) setjmp(env)
#define SPU_LONGJMP(env, v) longjmp(env, v)
#else
#define SPU_SETJMP(env) _setjmp(env)
#define SPU_LONGJMP(env, v) _longjmp(env, v)
#endif
#ifndef _WIN32
#include <sched.h>   /* sched_yield */
#endif
#include <time.h>
#include "../platform/win32_compat.h"
#include "ps3emu/log_first.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The SPU decrementer ticks at the PS3 timebase, 79.8 MHz -- the same clock
 * sys_time_get_timebase_frequency reports to the PPU. Titles calibrate real
 * delays against it, so the rate has to be right, not merely non-zero. */
#define SPU_DECREMENTER_HZ  79800000ull

static uint64_t spu_host_ns(void)
{
#ifdef _WIN32
    static LARGE_INTEGER s_freq;
    LARGE_INTEGER c;
    if (!s_freq.QuadPart) QueryPerformanceFrequency(&s_freq);
    QueryPerformanceCounter(&c);
    /* Split the divide to keep the multiply from overflowing: QPC counters are
     * large enough that (count * 1e9) wraps a u64 within hours of uptime. */
    return (uint64_t)(c.QuadPart / s_freq.QuadPart) * 1000000000ull
         + (uint64_t)(c.QuadPart % s_freq.QuadPart) * 1000000000ull
           / (uint64_t)s_freq.QuadPart;
#elif defined(__APPLE__)
    /* SPU_RdDec reads this on every decrementer read. Darwin builds
     * CLOCK_MONOTONIC from gettimeofday and the boot time, at microsecond
     * resolution; CLOCK_MONOTONIC_RAW is the mach continuous-time counter in
     * nanoseconds, at about half the cost. Both are monotonic, count across
     * sleep and start from an arbitrary origin, and the decrementer only ever
     * subtracts two readings of this one function. */
    return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

/* The decrementer's clock: a stamp (ctx->dec_base_ns) and what has passed since it, in ticks.
 * On Windows the time stamp counter itself, which every CPU this build runs on (AVX2) keeps
 * constant and in step: QueryPerformanceCounter took ~150 ns here, five times a job. Its rate
 * comes from 10 ms of QueryPerformanceCounter, the first time it is asked for. */
#ifdef _WIN32
static inline uint64_t spu_dec_now(void) { return __rdtsc(); }
static inline uint32_t spu_dec_ticks(uint64_t counts)
{
    static volatile uint64_t s_ticks_per_count;   /* 32.32 */
    uint64_t m = s_ticks_per_count;
    if (!m) {
        LARGE_INTEGER f, c0, c1;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&c0);
        const uint64_t t0 = __rdtsc();
        do QueryPerformanceCounter(&c1); while (c1.QuadPart - c0.QuadPart < f.QuadPart / 100);
        const uint64_t tsc_hz = (uint64_t)((double)(__rdtsc() - t0) * (double)f.QuadPart /
                                           (double)(c1.QuadPart - c0.QuadPart));
        s_ticks_per_count = m = (SPU_DECREMENTER_HZ << 32) / tsc_hz;
    }
    return (uint32_t)((counts * m) >> 32);
}
#else
static inline uint64_t spu_dec_now(void) { return spu_host_ns(); }
static inline uint32_t spu_dec_ticks(uint64_t ns)
{
    /* Split seconds from the remainder before scaling: ns * 79.8M overflows 64 bits 231 s
     * after the stamp. */
    return (uint32_t)((ns / 1000000000ull) * SPU_DECREMENTER_HZ +
                      ((ns % 1000000000ull) * SPU_DECREMENTER_HZ) / 1000000000ull);
}
#endif

/* ---------------------------------------------------------------------------
 * Clean SPU job abort (longjmp). The `br .` halt idiom and other terminal
 * spins can't be escaped by setting a status flag (lifted code never checks
 * it), so spu_halt() longjmps back to spu_run_with_halt() in the dispatcher.
 * -----------------------------------------------------------------------*/
#if defined(_MSC_VER)
#  define SPU_TLS __declspec(thread)
#else
#  define SPU_TLS __thread
#endif
/* Called after an SPU atomic commits a 128-byte line, with the lock-line lock
 * released. cellSpurs sets it so a PPU blocked in cellSpursEventFlagWait wakes
 * when a task sets the flag, instead of on its next 2 ms poll. */
void (*g_spu_line_commit_hook)(uint32_t line) = 0;
/* PS3_FT_LINE: words whose line's atomic commits go into the trace, set at
 * run time by whoever knows the addresses (ps3_ft_watch_word). */
#define PS3_FT_WORDS_MAX 32
static volatile uint32_t s_ft_words[PS3_FT_WORDS_MAX];
static volatile int s_ft_nwords;
void ps3_ft_line_note(uint32_t line, uint32_t who);
void ps3_ft_watch_word(uint32_t ea)
{
    g_ps3_ft_line_hook = ps3_ft_line_note;   /* the PPU's commits come through it */
    const int n = __atomic_load_n(&s_ft_nwords, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n; i++) if (s_ft_words[i] == ea) return;
    if (n < PS3_FT_WORDS_MAX) { s_ft_words[n] = ea; __atomic_store_n(&s_ft_nwords, n + 1, __ATOMIC_RELEASE); }
}
/* A committed atomic write to `line`; who as PS3_FT_LINE describes. */
void ps3_ft_line_note(uint32_t line, uint32_t who)
{
    const int n = __atomic_load_n(&s_ft_nwords, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n; i++) {
        const uint32_t ea = s_ft_words[i];
        if ((ea & ~127u) != line) continue;
        uint32_t v; memcpy(&v, vm_base + ea, 4);
        const uint64_t t = ps3_ft_now();
        ps3_ft_span(PS3_FT_LINE, who, ea, __builtin_bswap32(v), t, t);
    }
}
static uint32_t spu_ft_who(const spu_context* ctx)
{
    if (ctx->policy_mode)   /* the kernel context keeps the workload at LS 0x1DC */
        return 0x10000u | ((uint32_t)ctx->ls[0x1DC] << 24 | (uint32_t)ctx->ls[0x1DD] << 16 |
                           (uint32_t)ctx->ls[0x1DE] << 8 | ctx->ls[0x1DF]);
    return 0x20000u | ctx->spu_id;
}
/* spu_workload.c: wakes tasks parked in WAIT_SIGNAL on that line's taskset. */
void spu_taskset_line_committed(uint32_t line);
volatile int g_spu_rt_turn = 1;      /* spu_context.h */
spu_get_hook_fn g_spu_get_hook;       /* spu_dma.h: set by a program before the guest runs */
/* SPU_RT_TURNS=<ovl,coh,lift>: which of the runtime's switches follow the turns, so that one is measured
 * alone; every one unless set (spu_context.h). */
int spu_rt_follows(int which)
{
    static int m = -1;
    if (m < 0) {
        const char* e = getenv("SPU_RT_TURNS");
        int v = e ? 0 : 7;
        if (e && strstr(e, "ovl")) v |= SPU_RT_OVL;
        if (e && strstr(e, "coh")) v |= SPU_RT_COH;
        if (e && strstr(e, "lift")) v |= SPU_RT_LIFT;
        m = v;
    }
    return (m & which) != 0;
}
/* SPU_LS_WATCH=0x1BE80[,0x927D80...]: watch up to 4 16-byte LS lines (reads
 * and writes) in every SPU image. See spu_ls_watch_hit2 for the fast path. */
#define SPU_WATCH_MAX 4
int g_spu_ls_watch_n = -1;
static unsigned s_spu_ls_watch[SPU_WATCH_MAX];
unsigned* spu_ls_watch_list(int* out_n)
{
    if (g_spu_ls_watch_n < 0) {
        int n = 0; const char* e = getenv("SPU_LS_WATCH");
        while (e && *e && n < SPU_WATCH_MAX) {
            s_spu_ls_watch[n++] = (unsigned)strtoul(e, (char**)&e, 0) & ~0xFu;
            while (*e == ',' || *e == ' ') e++;
        }
        g_spu_ls_watch_n = n;
    }
    *out_n = g_spu_ls_watch_n;
    return s_spu_ls_watch;
}
void spu_ls_watch_slow(uint32_t lsa, int is_write, const uint8_t* p, uint32_t pc, uint32_t lr)
{
    int n; spu_ls_watch_list(&n);
    if (!n) return;
    uint32_t a = lsa & (SPU_LS_MASK & ~0xFu);
    for (int i = 0; i < g_spu_ls_watch_n; i++) {
        if (s_spu_ls_watch[i] == a) {
            fprintf(stderr, "[spu-watch %s 0x%05X pc=0x%05X lr=0x%05X] "
                "%02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X\n",
                is_write ? "WR" : "rd", a, pc, lr,
                p[0],p[1],p[2],p[3], p[4],p[5],p[6],p[7],
                p[8],p[9],p[10],p[11], p[12],p[13],p[14],p[15]);
            fflush(stderr);
            break;
        }
    }
}

static SPU_TLS jmp_buf s_spu_halt_env;
static SPU_TLS int     s_spu_halt_armed = 0;

/* Call right after a setjmp returned 0. On 64-bit Windows longjmp unwinds every
 * host frame between it and its setjmp (RtlUnwindEx, a function-table lookup
 * and a virtual unwind per frame), several microseconds per jump; with the
 * buffer's Frame zeroed it restores the registers directly. These jumps --
 * a halt back to spu_run_with_halt, an iret back to the drain loop that took
 * the interrupt -- only cross C frames of this runtime and of lifted code,
 * which have no destructors or __finally blocks to run. SPU_LONGJMP_UNWIND=1
 * keeps the unwinding jump. */
void spu_jmp_no_unwind(void* env)
{
#if defined(_WIN64) && defined(_MSC_VER)
    static int s_unwind = -1;
    if (s_unwind < 0) s_unwind = getenv("SPU_LONGJMP_UNWIND") ? 1 : 0;
    if (!s_unwind) ((_JUMP_BUFFER*)env)->Frame = 0;
#else
    (void)env;
#endif
}

/* A non-local return replaces the old host call chain without changing
 * any architectural registers, local store, or pending guest work. */
void spu_restart_dispatch(spu_context* ctx)
{
    g_spu_trampoline_fn = 0;
    if (SPU_JOBCAP_ON(2))
        spu_jobcap_restart(ctx);   /* SPU_JOB_REPLAY: the replay is the driver; does not return */
    if (s_spu_halt_armed) SPU_LONGJMP(s_spu_halt_env, 2);
    fprintf(stderr, "[spu] non-local return outside execution driver at 0x%05X\n", ctx->pc);
    ctx->status = SPU_STATUS_STOPPED_BY_HALT;
}

/* SPU->PPU outbound-mailbox delivery hook. The SPU writing WrOutMbox /
 * WrOutIntrMbox must wake PPU code blocked on the SPURS event queue bound to
 * the SPU thread group (e.g. cellSpursInitialize). lv2_register.c installs a
 * handler that maps spu_group_id -> connected event queue and pushes an event.
 * NULL until installed (plain SPU jobs with no PPU listener stay a no-op). */
int (*g_spu_user_event_hook)(spu_context*, uint32_t) = NULL;
void (*g_spu_out_mbox_hook)(uint32_t group_id, uint32_t spu_id,
                            int is_intr, uint32_t value) = 0;

/* Every MFC PUT an SPU completes, if anyone is listening. Installed by the GCM
 * layer (libs/video/cellGcmSys.c), which needs it to find the RSX pushbuffer:
 * a title whose SPUs build the command stream never tells libgcm where that
 * stream is, so the only evidence is the DMA that writes it. NULL until
 * installed, so a title with no SPU-built FIFO pays nothing. */
void (*g_spu_put_hook)(uint32_t ea, uint32_t size) = 0;

void spu_halt(spu_context* ctx)
{
    if (SPU_JOBCAP_ON(1))
        spu_jobcap_abandon("stop");   /* the record cannot hold what follows */
    /* Register/context dump at halt-asserts: the WWS job's parameter guard
     * (heqi 0x1650 in job_wws_7BD900) checks (r12 bit0) & (r9 16-aligned) &
     * (r15 != 0) -- job descriptor/ABI values our execute path must supply.
     * Dump the low registers + the job's parameter area so a firing assert
     * names exactly which input is wrong. */
    { static int _n = 0;
      if (_n < 6 && ctx->status == SPU_STATUS_STOPPED_BY_HALT) { _n++;
        fprintf(stderr, "[spu-halt] img=%d pc=0x%05X regs:", ctx->image_id,
                ctx->pc & SPU_LS_MASK);
        for (int r = 3; r <= 16; r++)
            fprintf(stderr, " r%d=%08X", r, ctx->gpr[r]._u32[0]);
        fprintf(stderr, " r80=%08X r85=%08X\n",
                ctx->gpr[80]._u32[0], ctx->gpr[85]._u32[0]);
        fflush(stderr);
      } }
    if (s_spu_halt_armed) { s_spu_halt_armed = 0; SPU_LONGJMP(s_spu_halt_env, 1); }
}

/* Diagnostic: dump the taskset-policy scheduler's working tables (LS 0x2700..)
 * at func_00000E60 entry, to reverse why it computes "no runnable task". Env
 * YDKJ_E60. Called from the lifted taskset policy. */
void spu_dbg_e60(spu_context* ctx)
{
    static int s_e = -1; if (s_e < 0) s_e = getenv("YDKJ_E60") ? 1 : 0;
    if (!s_e) return;
    static int _d = 0; if (!PS3_LOG_FIRST(_d, 6)) return;
    const uint8_t* L = ctx->ls;
    #define RD(o) (((uint32_t)L[(o)]<<24)|((uint32_t)L[(o)+1]<<16)|((uint32_t)L[(o)+2]<<8)|L[(o)+3])
    fprintf(stderr, "[E60] r20=%08X r24=%08X | run2700=%08X ready2710=%08X pend2720=%08X en2730=%08X sig2740=%08X wait2750=%08X x2770=%08X\n",
            ctx->gpr[20]._u32[0], ctx->gpr[24]._u32[0],
            RD(0x2700), RD(0x2710), RD(0x2720), RD(0x2730), RD(0x2740), RD(0x2750), RD(0x2770));
    #undef RD
    fflush(stderr);
}

/* SPU `stop` / stop-and-signal. A real SPU stop HALTS the core; the previous
 * lifted emission only did `status=...; return;`, which unwound ONE frame and
 * let the caller's service loop keep running -- so a SPURS policy doing
 * stop-and-signal in a loop spun millions of times instead of yielding. Halt the
 * host SPU thread (longjmp to spu_run_with_halt) so the job stops AT the stop,
 * with ctx->status + the outbound mailbox value available for the dispatcher to
 * service. Env YDKJ_STOP_NOHALT restores the old (looping) behavior for A/B. */
void spu_stop(spu_context* ctx)
{
    if (SPU_JOBCAP_ON(1))
        spu_jobcap_abandon("stop");   /* the record cannot hold what follows */
    /* A lifted `stop` sets status and RETURNS to its caller -- for a SPURS
     * policy this is stop-and-signal: it returns up into the kernel/policy
     * service loop, which continues (i.e. the SPU "resumes" past the stop). That
     * resume-by-return behavior is correct; the previous spin was caused by the
     * lack of (a) a PPU listener for the outbound mailbox and (b) mailbox
     * backpressure -- both handled in the channel write path, not here. So by
     * default DO NOT halt. Env YDKJ_STOP_HALT forces a hard halt (longjmp) for
     * A/B experiments (it makes the kernel terminate, which the game restarts). */
    static int s_halt = -1;
    if (s_halt < 0) s_halt = getenv("YDKJ_STOP_HALT") ? 1 : 0;
    ctx->status = SPU_STATUS_STOPPED_BY_STOP;
    if (s_halt) spu_halt(ctx);
}

/* SPU_FLOAT_RZ=1: SPU code runs with FPCR at round toward zero with flush-to-zero, so the
 * single-precision helpers take their native form (spu_helpers.h, spu__nv_rz). The mode is set
 * on entry to spu_run_with_halt and the caller's FPCR is put back on the way out: a run can
 * happen synchronously on a PPU thread (a workload dispatched from the PPU caller), whose
 * lifted floating point must keep round to nearest with denormals. Double precision restores
 * the default around itself inside a run. arm64, and x86-64 with MXCSR (the AVX2 forms; the
 * scalar ones the interpreter uses are exact in either mode); elsewhere the exact forms always
 * run. Returns the FPCR (MXCSR) to restore, or ~0 when nothing was changed. */
static uint64_t spu_float_mode_enter(void)
{
#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS)
    static int s_on = -1;
    int on = __atomic_load_n(&s_on, __ATOMIC_RELAXED);
    if (on < 0) {
        const char* e = getenv("SPU_FLOAT_RZ");
        on = e && e[0] == '1' && !e[1];
        __atomic_store_n(&s_on, on, __ATOMIC_RELAXED);
    }
    if (!on) return ~0ull;
    uint64_t v;
    __asm__ volatile("mrs %0, fpcr" : "=r"(v));
    if (v == SPU_FPCR_RZFZ) return ~0ull;   /* nested run: the outer one restores */
    __asm__ volatile("msr fpcr, %0" :: "r"((uint64_t)SPU_FPCR_RZFZ));
    return v;
#elif (defined(__x86_64__) || defined(_M_X64)) && !defined(SPU_SCALAR_HELPERS)
    /* x86: MXCSR at round toward zero with FTZ and DAZ (SPU_MXCSR_RZFZ). Lifted code picks its
     * forms by g_spu_float_rz rather than by reading MXCSR, so the flag is set before any run
     * switches the mode, and from then on every run does. */
    static int s_on = -1;
    int on = __atomic_load_n(&s_on, __ATOMIC_ACQUIRE);
    if (on < 0) {
        const char* e = getenv("SPU_FLOAT_RZ");
        on = e && e[0] == '1' && !e[1];
        if (on) __atomic_store_n(&g_spu_float_rz, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&s_on, on, __ATOMIC_RELEASE);
    }
    if (!on) return ~0ull;
    const unsigned v = _mm_getcsr();
    if ((v & SPU_MXCSR_RZFZ) == SPU_MXCSR_RZFZ) return ~0ull;   /* nested run: the outer one restores */
    _mm_setcsr(v | SPU_MXCSR_RZFZ);
    return v;
#else
    return ~0ull;
#endif
}
static void spu_float_mode_leave(uint64_t outer)
{
#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS)
    if (outer != ~0ull) __asm__ volatile("msr fpcr, %0" :: "r"(outer));
#elif (defined(__x86_64__) || defined(_M_X64)) && !defined(SPU_SCALAR_HELPERS)
    if (outer != ~0ull) _mm_setcsr((unsigned)outer);
#else
    (void)outer;
#endif
}

/* An external stop (raw SPU SPU_RunCntl = 0) halts the SPU at its next
 * channel operation. The SPU itself never sees the request; the host thread
 * that runs it leaves through the spu_run_with_halt landing pad, which is what
 * the stopping side waits for. */
static void spu_honour_stop_request(spu_context* ctx)
{
    if (!ctx->stop_request) return;
    ctx->status = SPU_STATUS_STOPPED;
    spu_halt(ctx);
}

/* Run a lifted SPU entry with a halt landing pad. Returns 1 if the job halted
 * (via spu_halt), 0 if it returned normally. */
int spu_run_with_halt(void (*entry)(spu_context*), spu_context* ctx)
{
    const uint64_t fpcr_outer = spu_float_mode_enter();   /* not modified after setjmp */
    int halted = 0;
    /* Job-args probe: image-1 (the WWS job binary) entries arrive at the crt
     * with r3/r4 zeroed in SOME runs while the jm2 runner sets them -- count
     * and stamp every image-1 run here to find the argless caller. */
    if (ctx->image_id == 1) {
        static int _n = 0;
        if (_n < 12) { _n++;
            fprintf(stderr, "[rwh] #%d img=1 ctx=%p r3=%08X r4=%08X entry=%p\n",
                    _n, (void*)ctx, ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0],
                    (void*)entry);
            fflush(stderr); }
    }
    /* Also discard any saved register file keyed to this context pointer:
     * contexts are stack locals, so the address recurs and a stale save from
     * an earlier run would be restored over this job's arguments. */
    { extern void spu_irq_regs_forget(spu_context*); spu_irq_regs_forget(ctx); }
    ctx->steps = 0;   /* fresh run: step 0 is the entry */
    if (g_spu_direct < 0) spu_direct_init();   /* PS3_SPU_DIRECT, spu_context.h */
    /* The host stack is empty here by definition, so no lifted caller frame
     * is live. A persistent context (a SPURS policy module re-entered every
     * scheduling quantum) otherwise carries the depth its last quantum
     * halted at: two frames per quantum for an idle job manager, and the
     * recursion guard halted the SPU at 2000 after a few minutes of idling. */
    ctx->host_depth = 0;
    ctx->irq_frame = 0;
    ctx->drain_ret_pc = 0;
    /* Nest-safe: a job run synchronously from inside another SPU's execution
     * re-enters here on the same host thread. The halt target is per-thread,
     * so save the outer one and put it back on the way out -- otherwise the
     * outer run's next halt longjmps into this (by then dead) frame, and a
     * stack-local job context skips its coherency unregister (GH3: crashes in
     * spu_coh_notify_write on a freed stack). */
    jmp_buf outer_env; const int outer_armed = s_spu_halt_armed;
    if (outer_armed) memcpy(outer_env, s_spu_halt_env, sizeof(jmp_buf));
    s_spu_halt_armed = 1;
    g_spu_trampoline_fn = 0;                        /* no stale transfer pending */
    /* Lockstep gate (env SPU_LOCKSTEP, default off): join the round-robin
     * ring and BLOCK until this ctx holds the run token, so only one lifted SPU
     * executes at a time. No-op when unarmed. The thread-local halt env above
     * makes a token pause/resume mid-run safe. */
    yz_lockstep_register(ctx);
    switch (SPU_SETJMP(s_spu_halt_env)) {
    case 1:
        halted = 1;
        g_spu_trampoline_fn = 0;
        break;
    case 2:
        /* A one-way guest stack reset invalidates every lifted host caller.
         * Re-enter its target with the same guest state on the driver stack. */
        ctx->host_depth = 0;
        g_spu_trampoline_fn = 0;
        spu_indirect_branch(ctx);
        SPU_DRAIN(ctx);
        break;
    default:
        spu_jmp_no_unwind(s_spu_halt_env);
        /* SPU_DRAIN trampoline model: the top-level entry runs until its first
         * cross-function tail transfer, which sets g_spu_trampoline_fn and
         * returns; the drain loop re-enters each queued target until the SPU
         * halts (stop -> longjmp) or the trampoline empties. Nested brsl/bisl
         * calls drain inside their own call brackets (see the lifter). */
        entry(ctx);
        /* The switch is read once: this runs after every module run, and an
         * uncached getenv here was ~3% of a SPURS workload's SPU time. */
        { static int _e = 0;
          static int aw = -1; if (aw < 0) aw = getenv("SPU_ARGWATCH") ? 1 : 0;
          if (aw && _e < 8) { _e++;
              fprintf(stderr, "[argwatch] after entry(): img=%d pc=0x%05X "
                      "r2=0x%08X r3=0x%08X r4=0x%08X\n", ctx->image_id,
                      (uint32_t)ctx->pc & SPU_LS_MASK, ctx->gpr[2]._u32[0],
                      ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0]);
              fflush(stderr); } }
        SPU_DRAIN(ctx);
    }
    yz_lockstep_unregister(ctx);   /* leave the ring; hand the token onward */
    s_spu_halt_armed = outer_armed;
    if (outer_armed) memcpy(s_spu_halt_env, outer_env, sizeof(jmp_buf));
    spu_float_mode_leave(fpcr_outer);
    return halted;
}

/* ===========================================================================
 * One private MFC engine per live virtual context. Persistent policy contexts
 * outnumber physical SPUs even when their scheduling quanta run sequentially.
 * Registry nodes have stable addresses and survive a quantum, including stalled
 * lists and tag state. The registry lock protects lookup/publication/removal;
 * the context's single execution owner protects its engine after lookup.
 * Release is permitted only after that owner has stopped using the context.
 * ===========================================================================*/
typedef struct spu_mfc_slot {
    spu_context* ctx;
    mfc_engine mfc;
    struct spu_mfc_slot* next;
} spu_mfc_slot;

static spu_mfc_slot* s_mfc_slots;
static SRWLOCK s_mfc_claim_lock = SRWLOCK_INIT;

/* SPU_PCSAMPLE=<secs>: every <secs>, print image and pc of every context
 * holding an MFC slot -- i.e. every live SPU that has done DMA. Answers
 * "which SPU task never returned, and where is it" without a debugger. */
static DWORD WINAPI spu_pcsample_thread(LPVOID p)
{
    const DWORD ms = (DWORD)(uintptr_t)p;
    for (;;) {
        Sleep(ms);
        int i = 0;
        AcquireSRWLockShared(&s_mfc_claim_lock);
        for (spu_mfc_slot* slot = s_mfc_slots; slot; slot = slot->next, i++) {
            spu_context* c = slot->ctx;
            if (c) fprintf(stderr, "[pcsample] slot=%d img=%d spu=0x%X pc=0x%05X lr=0x%05X"
                                   " r3=0x%08X r81=0x%08X r84=0x%X r13=0x%08X r14=0x%08X\n",
                           i, c->image_id, c->spu_id, (unsigned)(c->pc & SPU_LS_MASK),
                           (unsigned)(c->gpr[0]._u32[0] & SPU_LS_MASK), c->gpr[3]._u32[0],
                           c->gpr[81]._u32[0], c->gpr[84]._u32[0], c->gpr[13]._u32[0], c->gpr[14]._u32[0]);
        }
        ReleaseSRWLockShared(&s_mfc_claim_lock);
        fflush(stderr);
    }
}

/* Default-off memoization of the last virtual owner used by this host thread.
 * Engines remain registry-owned, not host-thread or physical-SPU-owned. A hit
 * borrows exactly the same pointer as the locked path; both require the owner
 * to stop before release/range cleanup. No context layout or memory is touched.
 *
 * Cleanup publishes a new generation before freeing any slot. A stale TLS
 * pointer is compared only after an acquire generation load and is never
 * dereferenced on mismatch. Other owners' cleanup conservatively drops hits.
 * Capture generations under the registry lock so a miss cannot bless an old
 * pointer with a generation published by concurrent cleanup. Saturation disables
 * hits permanently rather than permitting a generation-wrap ABA. */
static _Atomic(uint64_t) s_mfc_cache_generation = 1;
static SPU_TLS struct {
    spu_context* ctx;
    mfc_engine* engine;
    uint64_t generation;
} s_mfc_recent;
static int spu_mfc_cache_enabled(void)
{
    static atomic_int cached;
    int value = atomic_load_explicit(&cached, memory_order_relaxed);
    if (!value) {
        const char* flag = getenv("SPU_MFC_LOOKUP_CACHE");
        value = flag && !strcmp(flag, "1") ? 2 : 1;
        atomic_store_explicit(&cached, value, memory_order_relaxed);
    }
    return value == 2;
}
static void spu_mfc_cache_remember(spu_context* ctx, mfc_engine* engine)
{
    /* Caller holds either registry lock; removal cannot interleave here. */
    s_mfc_recent.ctx = ctx;
    s_mfc_recent.engine = engine;
    s_mfc_recent.generation = atomic_load_explicit(&s_mfc_cache_generation, memory_order_relaxed);
}
static void spu_mfc_cache_invalidate(void)
{
    /* Caller holds the writer lock. Keep UINT64_MAX as a permanent slow mode. */
    uint64_t generation = atomic_load_explicit(&s_mfc_cache_generation, memory_order_relaxed);
    if (generation != UINT64_MAX)
        atomic_store_explicit(&s_mfc_cache_generation, generation + 1, memory_order_release);
}

static mfc_engine* mfc_for(spu_context* ctx)
{
    int cache_enabled = spu_mfc_cache_enabled();
    if (cache_enabled) {
        uint64_t generation = atomic_load_explicit(&s_mfc_cache_generation, memory_order_acquire);
        if (generation != UINT64_MAX && generation == s_mfc_recent.generation &&
            ctx == s_mfc_recent.ctx)
            return s_mfc_recent.engine;
    }
    /* Looked up once. mfc_for runs on every MFC channel access, and with
     * SPU_PCSAMPLE unset `started` never became 1, so every access paid a
     * getenv: a tenth of all samples in a Twisted Metal profile. */
    { static volatile LONG checked = 0;
      if (!checked && !InterlockedExchange(&checked, 1)) {
          const char* e = getenv("SPU_PCSAMPLE");
          if (e) CreateThread(NULL, 0, spu_pcsample_thread, (LPVOID)(uintptr_t)(atoi(e) * 1000), 0, NULL);
      } }
    AcquireSRWLockShared(&s_mfc_claim_lock);
    for (spu_mfc_slot* slot = s_mfc_slots; slot; slot = slot->next) {
        if (slot->ctx == ctx) {
            if (cache_enabled) spu_mfc_cache_remember(ctx, &slot->mfc);
            ReleaseSRWLockShared(&s_mfc_claim_lock);
            return &slot->mfc;
        }
    }
    ReleaseSRWLockShared(&s_mfc_claim_lock);

    /* A concurrent miss may publish while the read lock is released. Recheck
     * under the writer lock before creating this context's private engine. */
    AcquireSRWLockExclusive(&s_mfc_claim_lock);
    for (spu_mfc_slot* slot = s_mfc_slots; slot; slot = slot->next) {
        if (slot->ctx == ctx) {
            if (cache_enabled) spu_mfc_cache_remember(ctx, &slot->mfc);
            ReleaseSRWLockExclusive(&s_mfc_claim_lock);
            return &slot->mfc;
        }
    }
    spu_mfc_slot* slot = (spu_mfc_slot*)malloc(sizeof(*slot));
    if (!slot) {
        fprintf(stderr, "[SPU] cannot allocate private MFC engine for context %p\n", (void*)ctx);
        fflush(stderr);
        abort(); /* Shared fallback state would silently corrupt DMA completion. */
    }
    slot->ctx = ctx;
    mfc_engine_init(&slot->mfc);
    slot->next = s_mfc_slots;
    s_mfc_slots = slot;
    if (cache_enabled) spu_mfc_cache_remember(ctx, &slot->mfc);
    ReleaseSRWLockExclusive(&s_mfc_claim_lock);
    return &slot->mfc;
}

void spu_mfc_release(spu_context* ctx)
{
    if (!ctx) return;
    AcquireSRWLockExclusive(&s_mfc_claim_lock);
    for (spu_mfc_slot** link = &s_mfc_slots; *link; link = &(*link)->next) {
        if ((*link)->ctx != ctx) continue;
        spu_mfc_slot* slot = *link;
        *link = slot->next;
        spu_mfc_cache_invalidate();
        free(slot);
        break;
    }
    ReleaseSRWLockExclusive(&s_mfc_claim_lock);
}

/* Exit safety net for contexts unwound off a departing thread's stack.
 * Pointer comparisons suffice: the abandoned context need not be readable. */
void spu_mfc_forget_range(uintptr_t lo, uintptr_t hi)
{
    AcquireSRWLockExclusive(&s_mfc_claim_lock);
    for (spu_mfc_slot** link = &s_mfc_slots; *link;) {
        spu_mfc_slot* slot = *link;
        uintptr_t owner = (uintptr_t)slot->ctx;
        if (owner >= lo && owner < hi) {
            *link = slot->next;
            spu_mfc_cache_invalidate();
            free(slot);
        } else {
            link = &slot->next;
        }
    }
    ReleaseSRWLockExclusive(&s_mfc_claim_lock);
}

/* ===========================================================================
 * Atomic reservation (GETLLAR / PUTLLC / PUTLLUC) -- real lock-line semantics
 *
 * Multiple SPU kernel threads (the SPURS workload runtime runs several SPUs on
 * one shared lock-free queue) issue GETLLAR/PUTLLC on the SAME 128-byte lines.
 * Without honoring the reservation, two SPUs both "claim" the same slot and the
 * queue corrupts (observed: the 2nd claim returns garbage [1,1,1,1] -> the SPU
 * traps). PUTLLC must FAIL when the line changed since GETLLAR. We implement the
 * compare-and-swap under one global lock across all SPU host threads.
 * ===========================================================================*/
extern uint8_t* vm_base;

/* The spinlock guarding all atomic line ops now lives in spu_coherency.c as
 * spu_lockline_lock/unlock. It used to be a file-static here, which serialized
 * SPU against SPU but left the PPU free to store into a line in the middle of
 * a PUTLLC's compare-and-commit -- the update the SPU was about to make would
 * be written over, and the SPU would never learn the line had changed. Same
 * lock, same critical sections, now shared with the PPU store paths. */

/* The SPURS kernel's answer to a policy module's poll (libs/spurs/cellSpurs.c
 * sets it when its scheduler starts): (workload << 32) | status for the SPU
 * and the polling module's workload. NULL, the intercept answers workload 0. */
uint64_t (*g_spurs_kernel_poll)(uint32_t ea, uint32_t spu_num, uint32_t cur_wid) = NULL;

/* PUTLLC attempts (all SPUs) while the sync watch is armed (spu_mfc_atomic). The PM flow trace
 * (spurs_policy.c) reads the delta across one policy run to find the run that performed a
 * claim. */
volatile unsigned g_spu_putllc_count = 0;
/* PUTLLCs that hit the WATCHED sync line (g_barrier_sync_watch) -- isolates the
 * work-run on the stalled job queue from the dozen idle jobmanager instances. */
volatile unsigned g_spu_putllc_sync_hit = 0;

/* Lowest LS address treated as "not job code". Jobs load at 0 and
 * their stacks top out well below this; a branch at or above it with no
 * lifted code is a runaway, not a service call. */
#define SPU_JM2_KERNEL_BASE 0x15000u

/* Link-register value handed to a SPURS job so its final `bi $r0` lands
 * somewhere we recognise. The real job manager passes a return address into
 * itself; we have no manager, so we pass this and treat arriving here as job
 * completion. Chosen above the context/descriptor we park near the top of LS. */
#define SPU_JOB_RETURN_LS   0x3FF00u

/* ===========================================================================
 * Idle lock-line polls
 *
 * A guest that waits for work by re-reading one lock line (GETLLAR, look,
 * GETLLAR again) costs nothing on a real SPU, which shares its core with no
 * one. Here every SPU is a host thread, and God of War HD's two particle job
 * SPUs spend about half their time in exactly that loop: a million GETLLARs a
 * second each, nearly all of them reading back the line unchanged, holding two
 * host cores at 100% with nothing to do.
 *
 * A GETLLAR is idle when the reservation from this context's previous GETLLAR
 * of the same line is still valid (PUTLLC and PUTLLUC always drop it, and so
 * does any store reported to the line) and the line still matches the
 * snapshot. Once idle GETLLARs have run back to back for the spin window, the
 * thread parks on its channel CV until a store to the line wakes it -- every
 * writer reports one: PPU stores through the reserved-line bitmap, SPU
 * PUTLLC/PUTLLUC and DMA puts -- or until SPU_LLAR_WAIT_MS passes. It then
 * returns and the GETLLAR goes ahead, so the guest runs one more iteration of
 * its loop and sees whatever woke it, a mailbox write included.
 *
 * Delaying a GETLLAR only moves the read later, which is always legal, so a
 * missed wake costs at most the timeout. In that game's combat no timed-out
 * wait found the line changed (the timeouts are the queue staying empty), and
 * the process went from 3.5 busy host cores to 2.3 with the frame time
 * unchanged. SPU_LLAR_BACKOFF=0 turns this off; any other value is the spin
 * window in microseconds (default 50).
 * ===========================================================================*/
static void spu_ft_wait_span(spu_context* ctx, uint32_t channel, uint64_t t0);

#define SPU_LLAR_GAP_NS   50000ull   /* a longer gap between polls is work */
#define SPU_LLAR_WAIT_MS  1

static void spu_llar_backoff(spu_context* ctx, uint32_t ea)
{
    static int64_t spin_ns = -1;
    if (spin_ns < 0) {
        const char* e = getenv("SPU_LLAR_BACKOFF");
        spin_ns = e ? (int64_t)atoi(e) * 1000 : 50000;
    }
    static SPU_THREAD_LOCAL const spu_context* t_ctx;
    static SPU_THREAD_LOCAL uint32_t t_ea;
    static SPU_THREAD_LOCAL uint64_t t_first, t_last;
    const uint8_t* line = vm_base + ea;
    if (!spin_ns || !ctx->resv_valid || ctx->resv_ea != ea ||
        memcmp(line, ctx->resv_line, MFC_ATOMIC_LINE) != 0) {
        t_ctx = NULL;
        return;
    }
    const uint64_t now = ps3_ft_now();
    if (t_ctx != ctx || t_ea != ea || now - t_last > SPU_LLAR_GAP_NS) {
        t_ctx = ctx; t_ea = ea; t_first = now;
    }
    t_last = now;
    if (now - t_first < (uint64_t)spin_ns) return;

    const uint64_t ft_t0 = PS3_FT_ON() ? now : 0;
    yz_lockstep_block_begin(ctx);
    AcquireSRWLockExclusive((SRWLOCK*)&ctx->ch_wait_lock);
    if (ctx->resv_valid && memcmp(line, ctx->resv_line, MFC_ATOMIC_LINE) == 0)
        SleepConditionVariableSRW((CONDITION_VARIABLE*)&ctx->ch_wait_cv,
                                  (SRWLOCK*)&ctx->ch_wait_lock, SPU_LLAR_WAIT_MS, 0);
    ReleaseSRWLockExclusive((SRWLOCK*)&ctx->ch_wait_lock);
    yz_lockstep_block_end(ctx);
    if (ft_t0) spu_ft_wait_span(ctx, MFC_RdAtomicStat, ft_t0);
    t_last = ps3_ft_now();
}

/* A GETLLAR re-issued millions of times on one line is an SPU spin-wait that
 * nobody is releasing: say so once per line. */
static inline void spu_llar_spin_note(spu_context* ctx, uint32_t ea)
{
    static SPU_THREAD_LOCAL uint32_t t_ea;
    static SPU_THREAD_LOCAL unsigned long t_n;
    if (ea != t_ea) { t_ea = ea; t_n = 0; }
    else if (++t_n == 4000000) {
        const uint8_t* m = vm_base + ea;
        fprintf(stderr, "[spu-spin] img=%d pc=0x%05X lr=0x%05X GETLLAR ea=0x%08X x4M; line:"
                        " %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X\n",
                ctx->image_id, (unsigned)(ctx->pc & SPU_LS_MASK), ctx->gpr[0]._u32[0] & SPU_LS_MASK, ea,
                m[0],m[1],m[2],m[3], m[4],m[5],m[6],m[7], m[8],m[9],m[10],m[11], m[12],m[13],m[14],m[15]);
    }
}

/* Returns 1 if `cmd` is an atomic line op and was handled here, else 0. */
/* SPU_SIG_TRACE=<ea>[,<ea>...] (hex, up to 8): 128-byte lines to follow --
 * a taskset (its signalled bitset is at +0x40), a barrier, a control block.
 * Every atomic commit to them, every WAIT_SIGNAL of a task of a listed
 * taskset and every runtime-delivered signal is printed with a time stamp. */
static int spu_sig_trace_hit(uint32_t ea)
{
    static uint32_t lines[8];
    static int n = -1;
    if (n < 0) {
        int k = 0;
        const char* e = getenv("SPU_SIG_TRACE");
        while (e && *e && k < 8) {
            lines[k++] = (uint32_t)strtoul(e, NULL, 16) & ~127u;
            while (*e && *e != ',') e++;
            if (*e == ',') e++;
        }
        n = k;
    }
    for (int i = 0; i < n; i++) if (lines[i] == (ea & ~127u)) return 1;
    return 0;
}

#ifdef PS3_SPU_JOBCAP
static int spu_mfc_atomic_body(spu_context* ctx, uint32_t cmd)
#else
static int spu_mfc_atomic(spu_context* ctx, uint32_t cmd)
#endif
{
    /* Classify FIRST. Every MFC_Cmd write lands here, and only the switch at
     * the bottom used to filter -- so the uncommitted-EA guard below reported
     * ORDINARY DMA as `[spu-atomic]`. A plain put (0x20) to a garbage EA read
     * as an atomic spin, which is a genuinely misleading place to start
     * debugging from. Non-atomic commands belong to the DMA engine. */
    if (cmd != MFC_GETLLAR_CMD && cmd != MFC_PUTLLC_CMD &&
        cmd != MFC_PUTLLUC_CMD && cmd != MFC_PUTQLLUC_CMD)
        return 0;

    uint32_t ea  = ctx->mfc_eal & ~(uint32_t)(MFC_ATOMIC_LINE - 1);
    uint32_t lsa = ctx->mfc_lsa & SPU_LS_MASK;
    uint8_t* ls  = &ctx->ls[lsa];
    uint8_t* mem = vm_base + ea;
    if (cmd != MFC_GETLLAR_CMD && spu_sig_trace_hit(ea)) {   /* SPU_SIG_TRACE */
        extern unsigned long long ps3_ms_now(void);
        const uint32_t tts = ((uint32_t)ctx->ls[0x27BC] << 24) | ((uint32_t)ctx->ls[0x27BD] << 16) |
                             ((uint32_t)ctx->ls[0x27BE] << 8)  |  (uint32_t)ctx->ls[0x27BF];
        const uint32_t tid = ctx->ls[0x27D7];
        extern void spu_sig_note(const char* fmt, ...);
        char line[224];
        int lp = snprintf(line, sizeof line, "[sig] %llu %s ea=0x%08X img=%d pc=0x%05X lr=0x%05X task=%08X/%u:",
                          ps3_ms_now(), cmd == MFC_PUTLLC_CMD ? "PUTLLC" : "PUTLLUC", ea, ctx->image_id,
                          (uint32_t)ctx->pc & SPU_LS_MASK, ctx->gpr[0]._u32[0] & SPU_LS_MASK,
                          ctx->policy_mode ? 0u : tts, ctx->policy_mode ? 0u : tid);
        for (uint32_t o = 0; o < MFC_ATOMIC_LINE && lp > 0 && lp < (int)sizeof line - 24; o += 4) {
            const uint32_t a = ((uint32_t)mem[o] << 24) | ((uint32_t)mem[o + 1] << 16) | ((uint32_t)mem[o + 2] << 8) | mem[o + 3];
            const uint32_t b = ((uint32_t)ls[o] << 24) | ((uint32_t)ls[o + 1] << 16) | ((uint32_t)ls[o + 2] << 8) | ls[o + 3];
            if (a != b) lp += snprintf(line + lp, sizeof line - (size_t)lp, " +%02X:%08X>%08X", o, a, b);
        }
        spu_sig_note("%s\n", line);
    }
    if ((void*)ctx == g_spurs_pm_trace_ctx) {   /* SPURS_PM_TRACE_WID */
        const uint8_t* d = cmd == MFC_GETLLAR_CMD ? mem : ls;
        fprintf(stderr, "[pm-wid]   %s ea=0x%08X lsa=0x%05X pc=0x%05X:",
                cmd == MFC_GETLLAR_CMD ? "GETLLAR" : cmd == MFC_PUTLLC_CMD ? "PUTLLC" : "PUTLLUC",
                ea, lsa, (uint32_t)ctx->pc & SPU_LS_MASK);
        for (uint32_t o = 0; o < 0x50; o += 4)
            fprintf(stderr, "%s%02X%02X%02X%02X", (o && !(o & 15)) ? " | " : " ",
                    d[o], d[o + 1], d[o + 2], d[o + 3]);
        fprintf(stderr, "\n");
    }

    { static int s_t = -1; if (s_t < 0) s_t = getenv("SPU_POLLTRACE") ? 1 : 0;
      if (s_t) { static uint64_t s_n = 0; static uint32_t s_lastea = 0;
        if ((++s_n % 2000000) == 0 || ea != s_lastea) {
          if ((s_n % 2000000) == 0)
            fprintf(stderr, "[atomcnt] %llu atomic ops; last cmd=0x%X ea=0x%08X\n",
                    (unsigned long long)s_n, cmd, ea);
          s_lastea = ea; } } }
    /* SPU_ATOMTRACE=1 keeps the old 40-line cap; =<N> raises it. A busy image
     * (FMOD) exhausts 40 before a quieter one issues its first atomic, which
     * reads as "that image never does atomics" when it simply never got a line. */
    { static int s_at = -1;
      if (s_at < 0) { const char* e = getenv("SPU_ATOMTRACE");
                      int v = e ? atoi(e) : 0; s_at = e ? (v > 1 ? v : 40) : 0; }
      if (s_at) { static int _a=0; if (PS3_LOG_FIRST(_a, s_at))
        fprintf(stderr, "[atom] cmd=0x%02X ea=0x%08X (img=%d)\n", cmd, ea, ctx->image_id); } }
    /* cri task (img22) atomic on the taskset: dump the loaded bitset line so we can
     * see if the task reads MY taskset (0x4005E000) with my READY bit, or elsewhere. */
    { static int s_ct=-1; if(s_ct<0) s_ct=getenv("SPU_ATOMTRACE")?1:0;
      if(s_ct && ctx->image_id==22 && cmd==0xD0 && mfc_ea_range_committed(ea,16)) {
        static int _c=0; if(PS3_LOG_FIRST(_c, 24)){
          uint8_t* m=vm_base+ea;
          #define BW(o) (((uint32_t)m[o]<<24)|((uint32_t)m[o+1]<<16)|((uint32_t)m[o+2]<<8)|m[o+3])
          fprintf(stderr,"[cri-atom] GETLLAR ea=0x%08X line[0..0x30]: %08X %08X %08X %08X | %08X %08X %08X %08X | %08X %08X %08X %08X\n",
            ea, BW(0),BW(4),BW(8),BW(0xC), BW(0x10),BW(0x14),BW(0x18),BW(0x1C), BW(0x20),BW(0x24),BW(0x28),BW(0x2C));
          #undef BW
        } } }
    /* YDKJ_CRI_R4: dump the CellSpursTaskset bitsets when the policy atomically
     * touches my taskset (0x0F000000), to watch the task-activation state machine
     * (why task0 isn't selected+first-run). running@0 ready@0x10 pending@0x20
     * enabled@0x30 signalled@0x40 waiting@0x50 (each 16B; word0 = MSB, task0=bit127). */
    { static int s_td = -1; if (s_td < 0) s_td = (getenv("YDKJ_CRI_CHAIN") && getenv("SPU_ATOMTRACE")) ? 1 : 0;
      if (s_td && ea >= 0x0F000000u && ea < 0x0F001900u) {
        extern uint8_t* vm_base;
        static int _t=0; if (vm_base && PS3_LOG_FIRST(_t, 24)) {
            uint8_t* t = vm_base + 0x0F000000u;
            #define TW(o) (((uint32_t)t[o]<<24)|((uint32_t)t[o+1]<<16)|((uint32_t)t[o+2]<<8)|t[o+3])
            fprintf(stderr, "[tset] %s run=%08X rdy=%08X pnd=%08X ena=%08X sig=%08X wait=%08X | wid=%08X last=%02X\n",
                    cmd==0xD0?"GET":cmd==0xB4?"PUT":"?", TW(0x00), TW(0x10), TW(0x20), TW(0x30), TW(0x40), TW(0x50), TW(0x74), t[0x73]);
            #undef TW
        }
      } }

    /* Guard atomic line ops against an uncommitted/garbage EA (e.g. a SPURS
     * policy computing a lock-line address from an incomplete instance context).
     * Same rationale as the DMA EA guard: a bad guest atomic must not segfault
     * the host. GETLLAR returns a zeroed line (no reservation); PUTLLC fails. */
    if (!mfc_ea_range_committed(ea, MFC_ATOMIC_LINE)) {
        static int s_w = 0;
        if (PS3_LOG_FIRST(s_w, 16))
            fprintf(stderr, "[spu-atomic] cmd=0x%X ea=0x%08X pc=0x%05X img=%d uncommitted -- skipped\n",
                    cmd, ea, (uint32_t)ctx->pc & SPU_LS_MASK, ctx->image_id);
        if (cmd == MFC_GETLLAR_CMD) {
            memset(ls, 0, MFC_ATOMIC_LINE);
            ctx->resv_ea = ea; ctx->resv_valid = 0; ctx->atomic_stat = 4;
        } else {
            ctx->atomic_stat = 1;   /* PUTLLC failure (line "moved") */
        }
        return 1;
    }

    /* SPU_ATOM_EA=<hex>: log every lock-line atomic touching that EA`s 128B line.
     * SPU_ATOM_FULL=1 additionally dumps 32 bytes of the line before and after.
     *
     * Built into ONE buffer and written with a single fprintf: several SPU host
     * threads and the PPU all write stderr, so a dump split across many fprintf
     * calls comes out shredded and unreadable exactly when it matters. */
    { static int s_ae = -1; static uint32_t s_aea;
      if (s_ae < 0) { const char* e = getenv("SPU_ATOM_EA");
        s_aea = e ? (uint32_t)strtoul(e, 0, 16) & ~127u : 0; s_ae = s_aea ? 1 : 0;
        if (s_ae == 1) { extern uint32_t g_barrier_sync_watch;
            g_barrier_sync_watch = s_aea; } /* arm PUTLLC OK/FAIL verdict log */ }
      if (s_ae == 1 && ((uint32_t)ea & ~127u) == s_aea) {
          static int _n = 0, s_cap = -1;
          /* SPU_ATOM_EA_MAX=<n>: lines to print (default 48, 0 = unlimited). */
          if (s_cap < 0) { const char* m = getenv("SPU_ATOM_EA_MAX"); s_cap = m ? atoi(m) : 48; }
          if (!s_cap || PS3_LOG_FIRST(_n, s_cap)) {
              extern uint8_t* vm_base;
              const uint8_t* r = vm_base + ((uint32_t)ea & ~127u);
              static int s_af = -1;
              if (s_af < 0) { const char* f = getenv("SPU_ATOM_FULL"); s_af = f ? (atoi(f) > 1 ? 2 : 1) : 0; }
              char buf[1024]; int p = 0;
              /* lr (gpr[0]) as well as pc: these atomics sit in generic helpers,
               * so pc names the HELPER and only lr names the real caller. */
              p += snprintf(buf + p, sizeof buf - p,
                            "[atom-ea] cmd=0x%X img=%d pc=0x%05X lr=0x%05X ea=0x%08X",
                            cmd, ctx->image_id, (uint32_t)ctx->pc & SPU_LS_MASK,
                            ctx->gpr[0]._u32[0] & SPU_LS_MASK, (uint32_t)ea);
              int nb = s_af == 2 ? 128 : s_af ? 64 : 8;   /* 64 covers +0x30 pendingRecv; =2 the whole line */
              p += snprintf(buf + p, sizeof buf - p, " RAM=");
              for (int i = 0; i < nb && p < (int)sizeof buf - 4; i++)
                  p += snprintf(buf + p, sizeof buf - p, "%02X%s", r[i],
                                (i % 4 == 3) ? " " : "");
              if (cmd == MFC_PUTLLC_CMD) {
                  p += snprintf(buf + p, sizeof buf - p, " STORE=");
                  for (int i = 0; i < nb && p < (int)sizeof buf - 4; i++)
                      p += snprintf(buf + p, sizeof buf - p, "%02X%s", ls[i],
                                    (i % 4 == 3) ? " " : "");
              }
              fprintf(stderr, "%s\n", buf); fflush(stderr);
          }
      } }
    /* Bink sync-line atomic trace (armed by the PPU-side producer probe). */
    { extern uint32_t g_barrier_sync_watch;
      uint32_t b = g_barrier_sync_watch;
      if (b && ea >= (b & ~127u) && ea < ((b + 0xC0 + 127) & ~127u)) {
          static int _n = 0;
          if (PS3_LOG_FIRST(_n, 64))
              fprintf(stderr, "[sync-atomic] %s img=%d pc=0x%05X ea=0x%08X\n",
                      cmd == MFC_GETLLAR_CMD ? "GETLLAR" :
                      cmd == MFC_PUTLLC_CMD ? "PUTLLC" : "PUTLLUC",
                      ctx->image_id, (uint32_t)ctx->pc, ea);
      } }
    switch (cmd) {
    case MFC_GETLLAR_CMD:
        /* Back off first: a GETLLAR that only re-reads an unchanged line
         * parks here, outside the lock-line lock, until the line is written. */
        spu_llar_backoff(ctx, ea);
        /* Lockstep tick: a guest GETLLAR..PUTLLC poll loop is intra-function
         * (all gotos), so it never crosses the SPU_DRAIN tick site -- without a
         * tick here a polling SPU would hold the run token forever while the
         * peer that must WRITE the line waits for it (canersaka ticks the
         * GETLLAR fast+slow paths for exactly this reason). */
        yz_lockstep_tick(ctx);
        /* A registered holder re-reading an already marked line -- every
         * policy-module poll -- publishes its reservation and copies without
         * the lock; any write the copy misses ends that reservation (see
         * spu_coh_reserve_fast). Anything else takes the lock as before. */
        const int llar_fast = spu_coh_reserve_fast(ctx, ea);
        if (!llar_fast) {
            spu_lockline_lock_ea(ea & ~127u, MFC_ATOMIC_LINE);
            /* Tell the PPU store paths this line is live, so a store into it goes
             * through the lock and raises SPU_EVENT_LR here instead of landing
             * unannounced. Nothing else about this transaction changes. */
            spu_coh_reserve(ctx, ea);
        }

        /* ONE read of guest memory, then the snapshot from that copy.
         *
         * This used to memcpy from `mem` twice -- once to the local store, once
         * to resv_line -- and a PPU store landing BETWEEN the two reads gave the
         * SPU a stale line and a fresh snapshot. That is a permanent deadlock,
         * and it is the one this port spent a session chasing: the SPU compares
         * its (stale) copy, finds produced == consumed, and sleeps on
         * MFC_LLR_LOST_EVENT; spu_resv_lost_poll then compares memory against a
         * snapshot that ALREADY has the new value, finds no difference, and
         * never raises the event. Measured at a freeze: mirror 0x9E, snapshot
         * 0x9F, memory 0x9F, and the SPU polling rchcnt 1.6 billion times.
         *
         * Hardware cannot produce that state: GETLLAR is a single atomic
         * 128-byte read, so the reserved data and the reservation come from the
         * same instant. Copying the snapshot from `ls` restores that property,
         * and a store that lands after the read now leaves BOTH stale -- which
         * is what makes the lost-reservation event fire. */
        memcpy(ls, mem, MFC_ATOMIC_LINE);              /* line -> local store */
        /* Snapshot from `ls`, NOT a second read of `mem`. Hardware GETLLAR is a
         * single atomic 128-byte read, so the reserved data and the reservation
         * come from the same instant. Reading guest memory twice lets a PPU store
         * land between them, leaving the SPU a STALE line and a FRESH snapshot --
         * and then both halves of the wait fail: the SPU compares its stale copy,
         * sees produced == consumed and sleeps on MFC_LLR_LOST_EVENT, while the
         * reservation poll compares memory against a snapshot that already holds
         * the new value, finds no difference, and never raises the event. Nobody
         * wakes anybody. Snapshotting from `ls` makes a later store leave BOTH
         * stale, which is exactly what makes the lost-reservation event fire. */
        memcpy(ctx->resv_line, ls, MFC_ATOMIC_LINE);   /* snapshot for compare */
        /* MFC_RdAtomicStat after a GETLLAR reads 4 (GETLLAR complete), not 0:
         * Havok's SPU allocator (GH3 collide task, LS 0xA66C) re-issues the
         * GETLLAR until that bit is set, and spun forever on 0. PUTLLUC is 2. */
        if (!llar_fast) { ctx->resv_ea = ea; ctx->resv_valid = 1; }   /* the fast path published it already */
        ctx->atomic_stat = 4;
        ctx->dbg_getllar++;
        /* A GETLLAR re-issued millions of times on one line is an SPU spin-wait
         * that nobody is releasing (a ticket lock, a counter barrier). Say so
         * once per line with the line's head, so the stuck word is visible
         * without a per-function probe. */
        spu_llar_spin_note(ctx, ea);
        if (!llar_fast) spu_lockline_unlock_ea(ea & ~127u, MFC_ATOMIC_LINE);
        /* SPU_LLARWATCH=<hex EA>: every GETLLAR of that line, with the LSA it
         * used and the first word as it lands in BOTH places.
         *
         * The deadlock this settles: at a freeze the reservation snapshot holds
         * the fresh produced value (0xC9) while the SPU's local-store mirror
         * still holds the stale one (0xC8) -- and the compare reads the mirror.
         * Both memcpys above copy from the same `mem`, so that can only happen
         * if `lsa` was not where the SPU asked. Reading ctx->mfc_lsa from a
         * later poll cannot prove it (by then the SPU has issued other DMA and
         * overwritten the field, which is exactly the compare-two-moments
         * mistake that has cost this port ten retractions). So log it HERE, at
         * the GETLLAR, with the word that actually landed. */
        { static int s_lw2 = -2; static uint32_t s_lwea;
          if (s_lw2 == -2) { const char* e6 = getenv("SPU_LLARWATCH");
                             s_lw2 = e6 ? 1 : 0;
                             s_lwea = e6 ? (uint32_t)strtoul(e6, 0, 16) & ~127u : 0u; }
          if (s_lw2 && (ea & ~127u) == s_lwea) {
              static unsigned long ln;
              /* A histogram of the LSAs this line's GETLLARs use, not a
               * sample of them. resv_line has exactly one writer -- this
               * GETLLAR -- and it copies to &ls[mfc_lsa] from the same source,
               * so a snapshot that is fresh while LS 0x10800 is stale can only
               * mean some GETLLAR ran with a DIFFERENT mfc_lsa. Sampling every
               * 256th hit would miss exactly those. Count them all and print
               * every LSA seen. */
              { static uint32_t seen[8]; static unsigned long cnt[8]; static int ns;
                int f = -1;
                for (int z = 0; z < ns; z++) if (seen[z] == lsa) { f = z; break; }
                if (f < 0 && ns < 8) { f = ns; seen[ns] = lsa; cnt[ns] = 0; ns++; }
                if (f >= 0) cnt[f]++;
                if ((ln % 4096) == 0) {
                    fprintf(stderr, "[llar-lsa] %lu GETLLARs on 0x%08X;", ln, ea);
                    for (int z = 0; z < ns; z++)
                        fprintf(stderr, " lsa=0x%05X x%lu", seen[z], cnt[z]);
                    fprintf(stderr, "\n"); fflush(stderr);
                } }
              if (++ln <= 8 || (ln % 256) == 0) {
                  const uint8_t* q = (const uint8_t*)ls;
                  const uint32_t landed = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16)
                                        | ((uint32_t)q[2] << 8) | q[3];
                  const uint8_t* m8 = (const uint8_t*)mem;
                  const uint32_t frommem = ((uint32_t)m8[0] << 24) | ((uint32_t)m8[1] << 16)
                                         | ((uint32_t)m8[2] << 8) | m8[3];
                  const uint8_t* mir = ctx->ls + 0x10800u;
                  const uint32_t mirw = ((uint32_t)mir[0] << 24) | ((uint32_t)mir[1] << 16)
                                      | ((uint32_t)mir[2] << 8) | mir[3];
                  fprintf(stderr, "[llar] n=%lu spu%u pc=0x%05X lsa=0x%05X"
                                  " ea=0x%08X mem=0x%08X landed=0x%08X"
                                  " mirror[0x10800]=0x%08X r90=0x%08X\n",
                          ln, (unsigned)(ctx->spu_id & 7u),
                          (uint32_t)ctx->pc & SPU_LS_MASK, lsa, ea,
                          frommem, landed, mirw, ctx->gpr[90]._u32[0]);
                  fflush(stderr);
              }
          } }
        return 1;

    case MFC_PUTLLC_CMD:
        /* The PM flow trace's counters (spurs_policy.c), counted only while its sync watch is
         * armed. Counted on every PUTLLC of every SPU, they kept writing the cache line that
         * holds g_spu_put_hook, g_spu_get_observer and g_spurs_kernel_poll, which every DMA and
         * kernel poll reads: each of those reads missed. */
        { extern uint32_t g_barrier_sync_watch;
          uint32_t b = g_barrier_sync_watch;
          if (b) {
              g_spu_putllc_count++;
              if ((ea & ~127u) == (b & ~127u)) g_spu_putllc_sync_hit++;
          } }
        spu_lockline_lock_ea(ea & ~127u, MFC_ATOMIC_LINE);
        if (ctx->resv_valid && ctx->resv_ea == ea &&
            memcmp(mem, ctx->resv_line, MFC_ATOMIC_LINE) == 0) {
            { extern void spu_lockguard_check(spu_context*, uint32_t, const uint8_t*, uint32_t, const char*);
              spu_lockguard_check(ctx, ea, ls, MFC_ATOMIC_LINE, "PUTLLC"); }
            spu_put_bytes(mem, ls, MFC_ATOMIC_LINE);   /* commit local store, head last */
            /* A committing PUTLLC is a line write like any other, so every
             * PEER reservation on it is lost and its SPU takes SPU_EVENT_LR.
             * Silent, this is the same lost update the PPU half was added to
             * close, with an SPU on the writing side: a peer is never told to
             * re-read, so it goes on polling a line it believes it still owns,
             * and a peer parked on RdEventStat sleeps through the commit it
             * was waiting for.
             *
             * Our own reservation is dropped FIRST so the notify does not
             * raise a self-LR: hardware CONSUMES the reservation on a
             * successful PUTLLC, it does not report it lost. Already under the
             * lock-line lock, which is what spu_coh_notify_write expects. */
            ctx->resv_valid = 0;
            { static int s_w = -1;
              if (s_w < 0) s_w = getenv("SPU_PUTLLC_WHY") ? 1 : 0;
              if (s_w) { static unsigned long long n;
                  if ((++n % 100000) == 1)
                      /* ...and the first four words of the line being written.
                       * A succeeding PUTLLC that repeats millions of times is a
                       * livelock, and the only useful question is what the SPU
                       * keeps seeing there -- the count alone cannot answer it. */
                      { uint32_t w[8] = {0,0,0,0,0,0,0,0};
                        for (int _i = 0; _i < 8; _i++) {
                            uint32_t t = 0;
                            memcpy(&t, (const unsigned char*)ctx->ls + ((lsa + _i*4) & SPU_LS_MASK), 4);
                            w[_i] = __builtin_bswap32(t);
                        }
                        fprintf(stderr, "[putllc-ok] %llu: img=%d ctx=%p ea=0x%08X"
                                        " line=%08X %08X %08X %08X %08X %08X %08X %08X\n",
                                n, ctx->image_id, (void*)ctx, ea,
                                w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]); } } }
            spu_coh_notify_write(ea);
            ctx->atomic_stat = 0;                      /* PUTLLC_SUCCESS */
        } else {
            ctx->atomic_stat = 1;                      /* PUTLLC_FAILURE -> retry */
            /* SPU_PUTLLC_WHY=1: which of the three conditions failed.
             * A PUTLLC retry loop that never succeeds is a livelock, and
             * "failed" alone cannot distinguish a lost reservation from a line
             * another agent is rewriting -- opposite causes, opposite fixes. */
            { static int s_w = -1;
              if (s_w < 0) s_w = getenv("SPU_PUTLLC_WHY") ? 1 : 0;
              if (s_w) {
                  static unsigned long long n_noresv, n_ea, n_line;
                  if (!ctx->resv_valid)            n_noresv++;
                  else if (ctx->resv_ea != ea)     n_ea++;
                  else                             n_line++;
                  static unsigned long long total;
                  if ((++total % 500000) == 0) {
                      fprintf(stderr, "[putllc-why] %llu fails: no-reservation=%llu"
                                      " ea-mismatch=%llu line-changed=%llu"
                                      " (last ea=0x%08X img=%d resv_ea=0x%08X"
                                      " getllar=%llu)\n",
                              total, n_noresv, n_ea, n_line, ea, ctx->image_id,
                              ctx->resv_ea, (unsigned long long)ctx->dbg_getllar);
                      fflush(stderr);
                  }
              } }
        }
        { extern uint32_t g_barrier_sync_watch;
          uint32_t b = g_barrier_sync_watch;
          if (b && ea >= (b & ~127u) && ea < ((b + 0xC0 + 127) & ~127u)) {
              static int _n = 0;
              if (PS3_LOG_FIRST(_n, 96) && ctx->atomic_stat == 0) {
                  uint32_t sn = ((uint32_t)ctx->ls[0x1C8]<<24)|((uint32_t)ctx->ls[0x1C9]<<16)|
                                ((uint32_t)ctx->ls[0x1CA]<<8)|ctx->ls[0x1CB];
                  extern uint8_t* vm_base;
                  const uint8_t* r = vm_base + b + 0x70;   /* row 3 (sync+0x40+16*3) */
                  fprintf(stderr, "[sync-atomic] PUTLLC-OK spuNum=%u ea=+0x%X lanes@row3={%u %u %u %u %u %u %u}\n",
                          sn, ea - b,
                          (r[2]<<8)|r[3],(r[4]<<8)|r[5],(r[6]<<8)|r[7],(r[8]<<8)|r[9],
                          (r[10]<<8)|r[11],(r[12]<<8)|r[13],(r[14]<<8)|r[15]);
              }
          } }
        /* SPU_ATOM_EA: the [atom-ea] line above prints every ATTEMPT, before
         * the compare. Say which of them committed, or a retried failure reads
         * as a lost update. */
        { static int s_v = -1; static uint32_t s_vl;
          if (s_v < 0) { const char* e = getenv("SPU_ATOM_EA");
                         s_vl = e ? (uint32_t)strtoul(e, 0, 16) & ~127u : 0; s_v = s_vl ? 1 : 0; }
          if (s_v && (ea & ~127u) == s_vl)
              fprintf(stderr, "[atom-ea] PUTLLC %s lr=0x%05X ea=0x%08X\n",
                      ctx->atomic_stat ? "FAIL" : "OK",
                      ctx->gpr[0]._u32[0] & SPU_LS_MASK, ea); }
        ctx->resv_valid = 0;                           /* reservation consumed */
        spu_lockline_unlock_ea(ea & ~127u, MFC_ATOMIC_LINE);
        if (ctx->atomic_stat == 0) {
            spu_taskset_line_committed(ea & ~127u);
            if (g_spu_line_commit_hook) g_spu_line_commit_hook(ea & ~127u);
            if (PS3_FT_ON()) ps3_ft_line_note(ea & ~127u, spu_ft_who(ctx));
        }
        return 1;

    case MFC_PUTLLUC_CMD:
    case MFC_PUTQLLUC_CMD:
        spu_lockline_lock_ea(ea & ~127u, MFC_ATOMIC_LINE);
        { extern void spu_lockguard_check(spu_context*, uint32_t, const uint8_t*, uint32_t, const char*);
          spu_lockguard_check(ctx, ea, ls, MFC_ATOMIC_LINE, "PUTLLUC"); }
        spu_put_bytes(mem, ls, MFC_ATOMIC_LINE);       /* unconditional store, head last */
        /* Unconditional, so it invalidates EVERY reservation on the line --
         * this SPU's included, which is why the notify runs before the
         * bookkeeping below rather than after it. A peer left holding a
         * reservation here would commit a PUTLLC against a snapshot this store
         * has already overwritten. */
        spu_coh_notify_write(ea);
        ctx->resv_valid = 0; ctx->atomic_stat = 2;   /* PUTLLUC complete */
        spu_lockline_unlock_ea(ea & ~127u, MFC_ATOMIC_LINE);
        spu_taskset_line_committed(ea & ~127u);
        if (g_spu_line_commit_hook) g_spu_line_commit_hook(ea & ~127u);
        if (PS3_FT_ON()) ps3_ft_line_note(ea & ~127u, spu_ft_who(ctx));
        return 1;

    default:
        return 0;
    }
}

#ifdef PS3_SPU_JOBCAP
/* SPU_JOB_CAPTURE / SPU_JOB_REPLAY (spu_jobcap.c): a replay serves an atomic
 * from its record; a capture records it, line and status, after it ran. */
static int spu_mfc_atomic(spu_context* ctx, uint32_t cmd)
{
    if (cmd == MFC_GETLLAR_CMD) SPU_JS_ADD(SPU_JS_LLAR, 1);
    else if (cmd == MFC_PUTLLC_CMD) SPU_JS_ADD(SPU_JS_LLC, 1);
    else if (cmd == MFC_PUTLLUC_CMD || cmd == MFC_PUTQLLUC_CMD) SPU_JS_ADD(SPU_JS_LLUC, 1);
    if (SPU_JOBCAP_ANY() &&
        (cmd == MFC_GETLLAR_CMD || cmd == MFC_PUTLLC_CMD ||
         cmd == MFC_PUTLLUC_CMD || cmd == MFC_PUTQLLUC_CMD)) {
        if (spu_jobcap_atomic(ctx, cmd))
            return 1;
        const int r = spu_mfc_atomic_body(ctx, cmd);
        if (r)
            spu_jobcap_atomic_done(ctx, cmd);
        return r;
    }
    return spu_mfc_atomic_body(ctx, cmd);
}
#endif

/* Told of every SPU GET before its copy, when set (a port's or library's
 * probe: cellGcmSys.c's GCM_ZPASS_TRACE). NULL: one load and a branch. */
void (*g_spu_get_observer)(uint32_t ea, uint32_t size) = NULL;

static int channel_is_mfc(uint32_t ch)
{
    switch (ch) {
    case MFC_WrMSSyncReq: case MFC_RdTagMask:  case MFC_LSA:
    case MFC_EAH:         case MFC_EAL:         case MFC_Size:
    case MFC_TagID:       case MFC_Cmd:         case MFC_WrTagMask:
    case MFC_WrTagUpdate: case MFC_RdTagStat:   case MFC_RdListStallStat:
    case MFC_WrListStallAck: case MFC_RdAtomicStat:
        return 1;
    default:
        return 0;
    }
}

/* ===========================================================================
 * Channel write
 * ===========================================================================*/
/* One switch for the channel functions' own diagnostics (SPU_CHHIST, SPU_POLLTRACE,
 * SPU_WHOPOLLS and the SPU_LSDUMP inside it), as spu_dma_diag is for the DMA path: 0 while none
 * is set. SPU_CHAN_DIAG=1 runs them all. */
static int spu_chan_diag(void)
{
    static SPU_DIAG_LINE struct { int v; char pad[60]; } s_line = { -1, { 0 } };
    int v = s_line.v;
    if (v < 0) {
        v = getenv("SPU_CHAN_DIAG") || getenv("SPU_CHHIST") || getenv("SPU_POLLTRACE") ||
            getenv("SPU_WHOPOLLS") || getenv("SPU_LSDUMP");
        s_line.v = v;
    }
    return v;
}

#if defined(_MSC_VER)
#define SPU_CH_NOINLINE __declspec(noinline)
#else
#define SPU_CH_NOINLINE __attribute__((noinline))
#endif

static SPU_CH_NOINLINE void spu_wrch_full(spu_context* ctx, uint32_t channel, u128 value);

/* The atomics' own diagnostics, as spu_chan_diag is for the channels: 0 while
 * none of them is set. SPU_ATOM_LEAN=0 also makes it 1, for an A/B. */
#define SPU_ATOM_LEAN_DEFAULT 1
static int spu_atom_diag(void)
{
    static SPU_DIAG_LINE struct { int v; char pad[60]; } s_line = { -1, { 0 } };
    int v = s_line.v;
    if (v < 0) {
        const char* e = getenv("SPU_ATOM_LEAN");
        v = !(e ? atoi(e) : SPU_ATOM_LEAN_DEFAULT) ||
            getenv("SPU_POLLTRACE") || getenv("SPU_ATOMTRACE") || getenv("YDKJ_CRI_CHAIN") ||
            getenv("SPU_ATOM_EA") || getenv("SPU_LLARWATCH") || getenv("SPU_PUTLLC_WHY") ||
            getenv("SPU_SIG_TRACE") || getenv("SPU_LOCKGUARD");
        s_line.v = v;
    }
    return v;
}

/* GETLLAR and PUTLLC without spu_wrch_full's frame: eight pushes, two saved XMM
 * registers and the security cookie, plus the knob checks of its dispatch and of
 * spu_mfc_atomic. The same transactions as spu_mfc_atomic in the same order.
 * Anything it does not cover returns 0 and takes that path. */
static SPU_CH_NOINLINE int spu_atomic_lean(spu_context* ctx, uint32_t cmd)
{
    extern uint32_t g_barrier_sync_watch;
    if (spu_atom_diag() || g_barrier_sync_watch || (void*)ctx == g_spurs_pm_trace_ctx || PS3_FT_ON())
        return 0;
    const uint32_t ea = ctx->mfc_eal & ~(uint32_t)(MFC_ATOMIC_LINE - 1);
    if (!mfc_ea_range_committed(ea, MFC_ATOMIC_LINE)) return 0;
    uint8_t* ls = &ctx->ls[ctx->mfc_lsa & SPU_LS_MASK];
    uint8_t* mem = vm_base + ea;
    if (cmd == MFC_GETLLAR_CMD) {
        spu_llar_backoff(ctx, ea);
        yz_lockstep_tick(ctx);
        const int fast = spu_coh_reserve_fast(ctx, ea);
        if (!fast) {
            spu_lockline_lock_ea(ea, MFC_ATOMIC_LINE);
            spu_coh_reserve(ctx, ea);
        }
        memcpy(ls, mem, MFC_ATOMIC_LINE);              /* one read of the line: see spu_mfc_atomic */
        memcpy(ctx->resv_line, ls, MFC_ATOMIC_LINE);
        if (!fast) { ctx->resv_ea = ea; ctx->resv_valid = 1; }
        ctx->atomic_stat = 4;
        ctx->dbg_getllar++;
        spu_llar_spin_note(ctx, ea);
        if (!fast) spu_lockline_unlock_ea(ea, MFC_ATOMIC_LINE);
        return 1;
    }
    spu_lockline_lock_ea(ea, MFC_ATOMIC_LINE);
    const int won = ctx->resv_valid && ctx->resv_ea == ea &&
                    memcmp(mem, ctx->resv_line, MFC_ATOMIC_LINE) == 0;
    if (won) {
        spu_put_bytes(mem, ls, MFC_ATOMIC_LINE);       /* head last */
        ctx->resv_valid = 0;                           /* no self-LR from the notify */
        spu_coh_notify_write(ea);
    }
    ctx->atomic_stat = won ? 0 : 1;
    ctx->resv_valid = 0;                               /* reservation consumed */
    spu_lockline_unlock_ea(ea, MFC_ATOMIC_LINE);
    if (won) {
        spu_taskset_line_committed(ea);
        if (g_spu_line_commit_hook) g_spu_line_commit_hook(ea);
    }
    return 1;
}

/* The MFC address, size, tag and tag-mask channels, five of the six channel writes of a DMA,
 * are each a store into the context (the one spu_wrch_full makes). With no channel diagnostic
 * on they are made here, without that function's frame. */
void spu_wrch(spu_context* ctx, uint32_t channel, u128 value)
{
    SPU_JS_ADD(SPU_JS_WRCH, 1);
    if (channel >= MFC_LSA && channel <= MFC_WrTagMask && channel != MFC_Cmd && !spu_chan_diag()) {
        const uint32_t v = value._u32[0];
        switch (channel) {
        case MFC_LSA:   ctx->mfc_lsa = v;        return;
        case MFC_EAH:   ctx->mfc_eah = v;        return;
        case MFC_EAL:   ctx->mfc_eal = v;        return;
        case MFC_Size:  ctx->mfc_size = v;       return;
        case MFC_TagID: ctx->mfc_tag = v & 0x1F; return;
        default:        ctx->mfc_tag_mask = v;   return;   /* MFC_WrTagMask */
        }
    }
#ifndef PS3_SPU_JOBCAP
    if (channel == MFC_Cmd && !spu_chan_diag()) {
        const uint32_t v = value._u32[0];
        if ((v == MFC_GETLLAR_CMD || v == MFC_PUTLLC_CMD) && spu_atomic_lean(ctx, v)) return;
    }
#endif
    spu_wrch_full(ctx, channel, value);
}

static SPU_CH_NOINLINE void spu_wrch_full(spu_context* ctx, uint32_t channel, u128 value)
{
    /* SPU_JOB_CAPTURE / SPU_JOB_REPLAY: an outbound mailbox word is a job's
     * output; a replay compares it with the record and drops it. */
    if (SPU_JOBCAP_ANY() &&
        (channel == SPU_WrOutMbox || channel == SPU_WrOutIntrMbox) &&
        spu_jobcap_wrch_out(ctx, channel, value._u32[0]))
        return;
    /* SPU_CHHIST=1: which channels a job actually touches, and how often. A
     * worker that never issues an MFC command is either not being handed its
     * work descriptor or is waiting on a channel we never satisfy; the channel
     * mix distinguishes those. */
    if (spu_chan_diag()) { static int s_c = -1; if (s_c < 0) { const char* e = getenv("SPU_CHHIST"); s_c = e ? (atoi(e) > 0 ? atoi(e) : 2000) : 0; }
      if (s_c) { static unsigned long long w[128]; static unsigned long long n;
          w[channel & 127]++;
          if ((++n % (unsigned long long)s_c) == 0) { fprintf(stderr, "[chw] %llu writes:%c", n, 10);
              for (int i = 0; i < 128; i++) if (w[i])
                  fprintf(stderr, "   wrch ch%-3d %llu%c", i, w[i], 10); } } }
    uint32_t v = value._u32[0];  /* channel writes use the preferred slot */

    if (channel_is_mfc(channel)) {
        /* The address, size, tag and tag-mask channels only store into the context (as
         * mfc_channel_write does): no engine lookup for them. It was looked up for each, six
         * times or more a DMA. */
        switch (channel) {
        case MFC_LSA:       ctx->mfc_lsa = v;          return;
        case MFC_EAH:       ctx->mfc_eah = v;          return;
        case MFC_EAL:       ctx->mfc_eal = v;          return;
        case MFC_Size:      ctx->mfc_size = v;         return;
        case MFC_TagID:     ctx->mfc_tag = v & 0x1F;   return;
        case MFC_WrTagMask: ctx->mfc_tag_mask = v;     return;
        default:            break;
        }
        /* Atomic line ops (GETLLAR/PUTLLC/...) need real reservation semantics,
         * not the plain GET/PUT the DMA engine would do. */
        if (channel == MFC_Cmd && spu_mfc_atomic(ctx, v))
            return;
        mfc_channel_write(mfc_for(ctx), ctx, channel, v);
        /* MFC tag-status-update EVENT producer (channel-stall milestone). Our
         * DMA completes synchronously, so the instant the program arms tag
         * notification (MFC_WrTagUpdate with a non-zero mode = any/all), the
         * tags in MFC_WrTagMask are already complete -- pend the tag event
         * (bit 0, MFC_TAG_STATUS_UPDATE_EVENT) when the SPU has it enabled, and
         * wake any host thread blocked in rdch SPU_RdEventStat. This is the
         * long-missing producer for event_status (previously only ever cleared
         * via WrEventAck -> RdEventStat waits could never complete). */
        if (channel == MFC_WrTagUpdate && v != 0 && (ctx->event_mask & 0x1u)) {
            SPU_EVENT_SET(ctx, 0x1u);
            spu_ch_wake(ctx);
        }
        return;
    }

    switch (channel) {
    case SPU_WrOutMbox:
        /* A raw SPU's outbound mailbox is one entry deep and wrch stalls while
         * it is full. Buffering instead let two replies queue up, and a PPU
         * that tests bit 0 of the count -- Tornado Outbreak's boot handshake,
         * func_000D5A10 -- read count 2 as empty and spun forever (an
         * intermittent boot hang). Raw SPUs only: their reader is the PPU
         * polling the MMIO window, whereas SPURS-thread mailboxes are drained
         * by paths that do not wake a stalled writer. A raw SPU's local store
         * is the guest window, not its own buffer. */
        if (ctx->ls != ctx->ls_store)
            while (ctx->ch_out_mbox.count >= SPU_MBOX_DEPTH && ctx->status != SPU_STATUS_STOPPED) {
                spu_honour_stop_request(ctx);
                Sleep(0);
            }
        spu_channel_write(&ctx->ch_out_mbox, v);
        /* SPU_DBG_MBOX=1: depth after the write. The image-1 SPUs publish their
         * LS work buffer here (LS 0x11D4) and then poll it, and the guest sets
         * class-2 mask 0x3 -- which excludes the plain-mailbox bit 0x10 -- so
         * this write raises no interrupt and the PPU must POLL to see it. If the
         * depth climbs and stays, nobody is polling and the message is stranded.
         * That is the difference between "the PPU is slow" and "the PPU never
         * looks", which no other probe here distinguishes. */
        { static int _d = -1; if (_d < 0) _d = getenv("SPU_DBG_MBOX") ? 1 : 0;
          if (_d) { static unsigned long _n = 0; if (++_n <= 24)
            fprintf(stderr, "[spu-outmbox] spu=%X wrote 0x%08X depth=%u\n",
                    ctx->spu_id, v, (unsigned)ctx->ch_out_mbox.count); } }
        { static int s_t = -1; if (s_t < 0) s_t = getenv("SPU_MBOXTRACE") ? 1 : 0;
          if (s_t) fprintf(stderr, "[spu-mbox] OUT  grp=0x%X spu=0x%X val=0x%08X\n",
                           ctx->spu_group_id, ctx->spu_id, v); }
        /* Plain mailbox data is consumed by the following interrupt request. */
        break;
    case SPU_WrOutIntrMbox:
        { static int s_t = -1; if (s_t < 0) s_t = getenv("SPU_MBOXTRACE") ? 1 : 0;
          if (s_t) fprintf(stderr, "[spu-mbox] INTR grp=0x%X spu=0x%X val=0x%08X\n",
                           ctx->spu_group_id, ctx->spu_id, v); }
        if (g_spu_user_event_hook && g_spu_user_event_hook(ctx, v)) break;
        spu_channel_write(&ctx->ch_out_intr_mbox, v);
        if (g_spu_out_mbox_hook) g_spu_out_mbox_hook(ctx->spu_group_id, ctx->spu_id, 1, v);
        break;
    case SPU_WrDec:          ctx->decrementer = v;
                             ctx->dec_base_ns = spu_dec_now();              break;
    case SPU_WrEventMask:    ctx->event_mask = v;                           break; /* WrEventMask */
    case SPU_WrEventAck:
        SPU_JS_ADD(SPU_JS_EVACK, 1);
        /* Every producer of the LR bit -- the PPU coherent store, a peer
         * SPU's PUTLLC, PUTLLUC or plain PUT -- raises it with an atomic OR,
         * and this clears with an atomic AND (SPU_EVENT_SET/CLEAR), so a raise
         * landing beside the ack keeps its bit. A plain read-modify-write here
         * once wrote a stale word back over a concurrent raise: the edge was
         * gone, and an SPU that had acknowledged the events it read went back
         * to sleep believing it still held a reservation it had already lost.
         * The lock-line lock this took against that is not needed with the
         * atomics, and it was the most taken acquisition of an EDGE job in
         * God of War: Ascension (2 of its 4.4, one per list-stall interrupt). */
        SPU_EVENT_CLEAR(ctx, v);
        /* A stall-and-notify nobody has read yet stays pending. We run a
         * resumed list inline, inside the MFC_WrListStallAck that resumes it,
         * so its next stall can land BEFORE the handler acknowledges the event
         * it was taken for; on hardware the MFC gets there later, after the
         * ack. Acking then cleared that new edge while the list stayed parked
         * (list_stall_stat set, Sn clear). */
        if ((v & 0x2u) && ctx->list_stall_stat)
            SPU_EVENT_SET(ctx, 0x2u);
        break;
    case SPU_WrSRR0:         ctx->srr0 = v;                                 break;
    default:
        /* Unknown / unhandled channel write -- ignore (matches a no-op SPU). */
        break;
    }
}

/* ===========================================================================
 * Channel-stall contract (faithful-adopt, from canersaka's fork).
 *
 * A blocking spu_rdch on an empty read channel parks the SPU host thread on a
 * per-SPU CV until a producer (mailbox/signal write, event raise) calls
 * spu_ch_wake -- never fabricating a value. Under SPU_LOCKSTEP the wait
 * releases the run token first (block_begin) so a peer SPU that must post the
 * awaited data is never blocked on this ctx. A 10 ms re-poll is the missed-wake
 * safety net. Opt-in (env SPU_CH_BLOCK=1), default OFF while the producers
 * (mailbox/signal writes, MFC tag-status event raise) are being wired -- until
 * then blocking a read whose producer is missing would hang, so default stays
 * legacy non-blocking with zero regression, exactly like the lockstep gate.
 * ===========================================================================*/
/* Set by runtime/spu/spu_raw.c once a raw SPU exists. A raw SPU runs on its own
 * host thread against a PPU that pokes its mailboxes by MMIO, so an empty
 * RdInMbox must PARK, not fabricate a zero -- there is no scheduler above it to
 * retry. Off unless a raw SPU is actually created, so no other port changes. */
int g_spu_force_ch_block = 0;

static int yz_ch_block(void)
{
    static int v = -1;
    if (v < 0) v = getenv("SPU_CH_BLOCK") ? 1 : 0;
    return v || g_spu_force_ch_block;
}

/* Would rdch complete right now? Plain reads + the 10 ms re-poll cover cross-
 * thread visibility (x86 TSO + the wait syscall's barrier); the s43 atomics are
 * a later refinement. */
/* MFC_LLR_LOST_EVENT (0x400) -- the only producer for it.
 *
 * The SPU "wait until another processor touches this variable" idiom is: GETLLAR
 * the 128-byte line, set the event mask to Lr, then block in
 * `rdch SPU_RdEventStat` until the reservation is lost. Nothing ever raised that
 * bit, so an SPU using it waited forever -- ps1_netemu's GPU core (SPU 4) parks
 * at pc=0x0A5E8 with evmask=0x400 exactly here while the PPU spins waiting on the
 * SPU. Deadlock, and the reason the PS1 core never starts.
 *
 * Losing a reservation means the reserved line changed, and GETLLAR already
 * snapshots it, so compare against that snapshot rather than hooking every store.
 * ponytail: polled, not store-hooked -- one 128-byte memcmp per 10 ms poll on an
 * already-blocked SPU, and nothing at all on the PPU store path. The ceiling is
 * one poll of wake latency, and an A-B-A write that restores the same bytes
 * between polls is missed; hook the writers if either ever matters.
 */
static void spu_resv_lost_poll(spu_context* ctx)
{
    if (!(ctx->event_mask & 0x400u) || !ctx->resv_valid) return;
    if (!vm_base || ctx->resv_ea == 0) return;
    if (memcmp(vm_base + ctx->resv_ea, ctx->resv_line, 128) != 0) {
        ctx->resv_valid = 0;
        SPU_EVENT_SET(ctx, 0x400u);
    }
}

static int spu_ch_ready(spu_context* ctx, uint32_t channel)
{
    if (channel == SPU_RdEventStat) spu_resv_lost_poll(ctx);
    switch (channel) {
    case SPU_RdInMbox:      return ctx->rcv_evt_n != 0 || ctx->ch_in_mbox.count != 0;
    case SPU_RdSigNotify1:  return ctx->ch_sig_notify[0].count != 0;
    case SPU_RdSigNotify2:  return ctx->ch_sig_notify[1].count != 0;
    case SPU_RdEventStat:   return (ctx->event_status & ctx->event_mask) != 0;
    default:                return 1;   /* non-blocking channels: always ready */
    }
}

/* Signal the per-SPU wait CV so a blocked spu_rdch re-checks its predicate.
 * MUST be called by every producer AFTER it makes a read predicate true. */
void spu_ch_wake(spu_context* ctx)
{
    if (!ctx) return;
    WakeAllConditionVariable((CONDITION_VARIABLE*)&ctx->ch_wait_cv);
}

/* PS3_FTRACE: when this SPU thread last left a blocking wait. The time between
 * two waits is a busy span, tagged with the lifted image and the SPURS workload
 * id the kernel keeps at LS 0x1DC (SpursKernelContext.wklCurrentId) when it
 * goes idle. Waits shorter than PS3_FTRACE_MIN_US do not split a busy span. */
static SPU_TLS uint64_t t_ft_busy0;

static void spu_ft_wait_span(spu_context* ctx, uint32_t channel, uint64_t t0)
{
    const uint64_t t1 = ps3_ft_now();
    if (t1 - t0 < ps3_ft_min_ns()) return;
    /* Not for a policy module's context: its worker records each run as a
     * busy span (cellSpurs.c), and t_ft_busy0 outlives the run, so the span
     * from here would cover the time the worker sat idle between runs too --
     * the trace showed more EDGE runs open than there are workers. */
    if (t_ft_busy0 && t0 > t_ft_busy0 && !ctx->policy_mode) {
        const uint8_t* w = ctx->ls + 0x1DC;
        ps3_ft_span(PS3_FT_SPU_BUSY, ctx->spu_id, (uint32_t)ctx->image_id,
                    ((uint32_t)w[0] << 24) | ((uint32_t)w[1] << 16) | ((uint32_t)w[2] << 8) | w[3],
                    t_ft_busy0, t0);
    }
    ps3_ft_span(PS3_FT_SPU_WAIT, ctx->spu_id, channel, ctx->pc & SPU_LS_MASK, t0, t1);
    t_ft_busy0 = t1;
}

/* Block the calling SPU host thread until `channel` is readable. */
static void spu_ch_wait(spu_context* ctx, uint32_t channel, const char* op)
{
    if (!yz_ch_block() || spu_ch_ready(ctx, channel)) return;
    const uint64_t ft_t0 = PS3_FT_ON() ? ps3_ft_now() : 0;

    { static unsigned long bn = 0; unsigned long n = ++bn;
      if (n <= 50 || (n % 512) == 0)
        fprintf(stderr, "[ch-block] spu=%X pc=0x%05X op=%s ch=%u evstat=0x%X evmask=0x%X\n",
                ctx->spu_id, ctx->pc & SPU_LS_MASK, op, channel,
                ctx->event_status, ctx->event_mask); }

    ctx->status = SPU_STATUS_WAITING_CHANNEL;
    yz_lockstep_block_begin(ctx);          /* release the run token before the OS wait */
    {
        unsigned long long start = GetTickCount64(), next_hb = 2000;
        while (!spu_ch_ready(ctx, channel)) {
            if (ctx->stop_request) {
                yz_lockstep_block_end(ctx);
                spu_honour_stop_request(ctx);
            }
            AcquireSRWLockExclusive((SRWLOCK*)&ctx->ch_wait_lock);
            if (!spu_ch_ready(ctx, channel))
                SleepConditionVariableSRW((CONDITION_VARIABLE*)&ctx->ch_wait_cv,
                                          (SRWLOCK*)&ctx->ch_wait_lock, 10, 0);
            ReleaseSRWLockExclusive((SRWLOCK*)&ctx->ch_wait_lock);
            unsigned long long waited = GetTickCount64() - start;
            if (waited >= next_hb) {
                fprintf(stderr, "[ch-wait] spu=%X pc=0x%05X ch=%u waited=%llums evstat=0x%X evmask=0x%X resv[valid=%d ea=0x%08X]\n",
                        ctx->spu_id, ctx->pc & SPU_LS_MASK, channel, waited,
                        ctx->event_status, ctx->event_mask,
                        ctx->resv_valid, ctx->resv_ea);
                fflush(stderr);
                next_hb = ((waited / 2000) + 1) * 2000;
            }
        }
    }
    yz_lockstep_block_end(ctx);            /* rejoin the rotation, reacquire the token */
    if (ft_t0) spu_ft_wait_span(ctx, channel, ft_t0);
    ctx->status = SPU_STATUS_RUNNING;
}

/* ===========================================================================
 * Channel read (returns value in the preferred word slot)
 * ===========================================================================*/
static SPU_CH_NOINLINE u128 spu_rdch_full(spu_context* ctx, uint32_t channel);

/* The decrementer must actually DECREMENT. Returning the latched WrDec
 * value verbatim makes every `rdch $ch8` deadline poll spin forever: the
 * elapsed-time term is always zero, so the deadline never passes. LBP's
 * wwsjob SPURS policy module hangs on exactly that at LS 0x2D68:
 *
 *     2d6c:  lqa   $2, 0x1530     ; deadline
 *     2d74:  rdch  $5, $ch8       ; now  <- always read 0
 *     2d78:  sf    $6, $2, $5     ; now - deadline
 *     2d80:  cgti  $5, $6, 0
 *     2d88:  binz  $2, $0         ; leave once it goes positive
 *
 * It never leaves, never reaches its first DMA, and blocks the workload.
 * Wraparound on subtract is deliberate -- it is what hardware does, and the
 * `cgti > 0` test above is written to tolerate it.
 *
 * The job manager reads it five times a job. Each read made six 64-bit divides
 * here and in spu_host_ns: 2-3 ms of worker time a flip in God of War:
 * Ascension's fight. So the stamp is in the clock's own counts (spu_dec_now),
 * and counts become ticks by one multiply: only the ticks' low 32 bits count,
 * and those are bits 32-63 of a 32.32 product whose top bits may wrap. */
static uint32_t spu_rdch_dec(spu_context* ctx)
{
    /* Never armed by a WrDec: stamp the base on first read rather than
     * measuring from epoch 0, which would subtract the host's entire
     * uptime and hand back a wild value to code that has every right to
     * read the decrementer before writing it. */
    if (!ctx->dec_base_ns) ctx->dec_base_ns = spu_dec_now();
    return ctx->decrementer - spu_dec_ticks(spu_dec_now() - ctx->dec_base_ns);
}

/* The MFC read channels, SPU_RdMachStat and SPU_RdDec, with no channel diagnostic on: the stop
 * check and the field, read as spu_rdch_full reads it, without that function's frame. */
#ifdef PS3_SPU_JOBCAP
static u128 spu_rdch_body(spu_context* ctx, uint32_t channel)
#else
u128 spu_rdch(spu_context* ctx, uint32_t channel)
#endif
{
    if ((channel_is_mfc(channel) || channel == SPU_RdMachStat || channel == SPU_RdDec) && !spu_chan_diag()) {
        spu_honour_stop_request(ctx);
        return spu_make_preferred_u32(channel == SPU_RdMachStat ? (uint32_t)(ctx->int_enable & 1u) :
                                      channel == SPU_RdDec      ? spu_rdch_dec(ctx)
                                                                : mfc_channel_read(ctx, channel));
    }
    return spu_rdch_full(ctx, channel);
}

static SPU_CH_NOINLINE u128 spu_rdch_full(spu_context* ctx, uint32_t channel)
{
    spu_honour_stop_request(ctx);
    if (spu_chan_diag()) { static int s_c = -1; if (s_c < 0) { const char* e = getenv("SPU_CHHIST"); s_c = e ? (atoi(e) > 0 ? atoi(e) : 2000) : 0; }
      if (s_c) { static unsigned long long r[128]; static unsigned long long n;
          r[channel & 127]++;
          if ((++n % (unsigned long long)s_c) == 0) { fprintf(stderr, "[chr] %llu reads:%c", n, 10);
              for (int i = 0; i < 128; i++) if (r[i])
                  fprintf(stderr, "   rdch ch%-3d %llu%c", i, r[i], 10); } } }
    /* Block (never fabricate) on an empty producer-fed read channel (opt-in
     * SPU_CH_BLOCK). RdEventStat now has a producer (the MFC tag-status event
     * raise above), but only block it when the SPU has actually enabled events
     * (event_mask != 0) -- a masked-off read must return 0 immediately, not
     * park forever. RdInMbox/RdSigNotify park on their PPU producers. */
    if (channel == SPU_RdInMbox || channel == SPU_RdSigNotify1 || channel == SPU_RdSigNotify2)
        spu_ch_wait(ctx, channel, "rdch");
    else if (channel == SPU_RdEventStat && ctx->event_mask != 0)
        spu_ch_wait(ctx, channel, "rdch");

    uint32_t v = 0;

    if (spu_chan_diag()) { static int s_t = -1; if (s_t < 0) s_t = getenv("SPU_POLLTRACE") ? 1 : 0;
      if (s_t) { static uint64_t s_c[10] = {0}; static uint64_t s_tot = 0;
        int b = (channel==SPU_RdInMbox)?0:(channel==SPU_RdSigNotify1)?1:(channel==SPU_RdSigNotify2)?2:
                (channel==SPU_RdDec)?3:(channel==SPU_RdEventStat)?4:(channel==SPU_RdEventMask)?5:
                (channel==MFC_RdTagStat)?6:(channel==MFC_RdAtomicStat)?7:(channel==SPU_RdMachStat)?8:9;
        s_c[b]++;
        if ((++s_tot % 2000000) == 0)
          fprintf(stderr, "[rdch] InMbox=%llu Sig1=%llu Sig2=%llu Dec=%llu EvStat=%llu EvMask=%llu TagStat=%llu AtomStat=%llu MachStat=%llu other=%llu\n",
            (unsigned long long)s_c[0],(unsigned long long)s_c[1],(unsigned long long)s_c[2],(unsigned long long)s_c[3],
            (unsigned long long)s_c[4],(unsigned long long)s_c[5],(unsigned long long)s_c[6],(unsigned long long)s_c[7],
            (unsigned long long)s_c[8],(unsigned long long)s_c[9]); } }

    if (channel_is_mfc(channel)) {
        v = mfc_channel_read(ctx, channel);
        return spu_make_preferred_u32(v);
    }

    switch (channel) {
    case SPU_RdInMbox:
        if (ctx->rcv_evt_n > 0) { v = ctx->rcv_evt[ctx->rcv_evt_i++]; ctx->rcv_evt_n--; }
        else v = spu_channel_read(&ctx->ch_in_mbox);
        break;
    case SPU_RdSigNotify1:  v = spu_channel_read(&ctx->ch_sig_notify[0]); break;
    case SPU_RdSigNotify2:  v = spu_channel_read(&ctx->ch_sig_notify[1]); break;
    case SPU_RdDec:         v = spu_rdch_dec(ctx);                      break;
    case SPU_RdEventMask:   v = ctx->event_mask;                        break;
    case SPU_RdEventStat:   spu_resv_lost_poll(ctx); v = ctx->event_status; break;
    /* CBEA 9.8: numeric bit 0 is interrupt-enable, independent of run status.
     * This runtime models nonisolated SPUs, so the isolation bit stays clear. */
    case SPU_RdMachStat:    v = ctx->int_enable & 1u; break;
    case SPU_RdSRR0:        v = ctx->srr0;                              break;
    default:
        v = 0;
        break;
    }
    return spu_make_preferred_u32(v);
}

#ifdef PS3_SPU_JOBCAP
/* SPU_JOB_CAPTURE / SPU_JOB_REPLAY: channel reads are a job's other input. */
u128 spu_rdch(spu_context* ctx, uint32_t channel)
{
    SPU_JS_ADD(SPU_JS_RDCH, 1);
    if (SPU_JOBCAP_ANY()) {
        u128 v;
        if (spu_jobcap_rdch(ctx, channel, &v))
            return v;
        v = spu_rdch_body(ctx, channel);
        spu_jobcap_rdch_done(ctx, channel, v);
        return v;
    }
    return spu_rdch_body(ctx, channel);
}
#endif

/* ===========================================================================
 * Channel count (rchcnt) -- how many entries can be read/written right now
 * ===========================================================================*/
#ifdef PS3_SPU_JOBCAP
static uint32_t spu_rchcnt_body(spu_context* ctx, uint32_t channel)
#else
uint32_t spu_rchcnt(spu_context* ctx, uint32_t channel)
#endif
{
    spu_honour_stop_request(ctx);
    /* SPU_WHOPOLLS=<n>: rchcnt/park accounting PER SPU, printed every n calls
     * with the pc each SPU is sitting at.
     *
     * SPU_CHHIST sums every SPU into one histogram, which is exactly the wrong
     * shape for a deadlock: it showed rchcnt ch0/ch4 climbing past 1.7 billion
     * while MFC_WrTagUpdate (ch23) stayed frozen, i.e. somebody polls forever
     * and somebody else stopped doing DMA -- without saying whether that is one
     * SPU or two. The freeze under investigation is the PPU-side spin in
     * func_000D2298 waiting for spu4 to advance a counter at 0x002DF008, so
     * which SPU is parked, and on what, is the whole question. */
    if (spu_chan_diag()) { static int s_w = -1;
      if (s_w < 0) { const char* e = getenv("SPU_WHOPOLLS");
        s_w = e ? (atoi(e) > 0 ? atoi(e) : 4000000) : 0; }
      if (s_w) { static unsigned long long c[8][40]; static unsigned long long n;
          static uint32_t lastpc[8], lastst[8], lastmask[8];
          static uint32_t lastsig[8][2], lastmb[8], lastrea[8];
          static int lastrv[8], lastrd[8];
          static uint32_t lastline[8][8], lastls[8][8];
          static uint32_t lastlsa[8], lastr90[8];
          const unsigned sp = (unsigned)(ctx->spu_id & 7u);
          if (channel < 40u) c[sp][channel]++;
          lastpc[sp] = (uint32_t)ctx->pc & SPU_LS_MASK;
          lastst[sp] = ctx->event_status; lastmask[sp] = ctx->event_mask;
          lastsig[sp][0] = ctx->ch_sig_notify[0].count;
          lastsig[sp][1] = ctx->ch_sig_notify[1].count;
          lastmb[sp] = ctx->ch_in_mbox.count;
          lastrv[sp] = ctx->resv_valid; lastrea[sp] = ctx->resv_ea;
          lastlsa[sp] = ctx->mfc_lsa & SPU_LS_MASK;
          lastr90[sp] = ctx->gpr[90]._u32[0];
          lastrd[sp] = (ctx->resv_valid && vm_base && ctx->resv_ea)
                     ? (memcmp(vm_base + ctx->resv_ea, ctx->resv_line, 128) != 0)
                     : -1;
          { static int s_ld2 = -2; static uint32_t s_lo2;
            if (s_ld2 == -2) { const char* e5 = getenv("SPU_LSDUMP");
                               s_ld2 = e5 ? 1 : 0;
                               s_lo2 = e5 ? (uint32_t)strtoul(e5,0,16) : 0u; }
            if (s_ld2 && ctx->ls)
                for (int z = 0; z < 8; z++) {
                    const uint8_t* l8 = ctx->ls + ((s_lo2 + z * 4) & SPU_LS_MASK);
                    lastls[sp][z] = ((uint32_t)l8[0] << 24) | ((uint32_t)l8[1] << 16)
                                  | ((uint32_t)l8[2] << 8) | l8[3];
                } }
          for (int z = 0; z < 8; z++) {
              const uint8_t* b8 = ctx->resv_line + z * 4;
              lastline[sp][z] = ((uint32_t)b8[0] << 24) | ((uint32_t)b8[1] << 16)
                              | ((uint32_t)b8[2] << 8) | b8[3];
          }
          if ((++n % (unsigned long long)s_w) == 0) {
              fprintf(stderr, "[whopolls] %llu rchcnt calls\n", n);
              for (unsigned q = 0; q < 8; q++) {
                  int any = 0;
                  for (unsigned k = 0; k < 40; k++) if (c[q][k]) any = 1;
                  if (!any) continue;
                  /* The channel state each poll is actually testing. Counts
                   * alone cannot say whether a poll returns 0 or 1, and that is
                   * the difference between "the SPU is not being told" and "the
                   * SPU is told and ignores it". */
                  fprintf(stderr, "   spu%u pc=0x%05X ev[st=%08X mask=%08X]"
                                  " sig[%u %u] inmbox=%u", q, lastpc[q],
                          lastst[q], lastmask[q], lastsig[q][0], lastsig[q][1],
                          lastmb[q]);
                  /* The reservation is the other half of an evmask=0x400 wait:
                   * spu_resv_lost_poll returns immediately unless resv_valid,
                   * so a cleared reservation is indistinguishable from "nobody
                   * wrote the line" in event_status alone -- and they are
                   * different bugs. diff says whether the line has actually
                   * changed under the snapshot right now. */
                  /* mfc_lsa and r90 alongside the reservation. GETLLAR
                   * copies the line to &ls[mfc_lsa] and to resv_line from the
                   * same source, so a snapshot that disagrees with the local
                   * store can only mean mfc_lsa was not what the SPU asked for
                   * -- and the SPU computes both that LSA and the address its
                   * compare reads from r90. Printing the two together is what
                   * decides it. */
                  fprintf(stderr, " resv[v=%d ea=0x%08X diff=%d]"
                                  " mfc_lsa=0x%05X r90=0x%08X",
                          lastrv[q], lastrea[q], lastrd[q],
                          lastlsa[q], lastr90[q]);
                  /* And the line itself. "The reservation is intact and the
                   * line has not changed" still does not say what the SPU is
                   * waiting FOR; the words do. Snapshot side, so it is exactly
                   * what the SPU last read. */
                  /* SPU_LSDUMP=<hex LS offset>: 8 words of this SPU's local
                   * store. The reserved line says what the SPU can SEE; its LS
                   * says what it BELIEVES. For the spu4 deadlock those are the
                   * two numbers to compare -- its consumed counter is staged at
                   * LS 0x10888 (the counter PUT's lsa 0x10880, +8). */
                  { static int s_ld = -2; static uint32_t s_lo;
                    if (s_ld == -2) { const char* e4 = getenv("SPU_LSDUMP");
                                      s_ld = e4 ? 1 : 0;
                                      s_lo = e4 ? (uint32_t)strtoul(e4,0,16) : 0u; }
                    if (s_ld) {
                        fprintf(stderr, " ls[0x%05X:", s_lo);
                        for (int z = 0; z < 8; z++)
                            fprintf(stderr, " %08X", lastls[q][z]);
                        fprintf(stderr, "]");
                    } }
                  if (lastrv[q]) {
                      fprintf(stderr, " line[");
                      for (int z = 0; z < 8; z++)
                          fprintf(stderr, "%s%08X", z ? " " : "", lastline[q][z]);
                      fprintf(stderr, "]");
                  }
                  for (unsigned k = 0; k < 40; k++) if (c[q][k])
                      fprintf(stderr, " ch%u=%llu", k, c[q][k]);
                  fprintf(stderr, "\n");
              }
              fflush(stderr);
          } } }
    /* SPU_CHHIST also covers rchcnt. It used to instrument only wrch/rdch,
     * which is the one place a parked persistent worker is guaranteed NOT to
     * appear: park_on_empty_inmbox halts from inside THIS function, so a
     * worker that polls rchcnt and parks produced a completely empty channel
     * histogram and read as 'never touches a channel'. */
    if (spu_chan_diag()) { static int s_c = -1;
      if (s_c < 0) { const char* e = getenv("SPU_CHHIST");
        s_c = e ? (atoi(e) > 0 ? atoi(e) : 2000) : 0; }
      if (s_c) { static unsigned long long c[128]; static unsigned long long n;
          c[channel & 127]++;
          if ((++n % (unsigned long long)s_c) == 0) {
              fprintf(stderr, "[chc] %llu rchcnt:%c", n, 10);
              for (int i = 0; i < 128; i++) if (c[i])
                  fprintf(stderr, "   rchcnt ch%-3d %llu%c", i, c[i], 10);
              fflush(stderr); } } }
    if (spu_chan_diag()) { static int s_t = -1; if (s_t < 0) s_t = getenv("SPU_POLLTRACE") ? 1 : 0;
      if (s_t) { static uint64_t s_cnt[8] = {0}; static uint64_t s_total = 0;
        int b = (channel==SPU_RdInMbox)?0:(channel==SPU_RdEventStat)?1:(channel==SPU_RdSigNotify1)?2:
                (channel==SPU_RdSigNotify2)?3:(channel==MFC_RdTagStat)?4:(channel==SPU_WrOutMbox)?5:
                (channel==SPU_WrOutIntrMbox)?6:7;
        s_cnt[b]++;
        if ((++s_total % 2000000) == 0)
          fprintf(stderr, "[pollcnt] InMbox=%llu EvStat=%llu Sig1=%llu Sig2=%llu TagStat=%llu OutMbox=%llu OutIntr=%llu other=%llu (ch last=%u)\n",
                  (unsigned long long)s_cnt[0],(unsigned long long)s_cnt[1],(unsigned long long)s_cnt[2],
                  (unsigned long long)s_cnt[3],(unsigned long long)s_cnt[4],(unsigned long long)s_cnt[5],
                  (unsigned long long)s_cnt[6],(unsigned long long)s_cnt[7], channel); } }
    switch (channel) {
    case SPU_RdInMbox:
        /* Synchronous persistent-worker park: after its handshake the SPU polls
         * the inbound mailbox for PPU commands; if empty and parking is armed,
         * halt (longjmp out of spu_run_with_halt) instead of spinning forever. */
        /* A pending sys_spu_thread_receive_event reply counts as readable
         * mailbox words: the worker checks rchcnt to decide whether its reply
         * has arrived, and parking on an "empty" inbox that actually holds the
         * reply strands it. */
        if (ctx->park_on_empty_inmbox && ctx->rcv_evt_n == 0 &&
            ctx->ch_in_mbox.count == 0) {
            extern void spu_halt(spu_context*);
            spu_halt(ctx);
        }
        return (uint32_t)ctx->rcv_evt_n + ctx->ch_in_mbox.count;           /* readable */
    /* Free slots, CLAMPED. The queue behind each channel is SPU_CHANNEL_CAP
     * deep -- deeper than the hardware depth reported here -- so `count` can
     * exceed the depth and a bare subtraction underflows, telling the SPU it
     * has four billion free slots. That silently converts a bounded mailbox
     * into an unbounded one for any title that polls before writing, which is
     * every SPU-heavy one. */
    case SPU_WrOutMbox:
        return ctx->ch_out_mbox.count >= SPU_MBOX_DEPTH
             ? 0u : (uint32_t)(SPU_MBOX_DEPTH - ctx->ch_out_mbox.count);
    case SPU_WrOutIntrMbox:
        return ctx->ch_out_intr_mbox.count >= SPU_INTR_MBOX_DEPTH
             ? 0u : (uint32_t)(SPU_INTR_MBOX_DEPTH - ctx->ch_out_intr_mbox.count);
    case SPU_RdSigNotify1:   return ctx->ch_sig_notify[0].count;
    case SPU_RdSigNotify2:   return ctx->ch_sig_notify[1].count;
    case MFC_Cmd:            return MFC_QUEUE_DEPTH - mfc_for(ctx)->queue_count;
    /* An enabled event pending, or 0 -- NOT the `default: 1` this used to fall
     * through to. The SPU idiom is `rchcnt SPU_RdEventStat; brnz -> rdch`: it
     * asks whether an event is pending and only commits to the BLOCKING read if
     * the answer is yes. Answering 1 unconditionally lured it into a read that
     * then parked forever, because rdch correctly blocks while
     * (event_status & event_mask) == 0 -- rchcnt and rdch disagreed.
     *
     * ps1_netemu's audio SPU does exactly this at LS 0x8934 and parked at
     * 0x0A5E8 waiting for MFC_LLR_LOST_EVENT on a line nothing was ever going
     * to touch; on hardware it would simply have fallen through to 0x893C and
     * kept working. Same condition as spu_ch_ready's case, including the
     * lost-reservation poll, so the two now agree by construction. */
    case SPU_RdEventStat:
        spu_resv_lost_poll(ctx);
        return (ctx->event_status & ctx->event_mask) != 0;
    case MFC_RdTagStat:      return 1;  /* synchronous: status always ready */
    /* Stall-and-notify status is a single-value channel: count is 1 while a
     * newly-stalled tag is pending to be read, else 0. The wwsjob interrupt
     * handler gates on this (rchcnt $ch25; brz IhcExit) -- returning the old
     * default of 1 made it enter on spurious interrupts with an empty stat,
     * running IhcLoop on a zero mask (clz(0) -> bogus tagId/ack). */
    case MFC_RdListStallStat: return ctx->list_stall_stat ? 1 : 0;
    default:                 return 1;  /* default: channel ready */
    }
}

#ifdef PS3_SPU_JOBCAP
/* SPU_JOB_CAPTURE / SPU_JOB_REPLAY: so are channel counts. */
uint32_t spu_rchcnt(spu_context* ctx, uint32_t channel)
{
    SPU_JS_ADD(SPU_JS_RCHCNT, 1);
    if (SPU_JOBCAP_ANY()) {
        uint32_t n;
        if (spu_jobcap_rchcnt(ctx, channel, &n))
            return n;
        n = spu_rchcnt_body(ctx, channel);
        spu_jobcap_rchcnt_done(ctx, channel, n);
        return n;
    }
    return spu_rchcnt_body(ctx, channel);
}
#endif

/* ===========================================================================
 * Indirect-branch dispatch + function registry
 * ===========================================================================*/
typedef void (*spu_fn)(spu_context*);

typedef struct {
    uint32_t addr;
    spu_fn   fn;
    int      image_id;   /* which recompiled image this function belongs to */
} spu_reg_entry;

/* One entry per lifted SPU function across EVERY registered image, and a game
 * that lifts its whole SPU workload set has a lot of them: Yakuza: Dead Souls
 * registers ~170k (cri_audio alone is ~35k, gs_task ~9k, the job binaries ~11k).
 * At 65536 the registry silently truncated every image registered past the cap
 * -- and the SPURS job-chain policy, the job binaries and the Edge geometry
 * task (gs_task) register LAST, so their functions were dropped wholesale and
 * every indirect branch into them fell through to a branch-to-0. Size it for
 * the real workload; the overflow is now loud (see spu_register_function). */
#define SPU_FN_REGISTRY_MAX 262144
static spu_reg_entry s_registry[SPU_FN_REGISTRY_MAX];
static uint32_t s_registry_count = 0;

/* Accessor for the sampling profiler in ppu_loader.cpp. Its address->function
 * map is built from the PPU table alone, which leaves the SPU-lifted bodies as
 * unowned gaps -- and an [entry, next_entry) extent then charges every SPU
 * sample to whichever PPU function happens to precede it. That produced a
 * confident and completely wrong "99% of guest time in one PPU function".
 * Handing the SPU host pointers over lets the map cover both, so the gaps are
 * real entries and the extents mean something. */
uint32_t spu_registry_size(void) { return s_registry_count; }

int spu_registry_entry(uint32_t i, void** host, uint32_t* ls_addr)
{
    if (i >= s_registry_count) return 0;
    if (host)    *host    = (void*)s_registry[i].fn;
    if (ls_addr) *ls_addr = s_registry[i].addr;
    return 1;
}

/* Hash index over the registry. spu_lookup runs on EVERY guest indirect
 * branch -- with the Bink decoder live that is millions of dispatches per
 * second, and the old linear scan (~950 binkspu entries walked per branch)
 * dominated movie playback. Buckets chain in REGISTRATION ORDER (tail
 * append) so the first-registered-match-wins semantics of the linear scan
 * are preserved exactly; the image-id wildcard rules stay in the bucket
 * walk, which is 1-3 entries (same LS addr across overlapping images).
 * Registration is startup-single-threaded; lookups treat the index as
 * read-only. Chain links store index+1 so zero-init means "empty". */
#define SPU_FN_HASH_SIZE 131072   /* power of two, ~= MAX/2 -> load factor ~2 */
static uint32_t s_hash_head[SPU_FN_HASH_SIZE];
static uint32_t s_hash_tail[SPU_FN_HASH_SIZE];
static uint32_t s_hash_next[SPU_FN_REGISTRY_MAX];

static inline uint32_t spu_fn_hash(uint32_t addr)
{
    return ((addr >> 2) * 2654435761u) & (SPU_FN_HASH_SIZE - 1);
}

/* Image currently being registered. SPURS images (kernel/policy/job) overlap in
 * LS, so each registers under a distinct id via spu_begin_image() before calling
 * its (prefixed) spu_recomp_register(). Single-image callers leave it 0. */
static int s_reg_image = 0;
void spu_begin_image(int image_id) { s_reg_image = image_id; }

void spu_register_function(uint32_t addr, spu_fn fn)
{
    if (s_registry_count >= SPU_FN_REGISTRY_MAX) {
        /* Silent truncation here dropped whole late-registered SPU images and
         * cost a multi-round hunt (the branch-to-0 looked like a lifter/overlay
         * bug). Never again: say so, once, loudly, with the number to raise the
         * cap to. */
        static int warned = 0;
        if (!warned) {
            warned = 1;
            fprintf(stderr,
                    "[spu] FATAL: SPU function registry full at %u entries "
                    "(SPU_FN_REGISTRY_MAX=%u) -- image %d function 0x%05X and all "
                    "later registrations DROPPED. Raise SPU_FN_REGISTRY_MAX.\n",
                    s_registry_count, (unsigned)SPU_FN_REGISTRY_MAX,
                    s_reg_image, addr);
            fflush(stderr);
        }
        return;
    }
    uint32_t i = s_registry_count;
    s_registry[i].addr = addr;
    s_registry[i].fn = fn;
    s_registry[i].image_id = s_reg_image;
    uint32_t h = spu_fn_hash(addr);
    s_hash_next[i] = 0;
    if (s_hash_head[h] == 0)
        s_hash_head[h] = i + 1;
    else
        s_hash_next[s_hash_tail[h] - 1] = i + 1;
    s_hash_tail[h] = i + 1;
    /* Published after the entry is linked: the dispatch cache keys its entries
     * by this count, so a lookup that sees the new count also finds the entry. */
    __atomic_store_n(&s_registry_count, i + 1, __ATOMIC_RELEASE);
}

/* Report a CROSS-IMAGE match: the registry served a function some other image
 * registered at this address, because one side's image_id was the 0 wildcard.
 *
 * This is a real hazard, reported with evidence by @canersaka (#59): SPURS job
 * chains load job binaries into descriptor-assigned LS slots, so the same binary
 * can sit at different addresses on different rounds. If the lift was fixed-base
 * and the exact match misses, the wildcard can serve ANOTHER image's function at
 * that address -- the job then runs the wrong program end to end, returns
 * cleanly, and the only symptom is something three layers downstream that never
 * happens. Their words: one log line would have saved a day.
 *
 * Logging, not refusing. Refusing the wildcard outright was measured and does
 * NOT survive contact: a dormant task image can register spans overlapping the
 * resident kernel's low LS range, so a legitimate service-to-kernel yield gets
 * falsely rejected. Telling resident from dormant needs residency tracking the
 * registry does not have. So this reports and keeps going.
 *
 * Deduped per (addr, from, to): spu_lookup runs millions of times a second, and
 * a substitution that repeats every dispatch would bury the log it is meant to
 * make readable. */
static void spu_report_cross_image(uint32_t addr, int want, int got)
{
    enum { SEEN_MAX = 64 };
    static struct { uint32_t addr; int want, got; } seen[SEEN_MAX];
    static unsigned n_seen = 0;
    for (unsigned i = 0; i < n_seen; i++)
        if (seen[i].addr == addr && seen[i].want == want && seen[i].got == got)
            return;
    if (n_seen < SEEN_MAX) {
        seen[n_seen].addr = addr; seen[n_seen].want = want; seen[n_seen].got = got;
        n_seen++;
    }
    fprintf(stderr,
            "[spu] CROSS-IMAGE dispatch: LS 0x%05X requested by image %d, served "
            "by image %d's function (id-0 wildcard). If this job was loaded at a "
            "runtime-chosen base, it may be running the WRONG program -- see "
            "issue #59.\n", addr, want, got);
}

spu_fn spu_lookup(uint32_t addr, int image_id)   /* exported: clang-built fast-path dispatch (spu_dispatch_mt.c) needs it */
{
    /* Match the context's active image; image_id 0 (context or entry) matches
     * any, for back-compat with single-image contexts. */
    for (uint32_t n = s_hash_head[spu_fn_hash(addr)]; n; n = s_hash_next[n - 1]) {
        const spu_reg_entry* e = &s_registry[n - 1];
        if (e->addr == addr &&
            (image_id == 0 || e->image_id == 0 || e->image_id == image_id)) {
            /* One compare on the return path; the report itself is rare. */
            if (e->image_id != image_id)
                spu_report_cross_image(addr, image_id, e->image_id);
            return e->fn;
        }
    }
    return NULL;
}

/* Indirect dispatch resolves the same (address, image) pairs on every guest
 * indirect branch. Each resolution walks the address's hash chain -- one entry
 * per image registered there, which reaches dozens where streamed job modules
 * share one code buffer. Memoize the result per host thread. Registration only
 * appends, so the registry count is a complete generation: any new function
 * invalidates every cached entry, including cached misses. The generation is
 * read before the walk, so a registration that races the walk leaves the entry
 * stale and the next lookup redoes it. */
typedef struct { uint32_t addr, gen; int image; spu_fn fn; } spu_lookup_memo;
#define SPU_LOOKUP_MEMO_SIZE 512   /* power of two */
static SPU_TLS spu_lookup_memo t_lookup_memo[SPU_LOOKUP_MEMO_SIZE];
static spu_fn spu_lookup_memoized(uint32_t addr, int image_id)
{
    spu_lookup_memo* m = &t_lookup_memo[((addr >> 2) ^ ((uint32_t)image_id * 0x9E3779B1u)) &
                                        (SPU_LOOKUP_MEMO_SIZE - 1)];
    const uint32_t gen = s_registry_count + 1;   /* +1: zero-init never matches */
    if (m->gen != gen || m->addr != addr || m->image != image_id) {
        m->fn = spu_lookup(addr, image_id);
        m->addr = addr; m->image = image_id; m->gen = gen;
    }
    return m->fn;
}

/* Which image registered a function at this LS address, or -1 if none did.
 *
 * Deliberately NOT spu_lookup(addr, 0): that call means "dispatch here in a
 * context with no image", so it reports a cross-image substitution for every
 * hit in a real image. This is a question about the registry, not a dispatch,
 * and it runs once per SPU thread start. First match wins, in registration
 * order, so it agrees with which function spu_lookup would actually serve. */
int spu_image_of_function(uint32_t addr)
{
    for (uint32_t n = s_hash_head[spu_fn_hash(addr)]; n; n = s_hash_next[n - 1]) {
        const spu_reg_entry* e = &s_registry[n - 1];
        if (e->addr == addr) return e->image_id;
    }
    return -1;
}

/* Does a lifted function exist at this LS address (any image)? Lets the lv2
 * layer decide between real SPU execution and the PPU-fallback paths. */
int spu_have_function(uint32_t addr)
{
    return spu_image_of_function(addr) >= 0;
}

/* Shared by indirect dispatch and interpreter rejoin. A bounded resident
 * code owner is authoritative even if it has no lift at this LSA: falling
 * through would execute stale code registered under another image. Task and
 * unbounded overlay misses retain their existing primary-image fallback. */
static int spu_overlay_resident_verified(spu_context* ctx, unsigned slot);
static spu_lifted_fn spu_pic_adopt(spu_context* ctx, uint32_t lsa);
static unsigned s_pic_sig_n;
static spu_lifted_fn spu_lifted_lookup_owned(const spu_context* ctx, uint32_t lsa);
static spu_lifted_fn spu_lifted_lookup_full(const spu_context* ctx, uint32_t lsa)
{
    SPU_JS_ADD(SPU_JS_LOOKUP_FULL, 1);
    spu_lifted_fn f = spu_lifted_lookup_owned(ctx, lsa);
    if (!f && ctx && s_pic_sig_n) f = spu_pic_adopt((spu_context*)ctx, lsa);
    return f;
}
/* SPU_LIFT_TURN=<image>:<hex>[,...] (benches): entries a new lift added, left out of the lookup while the runtime's
 * switches are off by turns (g_spu_rt_turn), so that one run shows what lifting them gave: their code goes to the
 * micro-step there, as before the lift. <hex> is the offset in the image's resident span when that is position-
 * independent, else the local-store address. Unset: nothing left out, and the lookup as before. */
#define SPU_LIFT_VETO_MAX 256
static uint64_t s_lift_veto[SPU_LIFT_VETO_MAX];
static int s_lift_veto_n = -1;
static int spu_lift_veto_on(void)
{
    if (__builtin_expect(s_lift_veto_n >= 0, 1)) return s_lift_veto_n > 0;
    int n = 0;
    const char* e = getenv("SPU_LIFT_TURN");
    while (e && *e && n < SPU_LIFT_VETO_MAX) {
        char* end;
        const unsigned long img = strtoul(e, &end, 10);
        if (*end != ':') break;
        const unsigned long at = strtoul(end + 1, &end, 16);
        s_lift_veto[n++] = ((uint64_t)img << 32) | (uint32_t)at;
        if (*end != ',') break;
        e = end + 1;
    }
    if (n) fprintf(stderr, "[spu] SPU_LIFT_TURN: %d entries left out in the turns that are off\n", n);
    s_lift_veto_n = n;
    return n > 0;
}
static int spu_lift_vetoed(int image, uint32_t at)
{
    if (spu_rt_on(SPU_RT_LIFT) || !spu_lift_veto_on()) return 0;
    const uint64_t k = ((uint64_t)(uint32_t)image << 32) | at;
    for (int i = 0; i < s_lift_veto_n; i++) if (s_lift_veto[i] == k) return 1;
    return 0;
}
static spu_lifted_fn spu_lifted_lookup_owned(const spu_context* ctx, uint32_t lsa)
{
    /* Every probe below goes through #436's per-thread memo rather than
     * spu_lookup() directly: the resolver makes up to three of them per
     * resolution and the first two usually miss, which is exactly the case a
     * generation-keyed memo answers without walking the hash chain again. */
    if (!ctx) return (spu_lifted_fn)spu_lookup_memoized(lsa, 0);
    for (unsigned slot = 0; slot < SPU_RESIDENT_CODE_SLOTS; ++slot)
        if (ctx->resident_code[slot].image_id &&
            lsa >= ctx->resident_code[slot].lsa &&
            lsa - ctx->resident_code[slot].lsa < ctx->resident_code[slot].size) {
            /* A region registered with its code bytes owns its span even when
             * unverified: other images' functions there would be stale. */
            if (ctx->resident_code[slot].verify_state &&
                !spu_overlay_resident_verified((spu_context*)ctx, slot)) return NULL;
            if (spu_lift_vetoed(ctx->resident_code[slot].image_id,
                                ctx->resident_code[slot].pic ? lsa - ctx->resident_code[slot].lsa : lsa))
                return NULL;
            if (ctx->resident_code[slot].pic) {
                const uint32_t d = ctx->resident_code[slot].pic_delta;
                const spu_lifted_fn f = (spu_lifted_fn)spu_lookup_memoized(
                    (lsa - d) & SPU_LS_MASK, ctx->resident_code[slot].image_id);
                if (f) ((spu_context*)ctx)->pic_base = d;
                return f;
            }
            return (spu_lifted_fn)spu_lookup_memoized(lsa, ctx->resident_code[slot].image_id);
        }
    spu_fn fn = NULL;
    if (ctx->resident_task && !spu_lift_vetoed(ctx->resident_task, lsa)) fn = spu_lookup_memoized(lsa, ctx->resident_task);
    if (!fn && ctx->resident_ovl && !spu_lift_vetoed(ctx->resident_ovl, lsa)) fn = spu_lookup_memoized(lsa, ctx->resident_ovl);
    if (!fn && !spu_lift_vetoed(ctx->image_id, lsa)) fn = spu_lookup_memoized(lsa, ctx->image_id);
    return (spu_lifted_fn)fn;
}

/* ---- Dispatch cache (on by default; SPU_DISPATCH_CACHE=0 turns it off) -----
 * Indirect dispatch and interpreter rejoin resolve the same few targets
 * millions of times a second, and each resolution re-derives ownership: the
 * resident code slots (verifying a pending load), then the task, overlay and
 * primary registries, each a hash-chain walk. The answer changes only when one
 * of its inputs does, so remember it per host thread, keyed by everything the
 * resolver reads:
 *  - the target and the context's image, resident overlay and resident task;
 *  - the registry, by its append-only count (any registration drops every
 *    entry);
 *  - the context's resident code slots, by the count of the target's 4 KB
 *    page (dcache_page_gen), which every change to a span covering the page
 *    bumps (spu_overlay_note_get and spu_pic_adopt are their only runtime
 *    writers). Only spans that contain the target take part in resolving it,
 *    and each covers the target's page. Per page, not per context: God of
 *    War: Ascension's EDGE jobs load ~2 KB position-independent pieces in
 *    turn, ~1.8 span changes a job, and each change used to drop the
 *    context's every entry -- 21 full resolutions a job, of the job module's
 *    and the job manager's code that had not moved;
 *  - the context's lifetime, by dcache_id: a context re-initialised at the
 *    same address starts with id 0 and takes a fresh one.
 * A verified slot is not re-compared, as without the cache (verify once per
 * load); a store by SPU code into a verified span is not tracked, the same as
 * there. A miss (NULL) is kept too: the interpreter asks at every step whether
 * it can rejoin lifted code, and each of those misses was a full resolution
 * (3.4 million a second in God of War: Ascension's first level, a third of all
 * lookups). Nothing outside the key changes that answer: a pending span
 * is verified by the resolution itself, a rejected one stays rejected until a
 * GET into it bumps dcache_residency, and an unlifted address stays unlifted
 * until a registration moves the count. SPU_DISPATCH_CACHE=shadow runs the full
 * resolver on every hit, counts disagreements and returns its answer. */
typedef struct {
    spu_lifted_fn fn;
    uint32_t id, lsa, rgen, residency;
    int image, ovl, task;
    uint32_t pic_base;   /* what the resolution set ctx->pic_base to */
    int turn;            /* g_spu_rt_turn it was resolved in, with SPU_LIFT_TURN set (else 0) */
} spu_dcache_ent;
#define SPU_DCACHE_ENTRIES 512u
static SPU_TLS spu_dcache_ent t_dcache[SPU_DCACHE_ENTRIES];
static uint32_t s_dcache_next_id;
static unsigned long long s_dcache_hits, s_dcache_misses, s_dcache_shadow_bad;
static int spu_dcache_mode(void)   /* 0 off, 1 on, 2 shadow */
{
    static int s_mode = -1;
    int m = __atomic_load_n(&s_mode, __ATOMIC_RELAXED);
    if (m < 0) {
        const char* e = getenv("SPU_DISPATCH_CACHE");
        m = !e ? 1 : (!strcmp(e, "0") || !strcmp(e, "off")) ? 0 : !strcmp(e, "shadow") ? 2 : 1;
        __atomic_store_n(&s_mode, m, __ATOMIC_RELAXED);
    }
    return m;
}
/* A resident code span [lsa, lsa + size) appeared, went or changed state. */
static void spu_dcache_span_changed(spu_context* ctx, uint32_t lsa, uint32_t size)
{
    ctx->dcache_residency++;
    if (!size) return;
    const uint32_t first = (lsa & SPU_LS_MASK) >> 12;
    uint32_t last = (uint32_t)(((uint64_t)lsa + size - 1u) >> 12);
    if (last >= (SPU_LS_SIZE >> 12)) last = (SPU_LS_SIZE >> 12) - 1u;
    for (uint32_t p = first; p <= last; ++p) ctx->dcache_page_gen[p]++;
}
static void spu_dcache_shadow_stats(void)
{
    const unsigned long long n = __atomic_load_n(&s_dcache_hits, __ATOMIC_RELAXED) +
                                 __atomic_load_n(&s_dcache_misses, __ATOMIC_RELAXED);
    if (n && (n & ((1ull << 24) - 1)) == 0)
        fprintf(stderr, "[spu-dcache] hits=%llu misses=%llu shadow_mismatches=%llu\n",
                __atomic_load_n(&s_dcache_hits, __ATOMIC_RELAXED),
                __atomic_load_n(&s_dcache_misses, __ATOMIC_RELAXED),
                __atomic_load_n(&s_dcache_shadow_bad, __ATOMIC_RELAXED));
}
spu_lifted_fn spu_lifted_lookup(const spu_context* ctx, uint32_t lsa)
{
    SPU_JS_ADD(SPU_JS_LOOKUP, 1);
    const int mode = spu_dcache_mode();
    if (!mode || !ctx) return spu_lifted_lookup_full(ctx, lsa);
    spu_context* c = (spu_context*)ctx;
    uint32_t id = c->dcache_id;
    if (!id) {
        do id = __atomic_add_fetch(&s_dcache_next_id, 1, __ATOMIC_RELAXED); while (!id);
        c->dcache_id = id;
    }
    /* Read before the resolver walks the registry: an entry is never keyed by
     * a count newer than the registry it saw. */
    const uint32_t rgen = __atomic_load_n(&s_registry_count, __ATOMIC_ACQUIRE);
    const uint32_t* const pgen = &c->dcache_page_gen[(lsa >> 12) & ((SPU_LS_SIZE >> 12) - 1u)];
    spu_dcache_ent* e = &t_dcache[((lsa >> 2) ^ (id * 0x9E3779B1u)) & (SPU_DCACHE_ENTRIES - 1)];
    /* the list read at the first lookup, so that no entry is kept without the turn */
    const int turn = spu_lift_veto_on() ? spu_rt_on(SPU_RT_LIFT) : 0;
    if (e->id == id && e->lsa == lsa && e->rgen == rgen &&
        e->residency == *pgen && e->image == c->image_id &&
        e->ovl == c->resident_ovl && e->task == c->resident_task && e->turn == turn) {
        /* A kept miss outlives a GET that ends no resident span, and a block
         * with a position-independent piece inside is such a GET: look for
         * one there again (spu_pic_adopt). */
        if (!e->fn && s_pic_sig_n) {
            const spu_lifted_fn f = spu_pic_adopt(c, lsa);
            if (f) {
                e->fn = f; e->residency = *pgen; e->pic_base = c->pic_base;
                return f;
            }
        }
        if (mode == 2) {
            __atomic_fetch_add(&s_dcache_hits, 1, __ATOMIC_RELAXED);
            const spu_lifted_fn full = spu_lifted_lookup_full(ctx, lsa);
            if (full != e->fn) {
                if (__atomic_fetch_add(&s_dcache_shadow_bad, 1, __ATOMIC_RELAXED) < 16)
                    fprintf(stderr, "[spu-dcache] shadow mismatch img=%d ovl=%d task=%d lsa=0x%05X "
                            "cached=%p full=%p\n", c->image_id, c->resident_ovl, c->resident_task,
                            lsa, (void*)e->fn, (void*)full);
                e->fn = NULL;
                return full;
            }
            spu_dcache_shadow_stats();
        }
        c->pic_base = e->pic_base;
        return e->fn;
    }
    SPU_JS_ADD(SPU_JS_LOOKUP_MISS, 1);
    if (mode == 2) {   /* shared counters only in shadow mode: they would bounce between SPU threads */
        __atomic_fetch_add(&s_dcache_misses, 1, __ATOMIC_RELAXED);
        spu_dcache_shadow_stats();
    }
    const spu_lifted_fn fn = spu_lifted_lookup_full(ctx, lsa);
    /* The resolver may have verified a pending slot or placed a piece; the
     * entry records the page's count it resolved against, read after it. */
    e->fn = fn; e->id = id; e->lsa = lsa; e->rgen = rgen;
    e->residency = *pgen; e->image = c->image_id;
    e->ovl = c->resident_ovl; e->task = c->resident_task;
    e->pic_base = c->pic_base;
    e->turn = turn;
    return fn;
}

/* SPU_IJMP_LOCAL=shadow (spu_context.h): a computed jump's goto to an entry of its
 * own function, checked against what the dispatcher would run there. The goto is
 * taken only when the lookup gives that entry's function; the rest go through the
 * dispatcher and the first 16 are reported. */
int spu_ijmp_shadow(spu_context* ctx, uint32_t pc, void (*fn)(spu_context*))
{
    static unsigned long long s_n, s_bad;
    const spu_lifted_fn f = spu_lifted_lookup(ctx, pc);
    const unsigned long long n = __atomic_add_fetch(&s_n, 1, __ATOMIC_RELAXED);
    if (f != (spu_lifted_fn)fn) {
        if (__atomic_fetch_add(&s_bad, 1, __ATOMIC_RELAXED) < 16)
            fprintf(stderr, "[spu-ijmp] shadow mismatch img=%d ovl=%d task=%d pc=0x%05X "
                            "goto=%p lookup=%p\n", ctx->image_id, (int)ctx->resident_ovl,
                    (int)ctx->resident_task, pc, (void*)fn, (void*)f);
        return 0;
    }
    if ((n & ((1ull << 24) - 1)) == 0)
        fprintf(stderr, "[spu-ijmp] shadow: %llu gotos, %llu mismatches\n", n,
                __atomic_load_n(&s_bad, __ATOMIC_RELAXED));
    return 1;
}

/* ---- Swappable code overlays (see spu_context.resident_ovl) --------------
 * A title registers each runtime-streamed overlay's SOURCE content EA with
 * the image id its lifted functions were registered under. The MFC GET path
 * marks that overlay resident in the streaming context; dispatch retries a
 * primary-image miss against the resident overlay's registry. */
typedef struct { uint32_t src_ea; int image_id; uint8_t sig[16]; uint64_t sig64[2]; int has_sig; uint32_t span;
                 uint32_t load_lsa; unsigned code_count; spu_overlay_code_segment* code;
                 int pic;
                 int next_ea;   /* the next source with this EA (s_ovl_ea_first), -1 none */
               } spu_ovl_src;
/* 6 FMOD codec/DSP overlays + up to 89 WWS job-code modules (all stream into
 * the same job code buffer at LS 0x4000, dispatched by content signature),
 * and the position-independent pieces jobs stream after them. */
#define SPU_OVL_SRC_MAX 256
static spu_ovl_src s_ovl_src[SPU_OVL_SRC_MAX];
static int s_ovl_src_count = 0;

/* Every MFC GET is checked against the registered sources, and a job that
 * streams its data in small pieces issues thousands of GETs a frame against
 * up to SPU_OVL_SRC_MAX sources. A GET under 512 bytes can only match a
 * source by EA (signature entries need >= 512 bytes), so keep every
 * registered source EA in an insert-only open-addressed set and skip the
 * scan for a small GET whose EA was never registered.
 *
 * The set is a superset of the EA-keyed entries the scan can see: it has
 * four times as many slots as there can be sources (so an insert always
 * finds a slot, and a probe always reaches an empty one), nothing is ever
 * removed, and an EA is inserted before the source count that publishes its
 * entry is release-stored. spu_overlay_note_get acquire-loads the count
 * before probing, so any entry the scan would visit is already in the set. */
#define SPU_OVL_EA_SET 1024u
static uint32_t s_ovl_ea_set[SPU_OVL_EA_SET];
static uint8_t s_ovl_ea_used[SPU_OVL_EA_SET];
/* Each EA's sources, in the order they were registered: the first here, the rest through next_ea.
 * The GET of a piece scanned every source for its EA, ~150 in God of War: Ascension, three pieces an
 * EDGE job; it now visits those with its EA, and the signature sources (s_ovl_sig_srcs) for a GET
 * that may match one, in the scan's order (spu_overlay_note_get). */
static int s_ovl_ea_first[SPU_OVL_EA_SET];
static unsigned spu_ovl_ea_slot(uint32_t ea) { return (ea * 0x9E3779B1u) >> 22; }
static int spu_ovl_ea_add(uint32_t ea)
{
    for (unsigned i = spu_ovl_ea_slot(ea), n = 0; n < SPU_OVL_EA_SET; ++n, i = (i + 1) & (SPU_OVL_EA_SET - 1)) {
        if (__atomic_load_n(&s_ovl_ea_used[i], __ATOMIC_ACQUIRE)) {
            if (s_ovl_ea_set[i] == ea) return (int)i;
            continue;
        }
        s_ovl_ea_set[i] = ea;
        __atomic_store_n(&s_ovl_ea_first[i], -1, __ATOMIC_RELAXED);
        __atomic_store_n(&s_ovl_ea_used[i], 1, __ATOMIC_RELEASE);
        return (int)i;
    }
    return -1;
}
/* The EA's slot in the set, -1 when it was never registered; -2 when the set is full (cannot happen). */
static int spu_ovl_ea_find(uint32_t ea)
{
    for (unsigned i = spu_ovl_ea_slot(ea), n = 0; n < SPU_OVL_EA_SET; ++n, i = (i + 1) & (SPU_OVL_EA_SET - 1)) {
        if (!__atomic_load_n(&s_ovl_ea_used[i], __ATOMIC_ACQUIRE)) return -1;
        if (s_ovl_ea_set[i] == ea) return (int)i;
    }
    return -2;
}
/* Source index src, its EA's slot: at the end of that EA's chain. Registration only (one thread at a time,
 * as the count it publishes). A reader stops at an index past the count it loaded. */
static void spu_ovl_ea_link(int slot, int src)
{
    s_ovl_src[src].next_ea = -1;
    if (slot < 0) return;
    int i = __atomic_load_n(&s_ovl_ea_first[slot], __ATOMIC_ACQUIRE);
    if (i < 0) { __atomic_store_n(&s_ovl_ea_first[slot], src, __ATOMIC_RELEASE); return; }
    while (s_ovl_src[i].next_ea >= 0) i = s_ovl_src[i].next_ea;
    __atomic_store_n(&s_ovl_src[i].next_ea, src, __ATOMIC_RELEASE);
}
static int s_ovl_sig_srcs[SPU_OVL_SRC_MAX];   /* the signature sources, in order */
static int s_ovl_sig_n;

/* SPU_OVL_CHECK=1: at every GET that may match a source, the sources the whole scan finds and those
 * the EA's chain and the signature sources give, compared in order; counts every 2^16 GETs. */
static int spu_ovl_check_on(void)
{
    static int on = -1;
    if (on < 0) on = getenv("SPU_OVL_CHECK") ? 1 : 0;
    return on;
}
static void spu_ovl_check(uint32_t ea, int big, uint64_t head0, uint64_t head1, int nsrc, int a, int nsig)
{
    static volatile long long s_n, s_bad;
    int full[SPU_OVL_SRC_MAX], nf = 0, cand[SPU_OVL_SRC_MAX], nc = 0, b = 0;
    for (int i = 0; i < nsrc; i++) {
        const spu_ovl_src* o = &s_ovl_src[i];
        if (o->has_sig ? (big && o->sig64[0] == head0 && o->sig64[1] == head1) : (o->src_ea == ea)) full[nf++] = i;
    }
    for (;;) {
        const int sa = a >= 0 ? a : SPU_OVL_SRC_MAX, sb = b < nsig ? s_ovl_sig_srcs[b] : SPU_OVL_SRC_MAX;
        const int i = sa < sb ? sa : sb;
        if (i >= nsrc) break;
        if (i == sa) a = s_ovl_src[a].next_ea;
        else b++;
        const spu_ovl_src* o = &s_ovl_src[i];
        if (o->has_sig ? (big && o->sig64[0] == head0 && o->sig64[1] == head1) : (o->src_ea == ea)) cand[nc++] = i;
    }
    if ((nf != nc || memcmp(full, cand, (size_t)nf * sizeof full[0])) &&
        __atomic_add_fetch(&s_bad, 1, __ATOMIC_RELAXED) <= 8)
        fprintf(stderr, "[spu-ovl] check: a GET from 0x%08X: the scan finds %d sources, the chain %d\n", ea, nf, nc);
    const long long n = __atomic_add_fetch(&s_n, 1, __ATOMIC_RELAXED);
    if (!(n & 0xFFFF))
        fprintf(stderr, "[spu-ovl] check: %lld GETs, %lld found other sources\n", n, (long long)s_bad);
}

/* A GET of 512 bytes or more was compared with every signature source's 16
 * bytes, one memcmp call each: in God of War: Ascension's first level ~60
 * sources, against every vertex block an EDGE job manager stages (~1.5 GB/s).
 * The first 8 bytes of every registered signature go in an insert-only set
 * built as the EA set above, so a GET whose first 8 bytes are in neither
 * skips the scan; the scan compares the 16 bytes inline. */
#define SPU_OVL_SIG_SET 1024u
static uint64_t s_ovl_sig_set[SPU_OVL_SIG_SET];
static uint8_t s_ovl_sig_used[SPU_OVL_SIG_SET];
static unsigned spu_ovl_sig_slot(uint64_t k) { return (unsigned)((k * 0x9E3779B97F4A7C15ull) >> 54); }
static void spu_ovl_sig_add(uint64_t k)
{
    for (unsigned i = spu_ovl_sig_slot(k), n = 0; n < SPU_OVL_SIG_SET; ++n, i = (i + 1) & (SPU_OVL_SIG_SET - 1)) {
        if (__atomic_load_n(&s_ovl_sig_used[i], __ATOMIC_ACQUIRE)) {
            if (s_ovl_sig_set[i] == k) return;
            continue;
        }
        s_ovl_sig_set[i] = k;
        __atomic_store_n(&s_ovl_sig_used[i], 1, __ATOMIC_RELEASE);
        return;
    }
}
static int spu_ovl_sig_known(uint64_t k)
{
    for (unsigned i = spu_ovl_sig_slot(k), n = 0; n < SPU_OVL_SIG_SET; ++n, i = (i + 1) & (SPU_OVL_SIG_SET - 1)) {
        if (!__atomic_load_n(&s_ovl_sig_used[i], __ATOMIC_ACQUIRE)) return 0;
        if (s_ovl_sig_set[i] == k) return 1;
    }
    return 1;   /* full (cannot happen): never filter */
}

void spu_overlay_register_source(uint32_t content_ea, int image_id)
{
    if (s_ovl_src_count < SPU_OVL_SRC_MAX) {
        const int slot = spu_ovl_ea_add(content_ea);
        s_ovl_src[s_ovl_src_count].src_ea = content_ea;
        s_ovl_src[s_ovl_src_count].image_id = image_id;
        s_ovl_src[s_ovl_src_count].has_sig = 0;
        spu_ovl_ea_link(slot, s_ovl_src_count);
        __atomic_store_n(&s_ovl_src_count, s_ovl_src_count + 1, __ATOMIC_RELEASE);
    }
}

/* Register a bounded code image that may coexist with other streamed images.
 * Its functions must be translated at the local-store addresses used by the title. */
void spu_overlay_register_region(uint32_t content_ea, uint32_t span, int image_id)
{
    if (!span || span > SPU_LS_SIZE || s_ovl_src_count >= SPU_OVL_SRC_MAX) return;
    /* SPU_OVL_SKIP=<hex ea>[,...]|all: leave these regions out, so their code runs interpreted. A result that changes
     * with it is a fault of the lifted code, one that does not is somewhere else. */
    for (const char* e = getenv("SPU_OVL_SKIP"); e && *e; ) {
        char* end;
        if (!strncmp(e, "all", 3)) return;
        if (strtoul(e, &end, 16) == content_ea && end != e) return;
        if (*end != ',') break;
        e = end + 1;
    }
    spu_overlay_register_source(content_ea, image_id);
    s_ovl_src[s_ovl_src_count - 1].span = span;
}

/* Residency proves which load happened, not what the bytes are: the source EA
 * could hold different content than was lifted. Compare the lifted segments
 * once per load, at the first dispatch into the span, instead of at every
 * transfer. Any later GET into the span resets the slot to pending (contiguous
 * continuation) or clears it (anything else), see spu_overlay_note_get. */
enum { SPU_OVERLAY_PENDING = 1, SPU_OVERLAY_VERIFIED, SPU_OVERLAY_REJECTED };
#define SPU_OVERLAY_CODE_SEGMENTS 8u
int spu_overlay_register_verified_region(uint32_t content_ea, uint32_t load_lsa,
    uint32_t span, int image_id, const spu_overlay_code_segment* code, unsigned count)
{
    if (!span || load_lsa >= SPU_LS_SIZE || span > SPU_LS_SIZE - load_lsa || image_id <= 0 ||
        !code || !count || count > SPU_OVERLAY_CODE_SEGMENTS || s_ovl_src_count >= SPU_OVL_SRC_MAX)
        return 0;
    size_t total = 0;
    for (unsigned i = 0; i < count; ++i) {
        const spu_overlay_code_segment* c = &code[i];
        if (!c->bytes || !c->size || c->lsa < load_lsa || c->size > span ||
            c->lsa - load_lsa > span - c->size) return 0;
        total += c->size;
    }
    spu_overlay_code_segment* copy = (spu_overlay_code_segment*)malloc(count * sizeof *copy + total);
    if (!copy) return 0;
    uint8_t* bytes = (uint8_t*)(copy + count);
    for (unsigned i = 0; i < count; ++i) {
        copy[i] = code[i];
        memcpy(bytes, code[i].bytes, code[i].size);
        copy[i].bytes = bytes;
        bytes += code[i].size;
    }
    spu_overlay_register_region(content_ea, span, image_id);
    spu_ovl_src* o = &s_ovl_src[s_ovl_src_count - 1];
    o->load_lsa = load_lsa; o->code = copy; o->code_count = count;
    return 1;
}

/* Position-independent pieces found by their bytes. A job can take a piece
 * out of a block the PPU assembled on its heap: God of War: Ascension's batch
 * jobs GET 16 KB at a time from heap buffers, and their 2.9 KB piece is
 * somewhere inside, so no GET starts at the piece or comes from the EA it is
 * registered under. It ran interpreted: 90% of the level's interpreted SPU
 * steps and most of Batch's time. When the resolver finds nothing at an
 * address no resident span covers, the 16 bytes there are looked up among the
 * starts of the pieces' lifted functions. On a hit the piece's instructions
 * are compared where that start puts them, and if all of them are there the
 * placement becomes a verified resident span with no source EA, as if a GET
 * had brought it: the next GET into it ends it, as for any span. The span
 * covers the instructions only, not the constant pool after them, which the
 * lifted code reads from local store like the SPU does. A start can be shared
 * (pieces carry the same helpers), so every candidate is tried.
 * SPU_PIC_ADOPTLOG=1 logs adoptions and candidates whose bytes differ. */
enum { SPU_PIC_SIG_N = 2048 };   /* power of two, filled to 3/4 at most */
static struct { uint64_t head[2]; uint32_t src, off; int used; } s_pic_sig[SPU_PIC_SIG_N];
static uint32_t spu_pic_sig_hash(uint64_t head) { return (uint32_t)((head * 0x9E3779B97F4A7C15ull) >> 53); }
static uint32_t spu_pic_code_extent(const spu_ovl_src* o)
{
    uint32_t end = 0;
    for (unsigned i = 0; i < o->code_count; ++i)
        if (o->code[i].lsa - o->load_lsa + o->code[i].size > end)
            end = o->code[i].lsa - o->load_lsa + o->code[i].size;
    return end;
}
/* Registration time only, before any SPU thread runs. */
static void spu_pic_sigs_add(int src)
{
    const spu_ovl_src* o = &s_ovl_src[src];
    for (int i = 0; i < src; ++i)   /* the same piece under another EA */
        if (s_ovl_src[i].pic && s_ovl_src[i].image_id == o->image_id) return;
    for (unsigned i = 0; i < o->code_count; ++i) {
        const spu_overlay_code_segment* c = &o->code[i];
        for (uint32_t k = 0; k + 16 <= c->size; k += 4) {
            if (!spu_lookup(c->lsa + k, o->image_id)) continue;
            if (s_pic_sig_n >= SPU_PIC_SIG_N * 3 / 4) {
                fprintf(stderr, "[spu-pic] signature table full: image %d is found by its EA only\n",
                        o->image_id);
                return;
            }
            uint64_t head[2];
            memcpy(head, c->bytes + k, 16);
            uint32_t h = spu_pic_sig_hash(head[0]);
            while (s_pic_sig[h].used) h = (h + 1) & (SPU_PIC_SIG_N - 1);
            s_pic_sig[h].head[0] = head[0]; s_pic_sig[h].head[1] = head[1];
            s_pic_sig[h].src = (uint32_t)src;
            s_pic_sig[h].off = c->lsa - o->load_lsa + k;
            s_pic_sig[h].used = 1;
            __atomic_store_n(&s_pic_sig_n, s_pic_sig_n + 1, __ATOMIC_RELEASE);
        }
    }
}

/* The bits of the 8 KB local-store pages that [lsa, lsa + size) touches (resident_pages).
 * Nothing at or past the end of the local store: no transfer reaches there. */
static inline uint32_t spu_ls_pages(uint32_t lsa, uint32_t size)
{
    if (!size || lsa >= SPU_LS_SIZE) return 0;
    const uint64_t end = (uint64_t)lsa + size;
    const uint32_t first = lsa >> 13;
    const uint32_t last = end > SPU_LS_SIZE ? 31u : (uint32_t)((end - 1u) >> 13);
    const uint32_t upto = last >= 31u ? 0xFFFFFFFFu : ((1u << (last + 1u)) - 1u);
    return upto & ~((1u << first) - 1u);
}

/* The pages a span covers for spu_overlay_note_get's overlap test (lsa < base + size &&
 * lsa + n > base): every GET the test can match touches one of them. A span of size 0 matches
 * a GET across its base, so its base's page counts. */
static inline uint32_t spu_span_pages(uint32_t base, uint32_t size)
{
    if (size) return spu_ls_pages(base, size);
    return base < SPU_LS_SIZE ? 1u << (base >> 13) : 0u;
}

/* resident_pages is a superset: a span's pages are added when it becomes resident, and stay
 * when it goes (a GET there then reads the slots, as every GET did). Rebuilding it at every
 * change cost about what the skipped loops saved; it is rebuilt exactly only where a context
 * is copied in whole. */
static inline void spu_resident_pages_add(spu_context* ctx, uint32_t base, uint32_t size)
{
    ctx->resident_pages |= spu_span_pages(base, size);
}

void spu_resident_pages_rebuild(spu_context* ctx)
{
    uint32_t m = 0;
    for (unsigned slot = 0; slot < SPU_RESIDENT_CODE_SLOTS; ++slot)
        if (ctx->resident_code[slot].image_id)
            m |= spu_span_pages(ctx->resident_code[slot].lsa, ctx->resident_code[slot].size);
    ctx->resident_pages = m;
}

static spu_lifted_fn spu_pic_adopt(spu_context* ctx, uint32_t lsa)
{
    if ((lsa & 3) || lsa > SPU_LS_SIZE - 16) return NULL;
    uint64_t head[2];
    memcpy(head, ctx->ls + lsa, 16);
    uint32_t h = spu_pic_sig_hash(head[0]);
    if (!s_pic_sig[h].used) return NULL;   /* nearly every miss ends here */
    /* Inside a resident span the span's image decides, even where it has no
     * function: a module can carry a piece's bytes in its own code. */
    for (unsigned slot = 0; slot < SPU_RESIDENT_CODE_SLOTS; ++slot)
        if (ctx->resident_code[slot].image_id && lsa >= ctx->resident_code[slot].lsa &&
            lsa - ctx->resident_code[slot].lsa < ctx->resident_code[slot].size) return NULL;
    for (; s_pic_sig[h].used; h = (h + 1) & (SPU_PIC_SIG_N - 1)) {
        if (s_pic_sig[h].head[0] != head[0] || s_pic_sig[h].head[1] != head[1] || lsa < s_pic_sig[h].off)
            continue;
        const spu_ovl_src* o = &s_ovl_src[s_pic_sig[h].src];
        const uint32_t place = lsa - s_pic_sig[h].off;   /* where the piece's load_lsa is now */
        const uint32_t extent = spu_pic_code_extent(o);
        if (extent > SPU_LS_SIZE - place) continue;
        int match = 1;
        for (unsigned i = 0; match && i < o->code_count; ++i)
            match = !memcmp(ctx->ls + place + (o->code[i].lsa - o->load_lsa), o->code[i].bytes, o->code[i].size);
        if (!match) {
            static int on = -1; static long n;
            if (on < 0) on = getenv("SPU_PIC_ADOPTLOG") ? 1 : 0;
            if (on && (++n <= 32 || (n & 65535) == 0)) {
                uint32_t at = 0, cnt = 0;
                for (unsigned i = 0; i < o->code_count; ++i)
                    for (uint32_t k = 0; k < o->code[i].size; ++k)
                        if (ctx->ls[place + (o->code[i].lsa - o->load_lsa) + k] != o->code[i].bytes[k] && !cnt++)
                            at = o->code[i].lsa - o->load_lsa + k;
                fprintf(stderr, "[pic-adopt] candidate #%ld image=%d at LS 0x%05X: %u bytes differ, first at +0x%X\n",
                        n, o->image_id, place, cnt, at);
            }
            continue;
        }
        /* A span the piece's bytes overlap is not there any more. */
        int free_slot = -1;
        for (unsigned slot = 0; slot < SPU_RESIDENT_CODE_SLOTS; ++slot) {
            if (ctx->resident_code[slot].image_id &&
                ctx->resident_code[slot].lsa < place + extent &&
                place < ctx->resident_code[slot].lsa + ctx->resident_code[slot].size) {
                spu_dcache_span_changed(ctx, ctx->resident_code[slot].lsa, ctx->resident_code[slot].size);
                ctx->resident_code[slot].image_id = 0;
            }
            if (!ctx->resident_code[slot].image_id && free_slot < 0) free_slot = (int)slot;
        }
        SPU_JS_ADD(SPU_JS_RES_PIC, 1);
        spu_dcache_span_changed(ctx, place, extent);
        if (free_slot < 0) return NULL;
        ctx->resident_code[free_slot].lsa = place;
        ctx->resident_code[free_slot].size = extent;
        ctx->resident_code[free_slot].source_ea = 0;
        ctx->resident_code[free_slot].image_id = o->image_id;
        ctx->resident_code[free_slot].verify_state = SPU_OVERLAY_VERIFIED;
        ctx->resident_code[free_slot].source_index = (int)s_pic_sig[h].src;
        ctx->resident_code[free_slot].pic = 1;
        ctx->resident_code[free_slot].pic_delta = place - o->load_lsa;
        spu_resident_pages_add(ctx, place, extent);
        { static int on = -1; static long n;
          if (on < 0) on = getenv("SPU_PIC_ADOPTLOG") ? 1 : 0;
          if (on && (++n <= 64 || (n & 4095) == 0))
              fprintf(stderr, "[pic-adopt] #%ld image=%d at LS 0x%05X (entry 0x%05X) pc=0x%05X\n",
                      n, o->image_id, place, lsa, (uint32_t)ctx->pc & SPU_LS_MASK); }
        const spu_lifted_fn f = (spu_lifted_fn)spu_lookup_memoized(o->load_lsa + s_pic_sig[h].off, o->image_id);
        if (f) ctx->pic_base = place - o->load_lsa;
        return f;
    }
    return NULL;
}

int spu_overlay_register_pic_region(uint32_t content_ea, uint32_t lift_lsa,
    uint32_t span, int image_id, const spu_overlay_code_segment* code, unsigned count)
{
    if (!spu_overlay_register_verified_region(content_ea, lift_lsa, span, image_id, code, count))
        return 0;
    s_ovl_src[s_ovl_src_count - 1].pic = 1;
    { const char* e = getenv("SPU_PIC_ADOPT");   /* SPU_PIC_ADOPT=0: found by EA only */
      if (!e || atoi(e) != 0) spu_pic_sigs_add(s_ovl_src_count - 1); }
    return 1;
}

static int spu_overlay_resident_verified(spu_context* ctx, unsigned slot)
{
    int* state = &ctx->resident_code[slot].verify_state;
    if (*state == SPU_OVERLAY_PENDING) {
        const spu_ovl_src* o = &s_ovl_src[ctx->resident_code[slot].source_index];
        /* Where the lifted bytes are now: their own address, or for
         * position-independent code that moved with its placement. */
        const uint32_t moved = ctx->resident_code[slot].lsa - o->load_lsa;
        int match = 1;
        for (unsigned i = 0; match && i < o->code_count; ++i) {
            SPU_JS_ADD(SPU_JS_VERIFY_B, o->code[i].size);
            match = !memcmp(ctx->ls + ((o->code[i].lsa + moved) & SPU_LS_MASK), o->code[i].bytes,
                            o->code[i].size);
        }
        *state = match ? SPU_OVERLAY_VERIFIED : SPU_OVERLAY_REJECTED;
        /* SPU_OVL_VERIFYLOG=1: a resident span whose bytes do not match its
         * lift, with the first differing address (the span runs interpreted). */
        { static int on = -1; static long n;
          if (on < 0) on = getenv("SPU_OVL_VERIFYLOG") ? 1 : 0;
          if (on && !match && (++n <= 64 || (n & 1023) == 0)) {
              uint32_t at = 0, len = 0;
              for (unsigned i = 0; i < o->code_count && !len; ++i)
                  for (uint32_t k = 0; k < o->code[i].size; ++k)
                      if (ctx->ls[o->code[i].lsa + moved + k] != o->code[i].bytes[k]) {
                          at = o->code[i].lsa + moved + k;
                          while (k < o->code[i].size && ctx->ls[o->code[i].lsa + moved + k] != o->code[i].bytes[k]) { k++; len++; }
                          break;
                      }
              fprintf(stderr, "[ovl-verify] #%ld image=%d rejected: first difference at LS 0x%05X (%u bytes) pc=0x%05X\n",
                      n, ctx->resident_code[slot].image_id, at, len, (uint32_t)ctx->pc & SPU_LS_MASK);
          } }
    }
    return *state == SPU_OVERLAY_VERIFIED;
}

/* Register one-way runtime entries that replace the guest call stack.
 * Matching the resolved function, not just its LS address, avoids affecting
 * unrelated overlays using the same address. Entries have one registration
 * writer and are immutable after publication. */
static struct { uint32_t entry; int image_id; } s_stack_reset[16];
unsigned g_spu_stack_reset_count;
/* Nonzero at (entry >> 2) & 1023 of every registered entry, so SPU_DIRECT
 * (spu_context.h) can tell with one load that a transfer needs the drain's
 * stack-reset check. Collisions only cost a trampoline step. */
uint8_t g_spu_stack_reset_hint[1024];
void spu_register_stack_reset_entry(uint32_t entry, int image_id)
{
    /* Registrations have one writer; publish a complete new slot before a
     * reader observes its count, including registration during a live run.
     * The hint byte is written before that release store for the same reason:
     * a reader that sees the new count must also see the hint. */
    unsigned n = __atomic_load_n(&g_spu_stack_reset_count, __ATOMIC_ACQUIRE);
    if (n < 16) {
        s_stack_reset[n].entry = entry & SPU_LS_MASK;
        s_stack_reset[n].image_id = image_id;
        g_spu_stack_reset_hint[((entry & SPU_LS_MASK) >> 2) & 1023u] = 1;
        __atomic_store_n(&g_spu_stack_reset_count, n + 1, __ATOMIC_RELEASE);
    }
}

#if defined(_MSC_VER)
static __declspec(noinline) void spu_check_stack_reset_scan(spu_context*, void (*)(spu_context*));
#else
static __attribute__((noinline, cold)) void spu_check_stack_reset_scan(spu_context*, void (*)(spu_context*));
#endif
/* Also called before direct trampoline transfers: generated calls can enter
 * a stack-switching routine without going through spu_indirect_branch. */
void spu_check_stack_reset(spu_context* ctx, void (*fn)(spu_context*))
{
    /* Runs on every drain transfer: test the registry before the
     * thread-local halt state, which is a function call on Darwin, and keep
     * the scan out of line so the common return needs no frame. */
    if (!spu_stack_reset_needed(ctx)) return;
    spu_check_stack_reset_scan(ctx, fn);
}

static void spu_check_stack_reset_scan(spu_context* ctx, void (*fn)(spu_context*))
{
    if (!s_spu_halt_armed) return;
    const unsigned count = __atomic_load_n(&g_spu_stack_reset_count, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; i < count; ++i)
        if (ctx->pc == s_stack_reset[i].entry &&
            fn == spu_lookup(ctx->pc, s_stack_reset[i].image_id)) {
            g_spu_trampoline_fn = 0;
            SPU_LONGJMP(s_spu_halt_env, 2);
        }
}

/* SPURS taskset TASK entries (see spu_context.resident_task). A taskset can hold
 * several tasks whose lifts share the SAME LS base -- the co-resident task-code
 * region -- so no LS address identifies which task owns it. The title registers
 * each task's ELF ENTRY point with the image id its functions were registered
 * under; spu_indirect_branch adopts that image the moment the policy branches
 * into the entry from outside the region. This is what lets each such task be
 * registered under its own real image id instead of the id-0 wildcard, so a
 * dormant co-resident task can no longer shadow the one the policy launched. */
#define SPU_TASK_ENTRY_MAX 16
static struct { uint32_t entry; int image_id; } s_task_entry[SPU_TASK_ENTRY_MAX];
static int s_task_entry_count = 0;
void spu_taskset_register_task_entry(uint32_t entry, int image_id)
{
    if (s_task_entry_count < SPU_TASK_ENTRY_MAX) {
        s_task_entry[s_task_entry_count].entry = entry & SPU_LS_MASK;
        s_task_entry[s_task_entry_count].image_id = image_id;
        s_task_entry_count++;
    }
}
static int spu_taskset_task_image(uint32_t entry)
{
    for (int i = 0; i < s_task_entry_count; i++)
        if (s_task_entry[i].entry == entry) return s_task_entry[i].image_id;
    return 0;
}
/* Resume PCs and even fresh entry PCs overlap between task ELFs. The
 * taskset policy's TaskInfo identifies which ELF it has actually loaded. */
static struct { uint32_t elf_ea; int image_id, policy_image_id; }
    s_task_elf[SPU_TASK_ENTRY_MAX];
static int s_task_elf_count;
void spu_taskset_register_task_elf(uint32_t elf_ea, int image_id, int policy_image_id)
{
    if (s_task_elf_count < SPU_TASK_ENTRY_MAX) {
        s_task_elf[s_task_elf_count].elf_ea = elf_ea & ~7u;
        s_task_elf[s_task_elf_count].image_id = image_id;
        s_task_elf[s_task_elf_count++].policy_image_id = policy_image_id;
    }
}
static int spu_taskset_resident_image(const spu_context* ctx)
{
    const uint8_t* p = ctx->ls + 0x2794; /* SpursTasksetContext.taskInfo.elf */
    uint32_t elf = (((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                    ((uint32_t)p[2] << 8) | p[3]) & ~7u;
    for (int i = 0; i < s_task_elf_count; ++i)
        if (s_task_elf[i].elf_ea == elf &&
            s_task_elf[i].policy_image_id == ctx->resident_ovl)
            return s_task_elf[i].image_id;
    return 0;
}
/* Lowest LS address of the shared task-code region: the taskset tasks all lift
 * at LS 0x3000 (below it is the SPURS kernel/policy/context, 0x290..0x2FFF). */
#define SPU_TASKSET_TASK_LO 0x3000u

/* Content-signature variant: FMOD COPIES codec overlays to the heap before
 * streaming them into the swap slot, so the source EA is unknowable ahead of
 * time -- match the first 16 bytes of the streamed content instead. */
void spu_overlay_register_sig(const uint8_t sig[16], int image_id)
{
    if (s_ovl_src_count < SPU_OVL_SRC_MAX) {
        s_ovl_src[s_ovl_src_count].src_ea = 0;
        s_ovl_src[s_ovl_src_count].image_id = image_id;
        memcpy(s_ovl_src[s_ovl_src_count].sig, sig, 16);
        memcpy(s_ovl_src[s_ovl_src_count].sig64, sig, 16);
        s_ovl_src[s_ovl_src_count].has_sig = 1;
        s_ovl_src[s_ovl_src_count].next_ea = -1;
        spu_ovl_sig_add(s_ovl_src[s_ovl_src_count].sig64[0]);
        s_ovl_sig_srcs[s_ovl_sig_n] = s_ovl_src_count;
        __atomic_store_n(&s_ovl_sig_n, s_ovl_sig_n + 1, __ATOMIC_RELEASE);
        __atomic_store_n(&s_ovl_src_count, s_ovl_src_count + 1, __ATOMIC_RELEASE);
    }
}

/* Called from the MFC GET path after the copy: ls points at the JUST-COPIED
 * bytes. EA match first (exact, cheap), then content signature for sizeable
 * chunks (overlay bodies are >= 0x500 bytes). */
/* SPU_DUMP_OVL=<dir>[,<lsa>]: write out every distinct code body streamed into
 * LS <lsa> (default 0x5000, the job code buffer), so job bodies the title
 * keeps in its own data can be lifted. A body larger than one DMA arrives as
 * consecutive GETs (contiguous EA and LS); those are appended to the same
 * file. One file per source EA: ovl_<ea>.bin. */
static void spu_ovl_dump(spu_context* ctx, uint32_t ea, uint32_t lsa, const uint8_t* ls, uint32_t size)
{
    static int s_on = -1; static char s_dir[400]; static uint32_t s_lsa = 0x5000;
    if (s_on < 0) { const char* e = getenv("SPU_DUMP_OVL"); s_on = e && *e;
        if (s_on) { snprintf(s_dir, sizeof s_dir, "%s", e);
                    char* c = strchr(s_dir, ','); if (c) { *c = 0; s_lsa = (uint32_t)strtoul(c + 1, 0, 0); } } }
    if (!s_on) return;
    static uint32_t s_seen[256]; static unsigned s_n;
    static SPU_TLS uint32_t t_src, t_next_ea, t_next_lsa;
    FILE* f = NULL; char path[512];
    if (lsa == s_lsa && size >= 256) {
        for (unsigned i = 0; i < s_n; i++) if (s_seen[i] == ea) { t_src = 0; return; }
        if (s_n < 256) s_seen[s_n++] = ea;
        t_src = ea;
        snprintf(path, sizeof path, "%s/ovl_%08X.bin", s_dir, ea);
        f = fopen(path, "wb");
        fprintf(stderr, "[spu-ovl-dump] img=%d body ea=0x%08X size=%u -> %s\n", ctx->image_id, ea, size, path);
    } else if (t_src && ea == t_next_ea && lsa == t_next_lsa) {
        snprintf(path, sizeof path, "%s/ovl_%08X.bin", s_dir, t_src);
        f = fopen(path, "ab");
    } else { t_src = 0; return; }
    if (f) { fwrite(ls, 1, size, f); fclose(f); }
    t_next_ea = ea + size; t_next_lsa = lsa + size;
}

/* SPU_LOCKGUARD=<hex ea>: the word at that EA is a ticket lock (serving,next
 * halfwords). Log any SPU write that moves either halfword by anything other
 * than 0 or +1 -- a stale whole-line store rolling the lock back. `src` is the
 * new bytes for [ea, ea+size). */
void spu_lockguard_check(spu_context* ctx, uint32_t ea, const uint8_t* src, uint32_t size, const char* what)
{
    static int64_t s_g = -2;
    if (s_g == -2) { const char* e = getenv("SPU_LOCKGUARD"); s_g = e ? (int64_t)strtoul(e, 0, 16) : -1; }
    if (s_g < 0 || !vm_base) return;
    uint32_t g = (uint32_t)s_g;
    if (g < ea || g + 4 > ea + size) return;
    const uint8_t* o = vm_base + g; const uint8_t* n = src + (g - ea);
    unsigned os = (o[0] << 8) | o[1], on = (o[2] << 8) | o[3];
    unsigned ns = (n[0] << 8) | n[1], nn = (n[2] << 8) | n[3];
    int bad = !(ns == os || ns == ((os + 1) & 0xFFFF)) || !(nn == on || nn == ((on + 1) & 0xFFFF));
    if (bad) { static int c; if (PS3_LOG_FIRST(c, 32))
        fprintf(stderr, "[lockguard] %s img=%d pc=0x%05X ea=0x%08X size=%u: %04X/%04X -> %04X/%04X\n",
                what, ctx ? ctx->image_id : -1, ctx ? (unsigned)(ctx->pc & SPU_LS_MASK) : 0u,
                ea, size, os, on, ns, nn); }
}

/* A GET from a verified span's own source wrote [lsa, lsa + size). Did it leave
 * the span's code as it was? Only the bytes it wrote can differ, so only those
 * that fall on a code segment are compared. The job manager loads a module it
 * runs again, and modules DMA their own data next to their code: compared once
 * per GET, the span stays verified and the dispatch cache keeps its entries,
 * where marking it pending compared every segment again at the next dispatch
 * (1.5 GB a second in God of War: Ascension's first level). */
static int spu_overlay_get_kept_code(const spu_context* ctx, unsigned slot, uint32_t lsa, uint32_t size)
{
    if (ctx->resident_code[slot].verify_state != SPU_OVERLAY_VERIFIED ||
        lsa + size > SPU_LS_SIZE) return 0;
    const spu_ovl_src* o = &s_ovl_src[ctx->resident_code[slot].source_index];
    const uint32_t moved = ctx->resident_code[slot].lsa - o->load_lsa;
    for (unsigned i = 0; i < o->code_count; ++i) {
        const uint32_t c0 = o->code[i].lsa + moved, c1 = c0 + o->code[i].size;
        if (c1 > SPU_LS_SIZE || c1 < c0) return 0;
        const uint32_t a = lsa > c0 ? lsa : c0, b = lsa + size < c1 ? lsa + size : c1;
        if (a < b) SPU_JS_ADD(SPU_JS_KEPT_CMP_B, b - a);
        if (a < b && memcmp(ctx->ls + a, o->code[i].bytes + (a - c0), b - a)) return 0;
    }
    return 1;
}

/* Set by runtime/diag/missed_code.c while it records: every GET, to name what streamed code came in. */
void (*g_spu_missed_get)(const void* ctx, uint32_t ea, uint32_t lsa, uint32_t size);
/* And each run of code no lift has (spu_interp.c defines it; the micro-step's runs report to it too). */
extern volatile long long* (*g_spu_missed_entry)(const void* ctx, uint32_t pc, int owner, const uint32_t sig[4]);

/* The last GETs of this SPU thread into the top of local store (0x3FC00 up), where the WWS job
 * manager keeps its stack and writes its interrupt stubs (LS 0x3FEC0): spu_bad_op_tell names them
 * when a stub there is no code (issue #75). One compare a GET. */
#define SPU_TOP_GET_LSA 0x3FC00u
#define SPU_TOP_GET_N 8u
static SPU_THREAD_LOCAL struct { uint32_t ea, lsa, size; unsigned long long nth; } t_top_get[SPU_TOP_GET_N];
static SPU_THREAD_LOCAL unsigned long long t_get_n;
static SPU_THREAD_LOCAL unsigned t_top_get_i;
extern void (*g_spu_top_gets_tell)(void);   /* spu_interp.c */

/* Only the calling thread's ring: the stub's SPU is the thread that runs it. */
static void spu_top_gets_tell(void)
{
    fprintf(stderr, "[spu-badop]   GETs of this thread: %llu; the last into LS 0x%05X up:\n", t_get_n, SPU_TOP_GET_LSA);
    for (unsigned i = 0; i < SPU_TOP_GET_N; i++)
        if (t_top_get[i].size)
            fprintf(stderr, "[spu-badop]     GET #%llu (%llu GETs ago) ea=0x%08X -> LS 0x%05X, %u bytes\n",
                    t_top_get[i].nth, t_get_n - t_top_get[i].nth, t_top_get[i].ea, t_top_get[i].lsa,
                    t_top_get[i].size);
}

void spu_overlay_note_get(spu_context* ctx, uint32_t ea, const uint8_t* ls, uint32_t size)
{
    uint32_t lsa = (uint32_t)(ls - ctx->ls);
    SPU_JS_ADD(SPU_JS_NOTE_GET, 1);
    ++t_get_n;
    if (lsa + size > SPU_TOP_GET_LSA) {
        const unsigned k = t_top_get_i++ % SPU_TOP_GET_N;
        t_top_get[k].ea = ea; t_top_get[k].lsa = lsa; t_top_get[k].size = size; t_top_get[k].nth = t_get_n;
        g_spu_top_gets_tell = spu_top_gets_tell;
    }
    if (g_spu_missed_get) g_spu_missed_get(ctx, ea, lsa, size);
    spu_ovl_dump(ctx, ea, lsa, ls, size);
    /* Only a GET into a page that holds a resident span can end or change one
     * (resident_pages); for the others, most of a job's GETs, the slots are not read. */
    if (ctx->resident_pages & spu_ls_pages(lsa, size))
    for (unsigned slot = 0; slot < SPU_RESIDENT_CODE_SLOTS; ++slot) {
        if (!ctx->resident_code[slot].image_id) continue;
        uint32_t base = ctx->resident_code[slot].lsa;
        uint32_t end = base + ctx->resident_code[slot].size;
        if (lsa < end && lsa + size > base) {
            SPU_JS_ADD(SPU_JS_CODE_GET_B, size);
            if (lsa < base || ea != ctx->resident_code[slot].source_ea + (lsa - base)) {
                /* SPU_OVL_CLEARLOG=1: the GET that ends a resident code span's
                 * residency (its lifted code goes to the interpreter after). */
                { static int on = -1; static long n;
                  if (on < 0) on = getenv("SPU_OVL_CLEARLOG") ? 1 : 0;
                  if (on && (++n <= 64 || (n & 1023) == 0))
                      fprintf(stderr, "[ovl-clear] #%ld image=%d span=0x%05X-0x%05X src=0x%08X by GET ea=0x%08X lsa=0x%05X size=0x%X pc=0x%05X\n",
                              n, ctx->resident_code[slot].image_id, base, end,
                              ctx->resident_code[slot].source_ea, ea, lsa, size,
                              (uint32_t)ctx->pc & SPU_LS_MASK); }
                ctx->resident_code[slot].image_id = 0;
                SPU_JS_ADD(SPU_JS_RES_DROP, 1);
                spu_dcache_span_changed(ctx, base, end - base);
            } else if (ctx->resident_code[slot].verify_state &&
                       !spu_overlay_get_kept_code(ctx, slot, lsa, size)) {
                ctx->resident_code[slot].verify_state = SPU_OVERLAY_PENDING;
                SPU_JS_ADD(SPU_JS_RES_PEND, 1);
                spu_dcache_span_changed(ctx, base, end - base);
            }
        }
    }
    int nsrc = __atomic_load_n(&s_ovl_src_count, __ATOMIC_ACQUIRE);
    /* A source matches by EA, or (512 bytes or more) by its 16-byte signature:
     * with the EA in neither set and the head in no signature, none can. */
    const int big = size >= 512;
    uint64_t head0 = 0, head1 = 0;   /* not an array: the frame then needs no stack cookie */
    if (big) { memcpy(&head0, ls, 8); memcpy(&head1, ls + 8, 8); }
    const int eslot = spu_ovl_ea_find(ea), sig_ok = big && spu_ovl_sig_known(head0);
    if (eslot == -1 && !sig_ok) return;
    /* The sources that can match, in the order of the scan they replace: those with this EA and,
     * when the head is a signature's, the signature sources. The whole scan when the EA set is
     * full (cannot happen), or with the runtime's switches off by turns (g_spu_rt_turn). */
    const int all = eslot == -2 || !spu_rt_on(SPU_RT_OVL);
    int a = eslot >= 0 ? __atomic_load_n(&s_ovl_ea_first[eslot], __ATOMIC_ACQUIRE) : -1;
    const int nsig = sig_ok ? __atomic_load_n(&s_ovl_sig_n, __ATOMIC_ACQUIRE) : 0;
    int b = 0, scan = 0;
    if (__builtin_expect(spu_ovl_check_on(), 0) && !all) spu_ovl_check(ea, big, head0, head1, nsrc, a, nsig);
    for (;;) {
        int i;
        if (all) {
            if (scan >= nsrc) break;
            i = scan++;
        } else {
            const int sa = a >= 0 ? a : SPU_OVL_SRC_MAX, sb = b < nsig ? s_ovl_sig_srcs[b] : SPU_OVL_SRC_MAX;
            i = sa < sb ? sa : sb;
            if (i >= nsrc) break;
            if (i == sa) a = __atomic_load_n(&s_ovl_src[a].next_ea, __ATOMIC_ACQUIRE);
            else b++;
        }
        const spu_ovl_src* o = &s_ovl_src[i];
        int hit = o->has_sig ? (big && o->sig64[0] == head0 && o->sig64[1] == head1)
                             : (o->src_ea == ea);
        if (hit) {
            if (o->span) {
                if (lsa + o->span > SPU_LS_SIZE) return;
                /* Verified code was lifted for one load address, unless it is
                 * position-independent. */
                if (o->code && !o->pic && lsa != o->load_lsa) continue;
                /* The same module again where it already is, its code still as
                 * verified (spu_overlay_get_kept_code above) or none to verify:
                 * nothing changed, and the dispatch cache keeps its entries. */
                for (unsigned slot = 0; slot < SPU_RESIDENT_CODE_SLOTS; ++slot)
                    if (ctx->resident_code[slot].image_id == o->image_id &&
                        ctx->resident_code[slot].lsa == lsa && ctx->resident_code[slot].source_ea == ea &&
                        ctx->resident_code[slot].source_index == i &&
                        ctx->resident_code[slot].verify_state == (o->code ? SPU_OVERLAY_VERIFIED : 0))
                        return;
                for (unsigned slot = 0; slot < SPU_RESIDENT_CODE_SLOTS; ++slot) {
                    if (ctx->resident_code[slot].image_id && ctx->resident_code[slot].lsa != lsa)
                        continue;
                    if (ctx->resident_code[slot].image_id)   /* the span it replaces */
                        spu_dcache_span_changed(ctx, lsa, ctx->resident_code[slot].size);
                    ctx->resident_code[slot].lsa = lsa;
                    ctx->resident_code[slot].size = o->span;
                    ctx->resident_code[slot].source_ea = ea;
                    ctx->resident_code[slot].image_id = o->image_id;
                    ctx->resident_code[slot].verify_state = o->code ? SPU_OVERLAY_PENDING : 0;
                    ctx->resident_code[slot].source_index = i;
                    ctx->resident_code[slot].pic = o->pic;
                    ctx->resident_code[slot].pic_delta = lsa - o->load_lsa;
                    spu_resident_pages_add(ctx, lsa, o->span);
                    SPU_JS_ADD(SPU_JS_RES_NEW, 1);
                    spu_dcache_span_changed(ctx, lsa, o->span);
                    return;
                }
                fprintf(stderr, "[spu-ovl] no free resident code span for image %d\n", o->image_id);
                return;
            }
            if (ctx->resident_ovl != o->image_id) {
                ctx->resident_ovl = o->image_id;
                { static int _n = 0; if (PS3_LOG_FIRST(_n, 32))
                    fprintf(stderr, "[spu-ovl] img=%d streamed overlay src=0x%08X "
                            "-> LS 0x%05X size=%u -> resident ovl image %d%s\n",
                            ctx->image_id, ea, (uint32_t)(ls - ctx->ls), size,
                            ctx->resident_ovl, o->has_sig ? " (sig match)" : ""); }
            }
            return;
        }
    }
}

/* Match a 16-byte module header against the registered content signatures.
 * Returns the overlay image id, or 0 if none. Used by the WWS job-code dispatch
 * path: the job manager streams a module into the code buffer via a DMA LIST
 * (per-element GETs the single-transfer note_get hook doesn't see as one >=512
 * chunk), so resident_ovl is set at branch-in time by matching the buffer head. */
int spu_overlay_match_sig(const uint8_t hdr[16])
{
    for (int i = 0; i < s_ovl_src_count; i++) {
        const spu_ovl_src* o = &s_ovl_src[i];
        if (o->has_sig && memcmp(hdr, o->sig, 16) == 0)
            return o->image_id;
    }
    return 0;
}

/* HLE of the taskset Policy Module's task-syscall entry (LS 0xA70). A SPURS task
 * (e.g. the cri_mpv task, image 22) reads syscallAddr from its SpursTasksetContext
 * (LS 0x27C4) and branches to it to perform a task syscall (EXIT/YIELD/WAIT/POLL).
 * The real kernel has the PM code resident at 0xA70; we don't, so we plant 0xA70 as
 * syscallAddr (in the cri dispatch) and INTERCEPT a branch to it here to HLE the
 * syscall. num = r3&0xF (0x10 bit = the "2" variant), args in r4. Adopted from the
 * JonathanDC64/ps3recomp fork (aaea4158) which uses this to run SPURS tasks clean. */
/* Write the event bits a PPU-side Set owed this wait object into guest memory,
 * at object+0x00 (events) and every object+0x30 slot (pendingRecv).
 *
 * Called from the WAIT_SIGNAL handler immediately before control returns to the
 * guest. Doing it at Set time loses a race: the guest reads object+0x30 the
 * instant it resumes, and a task that took the latched-wake path was never
 * parked for the Set to target. Here the guest demonstrably has not read yet.
 *
 * ponytail: fills all 16 slots rather than the one the guest picked -- the slot
 * index is derived from state we do not model, and a wrong slot delivers
 * nothing. Narrow it if a title ever cares which slot fired. */
static void spu_ef_deliver_owed(spu_context* ctx, uint32_t wobj)
{
    (void)ctx;
    static int s_od = -1;
    if (s_od < 0) s_od = getenv("SPURS_EF_OBJ_DELIVER") ? 1 : 0;
    if (!s_od || !wobj || !vm_base) return;
    extern uint16_t spu_ef_bits_take(uint32_t);
    uint16_t bits = spu_ef_bits_take(wobj);
    if (!bits) return;
    uint8_t* m = vm_base + wobj;
    m[0] = (uint8_t)(bits >> 8); m[1] = (uint8_t)bits;          /* +0x00 events */
    for (uint32_t s = 0; s < 16; s++) {                          /* +0x30 slots */
        m[0x30 + 2*s]     = (uint8_t)(bits >> 8);
        m[0x30 + 2*s + 1] = (uint8_t)bits;
    }
    { static int _n = 0; if (PS3_LOG_FIRST(_n, 8))
        fprintf(stderr, "[spu] delivered owed bits=0x%04X to object 0x%08X \n",
                (unsigned)bits, wobj); }
}

void spu_spurs_taskset_syscall(spu_context* ctx)   /* non-static: also called by the pure interpreter (spu_interp.c) */
{
    uint32_t raw = ctx->gpr[3]._u32[0];
    uint32_t num = raw & 0x0F;
    /* SPU_SYSCALL_IMG=<n>: every syscall of image n, uncapped (the 24-line
     * budget is spent by FMOD's WAIT_SIGNAL loop long before a later task). */
    static int s_si = -2;
    if (s_si == -2) { const char* e = getenv("SPU_SYSCALL_IMG"); s_si = e ? atoi(e) : -1; }
    { static int _n = 0; if (PS3_LOG_FIRST(_n, 24) || ctx->image_id == s_si)
        fprintf(stderr, "[spu] SPURS taskset syscall num=%u (raw=0x%X args=0x%08X) image=%d link/r0=0x%05X wobj@2FDC=0x%02X%02X%02X%02X\n",
                num, raw, ctx->gpr[4]._u32[0], ctx->image_id, ctx->gpr[0]._u32[0] & SPU_LS_MASK,
                ctx->ls[0x2FDC], ctx->ls[0x2FDD], ctx->ls[0x2FDE], ctx->ls[0x2FDF]); }
    /* The task-API argument is passed in LOCAL STORE at 0x2FD0, not in r4: the
     * caller does shufb(arg,...) -> stqd 0x2FD0 and only then sets r3 = number
     * (see func_00026DE0 / func_000272AC in image 22). Logging r4 shows caller
     * leftovers and hides what the task actually asked for. */
    { static int s_sa = -1; if (s_sa < 0) s_sa = getenv("YDKJ_SYSCALL_ARG") ? 1 : 0;
      if (s_sa) { static int _n = 0; if (PS3_LOG_FIRST(_n, 40)) {
        const uint8_t* a = &ctx->ls[0x2FD0];
        fprintf(stderr, "[spu] syscall num=%u LS[0x2FD0]=%02X%02X%02X%02X %02X%02X%02X%02X"
                        " %02X%02X%02X%02X %02X%02X%02X%02X img=%d\n",
                num, a[0],a[1],a[2],a[3], a[4],a[5],a[6],a[7],
                a[8],a[9],a[10],a[11], a[12],a[13],a[14],a[15], ctx->image_id);
        fflush(stderr); } } }
    /* NOTE (YDKJ cri_mpv): the cri task's BOOTSTRAP (func_00003040) calls the
     * task-API syscall and EXPECTS IT TO RETURN, then branches to the real task
     * entry (0x3050). Halting on num=0 here kills the task at bootstrap before it
     * runs. So for image 22 we DON'T halt on num=0 -- we return so the bootstrap
     * continues to the decode entry. (A genuine end-of-task EXIT would re-enter and
     * spin; if that happens, gate a real halt after the task has done work.)
     * For non-cri images keep the fork's EXIT=halt semantics. Env YDKJ_CRI_EXIT_HALT
     * forces the old halt behaviour for comparison. */
    /* The cri bootstrap calls EXIT once and EXPECTS IT TO RETURN, then branches to
     * the real task entry -- so image 22 cannot halt on the first one. But a task
     * that has since done work and calls EXIT again means it: returning there makes
     * it re-enter and spin (observed: 6x num=0 from link 0x26E18 once the task is
     * woken). Honour the first call, halt on the rest. Each task runs on its own
     * host thread, so a thread-local count is per task. */
    static _Thread_local int s_exit_seen = 0;
    if (num == 0 && ctx->image_id == 22 && !getenv("YDKJ_CRI_EXIT_HALT")) {
        if (s_exit_seen++ == 0) { ctx->gpr[3]._u32[0] = 0; return; }   /* bootstrap */
        { static int _n = 0; if (PS3_LOG_FIRST(_n, 8))
            fprintf(stderr, "[spu] cri task EXIT #%d -- halting (was spinning)\n",
                    s_exit_seen); }
        ctx->status = SPU_STATUS_STOPPED_BY_STOP;
        spu_halt(ctx);
        return;
    }
    if (num == 0 && (ctx->image_id != 22 || getenv("YDKJ_CRI_EXIT_HALT"))) {
        ctx->status = SPU_STATUS_STOPPED_BY_STOP;
        spu_halt(ctx);          /* longjmp out to spu_run_with_halt; post-run writes exit code */
        return;
    }
    /* WAIT_SIGNAL(2): REAL semantics (RPCS3 spursTasksetProcessSyscall) --
     * consume the task's bit in the guest taskset's `signalled` bitset, or
     * SLEEP this task's host thread until _cellSpursSendSignal /
     * cellSpursEventFlagSet delivers one (the FMOD mixer's flag-A wait path:
     * the task registers its wait slot in the flag struct with atomics, then
     * syscalls WAIT_SIGNAL; the PPU-side Set satisfies the slot and signals).
     * Returning "success" here without waiting made the task spin on empty
     * work state forever -- the LBP boot deadlock. taskset/taskId come from
     * the SpursTasksetContext this runtime planted at LS 0x2700. */
    if (num == 2) {
        uint32_t ts  = ((uint32_t)ctx->ls[0x27BC] << 24) | ((uint32_t)ctx->ls[0x27BD] << 16) |
                       ((uint32_t)ctx->ls[0x27BE] << 8)  |  (uint32_t)ctx->ls[0x27BF];
        uint32_t tid = ((uint32_t)ctx->ls[0x27D4] << 24) | ((uint32_t)ctx->ls[0x27D5] << 16) |
                       ((uint32_t)ctx->ls[0x27D6] << 8)  |  (uint32_t)ctx->ls[0x27D7];
        /* The guest names its wait OBJECT in the task-API argument at LS 0x2FD0
         * (low nibble is flags). It reads its received event bits from
         * object+0x30, so this is both who to wake and where to deliver. */
        uint32_t wobj = (((uint32_t)ctx->ls[0x2FDC] << 24) |
                         ((uint32_t)ctx->ls[0x2FDD] << 16) |
                         ((uint32_t)ctx->ls[0x2FDE] << 8)  |
                          (uint32_t)ctx->ls[0x2FDF]) & ~0xFu;
        /* SPURS_EF_SPU_REPLY=1 -- DIAGNOSTIC BISECT, NOT A FIX.
         *
         * The guest task is supposed to set its SPU->PPU flag (object+0x100)
         * when a work cycle completes; it never does, so the PPU blocks on that
         * flag forever and can never enqueue the next unit of work. That is a
         * cycle: we cannot see what the PPU would do next without breaking it.
         *
         * On RE-ENTRY to WAIT_SIGNAL for the same object the previous cycle has
         * finished, so set the flag on the task`s behalf and watch where the PPU
         * goes. This FABRICATES guest state -- the repo`s own history says faked
         * success is the most expensive kind of bug (see the unresolved-NID note
         * in ppu_hle.cpp), so it stays opt-in and must never become the default.
         * If the PPU advances, the answer is what the task must do to earn it. */
        { static int s_rp = -1;
          if (s_rp < 0) { const char* e = getenv("SPURS_EF_SPU_REPLY");
                          s_rp = e ? atoi(e) : 0; }   /* 2 = reply on EVERY entry */
          if (s_rp && wobj) {
              static uint32_t seen[8]; static int seen_n = 0;
              int again = 0;
              for (int i = 0; i < seen_n; i++) if (seen[i] == wobj) { again = 1; break; }
              if (s_rp >= 2) again = 1;   /* force: answer "would the PPU move at all?" */
              if (!again) { if (seen_n < 8) seen[seen_n++] = wobj; }
              else {
                  extern void spurs_ef_set_from_spu(uint32_t, uint16_t);
                  spurs_ef_set_from_spu(wobj + 0x100u, 1);
                  static int _n = 0;
                  if (PS3_LOG_FIRST(_n, 8))
                      fprintf(stderr, "[spu] SPU-REPLY: set flag 0x%08X for object "
                                      "0x%08X (cycle complete)\n", wobj + 0x100u, wobj);
              }
          } }

        if (ts) {
            extern int spu_taskset_wait_signal(uint32_t, uint32_t);
            /* Park = OS-level wait on this SPU's host thread. Under the lockstep
             * gate the thread HOLDS the global run token here; parking without
             * releasing it starves every other lifted SPU (observed: FMOD task 1
             * parks in WAIT_SIGNAL holding the token -> the mixer never runs
             * again -> the PPU audio pump blocks forever on flag 0x94F600). */
            /* Publish that this task is parked so a PPU-side event-flag Set can
             * reach it even though it registered no wait slot in the flag. */
            extern void spu_taskset_parked_add(uint32_t, uint32_t, uint32_t);
            extern void spu_taskset_parked_del(uint32_t, uint32_t);
            extern int spu_taskset_consume_wake(uint32_t);
            const int sig_trace = spu_sig_trace_hit(ts);   /* SPU_SIG_TRACE */
            extern void spu_sig_note(const char* fmt, ...);
            extern unsigned long long ps3_ms_now(void);
            if (spu_taskset_consume_wake(ts)) {   /* a Set beat us to the park */
                if (sig_trace)
                    spu_sig_note("[sig] %llu WAIT task=%08X/%u lr=0x%05X: wake already owed, no wait\n",
                                 ps3_ms_now(), ts, tid, ctx->gpr[0]._u32[0] & SPU_LS_MASK);
                spu_ef_deliver_owed(ctx, wobj);
                ctx->gpr[3]._u32[0] = 0;
                return;
            }
            const unsigned long long sig_t0 = sig_trace ? ps3_ms_now() : 0;
            if (sig_trace)
                spu_sig_note("[sig] %llu WAIT task=%08X/%u lr=0x%05X signalled=%02X\n",
                             sig_t0, ts, tid, ctx->gpr[0]._u32[0] & SPU_LS_MASK, vm_base[ts + 0x40]);
            yz_lockstep_block_begin(ctx);
            spu_taskset_parked_add(ts, tid, wobj);
            spu_taskset_wait_signal(ts, tid);
            if (sig_trace)
                spu_sig_note("[sig] %llu WOKE task=%08X/%u after %llums signalled=%02X\n",
                             ps3_ms_now(), ts, tid, ps3_ms_now() - sig_t0, vm_base[ts + 0x40]);
            spu_taskset_parked_del(ts, tid);
            yz_lockstep_block_end(ctx);
            spu_ef_deliver_owed(ctx, wobj);
        }
        ctx->gpr[3]._u32[0] = 0;
        return;
    }
    /* EXIT(0, cri bootstrap)/YIELD(1)/POLL(3)/RECV_WKL_FLAG(4):
     * report success and resume (return -> lifted caller continues at its link). */
    ctx->gpr[3]._u32[0] = 0;
}

/* ---------------------------------------------------------------------------
 * Micro-interpreter for RUNTIME-GENERATED stub code (SMC).
 *
 * The WWS jobmanager's interrupt handler GENERATES a register save/restore
 * stub above the static image (LS 0x3FEC0: a chain of stqd/lqd plus a `bi`
 * terminator, written at interrupt entry) and calls it. No lift can exist for
 * bytes that only come into being at runtime, so when the indirect dispatch
 * finds no registered function we interpret the LIVE LS bytes directly for
 * the small instruction set such stubs use, and exit back into lifted code at
 * the first branch (trampoline re-dispatch). Returns 1 if it executed to a
 * branch, 0 on an unknown opcode (caller falls through to BRANCH-TO-0). */
static int spu_smc_microstep(spu_context* ctx)
{
    uint32_t pc = ctx->pc & SPU_LS_MASK & ~3u;
    /* Straight runs of quadword loads and stores (lqa/stqa/lqd/stqd) go through
     * a tight loop: no decode chain, no per-access probe. The WWS handler's
     * generated save and restore stubs are 76 of them and a `bi`, run on every
     * stall-and-notify interrupt -- ~40k stubs a second on God of War:
     * Ascension's serial EDGE chain, ~7% of its time at ~25 ns an instruction
     * the generic way. Only while every LS diagnostic is off (they read 0 once
     * the first access has read their switches); otherwise the generic path
     * below runs them. */
    const int ldst_fast = g_spu_ls_watch_n == 0 && g_spu_ls_probe == 0 &&
                          g_spu_smc_watch == 0 && ctx->image_id != 2;
    for (int steps = 0; steps < 4096; steps++) {
        if (ldst_fast) {
            for (; steps < 4096; steps++, pc = (pc + 4) & SPU_LS_MASK) {
                uint32_t wf;
                memcpy(&wf, ctx->ls + pc, 4);
                wf = SPU_BSWAP32(wf);
                const uint32_t op9f = wf >> 23, op8f = wf >> 24;
                uint32_t a;
                if (op9f == 0x041 || op9f == 0x061)                   /* stqa / lqa: LSA = I16 << 2 */
                    a = ((wf >> 7) & 0xFFFF) << 2;
                else if (op8f == 0x24 || op8f == 0x34)                /* stqd / lqd */
                    a = ctx->gpr[(wf >> 7) & 0x7F]._u32[0] + ((uint32_t)((int32_t)(wf << 8) >> 22) << 4);
                else
                    break;
                uint8_t* p = ctx->ls + (a & SPU_LS_MASK & ~15u);
                u128* r = &ctx->gpr[wf & 0x7F];
                if (op9f == 0x041 || op8f == 0x24) {
                    const uint32_t q[4] = { SPU_BSWAP32(r->_u32[0]), SPU_BSWAP32(r->_u32[1]),
                                            SPU_BSWAP32(r->_u32[2]), SPU_BSWAP32(r->_u32[3]) };
                    memcpy(p, q, 16);
                } else {
                    uint32_t q[4];
                    memcpy(q, p, 16);
                    for (int k = 0; k < 4; k++) r->_u32[k] = SPU_BSWAP32(q[k]);
                }
            }
            if (steps >= 4096) break;
        }
        uint32_t w = ((uint32_t)ctx->ls[pc] << 24) | ((uint32_t)ctx->ls[pc+1] << 16) |
                     ((uint32_t)ctx->ls[pc+2] << 8) | ctx->ls[pc+3];
        uint32_t op11 = w >> 21, op9 = w >> 23, op8 = w >> 24, op7 = w >> 25;
        uint32_t rt = w & 0x7F, ra = (w >> 7) & 0x7F, rb = (w >> 14) & 0x7F;
        int32_t  i10 = (int32_t)(w << 8) >> 22;               /* bits 14-23 sext */
        int32_t  i16 = (int32_t)(int16_t)((w >> 7) & 0xFFFF);
        (void)rb;

        if (op11 == 0x1A8 || op11 == 0x1A9 || op11 == 0x1AA || op11 == 0x1AB) {
            /* bi / bisl / iret / bisled (+E/D interrupt bits) */
            if (op11 == 0x1AB &&                       /* bisled: only on event */
                (ctx->event_status & ctx->event_mask) == 0) { pc += 4; continue; }
            if (w & 0x40000) ctx->int_enable = 1;
            else if (w & 0x80000) ctx->int_enable = 0;
            uint32_t tgt = (op11 == 0x1AA) ? ctx->srr0
                                           : ctx->gpr[ra]._u32[0];
            if (op11 == 0x1A9 || op11 == 0x1AB)
                ctx->gpr[rt] = spu_splat_u32(pc + 4);
            ctx->pc = tgt & SPU_LS_MASK & ~3u;
            g_spu_trampoline_fn = spu_indirect_branch;
            return 1;
        }
        if (op11 >= 0x128 && op11 <= 0x12B) {
            /* biz / binz / bihz / bihnz rt,ra (+E/D bits, taken-only) */
            uint32_t cv = ctx->gpr[rt]._u32[0];
            int taken;
            switch (op11) {
            case 0x128: taken = (cv == 0); break;                     /* biz  */
            case 0x129: taken = (cv != 0); break;                     /* binz */
            case 0x12A: taken = ((cv & 0xFFFF) == 0); break;          /* bihz */
            default:    taken = ((cv & 0xFFFF) != 0); break;          /* bihnz*/
            }
            if (!taken) { pc += 4; continue; }
            if (w & 0x40000) ctx->int_enable = 1;
            else if (w & 0x80000) ctx->int_enable = 0;
            ctx->pc = ctx->gpr[ra]._u32[0] & SPU_LS_MASK & ~3u;
            g_spu_trampoline_fn = spu_indirect_branch;
            return 1;
        }
        if (op9 == 0x064 || op9 == 0x060 || op9 == 0x066 || op9 == 0x062) {
            /* br / bra / brsl / brasl */
            uint32_t tgt = (op9 == 0x060 || op9 == 0x062)
                         ? ((uint32_t)i16 << 2)
                         : (pc + ((uint32_t)i16 << 2));
            if (op9 == 0x066 || op9 == 0x062)
                ctx->gpr[rt] = spu_splat_u32(pc + 4);
            ctx->pc = tgt & SPU_LS_MASK & ~3u;
            g_spu_trampoline_fn = spu_indirect_branch;
            return 1;
        }
        if (op9 == 0x040 || op9 == 0x042 || op9 == 0x044 || op9 == 0x046) {
            /* brz / brnz / brhz / brhnz rt,label (relative) */
            uint32_t cv = ctx->gpr[rt]._u32[0];
            int taken;
            switch (op9) {
            case 0x040: taken = (cv == 0); break;
            case 0x042: taken = (cv != 0); break;
            case 0x044: taken = ((cv & 0xFFFF) == 0); break;
            default:    taken = ((cv & 0xFFFF) != 0); break;
            }
            if (!taken) { pc += 4; continue; }
            ctx->pc = (pc + ((uint32_t)i16 << 2)) & SPU_LS_MASK & ~3u;
            g_spu_trampoline_fn = spu_indirect_branch;
            return 1;
        }
        if (op8 == 0x24) {                                    /* stqd rt,i10(ra) */
            uint32_t a = (ctx->gpr[ra]._u32[0] + ((uint32_t)i10 << 4)) & SPU_LS_MASK & ~15u;
            spu_ls_write128(ctx, a, ctx->gpr[rt]);
            pc += 4; continue;
        }
        if (op8 == 0x34) {                                    /* lqd rt,i10(ra) */
            uint32_t a = (ctx->gpr[ra]._u32[0] + ((uint32_t)i10 << 4)) & SPU_LS_MASK & ~15u;
            ctx->gpr[rt] = spu_ls_read128(ctx, a);
            pc += 4; continue;
        }
        if (op9 == 0x041 || op9 == 0x061) {                   /* stqa / lqa (abs) */
            /* LSA = I16 << 2 (SPU ISA, RI16 form), as in spu_interp.c and
             * the lifter. */
            uint32_t a = (((w >> 7) & 0xFFFF) << 2) & SPU_LS_MASK & ~15u;
            if (op9 == 0x041) spu_ls_write128(ctx, a, ctx->gpr[rt]);
            else              ctx->gpr[rt] = spu_ls_read128(ctx, a);
            pc += 4; continue;
        }
        if (op9 == 0x047 || op9 == 0x067) {                   /* stqr / lqr (rel) */
            uint32_t a = (pc + ((uint32_t)i16 << 2)) & SPU_LS_MASK & ~15u;
            if (op9 == 0x047) spu_ls_write128(ctx, a, ctx->gpr[rt]);
            else              ctx->gpr[rt] = spu_ls_read128(ctx, a);
            pc += 4; continue;
        }
        if (op8 == 0x44) {                                    /* xori rt,ra,i10 */
            /* Runtime-generated job stubs toggle their own instruction words.
             * Use the signed RI10 immediate, just like statically lifted xori. */
            ctx->gpr[rt] = spu_xori(ctx->gpr[ra], i10);
            pc += 4; continue;
        }
        if (op8 == 0x1C) {                                    /* ai rt,ra,i10 */
            u128 r = ctx->gpr[ra];
            for (int k = 0; k < 4; k++) r._u32[k] += (uint32_t)i10;
            ctx->gpr[rt] = r; pc += 4; continue;
        }
        if (op11 == 0x040 || op11 == 0x0C0) {                 /* sf / a (word) */
            u128 x = ctx->gpr[ra], y = ctx->gpr[rb], r;
            for (int k = 0; k < 4; k++)
                r._u32[k] = (op11 == 0x040) ? y._u32[k] - x._u32[k]
                                            : x._u32[k] + y._u32[k];
            ctx->gpr[rt] = r; pc += 4; continue;
        }
        if (op9 == 0x081) { ctx->gpr[rt] = spu_splat_u32((uint32_t)i16); pc += 4; continue; }  /* il  */
        if (op9 == 0x082) { ctx->gpr[rt] = spu_splat_u32(((w >> 7) & 0xFFFF) << 16); pc += 4; continue; } /* ilhu */
        if (op9 == 0x0C1) { u128 r = ctx->gpr[rt];            /* iohl */
            for (int k = 0; k < 4; k++) r._u32[k] |= (w >> 7) & 0xFFFF;
            ctx->gpr[rt] = r; pc += 4; continue; }
        if (op7 == 0x21)  { ctx->gpr[rt] = spu_splat_u32((w >> 7) & 0x3FFFF); pc += 4; continue; } /* ila */
        if (op11 == 0x201 || op11 == 0x001) { pc += 4; continue; }  /* nop/lnop */
        if (op11 == 0x002 || op11 == 0x003) { pc += 4; continue; }  /* sync/dsync */
        /* Branch hints, all no-ops for execution: hbr is the 11-bit-opcode RR
         * form (0x1AC), hbra and hbrr are the 7-bit-opcode RI18 form (0x08,
         * 0x09) -- the same op7 group as ila (0x21) above, NOT op9. Testing
         * op9 here never matched either (hbrr 0x12033296 has op9 0x24), so a
         * runtime-generated stub carrying a branch hint decoded to UNKNOWN,
         * the microstep bailed, and the SPU fell into branch-to-0. */
        /* sagemono reached the same fix independently in #166, from a different
         * witness (hbrr 0x1200048C rather than 0x12033296). Same line, same
         * diagnosis, arrived at separately -- which is about as good as
         * corroboration gets for a decode bug. */
        if (op11 == 0x1AC || op7 == 0x08 || op7 == 0x09) { pc += 4; continue; } /* hbr/hbra/hbrr */

        /* Hand off to the real interpreter rather than giving up.
         *
         * This microstepper knows a dozen opcodes -- enough for the
         * runtime-generated stubs it was written for -- and spu_interp.c is a
         * full, selftested SPU interpreter that was already sitting here
         * unused on this path. Bailing on the first ordinary instruction is
         * strictly worse than running it.
         *
         * It matters for overlay code: a SPURS job policy module DMAs its job
         * bodies into local store and branches to them, so there is no lifted
         * body to find and the fallback IS the execution path. Guitar Hero
         * III`s job kernel dies here on an `ilh` at LS 0x6638 -- a perfectly
         * ordinary instruction the interpreter handles -- and with it the
         * decompression job it was running never completes. */
        { static int _n = 0;
          if (PS3_LOG_FIRST(_n, 8))
              fprintf(stderr, "[spu-smc] microstep img=%d pc=0x%05X word 0x%08X not in the"
                      " microstep set -- handing to the interpreter (steps=%d)\n",
                      ctx->image_id, pc, w, steps); }
        ctx->pc = pc;
        /* Stop at the drain's return point too: it sits mid-function, so it is
         * no lifted entry, and a job's return would otherwise run on through
         * the caller's code (GH3's song-freeze; see drain_ret_pc). */
        const uint32_t return_pc = ctx->drain_ret_pc;
        uint32_t result = spu_interp_run_until(ctx, pc, return_pc);
        /* A live interpreter rejoin is a transfer, not a host return. Nested
         * drains can repair an empty trampoline, but the top-level driver
         * otherwise ends the run before executing the lifted target.
         * An already-owning drain must retain its own host continuation;
         * stopped states and diagnostic exits keep their existing behavior. */
        if (ctx->image_id >= 0 && (ctx->status & SPU_STATUS_RUNNING) &&
            (!return_pc || (ctx->pc & SPU_LS_MASK) != return_pc) &&
            spu_lifted_lookup(ctx, ctx->pc)) {
            g_spu_trampoline_fn = spu_indirect_branch;
            return 1;
        }
        return result ? 1 : 0;
    }
    { static int _n = 0; if (PS3_LOG_FIRST(_n, 4))
        fprintf(stderr, "[spu-smc] microstep img=%d runaway (4096 steps from 0x%05X)\n",
                ctx->image_id, ctx->pc & SPU_LS_MASK); }
    return 0;
}

/* A runtime-generated stub run again: the WWS job manager's register save and restore at
 * 0x3FEC0, written and called at every interrupt, about four calls an EDGE job. With no lifted
 * function there, each call took the fast path's lookup (a cached miss, then spu_pic_adopt's
 * signature probe), the full path's special cases, the lookup and spu_pic_adopt again, and only
 * then spu_smc_microstep: 44% of all full-path branches in the game.
 *
 * The full path remembers here, per thread, the last two stubs it ran through the micro-step
 * and what its way there rested on: the context, the pc, the stub's bytes, the image, the policy
 * mode, the resident overlay and task, the dispatch generation of the stub's page, and the
 * counts of registered functions and piece signatures (the lookup's inputs). While all of them
 * are the same, the full path would decide the same and run the same bytes from the same state,
 * so the fast path runs the micro-step itself. Only a straight run of quadword loads and stores
 * ending in bi or bisl is remembered: it cannot go another way, and the micro-step runs it to
 * the end. The lookup it skips would only have set ctx->pic_base, which the next dispatch sets
 * again before any position-independent code reads it. */
#define SPU_SMC_MEMO_MAX 512u
typedef struct {
    const spu_context* ctx;
    uint32_t pc, len;
    int image_id, policy_mode, resident_ovl, resident_task;
    uint32_t page_gen, rgen, pic_n;
    uint8_t bytes[SPU_SMC_MEMO_MAX];
    /* The stub decoded, when it is all lqa/stqa (absolute addresses) and stores none of them
     * into its own bytes: what spu_smc_microstep's fast loop does for each word, in order,
     * then the branch. (God of War: Ascension's WWS stubs are all such, SPU_SMC_STATS.) */
    int decoded;
    uint32_t nops, branch;
    uint32_t addr[SPU_SMC_MEMO_MAX / 4];
    uint8_t rt[SPU_SMC_MEMO_MAX / 4], store[SPU_SMC_MEMO_MAX / 4];
} spu_smc_memo_ent;
/* Two entries: the WWS handler writes its save stub (stqa) and its restore stub (lqa) at the
 * same address, one after the other. */
static SPU_THREAD_LOCAL spu_smc_memo_ent t_smc_memo[2];
static SPU_THREAD_LOCAL unsigned t_smc_memo_next;

/* The bytes of a straight stub at pc (lqd, stqd, lqa, stqa, then bi or bisl), else 0. */
static uint32_t spu_smc_straight_len(const spu_context* ctx, uint32_t pc)
{
    for (uint32_t n = 0; n < SPU_SMC_MEMO_MAX && pc + n + 4u <= SPU_LS_SIZE; n += 4u) {
        uint32_t w;
        memcpy(&w, ctx->ls + pc + n, 4);
        w = SPU_BSWAP32(w);
        const uint32_t op8 = w >> 24, op9 = w >> 23, op11 = w >> 21;
        if (op8 == 0x24 || op8 == 0x34 || op9 == 0x041 || op9 == 0x061) continue;
        return (op11 == 0x1A8 || op11 == 0x1A9) ? n + 4u : 0u;
    }
    return 0;
}

static inline uint32_t spu_smc_page_gen(const spu_context* ctx, uint32_t pc)
{
    return ctx->dcache_page_gen[(pc >> 12) & ((SPU_LS_SIZE >> 12) - 1u)];
}

/* Before the full path's micro-step: remember a straight stub in the entry holding this
 * context, pc and first word, else in the older entry. The entry, or -1 for none. */
static int spu_smc_memo_note(spu_context* ctx, uint32_t pc)
{
    const uint32_t len = spu_smc_straight_len(ctx, pc);
    if (!len) return -1;
    int k = -1;
    for (int i = 0; i < 2; i++)
        if (t_smc_memo[i].ctx == ctx && t_smc_memo[i].pc == pc &&
            !memcmp(t_smc_memo[i].bytes, ctx->ls + pc, 4))
            k = i;
    if (k < 0) { k = (int)t_smc_memo_next; t_smc_memo_next ^= 1u; }
    spu_smc_memo_ent* const m = &t_smc_memo[k];
    m->ctx = ctx; m->pc = pc; m->len = len;
    m->image_id = ctx->image_id; m->policy_mode = ctx->policy_mode;
    m->resident_ovl = ctx->resident_ovl; m->resident_task = ctx->resident_task;
    m->page_gen = spu_smc_page_gen(ctx, pc);
    m->rgen = __atomic_load_n(&s_registry_count, __ATOMIC_ACQUIRE);
    m->pic_n = __atomic_load_n(&s_pic_sig_n, __ATOMIC_ACQUIRE);
    memcpy(m->bytes, ctx->ls + pc, len);
    m->nops = len / 4u - 1u;
    m->decoded = 1;
    for (uint32_t i = 0; i <= m->nops; i++) {
        uint32_t w;
        memcpy(&w, m->bytes + 4u * i, 4);
        w = SPU_BSWAP32(w);
        if (i == m->nops) { m->branch = w; break; }
        const uint32_t op9 = w >> 23;
        if (op9 != 0x041 && op9 != 0x061) { m->decoded = 0; break; }     /* lqd/stqd: by register */
        const uint32_t a = ((((w >> 7) & 0xFFFFu) << 2) & SPU_LS_MASK) & ~15u;
        if (op9 == 0x041 && a < pc + len && a + 16u > pc) { m->decoded = 0; break; }   /* into itself */
        m->addr[i] = a; m->rt[i] = (uint8_t)(w & 0x7F); m->store[i] = op9 == 0x041;
    }
    return k;
}

/* A remembered stub run from its decoded list: the stores and loads of the micro-step's fast
 * loop, in order and byte for byte, then its bi or bisl. Only where that loop would run them
 * (no local-store diagnostic armed, not image 2). */
static int spu_smc_memo_run(spu_context* ctx, const spu_smc_memo_ent* m)
{
    if (!m->decoded || g_spu_ls_watch_n != 0 || g_spu_ls_probe != 0 || g_spu_smc_watch != 0 ||
        ctx->image_id == 2)
        return 0;
    for (uint32_t i = 0; i < m->nops; i++) {
        uint8_t* const p = ctx->ls + m->addr[i];
        u128* const r = &ctx->gpr[m->rt[i]];
        if (m->store[i]) {
            const uint32_t q[4] = { SPU_BSWAP32(r->_u32[0]), SPU_BSWAP32(r->_u32[1]),
                                    SPU_BSWAP32(r->_u32[2]), SPU_BSWAP32(r->_u32[3]) };
            memcpy(p, q, 16);
        } else {
            uint32_t q[4];
            memcpy(q, p, 16);
            for (int k = 0; k < 4; k++) r->_u32[k] = SPU_BSWAP32(q[k]);
        }
    }
    const uint32_t w = m->branch;
    if (w & 0x40000) ctx->int_enable = 1;
    else if (w & 0x80000) ctx->int_enable = 0;
    const uint32_t tgt = ctx->gpr[(w >> 7) & 0x7F]._u32[0];
    if ((w >> 21) == 0x1A9)                                                  /* bisl */
        ctx->gpr[w & 0x7F] = spu_splat_u32(m->pc + 4u * m->nops + 4u);
    ctx->pc = tgt & SPU_LS_MASK & ~3u;
    g_spu_trampoline_fn = spu_indirect_branch;
    return 1;
}

/* SPU_SMC_MEMO_CHECK=1: every remembered stub run both ways, the decoded run and then the micro-step
 * from the same state, and the registers, the pc, the interrupt enable and the local store at every
 * quadword the stub touches compared; the micro-step's result stays. Counts every 2^16 checks. */
static SPU_THREAD_LOCAL u128 t_smcchk_gpr[128];
static SPU_THREAD_LOCAL uint8_t t_smcchk_ls[SPU_SMC_MEMO_MAX / 4][16], t_smcchk_ls2[SPU_SMC_MEMO_MAX / 4][16];
static SPU_THREAD_LOCAL uint32_t t_smcchk_at[SPU_SMC_MEMO_MAX / 4];
static volatile long long s_smcchk_n, s_smcchk_bad, s_smcchk_bail;
static int spu_smc_memo_check_on(void)
{
    static int on = -1;
    if (on < 0) on = getenv("SPU_SMC_MEMO_CHECK") ? 1 : 0;
    return on;
}
static int spu_smc_memo_run(spu_context* ctx, const spu_smc_memo_ent* m);
static int spu_smc_microstep(spu_context* ctx);
static void spu_smc_memo_check(spu_context* ctx, const spu_smc_memo_ent* m)
{
    const uint32_t pc0 = ctx->pc;
    const int ie0 = ctx->int_enable;
    memcpy(t_smcchk_gpr, ctx->gpr, sizeof t_smcchk_gpr);
    const uint32_t n = m->decoded ? m->nops : 0;
    for (uint32_t i = 0; i < n; i++) {
        t_smcchk_at[i] = m->addr[i];
        memcpy(t_smcchk_ls[i], ctx->ls + t_smcchk_at[i], 16);
    }
    if (!spu_smc_memo_run(ctx, m)) {
        __atomic_add_fetch(&s_smcchk_bail, 1, __ATOMIC_RELAXED);
        spu_smc_microstep(ctx);
        return;
    }
    u128 g[128];
    memcpy(g, ctx->gpr, sizeof g);
    const uint32_t pc1 = ctx->pc;
    const int ie1 = ctx->int_enable;
    for (uint32_t i = 0; i < n; i++) memcpy(t_smcchk_ls2[i], ctx->ls + t_smcchk_at[i], 16);
    /* back to where it started (the stores in reverse, so an address stored twice ends as it was) */
    for (uint32_t i = n; i-- > 0;) memcpy(ctx->ls + t_smcchk_at[i], t_smcchk_ls[i], 16);
    memcpy(ctx->gpr, t_smcchk_gpr, sizeof t_smcchk_gpr);
    ctx->pc = pc0;
    ctx->int_enable = ie0;
    spu_smc_microstep(ctx);
    int bad = memcmp(g, ctx->gpr, sizeof g) != 0 || pc1 != ctx->pc || ie1 != ctx->int_enable;
    for (uint32_t i = 0; i < n && !bad; i++) bad = memcmp(t_smcchk_ls2[i], ctx->ls + t_smcchk_at[i], 16) != 0;
    if (bad && __atomic_add_fetch(&s_smcchk_bad, 1, __ATOMIC_RELAXED) <= 8)
        fprintf(stderr, "[spu-smc] memo check: a stub at 0x%05X (%u words) ran differently\n", m->pc, m->nops + 1);
    const long long c = __atomic_add_fetch(&s_smcchk_n, 1, __ATOMIC_RELAXED);
    if (!(c & 0xFFFF))
        fprintf(stderr, "[spu-smc] memo check: %lld stubs run both ways, %lld different, %lld left to the micro-step\n",
                c, (long long)s_smcchk_bad, (long long)s_smcchk_bail);
}

/* SPU_SMC_STATS=1: the micro-step's work, every 2^18: the remembered stubs run decoded or left to the
 * micro-step, and what the full path ran (not remembered: a stub that is not straight or not the one
 * remembered, or code no lift has), the most run of those with their first words. It found God of
 * War: Ascension's job modules' and pieces' entries no lift had, ~30 million a fight run, which the
 * missed-code recorder now sees too (spu_indirect_branch_full). */
static volatile long long s_smcst_abs, s_smcst_bail, s_smcst_full, s_smcst_full_noted;
static struct { uint32_t pc, w0, w1, len; long long n; } s_smcst_top[64];
static int spu_smc_stats_on(void)
{
    static int on = -1;
    if (on < 0) on = getenv("SPU_SMC_STATS") ? 1 : 0;
    return on;
}
static void spu_smc_stats_print(void)
{
    const long long t = s_smcst_abs + s_smcst_bail + s_smcst_full;
    if (t & ((1ll << 18) - 1)) return;
    fprintf(stderr, "[spu-smc] stats: remembered and run decoded %lld, left to the micro-step %lld; through the full "
            "path %lld (%lld of them noted as straight)\n",
            (long long)s_smcst_abs, (long long)s_smcst_bail, (long long)s_smcst_full, (long long)s_smcst_full_noted);
    for (int r = 0; r < 6; r++) {
        int b = -1;
        for (int i = 0; i < 64; i++) if (s_smcst_top[i].n > 0 && (b < 0 || s_smcst_top[i].n > s_smcst_top[b].n)) b = i;
        if (b < 0) break;
        fprintf(stderr, "[spu-smc]   full path at 0x%05X: %lld, words %08X %08X, straight %u bytes\n", s_smcst_top[b].pc,
                s_smcst_top[b].n, s_smcst_top[b].w0, s_smcst_top[b].w1, s_smcst_top[b].len);
        s_smcst_top[b].n = -s_smcst_top[b].n;
    }
    for (int i = 0; i < 64; i++) if (s_smcst_top[i].n < 0) s_smcst_top[i].n = -s_smcst_top[i].n;
}
static void spu_smc_stats_hit(const spu_smc_memo_ent* m, int ran)
{
    (void)m;
    __atomic_add_fetch(!ran ? &s_smcst_bail : &s_smcst_abs, 1, __ATOMIC_RELAXED);
    spu_smc_stats_print();
}
static uint32_t spu_smc_straight_len(const spu_context* ctx, uint32_t pc);
static void spu_smc_stats_full(const spu_context* ctx, int noted)
{
    __atomic_add_fetch(&s_smcst_full, 1, __ATOMIC_RELAXED);
    if (noted >= 0) __atomic_add_fetch(&s_smcst_full_noted, 1, __ATOMIC_RELAXED);
    const uint32_t pc = ctx->pc & SPU_LS_MASK & ~3u;
    uint32_t w0, w1;
    memcpy(&w0, ctx->ls + pc, 4); memcpy(&w1, ctx->ls + ((pc + 4u) & SPU_LS_MASK), 4);
    w0 = SPU_BSWAP32(w0); w1 = SPU_BSWAP32(w1);
    const int k = (int)(((pc >> 2) ^ w0 * 2654435761u) & 63u);
    if (s_smcst_top[k].n && (s_smcst_top[k].pc != pc || s_smcst_top[k].w0 != w0)) {
        if (--s_smcst_top[k].n > 0) { spu_smc_stats_print(); return; }
    }
    if (s_smcst_top[k].pc != pc || s_smcst_top[k].w0 != w0) s_smcst_top[k].n = 0;
    s_smcst_top[k].pc = pc; s_smcst_top[k].w0 = w0; s_smcst_top[k].w1 = w1;
    s_smcst_top[k].len = spu_smc_straight_len(ctx, pc);
    s_smcst_top[k].n++;
    spu_smc_stats_print();
}

static inline int spu_smc_memo_ent_holds(const spu_smc_memo_ent* m, const spu_context* ctx)
{
    return ctx == m->ctx && ctx->pc == m->pc &&
           ctx->image_id == m->image_id && ctx->policy_mode == m->policy_mode &&
           ctx->resident_ovl == m->resident_ovl && ctx->resident_task == m->resident_task &&
           spu_smc_page_gen(ctx, m->pc) == m->page_gen &&
           __atomic_load_n(&s_registry_count, __ATOMIC_ACQUIRE) == m->rgen &&
           __atomic_load_n(&s_pic_sig_n, __ATOMIC_ACQUIRE) == m->pic_n &&
           !memcmp(ctx->ls + m->pc, m->bytes, m->len);
}

/* At the fast path: the stub remembered for this context and pc, everything still the same. */
static inline const spu_smc_memo_ent* spu_smc_memo_holds(const spu_context* ctx)
{
    if (spu_smc_memo_ent_holds(&t_smc_memo[0], ctx)) return &t_smc_memo[0];
    if (spu_smc_memo_ent_holds(&t_smc_memo[1], ctx)) return &t_smc_memo[1];
    return NULL;
}

/* Resolve both fresh launches and mid-function resumes from TaskInfo.
 * A scheduler call temporarily leaves the task region, but its return PC
 * is usually not an ELF entry. Prefer the policy's selected ELF so tasks
 * sharing an entry address cannot shadow one another. Keep the legacy
 * entry-only mapping for runners that have not registered ELF metadata. */
static inline void spu_ib_resolve_task(spu_context* ctx)
{
    if (ctx->pc < SPU_TASKSET_TASK_LO) {
        ctx->resident_task = 0;
    } else {
        int ti = spu_taskset_resident_image(ctx);
        if (ti && !ctx->resident_task && ctx->host_depth &&
            s_spu_halt_armed && !ctx->policy_mode) {
            /* The policy restored a task's guest registers and branches to
             * its saved PC. Its host frames still belong to the scheduler or
             * an earlier task invocation; none can satisfy this task's return.
             * Resume at depth zero so SPU_RET follows the restored guest link. */
            ctx->resident_task = ti;
            g_spu_trampoline_fn = 0;
            SPU_LONGJMP(s_spu_halt_env, 2);
        }
        if (!ti && !ctx->resident_task) ti = spu_taskset_task_image(ctx->pc);
        if (ti) ctx->resident_task = ti;
    }
}

/* The diagnostics spu_indirect_branch reads from the environment, any of them
 * set: those runs take the full path at every branch. */
static int spu_ib_diag(void)
{
    static int s_diag = -1;
    int d = __atomic_load_n(&s_diag, __ATOMIC_RELAXED);
    if (d < 0) {
        static const char* const names[] = { "SPU_IRQTRACE", "SPURS_PM_TRACE", "SPU_IBCOV", "SPU_POLLTRACE",
                                             "YDKJ_POLTRACE", "SPU_JOBTRACE", "LBP_HLE_JOBDONE", "SPU_JOBEXEC" };
        d = 0;
        for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++)
            if (getenv(names[i])) d = 1;
        __atomic_store_n(&s_diag, d, __ATOMIC_RELAXED);
    }
    return d;
}

/* Every address the full path below treats specially before its lookup is
 * the kernel services 0x9C0/0x9D0, the policy entry 0xA00 or the task syscall
 * 0xA70; the rest above them are plain. The WWS job manager's interrupt
 * handler starts at 0xA2C (LS 0 holds `bra 0xA2C`), ~2 times an EDGE job in
 * God of War: Ascension, and took the full path when the bound was 0xA80. */
#define SPU_IB_PLAIN_LO 0x9E0u
static inline int spu_ib_plain(uint32_t pc)
{
    return pc >= SPU_IB_PLAIN_LO && pc != 0xA00u && pc != SPURS_TASKSET_PM_SYSCALL_LS;
}

/* Everything spu_indirect_branch does but the common branch. A function of its
 * own: in one function with the common branch, its large frame -- eight saved
 * registers, xmm6, a 0x338-byte frame with a stack cookie -- was set up and
 * torn down for every branch, the common one too. */
#if defined(_MSC_VER)
static __declspec(noinline) void spu_indirect_branch_full(spu_context* ctx);
#else
static __attribute__((noinline)) void spu_indirect_branch_full(spu_context* ctx);
#endif

void spu_indirect_branch(spu_context* ctx)
{
    SPU_JS_ADD(SPU_JS_IB, 1);
    /* Real SPU bi/bisl mask the target to the 256 KB local store; the high bits
     * of a computed pointer (e.g. a packed handle like 0x7a028803) are ignored.
     * Without this, any indirect branch through such a value fails the lookup
     * and falls into branch-to-0. All lifted funcs live below SPU_LS_SIZE, so
     * masking is a no-op for already-valid targets. */
    ctx->pc &= SPU_LS_MASK;
    /* SPU_JOB_CAPTURE: a policy module starting a job (spu_jobcap.c). */
    if (SPU_JOBCAP_ARMED())
        spu_jobcap_maybe_begin(ctx);
    /* The common branch -- a target above the special addresses, not an
     * interrupt return, not the resolver-only image, no diagnostic set -- gets
     * what the full path below does for it: the task resolution, the lookup,
     * the stack-reset check and the call. The full path tests two dozen special
     * cases first, most behind statics; 3.7% of a RenderJobs worker's time.
     * A miss goes on to the full path, which repeats the resolution (it changes
     * nothing the second time) and handles it.
     *
     * Inside an interrupt handler only the branch to the saved resume point can
     * be the iret that spu_irq_regs_maybe_restore acts on; every other branch
     * the handler makes is a common one. They all took the full path, and the
     * Wws job manager takes ~4 interrupts a job (its DMA lists stall and
     * notify): ~20 of an EDGE run's 27 full branches. */
    if (__builtin_expect(spu_ib_plain(ctx->pc) &&
                         (!ctx->irq_saved || ctx->pc != (ctx->irq_resume_pc & SPU_LS_MASK)) &&
                         ctx->image_id != SPU_RESOLVER_ONLY_IMAGE_ID && !spu_ib_diag(), 1)) {
        spu_ib_resolve_task(ctx);
        const spu_smc_memo_ent* const memo = spu_smc_memo_holds(ctx);
        if (memo) {                          /* a runtime stub the full path ran (t_smc_memo) */
            if (__builtin_expect(spu_smc_memo_check_on(), 0)) { spu_smc_memo_check(ctx, memo); return; }
            if (!spu_smc_memo_run(ctx, memo)) {
                if (__builtin_expect(spu_smc_stats_on(), 0)) spu_smc_stats_hit(memo, 0);
                spu_smc_microstep(ctx);
            } else if (__builtin_expect(spu_smc_stats_on(), 0)) spu_smc_stats_hit(memo, 1);
            return;
        }
        spu_fn fn = spu_lifted_lookup(ctx, ctx->pc);
        if (fn && (ctx->policy_mode || ctx->pc != SPU_JOB_RETURN_LS)) {
            spu_check_stack_reset(ctx, fn);
#if defined(__clang__)
            __attribute__((musttail)) return fn(ctx);
#else
            fn(ctx);
            return;
#endif
        }
    }
#if defined(__clang__)
    __attribute__((musttail)) return spu_indirect_branch_full(ctx);
#else
    spu_indirect_branch_full(ctx);
#endif
}

/* SPU_IBFULL=<seconds>: the indirect branches that took the full path, by the
 * image owning the target (its resident span's, else the context's), the
 * target and the kind: low (a special address, not spu_ib_plain), iret
 * (the interrupt resume point), miss (no lifted function there). The 16 most
 * taken, every <seconds>, across all SPU threads (approximate counts). */
static void spu_ibfull_note(const spu_context* ctx)
{
    static long secs = -1;
    if (secs < 0) { const char* e = getenv("SPU_IBFULL"); secs = e ? atol(e) : 0; }
    if (!secs) return;
    enum { N = 4096 };
    static struct { uint32_t pc, kind, off; int img; unsigned long n; } tab[N];
    static unsigned long long t0;
    const uint32_t pc = ctx->pc & SPU_LS_MASK;
    int img = ctx->image_id;
    uint32_t off = pc;   /* the target's offset in the owning span (its address with none) */
    for (unsigned slot = 0; slot < SPU_RESIDENT_CODE_SLOTS; ++slot)
        if (ctx->resident_code[slot].image_id && pc >= ctx->resident_code[slot].lsa &&
            pc - ctx->resident_code[slot].lsa < ctx->resident_code[slot].size) {
            img = ctx->resident_code[slot].image_id;
            off = pc - ctx->resident_code[slot].lsa;
            break;
        }
    const uint32_t kind = !spu_ib_plain(pc) ? 0u
                        : (ctx->irq_saved && pc == (ctx->irq_resume_pc & SPU_LS_MASK)) ? 1u : 2u;
    uint32_t h = ((pc >> 2) ^ ((uint32_t)img * 2654435761u)) & (N - 1);
    for (int probe = 0; probe < 16; probe++, h = (h + 1) & (N - 1)) {
        if (tab[h].n && (tab[h].pc != pc || tab[h].img != img || tab[h].kind != kind)) continue;
        tab[h].pc = pc; tab[h].img = img; tab[h].kind = kind; tab[h].off = off; tab[h].n++;
        break;
    }
    const unsigned long long now = ps3_ft_now();
    if (!t0) t0 = now;
    if (now - t0 < (unsigned long long)secs * 1000000000ull) return;
    t0 = now;
    static const char* const kinds[] = { "low", "iret", "miss" };
    unsigned long total = 0;
    for (int i = 0; i < N; i++) total += tab[i].n;
    fprintf(stderr, "[ibfull] %lu full-path branches in %ld s; most taken:\n", total, secs);
    for (int k = 0; k < 16; k++) {
        int best = -1;
        for (int i = 0; i < N; i++) if (tab[i].n && (best < 0 || tab[i].n > tab[best].n)) best = i;
        if (best < 0) break;
        fprintf(stderr, "[ibfull]   img=%d pc=0x%05X (+0x%X in its span) %s %lu\n", tab[best].img,
                tab[best].pc, tab[best].off, kinds[tab[best].kind], tab[best].n);
        tab[best].n = 0;
    }
    memset(tab, 0, sizeof tab);
}

static void spu_indirect_branch_full(spu_context* ctx)
{
    spu_ibfull_note(ctx);
#ifdef PS3_SPU_JOBCAP
    SPU_JS_ADD(SPU_JS_IB_FULL, 1);
    if (!spu_ib_plain(ctx->pc)) SPU_JS_ADD(SPU_JS_IB_LOW, 1);
    else if (ctx->irq_saved && ctx->pc == (ctx->irq_resume_pc & SPU_LS_MASK)) SPU_JS_ADD(SPU_JS_IB_IRET, 1);
#endif
    /* Interrupt-return register restore (see spu_drain.c spu_irq_regs_save):
     * the WWS handler's save/restore shim lives at unlifted top-of-LS, so we
     * enforce the preserve-all-registers hardware contract here -- the first
     * interrupts-enabled dispatch at the saved srr0 is the irete. */
    { extern int spu_irq_regs_maybe_restore(spu_context*);
      if (spu_irq_regs_maybe_restore(ctx)) {
          static int s_it = -1; if (s_it < 0) s_it = getenv("SPU_IRQTRACE") ? 1 : 0;
          static int _r = 0;
          if (s_it && PS3_LOG_FIRST(_r, 200))
              fprintf(stderr, "[irq] IRET restore at srr0=0x%05X\n", ctx->pc & SPU_LS_MASK);
      } }
    /* SPURS kernel services (policy-module runs only): the HLE kernel plants
     * these two reserved addresses as exitToKernelAddr / selectWorkloadAddr in
     * the SpursKernelContext (spurs_policy.c). */
    if (ctx->policy_mode) {
        extern uint64_t (*g_spurs_kernel_poll)(uint32_t, uint32_t, uint32_t);
        extern SPU_THREAD_LOCAL volatile unsigned g_spurs_pm_polls, g_spurs_pm_exited;
        if (ctx->pc == SPURS_PM_EXIT_TO_KERNEL_LS) {
            /* Module exit: the workload returned to the kernel (drained/yield).
             * Print gated: fires once per policy run = thousands/sec. */
            g_spurs_pm_exited = 1;
            { static SPU_THREAD_LOCAL int s_t = -1; if (s_t < 0) s_t = getenv("SPURS_PM_TRACE") ? 1 : 0;
              if (s_t) { static SPU_THREAD_LOCAL unsigned long _n = 0; unsigned long n = ++_n;
                if (n <= 64 || (n & 0xFFF) == 0)
                    fprintf(stderr, "[spurs-pm] exit-to-kernel#%lu (r3=0x%08X polls=%u)\n",
                            n, ctx->gpr[3]._u32[0], g_spurs_pm_polls); } }
            ctx->status = SPU_STATUS_STOPPED_BY_STOP;
            spu_halt(ctx);
            return;
        }
        if (ctx->pc == SPURS_PM_SELECT_WORKLOAD_LS) {
            SPU_JS_ADD(SPU_JS_KPOLL, 1);
            /* cellSpursModulePoll: the kernel's choice for this SPU now, in the
             * preferred doubleword (workload << 32 | status); the module goes
             * on when the workload is its own (wklCurrentId, LS 0x1DC). The
             * SPURS kernel (libs/spurs) answers through g_spurs_kernel_poll;
             * without it, workload 0, the old answer. */
            unsigned n = ++g_spurs_pm_polls;
            /* The count restarts with every policy-module run, and a job
             * manager runs dozens of times a second, so these lines follow the
             * RUN/END trace: SPURS_PM_TRACE=1 (#521) -- and even with the
             * trace asked for they are bounded by process, not by run (#431),
             * which is what the exit-to-kernel line above already does. */
            { static SPU_THREAD_LOCAL int s_t = -1;
              if (s_t < 0) s_t = getenv("SPURS_PM_TRACE") ? 1 : 0;
              /* Racy across workers; it only bounds a log. */
              static volatile unsigned s_poll_logs;
              if (s_t && (n <= 4 || (n % 4096) == 0) && s_poll_logs++ < 64)
                  fprintf(stderr, "[spurs-pm] poll #%u (r3=0x%08X) -> continue\n",
                          n, ctx->gpr[3]._u32[0]); }
            { const uint8_t* k = ctx->ls;
              const uint32_t sp = ((uint32_t)k[0x1C4] << 24) | ((uint32_t)k[0x1C5] << 16) | ((uint32_t)k[0x1C6] << 8) | k[0x1C7];
              const uint32_t sn = ((uint32_t)k[0x1C8] << 24) | ((uint32_t)k[0x1C9] << 16) | ((uint32_t)k[0x1CA] << 8) | k[0x1CB];
              const uint32_t cur = ((uint32_t)k[0x1DC] << 24) | ((uint32_t)k[0x1DD] << 16) | ((uint32_t)k[0x1DE] << 8) | k[0x1DF];
              uint64_t r = (sp && g_spurs_kernel_poll) ? g_spurs_kernel_poll(sp, sn, cur) : 0;
              /* The kernel's selection copies the instance's first line into the
               * context's tempArea (LS 0x100) on every call, not only at module
               * entry, and jobs that ran since may have overwritten it. A job
               * capture records the answer and the line; a replay, which has no
               * kernel, is served both from the record. */
              if (sp) {
                  if (SPU_JOBCAP_ANY())
                      r = spu_jobcap_kernel_poll(ctx, sp, r);   /* SPU_JOB_CAPTURE / SPU_JOB_REPLAY */
                  else
                      memcpy(ctx->ls + 0x100, vm_base + sp, 0x80);
              }
              ctx->gpr[3] = spu_make_preferred_u32((uint32_t)(r >> 32));
              ctx->gpr[3]._u32[1] = (uint32_t)r; }
            ctx->pc = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
            return;
        }
    }
    /* Synthetic HLE tasks have no resident taskset policy at 0xA70. Real
     * tasksets use the SAME syscall address, so the API table alone is not
     * evidence that this is an HLE context. LLE tasks must enter Sony's policy
     * to yield/select workloads instead of parking an entire SPU host thread.
     * Image 22 is the legacy standalone HLE CRI task runner. */
    if (ctx->pc == SPURS_TASKSET_PM_SYSCALL_LS) {
        uint32_t sc = ((uint32_t)ctx->ls[0x27C4] << 24) | ((uint32_t)ctx->ls[0x27C5] << 16)
                    | ((uint32_t)ctx->ls[0x27C6] << 8)  | ctx->ls[0x27C7];
        /* A task dispatched standalone (no policy module in this local store)
         * runs on the SpursTasksetContext spu_workload.c plants, whose
         * syscallAddr is this address; nothing is lifted at 0xA70 for it, so
         * the only alternative to the HLE is the synthesised-stop exit below
         * -- which is how LBP's audio tasks (images 6/7) ended on their first
         * syscall and left the loading thread waiting on their event flag. */
        int lifted = spu_lookup(SPURS_TASKSET_PM_SYSCALL_LS, ctx->image_id) ||
            (ctx->resident_task && spu_lookup(SPURS_TASKSET_PM_SYSCALL_LS, ctx->resident_task)) ||
            (ctx->resident_ovl  && spu_lookup(SPURS_TASKSET_PM_SYSCALL_LS, ctx->resident_ovl));
        int standalone = !ctx->policy_mode && sc == SPURS_TASKSET_PM_SYSCALL_LS && !lifted;
        if (ctx->image_id == 22 || standalone ||
            (ctx->policy_mode && sc == SPURS_TASKSET_PM_SYSCALL_LS)) {
            spu_spurs_taskset_syscall(ctx);
            ctx->pc = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
            return;
        }
    }
    /* YDKJ_CRI_R4: the taskset policy entry (LS 0xA00, image 23) writes r4 into
     * SpursTasksetContext.taskset @LS 0x27B8 (per RPCS3 cellSpursSpu.cpp). Our
     * kernel->policy handoff doesn't convey the taskset EA, so the policy DMAs
     * the taskset from garbage -> waiting!=0 -> wrong resume path -> savedContextLr=0.
     * Inject r4 = taskset EA (0x0F000000) at the policy entry dispatch (this is the
     * exact point before the entry reads r4, after the kernel's arg setup). */
    if (ctx->image_id == SPU_RESOLVER_ONLY_IMAGE_ID && !getenv("YDKJ_NO_CRI_R4")) {
        static int s_r4 = -1; if (s_r4 < 0) s_r4 = getenv("YDKJ_CRI_CHAIN") ? 1 : 0;
        if (s_r4) {
            /* Force ctxt->taskset @LS 0x27B8 = the REAL game taskset EA on every
             * image-23 branch, so the policy's atomic reads + context-EA computation
             * use the actual taskset (the r4 handoff sets it to garbage 0x0000FFFF via
             * a path we can't intercept). Was hardcoded 0x0F000000, which mismatched
             * the game's real taskset (0x45F1B000) -> policy DMA'd garbage. */
            extern uint32_t g_ydkj_real_taskset_ea;
            uint32_t ts = g_ydkj_real_taskset_ea ? g_ydkj_real_taskset_ea : 0x0F000000u;
            ctx->ls[0x27B8]=0x00; ctx->ls[0x27B9]=0x00; ctx->ls[0x27BA]=0x00; ctx->ls[0x27BB]=0x00;
            ctx->ls[0x27BC]=(uint8_t)(ts>>24); ctx->ls[0x27BD]=(uint8_t)(ts>>16); ctx->ls[0x27BE]=(uint8_t)(ts>>8); ctx->ls[0x27BF]=(uint8_t)ts;
            if (ctx->pc == 0xA00u) { static int _n=0; if (PS3_LOG_FIRST(_n, 4))
                fprintf(stderr, "[cri-r4] policy entry pc=0xA00: forced ctxt->taskset LS[0x27B8]=0x0F000000\n"); }
        }
    }
    /* SPU_IBCOV: image-3 (Bink SPU) PC-page coverage. Track which 0x1000-byte LS
     * pages the task's indirect branches land in; dump the set periodically. If
     * coverage stays in the kernel/wait region (~0x13xxx) the decode routine never
     * runs; if it spans a wide high range, decode executes but doesn't output. */
    { static int s_cov = -1; if (s_cov < 0) s_cov = getenv("SPU_IBCOV") ? 1 : 0;
      if (s_cov && ctx->image_id == 3) {
        static uint8_t pages[64] = {0};   /* 64 pages * 0x1000 = 256KB LS */
        static uint64_t hits = 0;
        uint32_t pg = (ctx->pc & 0x3FFFF) >> 12;
        int newp = 0;
        if (pg < 64 && !pages[pg]) { pages[pg] = 1; newp = 1; }
        ++hits;
        if (newp || (hits % 200000) == 0) {
            char line[400]; int p = snprintf(line, sizeof line, "[ibcov3] hits=%llu tgt=0x%05X pages:", (unsigned long long)hits, ctx->pc & 0x3FFFF);
            for (int i = 0; i < 64; i++) if (pages[i]) p += snprintf(line+p, sizeof(line)-p, " 0x%X", i<<12);
            fprintf(stderr, "%s\n", line); }
      } }
    { static int s_t = -1; if (s_t < 0) s_t = getenv("SPU_POLLTRACE") ? 1 : 0;
      if (s_t) { static uint64_t s_n = 0; static uint32_t s_last = 0; static uint64_t s_run = 0;
        if (ctx->pc == s_last) s_run++; else { s_last = ctx->pc; s_run = 1; }
        if ((++s_n % 2000000) == 0)
          fprintf(stderr, "[ibranch] %llu indirect branches; current target=0x%05X run=%llu\n",
                  (unsigned long long)s_n, ctx->pc, (unsigned long long)s_run); } }
    /* Policy-entry trace: the SPURS policy at LS 0xA00 branches on
     * r8 = word at LS[r6] (must be 32 for the path that sets the dispatch ptr
     * LS[0x780]). Log r3..r6 + the word the kernel handed it, to see why the
     * wrong branch is taken. Env YDKJ_POLTRACE. */
    if (ctx->pc == 0xA00u) {
        static int64_t pt=-2; if (pt==-2){ const char* e=getenv("YDKJ_POLTRACE"); pt=e?1:0; }
        if (pt) { static int _p=0; if (PS3_LOG_FIRST(_p, 8)) {
            /* re-lifted policy entry uses r80 (kernel-set context base): r44=LS[r80+0xC0] */
            uint32_t r80=ctx->gpr[80]._u32[0] & SPU_LS_MASK;
            const uint8_t* q = ctx->ls + ((r80+0xC0)&SPU_LS_MASK);
            uint32_t ctxw = ((uint32_t)q[0]<<24)|((uint32_t)q[1]<<16)|((uint32_t)q[2]<<8)|q[3];
            fprintf(stderr, "[POLTRACE] policy@0xA00 r3=%08X r4=%08X r80=%08X  LS[r80+0xC0]=%08X\n",
                ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0], r80, ctxw);
            fflush(stderr);
        } }
    }
    spu_ib_resolve_task(ctx);
    /* Use the same ownership order as the interpreter's rejoin probe. */
    spu_fn fn = spu_lifted_lookup(ctx, ctx->pc);
    /* The job returned through the link register we planted: it is finished.
     * Its outermost frame ends in `bi $r0`, and r0 was 0 -- so without this the
     * return landed on LS 0, which is the job's OWN entry, and it ran a second
     * lap with dead registers: re-reading its parameters through a now-zero
     * context pointer and spinning on a DMA to what were really its own
     * opcodes. The work is already done by the time it returns. */
    if (!ctx->policy_mode && ctx->pc == SPU_JOB_RETURN_LS) {
        static int _n = 0;
        if (PS3_LOG_FIRST(_n, 4))
            fprintf(stderr, "[spurs-job] img=%d returned to the job manager \n",
                    ctx->image_id);
        spu_halt(ctx);
        return;
    }
    /* Branch into high LS with no lifted code there.
     *
     * This was added believing the jobs called a resident SPURS job-manager
     * kernel at 0x16100 / 0x18160 / 0x1A100. That was WRONG. Those "absolute
     * branches" were the disassembler decoding ASCII as instructions: the
     * bytes behind one of them are 30 2C 20 43, i.e. "0, C" from the string
     * "ch0, F:0:400, 100, Channel 0 level, %". Every job embeds the same
     * parameter-description text, which is why the same phantom target
     * appeared in 9 of 12 unrelated images and looked like a shared ABI.
     *
     * The guard is kept because branching into unlifted high local store is
     * still an error worth stopping at rather than executing whatever is
     * there -- but it is a backstop, not a kernel interface. */
    /* SPU exit: the CRT does not branch to a `stop` in the image -- it BUILDS one
     * in memory and jumps to it. ps1_netemu's GPU core ends with
     *
     *     ori $r80,$r3,0 / andi $r80,$r80,255 / iohl $r80,0x2000
     *     stqd $r80,0x10($r1) / sync / ai $r3,$r1,16 / bi $r3
     *
     * i.e. `stop (0x2000 | status)` assembled onto the stack and executed there.
     * That target is a stack address with no lifted code, so the unlifted-branch
     * guard below called a clean exit "branched into unlifted LS 0x3FFB0 -- ending
     * the job" and reported stop_code 0, which reads as a runaway and sent a long
     * chase after phantom memory corruption. Decode the target word instead: a
     * `stop` is opcode 0 in the top 11 bits, so this is unambiguous. */
    if (!fn) {
        uint32_t p0 = ctx->pc & SPU_LS_MASK;
        if (p0 + 3 < SPU_LS_SIZE) {
            uint32_t w = ((uint32_t)ctx->ls[p0] << 24) | ((uint32_t)ctx->ls[p0+1] << 16) |
                         ((uint32_t)ctx->ls[p0+2] << 8) | ctx->ls[p0+3];
            if ((w >> 21) == 0u) {                 /* stop / stopd */
                ctx->stop_code = w & 0x3FFFu;
                static int _n = 0;
                if (PS3_LOG_FIRST(_n, 8))
                    fprintf(stderr, "[spu] img=%d exit: synthesised stop 0x%04X at LS 0x%05X\n",
                            ctx->image_id, ctx->stop_code, p0);
                spu_halt(ctx);
                return;
            }
        }
    }

    if (!fn && !ctx->policy_mode && ctx->pc >= SPU_JM2_KERNEL_BASE) {
        static uint32_t seen[16]; static int n_seen = 0;
        int known = 0;
        for (int i = 0; i < n_seen; i++) if (seen[i] == ctx->pc) { known = 1; break; }
        if (!known && n_seen < 16) {
            seen[n_seen++] = ctx->pc;
            fprintf(stderr, "[spu] img=%d branched into unlifted LS 0x%05X "
                    "(lr=0x%05X) -- ending the job\n",
                    ctx->image_id, ctx->pc, ctx->gpr[0]._u32[0] & SPU_LS_MASK);
            { fprintf(stderr, "      last dispatched PCs (oldest first):");
              for (unsigned q = 0; q < 8; q++) {
                  unsigned idx = (g_spu_pch_n + q) & 7u;
                  if (g_spu_pch_n > q || g_spu_pch[idx]) fprintf(stderr, " 0x%05X", g_spu_pch[idx]);
              }
              fprintf(stderr, "%c", 10); }
            /* Is there real code at the target, or is the pc garbage? Eight
             * words at the target and at the return address separate "the lift
             * missed a function" from "this branch should never have happened". */
            { uint32_t a[2]; a[0] = ctx->pc & SPU_LS_MASK;
              a[1] = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
              for (int k = 0; k < 2; k++) {
                  fprintf(stderr, "      LS[0x%05X]:", a[k]);
                  for (uint32_t o = 0; o < 32 && a[k] + o + 3 < SPU_LS_SIZE; o += 4)
                      fprintf(stderr, " %02X%02X%02X%02X",
                              ctx->ls[a[k]+o], ctx->ls[a[k]+o+1],
                              ctx->ls[a[k]+o+2], ctx->ls[a[k]+o+3]);
                  fprintf(stderr, "\n");
              } }
            fflush(stderr);
        }
        /* SPU_INTERP_UNLIFTED=1: if real code is present at the target, run it
         * through the interpreter instead of ending the job. No lift can exist
         * for a module the title loads at runtime -- You Don't Know Jack's FMOD
         * mixer relocates a DSP plugin into local store and calls it -- and the
         * interpreter rejoins the compiled path as soon as it reaches a lifted
         * address, which is what the plugin's return does. Opt-in so titles
         * that reach here on a genuinely bad pc keep the loud stop. */
        { uint32_t p = ctx->pc & SPU_LS_MASK;
          uint32_t w0 = ((uint32_t)ctx->ls[p] << 24) | ((uint32_t)ctx->ls[p+1] << 16) |
                        ((uint32_t)ctx->ls[p+2] << 8) | ctx->ls[p+3];
          static int s_iu = -1;
          if (s_iu < 0) { const char* e = getenv("SPU_INTERP_UNLIFTED"); s_iu = e ? 1 : 0; }
          if (s_iu && w0) {
              static int _n = 0;
              if (PS3_LOG_FIRST(_n, 8))
                  fprintf(stderr, "[spu] img=%d interpreting unlifted LS 0x%05X "
                          "(runtime-loaded code)\n", ctx->image_id, p);
              spu_interp_run(ctx, p);
              return;
          } }
        spu_halt(ctx);
        return;
    }
    /* WWS job-code overlay match: the PM (image 2) streams a job module into the
     * code buffer (base = LS[0x1320]) and branches to base+entryOffset. Its 16-byte
     * ila header identifies which of the 89 lifted job modules it is; match it and
     * mark that overlay resident so the module's lifted functions dispatch. The
     * module arrives via a DMA LIST, so the single-GET note_get hook never fired. */
    if (!fn && ctx->image_id == 2 && ctx->pc >= 0x4000 && ctx->pc < 0x3E000) {
        uint32_t codeBase = ((uint32_t)ctx->ls[0x1320] << 24) | ((uint32_t)ctx->ls[0x1321] << 16) |
                            ((uint32_t)ctx->ls[0x1322] << 8) | ctx->ls[0x1323];
        if (codeBase + 16 <= SPU_LS_SIZE) {
            extern int spu_overlay_match_sig(const uint8_t hdr[16]);
            int img = spu_overlay_match_sig(&ctx->ls[codeBase]);
            if (img) {
                if (ctx->resident_ovl != img) {
                    ctx->resident_ovl = img;
                    static int _n = 0; if (PS3_LOG_FIRST(_n, 32))
                        fprintf(stderr, "[spu-ovl] WWS job module resident: codeBase=0x%05X "
                                "pc=0x%05X -> overlay image %d\n", codeBase, ctx->pc & SPU_LS_MASK, img);
                }
                fn = spu_lookup(ctx->pc, img);
            }
        }
    }
    /* WWS job-code fallback: the jobmanager PM (image 2) stages each job's
     * code into an LS buffer and branches into it. The staged blobs are
     * lifted as their own images at their LS residence addresses (image 1 =
     * job_wws_7BD900 at the 0x14400-region buffer); the PM's own table can
     * never contain them. On a policy-module miss inside the job-buffer
     * range, retry against the job image before falling to the interpreter. */
    /* WWS job-code fallback -- but ONLY when real code is staged at the target.
     * A PM job whose code buffer is empty (the {0xA400,0} null-code placeholder)
     * must NOT resolve to image-1's unrelated function that happens to share the
     * file offset: that ran garbage, the job did no work, and its ring slot
     * never advanced -> the loader's job ring deadlocked. An empty buffer falls
     * through to the null-job handling below. */
    if (!fn && ctx->image_id == 2 && ctx->policy_mode &&
        ctx->pc >= 0x4000 && ctx->pc < 0x3E000) {
        uint32_t w0 = ((uint32_t)ctx->ls[ctx->pc] << 24) | ((uint32_t)ctx->ls[ctx->pc+1] << 16) |
                      ((uint32_t)ctx->ls[ctx->pc+2] << 8) | ctx->ls[ctx->pc+3];
        if (w0 != 0)
            fn = spu_lookup(ctx->pc, 1);
    }
    /* Null-code PM job (empty buffer): return control to the dispatcher's own
     * host-call bracket so its post-job continuation runs the completion
     * bookkeeping -- exactly as a real job that did nothing and returned.
     * (Falling to the SMC microstep would log a spurious BRANCH-TO-0 on the
     * 0x00000000 word; this is the same outcome, quiet.) */
    if (!fn && ctx->image_id == 2 && ctx->policy_mode &&
        ctx->pc >= 0x4000 && ctx->pc < 0x3E000 &&
        ((uint32_t)ctx->ls[ctx->pc] | ctx->ls[ctx->pc+1] |
         ctx->ls[ctx->pc+2] | ctx->ls[ctx->pc+3]) == 0) {
        static int _n = 0;
        if (PS3_LOG_FIRST(_n, 8)) {
            /* Ground-truth dump of the WWS code-buffer resolution at dispatch
             * (wwsjob-rosetta offsets). jobEntry = lsaJobCodeBuffer + [buf+0x10];
             * lsaJobCodeBuffer = Gbt_bufferPageNum<<10 from the RunJob command.
             * If the code buffer really is 0x4000 but empty -> the code LOAD is
             * the bug; if lsaJobCodeBuffer should be 0x14400 -> the RunJob
             * buffer-set resolution is. Dump both + the bufferSetArray rows. */
            uint32_t lsaCode = (uint32_t)ctx->ls[0x1330]<<24 | ctx->ls[0x1331]<<16 |
                               ctx->ls[0x1332]<<8 | ctx->ls[0x1333];
            uint32_t runJob  = (uint32_t)ctx->ls[0x12E0]<<24 | ctx->ls[0x12E1]<<16 |
                               ctx->ls[0x12E2]<<8 | ctx->ls[0x12E3];
            const uint8_t* bs = ctx->ls + 0xDF0;   /* g_WwsJob_bufferSetArray */
            fprintf(stderr, "[pm-jobres] pc=0x%05X lsaJobCodeBuffer(0x1330)=0x%08X "
                    "runJobNum(0x12E0)=0x%08X code@14400:%02X%02X%02X%02X\n"
                    "           bufferSetArray[0xDF0]: %02X%02X%02X%02X %02X%02X%02X%02X "
                    "%02X%02X%02X%02X %02X%02X%02X%02X\n",
                    ctx->pc & SPU_LS_MASK, lsaCode, runJob,
                    ctx->ls[0x14400],ctx->ls[0x14401],ctx->ls[0x14402],ctx->ls[0x14403],
                    bs[0],bs[1],bs[2],bs[3], bs[4],bs[5],bs[6],bs[7],
                    bs[8],bs[9],bs[10],bs[11], bs[12],bs[13],bs[14],bs[15]);
        }
        return;   /* enclosing SPU_DRAIN bracket resumes the dispatcher */
    }
    /* JOB-BODY EXECUTION probe: the WWS job manager enters a staged job via
     * `bie pJobCode` (changeloadtorunjob.spu), an INDIRECT branch to
     * lsaJobCodeBuffer + entryOffset. A successful dispatch with the pc inside
     * the job code buffer and a jobmod overlay resident (image ids 200+) is the
     * proof the lifted job module actually runs. Env SPU_JOBEXEC=1. */
    /* SPU_JOBTRACE=1: log EVERY dispatcher entry while a job module (overlay
     * id >= 200) is resident -- the job's cross-function control-flow trail.
     * The pm-flow drain hook can't see a job that performs no channel ops
     * (LBP's frozen job runs as a complete no-op: entry, no DMAs, return);
     * this names its early-out path instead. */
    { static int s_jt = -1;
      if (s_jt < 0) { const char* e = getenv("SPU_JOBTRACE"); s_jt = e ? 1 : 0; }
      if (s_jt && ctx->resident_ovl >= 200) { static int _n = 0;
        uint32_t p = ctx->pc & SPU_LS_MASK;
        /* Full trail, but only start logging once the job body proper begins
         * (pc in the job code buffer >= 0x4000) so the cap isn't spent on the
         * PM code the job calls back into -- and keep logging thereafter. */
        static int _armed = 0;
        if (p >= 0x4000) _armed = 1;
        if (_armed && PS3_LOG_FIRST(_n, 1500)) {
            fprintf(stderr, "[jobtrace] pc=0x%05X lr=0x%05X%s",
                    p, ctx->gpr[0]._u32[0] & SPU_LS_MASK,
                    fn ? "" : " (no lift)");
            /* JobApi entries: args r3-r5. Post-job return 0x3308: result r3 +
             * the job's saved GetBufferTag result r80. */
            if (p == 0x2F30 || p == 0x1700 || p == 0x1770 || p == 0x17C8)
                fprintf(stderr, " args r3=%08X.%08X r4=%08X r5=%08X",
                        ctx->gpr[3]._u32[0], ctx->gpr[3]._u32[1],
                        ctx->gpr[4]._u32[0], ctx->gpr[5]._u32[0]);
            if (p == 0x3308 || p == 0x3258)
                fprintf(stderr, " r3=%08X.%08X.%08X.%08X r80=%08X.%08X",
                        ctx->gpr[3]._u32[0], ctx->gpr[3]._u32[1],
                        ctx->gpr[3]._u32[2], ctx->gpr[3]._u32[3],
                        ctx->gpr[80]._u32[0], ctx->gpr[80]._u32[1]);
            /* Mid-GetBufferTag: r8 = the set/buf id bytes computed at 0x2F30
             * entry; if wrong here, something clobbered it ACROSS the
             * GetLogicalBuffer call (interrupt delivery?). */
            if (p == 0x2F6C)
                fprintf(stderr, " r8=%08X r10=%08X r13=%08X r15=%08X int=%d",
                        ctx->gpr[8]._u32[0], ctx->gpr[10]._u32[0],
                        ctx->gpr[13]._u32[0], ctx->gpr[15]._u32[0],
                        ctx->int_enable);
            if (p == 0x3030)   /* final BufferTag in r7 (result) */
                fprintf(stderr, " BufferTag r7=%08X.%08X",
                        ctx->gpr[7]._u32[0], ctx->gpr[7]._u32[1]);
            fprintf(stderr, "\n");
        }
      } }
    /* LBP_HLE_JOBDONE=1: HLE the WWS job COMPLETION. Our lifted SPURS PM never
     * reaches the store/DecrementDependency phase (the multi-SPU barrier never
     * converges), so a job's completion word -- passed by the PPU as param[4],
     * an EA in the 0x470Axxxx pool, embedded in the job's command list at LS
     * ~0xC00 -- is never written, and the PPU JobManagerWorker (guest-fn
     * 0x521BD4) spins on it forever (loading freeze). When a job body actually
     * dispatches (overlay >=200, entry 0x4A40), scan its staged command list
     * for the completion EA and write it nonzero, unblocking the worker. This
     * fakes ONLY the done-signal (not the job's data DMA), so it tests how far
     * the boot gets once loading stops deadlocking. */
    if (ctx->pc == 0x4A40 && ctx->resident_ovl >= 200) {
        static int s_hd = -1;
        if (s_hd < 0) { const char* e = getenv("LBP_HLE_JOBDONE"); s_hd = e ? 1 : 0; }
        if (s_hd) {
            extern uint8_t* vm_base;
            int wrote = 0;
            for (uint32_t o = 0xC00; o + 4 <= 0xE80 && wrote < 4; o += 4) {
                uint32_t w = (ctx->ls[o]<<24)|(ctx->ls[o+1]<<16)|(ctx->ls[o+2]<<8)|ctx->ls[o+3];
                if ((w & 0xFFFF0000u) == 0x470A0000u && vm_base) {
                    /* write nonzero to the completion word in main RAM (BE) */
                    if (vm_base[w]==0 && vm_base[w+1]==0 && vm_base[w+2]==0 && vm_base[w+3]==0) {
                        vm_base[w+3] = 1;
                        static int _n = 0; if (PS3_LOG_FIRST(_n, 24))
                            fprintf(stderr, "[hle-jobdone] wrote completion 0x%08X=1 (job overlay %d)\n",
                                    w, ctx->resident_ovl);
                        wrote++;
                    }
                }
            }
        }
    }
    if (fn && ctx->pc >= 0x4000 && ctx->resident_ovl >= 200) {
        static int s_je = -1;
        if (s_je < 0) { const char* e = getenv("SPU_JOBEXEC"); s_je = e ? 1 : 0; }
        if (s_je) { static int _n = 0; if (PS3_LOG_FIRST(_n, 24))
            fprintf(stderr, "[jobexec] DISPATCH job code pc=0x%05X overlay=%d "
                    "runJobNum=0x%02X%02X%02X%02X\n",
                    ctx->pc & SPU_LS_MASK, ctx->resident_ovl,
                    ctx->ls[0x12E0], ctx->ls[0x12E1], ctx->ls[0x12E2], ctx->ls[0x12E3]);
          /* SPU_JOBEXEC_DUMP=<path>: write the full 256KB LS the first time a job
           * entry (pc==codeBuffer+entryOffset) dispatches, to diff vs the RPCS3
           * oracle SPU4 dump (why our job bails where the oracle's runs). */
          static int s_dumped = 0;
          if (!s_dumped && ctx->pc == 0x4A40) {
              const char* dp = getenv("SPU_JOBEXEC_DUMP");
              if (dp) { FILE* f = fopen(dp, "wb");
                  if (f) { fwrite(ctx->ls, 1, SPU_LS_SIZE, f); fclose(f);
                      fprintf(stderr, "[jobexec] dumped LS at job entry -> %s\n", dp); }
                  s_dumped = 1; } } }
    }
    if (fn) {
        spu_check_stack_reset(ctx, fn);
        /* MUSTTAIL: a guest loop that iterates through an indirect branch (the
         * Bink decoder's per-command dispatch does) must not grow the host
         * stack -- a plain call here leaked a resolver+callee frame per
         * iteration and blew the thread stack ~4k iterations into the first
         * really-decoding movie frame (silent 0x80000001 death). */
#if defined(__clang__)
        __attribute__((musttail)) return fn(ctx);
#else
        fn(ctx);
        return;
#endif
    }
    /* wwsjob JOB-CODE entry probe: the PM stages each job's code into a
     * buffer above its static image (0x3700..) and branches into it. No lift
     * exists at those pcs (the code arrives at runtime), so the branch lands
     * here. Log the entry + leading bytes -- the bytes identify WHICH job
     * blob was staged (match against lifted job images for dispatch). */
    /* Staged-job "return to kernel": a jm2-protocol job binary ends by
     * jumping to LS 0 (the jm2 kernel's home on real hardware). Inside the
     * wwsjob PM's LS, address 0 holds the interrupt VECTOR instead -- letting
     * the jump proceed runs the interrupt handler as the job's continuation
     * and wedges the pipeline (lanes freeze mid-queue). The PM called the job
     * with a return link in r0 (0x31C8 sets 0x3258); route the kernel-return
     * there: the PM resumes its post-job flow, which is exactly what the jm2
     * kernel hand-back does on hardware. */
    if (ctx->image_id == 2 && ctx->policy_mode && ctx->pc == 0 &&
        (ctx->gpr[0]._u32[0] & SPU_LS_MASK) >= 0xA00 &&
        (ctx->gpr[0]._u32[0] & SPU_LS_MASK) < 0x3700) {
        static int _n = 0;
        if (PS3_LOG_FIRST(_n, 8))
            fprintf(stderr, "[wws-jobret] staged job returned to kernel (LS 0); "
                    "resuming PM at link 0x%05X\n", ctx->gpr[0]._u32[0] & SPU_LS_MASK);
        ctx->pc = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
        spu_indirect_branch(ctx);      /* re-dispatch at the rewritten pc */
        return;
    }

    /* A SPURS *job* that branches back to LS 0 has RETURNED TO THE JOB MANAGER.
     * That is how a jm2 job signals completion: its crt tail-jumps to the
     * resident manager, which on hardware loads the next job and sets up r3/r4
     * afresh. We load the job at LS 0 and have no manager, so the jump lands on
     * the job's OWN entry and it runs a second lap -- with dead registers.
     *
     * Tokyo Jungle showed exactly that: lap one is correct at every step and
     * does the real work, then the crt jumps to 0 and lap two re-reads its
     * parameters through a now-zero context pointer (hence the reads of LS 0x20
     * and the DMA addresses that were really its own opcodes) and spins forever.
     * The work was already finished before the jump; the second lap is noise.
     *
     * The initial entry is called directly, not through here, so any arrival at
     * LS 0 in this path is a re-entry. Treat it as job end. */
    if (!ctx->policy_mode && ctx->pc == 0 && ctx->image_id > 0) {
        static int _n = 0;
        if (PS3_LOG_FIRST(_n, 8))
            fprintf(stderr, "[spurs-job] img=%d returned to the job manager "
                    "(branch to LS 0) -- job complete\n", ctx->image_id);
        spu_halt(ctx);
        return;
    }
    if (ctx->image_id == 2 &&
        ((ctx->pc >= 0x3700 && ctx->pc < 0x3FE80) ||
         (ctx->pc < 0xA00 && ctx->pc != SPURS_PM_EXIT_TO_KERNEL_LS &&
          ctx->pc != SPURS_PM_SELECT_WORKLOAD_LS))) {
        static int _n = 0;
        if (_n < 12) {
            _n++;
            const uint8_t* p = ctx->ls + (ctx->pc & SPU_LS_MASK);
            fprintf(stderr, "[wws-jobentry] pc=0x%05X lr=0x%05X bytes:"
                    " %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X\n",
                    ctx->pc & SPU_LS_MASK, ctx->gpr[0]._u32[0] & SPU_LS_MASK,
                    p[0],p[1],p[2],p[3], p[4],p[5],p[6],p[7],
                    p[8],p[9],p[10],p[11], p[12],p[13],p[14],p[15]);
            /* Companion state: the OTHER load target (the real 0x100-byte
             * loads land at 0x14400 -- possibly the actual job code, with the
             * entry computed from the wrong slot's base) + the job records
             * the entry math reads (0x1320 base block, 0x1440 batch record). */
            { const uint8_t* q = ctx->ls + 0x14400;
              const uint8_t* r1 = ctx->ls + 0x1320;
              const uint8_t* r2 = ctx->ls + 0x1440;
              fprintf(stderr, "[wws-jobentry]   LS14400: %02X%02X%02X%02X %02X%02X%02X%02X"
                      "  LS1320: %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X"
                      "  LS1440: %02X%02X%02X%02X %02X%02X%02X%02X\n",
                      q[0],q[1],q[2],q[3], q[4],q[5],q[6],q[7],
                      r1[0],r1[1],r1[2],r1[3], r1[4],r1[5],r1[6],r1[7],
                      r1[8],r1[9],r1[10],r1[11], r1[12],r1[13],r1[14],r1[15],
                      r2[0],r2[1],r2[2],r2[3], r2[4],r2[5],r2[6],r2[7]); }
            fflush(stderr);
        }
    }
    /* No lifted function at this PC: it may be RUNTIME-GENERATED code (the
     * WWS jobmanager writes a save/restore stub above its static
     * image and calls it). Interpret the live LS bytes; on success the next
     * branch re-enters lifted code via the trampoline. */
    const int memo = spu_smc_memo_note(ctx, ctx->pc);
    if (__builtin_expect(spu_smc_stats_on(), 0)) spu_smc_stats_full(ctx, memo);
    /* The missed-code recorder (runtime/diag/missed_code.c) sees the micro-step's runs too: a job
     * module's function reached only through a pointer (a constructor, a callback) has no lift and
     * ran here, at every call, without ever reaching the interpreter it watches. A runtime-generated
     * stub has bytes no ELF holds; the tool leaves it out. */
    volatile long long* missed_steps = NULL;
    if (__builtin_expect(g_spu_missed_entry != NULL, 0)) {
        const uint32_t pc = ctx->pc & SPU_LS_MASK & ~3u;
        uint32_t sig[4];
        for (int k = 0; k < 4; k++) {
            uint32_t w;
            memcpy(&w, ctx->ls + ((pc + 4u * (uint32_t)k) & SPU_LS_MASK), 4);
            sig[k] = SPU_BSWAP32(w);
        }
        int owner = ctx->image_id;
        for (unsigned s = 0; s < SPU_RESIDENT_CODE_SLOTS; ++s)
            if (ctx->resident_code[s].image_id && pc >= ctx->resident_code[s].lsa &&
                pc - ctx->resident_code[s].lsa < ctx->resident_code[s].size)
                owner = ctx->resident_code[s].image_id;
        missed_steps = g_spu_missed_entry(ctx, pc, owner, sig);
    }
    if (spu_smc_microstep(ctx)) {
        if (missed_steps) __atomic_fetch_add(missed_steps, 1, __ATOMIC_RELAXED);
        return;
    }
    if (memo >= 0) t_smc_memo[memo].ctx = NULL;
    /* Cap the unresolved-branch log PER IMAGE: a global cap let one noisy
     * image (the FMOD mixer's overlay calls) exhaust it and silently hide
     * every other image's misses -- LBP's loading jobs skipped their command
     * handlers for a whole session without a single log line. */
    { enum { BT0_MAX_IMG = 64, BT0_PER_IMG = 12 };
      static int _bt0[BT0_MAX_IMG];
      unsigned img = (ctx->image_id >= 0 && ctx->image_id < BT0_MAX_IMG)
                     ? (unsigned)ctx->image_id : 0;
      if (PS3_LOG_FIRST(_bt0[img], BT0_PER_IMG))
        fprintf(stderr, "[SPU] BRANCH-TO-0 unresolved pc=0x%05X image=%d lr=0x%05X\n",
                ctx->pc, ctx->image_id, ctx->gpr[0]._u32[0] & SPU_LS_MASK); }
    /* One-shot: the FMOD null-handler DSP node carries a PPU descriptor EA at
     * node+0x14 (observed 0x93C3C0). Dump it to identify which plugin/unit
     * type never got its SPU code streamed (env SPU_DSPDESC=<hex ea>). */
    { static int _d = -1; static uint32_t _ea = 0;
      if (_d < 0) { const char* e = getenv("SPU_DSPDESC");
        _ea = e ? (uint32_t)strtoul(e, 0, 16) : 0; _d = _ea ? 1 : 0; }
      if (_d == 1) { _d = 2;
        extern uint8_t* vm_base;
        fprintf(stderr, "[dspdesc] RAM[0x%08X]:", _ea);
        for (int k = 0; k < 0x60; k += 4)
            fprintf(stderr, " %02X%02X%02X%02X", vm_base[_ea+k], vm_base[_ea+k+1],
                    vm_base[_ea+k+2], vm_base[_ea+k+3]);
        fprintf(stderr, "\n"); fflush(stderr); } }
    /* SPU_MISS_DUMP_IMG=<n>: reserve the deep-dump budget for image n's misses
     * (the global 2-shot budget was always consumed by an earlier image's
     * misses, hiding the one under investigation). Unset = old behavior. */
    { static int s_img = -2; static uint32_t s_pcmin = 0;
      if (s_img == -2) { const char* e = getenv("SPU_MISS_DUMP_IMG"); s_img = e ? atoi(e) : -1;
        const char* p = getenv("SPU_MISS_DUMP_PCMIN"); s_pcmin = p ? (uint32_t)strtoul(p,0,0) : 0; }
      static int _n=0;
      uint32_t misspc = ctx->pc & SPU_LS_MASK;
      if ((s_img < 0 || ctx->image_id == s_img) && misspc >= s_pcmin && PS3_LOG_FIRST(_n, 2)) {
        fprintf(stderr, "[SPU] branch-to-0 lr=0x%05X r1=0x%05X\n",
                ctx->gpr[0]._u32[0] & SPU_LS_MASK, ctx->gpr[1]._u32[0] & SPU_LS_MASK);
#ifdef _WIN32
        void* frames[24]; unsigned short fn = RtlCaptureStackBackTrace(0, 24, frames, NULL);
        char* base = (char*)GetModuleHandleA(NULL);
        fprintf(stderr, "[SPU] host bt RVAs:");
        for (unsigned short i = 0; i < fn; i++)
            fprintf(stderr, " 0x%zX", (size_t)((char*)frames[i] - base));
        fprintf(stderr, "\n");
#endif
        /* State-diff oracle: dump full LS + all GPRs at the branch-to-0 so it can
         * be compared byte-for-byte against the RPCS3 savestate LS of the same
         * (cri_mpv) task. Path from YDKJ_SPU_LSDUMP, else ./recomp_spu_ls.bin. */
        const char* dp = getenv("YDKJ_SPU_LSDUMP");
        if (!dp || !*dp) dp = "recomp_spu_ls.bin";
        FILE* lf = fopen(dp, "wb");
        if (lf) { fwrite(ctx->ls, 1, SPU_LS_SIZE, lf); fclose(lf);
                  fprintf(stderr, "[SPU] dumped 256KB LS -> %s\n", dp); }
        fprintf(stderr, "[SPU] image_id=%d  GPR dump (r0..r127, hi64:lo64 of each quadword, preferred slot = _u32[0]):\n", ctx->image_id);
        for (int g = 0; g < 128; g++) {
            fprintf(stderr, " r%-3d=%08X %08X %08X %08X", g,
                    ctx->gpr[g]._u32[0], ctx->gpr[g]._u32[1],
                    ctx->gpr[g]._u32[2], ctx->gpr[g]._u32[3]);
            if ((g & 1) == 1) fprintf(stderr, "\n");
        }
        fprintf(stderr, "\n");
        /* echo the dispatch chain values the way func_00026DE0 computes them */
        { uint32_t bec0 = ctx->ls[0xBEC0]<<24 | ctx->ls[0xBEC1]<<16 | ctx->ls[0xBEC2]<<8 | ctx->ls[0xBEC3];
          fprintf(stderr, "[SPU] LS[0xBEC0].w0=0x%08X  LS[0x2d4e0:16]=%02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X\n",
            bec0,
            ctx->ls[0x2d4e0],ctx->ls[0x2d4e1],ctx->ls[0x2d4e2],ctx->ls[0x2d4e3],
            ctx->ls[0x2d4e4],ctx->ls[0x2d4e5],ctx->ls[0x2d4e6],ctx->ls[0x2d4e7],
            ctx->ls[0x2d4e8],ctx->ls[0x2d4e9],ctx->ls[0x2d4ea],ctx->ls[0x2d4eb],
            ctx->ls[0x2d4ec],ctx->ls[0x2d4ed],ctx->ls[0x2d4ee],ctx->ls[0x2d4ef]); }
    } }
    ctx->status = SPU_STATUS_STOPPED_BY_HALT;
}

/* ===========================================================================
 * Execution trace (for §3 validation: diff vs RPCS3 SPU interpreter)
 *
 * When the lifter is invoked with --trace, every emitted instruction is
 * surrounded by spu_trace_pc(ctx, PC) before execution and spu_trace_rt(
 * ctx, RT) after, for instructions whose destination is the rt slot. The
 * output is one line per event:
 *
 *     <PC-5hex>                          - PC about to execute
 *       r<rt> <hi-64hex> <lo-64hex>      - register written, post-state
 *
 * Direct to stderr by default; call spu_trace_init(path) once at startup
 * to redirect to a file. The format is intentionally minimal and stable
 * so a small converter can line it up against an RPCS3.log SPU trace.
 * ===========================================================================*/
static FILE* s_trace_fp = NULL;

void spu_trace_init(const char* path)
{
    if (!path || !*path) { s_trace_fp = stderr; return; }
    s_trace_fp = fopen(path, "w");
    if (!s_trace_fp) s_trace_fp = stderr;
}

/* Bounded by design: a --trace lift emits one call PER INSTRUCTION, so an image
 * that spins (a persistent SPURS policy module polling its job queue never
 * returns) would otherwise write stderr until the disk fills. The cap keeps the
 * useful part -- the entry path plus enough revolutions to show what the loop
 * tests -- and the tail IS the loop. SPU_TRACE_MAX=0 restores unbounded.
 * SPU_TRACE_FILE redirects off stderr so the trace does not interleave with the
 * boot log. */
/* Trace output is OPT-IN at runtime: a --trace lift bakes the calls into the
 * generated C forever, so a trace-lifted image shipped in a title build (LBP's
 * job kernel, kept from the WWS verification) would otherwise spew the
 * per-instruction log into every boot. Enable with SPU_TRACE=1 (stderr) or
 * SPU_TRACE_FILE=<path>. */
static long long s_trace_left = -1;     /* -1 uninit, -2 unbounded, 0 off */
/* Set when spu_trace_pc suppressed its line (gates below): the paired
 * spu_trace_rt call for the same instruction must also stay silent. */
static SPU_THREAD_LOCAL int s_trace_suppress;

void spu_trace_pc(spu_context* ctx, uint32_t pc)
{
    (void)ctx;
    /* SPU_TRACE_AT_WALL=1: hold the trace until the PPU's job-barrier probe
     * arms g_barrier_sync_watch, so the budget covers the post-ticket claim/
     * stage pass instead of boot-time idle polling. */
    { static int s_aw = -1;
      if (s_aw < 0) s_aw = getenv("SPU_TRACE_AT_WALL") ? 1 : 0;
      if (s_aw) { extern uint32_t g_barrier_sync_watch;
                  if (!g_barrier_sync_watch) { s_trace_suppress = 1; return; } } }
    /* SPU_TRACE_FLOWCTX=1: trace ONLY the run the SPURS_PM_FLOW tracer armed
     * (the stalled queue's spu0 dispatch) -- post-wall idle dispatches of the
     * other 13 jobmanager wids otherwise exhaust the budget in under a second. */
    { static int s_fc = -1;
      if (s_fc < 0) s_fc = getenv("SPU_TRACE_FLOWCTX") ? 1 : 0;
      if (s_fc) { extern void* volatile g_pm_flow_ctx;
                  if (g_pm_flow_ctx != (void*)ctx) { s_trace_suppress = 1; return; } } }
    /* SPU_TRACE_IMG=<n>: trace only contexts running image n (e.g. 1 = the
     * WWS job binary, to catch the crt corrupting the job's r3/r4 args). */
    { static int64_t s_ti = -2;
      if (s_ti == -2) { const char* e = getenv("SPU_TRACE_IMG");
                        s_ti = e ? atoll(e) : -1; }
      if (s_ti >= 0 && ctx->image_id != (int)s_ti) { s_trace_suppress = 1; return; } }
    s_trace_suppress = 0;
    if (s_trace_left < 0) {
        if (s_trace_left == -1) {
            const char* p = getenv("SPU_TRACE_FILE");
            if ((!p || !*p) && !getenv("SPU_TRACE")) { s_trace_left = 0; return; }
            if (p && *p && !s_trace_fp) spu_trace_init(p);
            const char* m = getenv("SPU_TRACE_MAX");
            s_trace_left = (m && *m) ? atoll(m) : 200000;
            if (s_trace_left == 0) s_trace_left = -2;   /* -2 = unbounded */
        }
    }
    if (!s_trace_fp) s_trace_fp = stderr;
    if (s_trace_left == 0) return;
    if (s_trace_left > 0 && --s_trace_left == 0) {
        fprintf(s_trace_fp, "-- SPU_TRACE_MAX reached; trace stopped --\n");
        fflush(s_trace_fp);
        return;
    }
    fprintf(s_trace_fp, "%05X\n", pc & SPU_LS_MASK);
}

void spu_trace_rt(spu_context* ctx, uint32_t rt)
{
    if (s_trace_suppress) return;          /* paired _pc line was gated out */
    if (s_trace_left == 0) return;         /* tracing off/stopped (see _pc) */
    if (!s_trace_fp) s_trace_fp = stderr;
    u128 v = ctx->gpr[rt & 0x7F];
    fprintf(s_trace_fp, "  r%-3u %016llX %016llX\n",
            (unsigned)(rt & 0x7F),
            (unsigned long long)v._u64[0],
            (unsigned long long)v._u64[1]);
}

#ifdef __cplusplus
}
#endif