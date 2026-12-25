/*
 * ps3recomp - cellSail HLE implementation
 *
 * The player's calls complete before they return, and tell the title so through its callback as the firmware does.
 * A PAMF stream plays (sail_movie.c) in the way a title with adapters of its own takes it: it asks for each block of
 * sound and each picture. Any other stream, or a build without FFmpeg, has ended the moment it is started.
 */

#include "ps3emu/guest_call.h"
#include "cellSail.h"
#include "../../runtime/ppu/ppu_memory.h"   /* vm_read32 / vm_write32 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>   /* getenv -- Clang errors on the implicit declaration MSVC allows */
#include "../guest_struct.h"   /* GUEST_EA, guest_struct_load/store */
#include "../../runtime/platform/win32_compat.h"
#include "sail_movie.h"
#include "cellPamf.h"          /* cellPamf_reader_times */
#include "vdec_ffmpeg.h"       /* vdec_store_picture */

extern uint64_t ppu_guest_call(uint32_t opd, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                               uint64_t a5, uint64_t a6, uint64_t a7);
/* A guest path's file on the host: the port's file system sets it (runtime/ppu/ppu_fs.cpp). */
void (*g_ps3_vfs_path_hook)(char* out, size_t cap, const char* guest);

/* Internal state */

static int s_initialized = 0;

typedef struct {
    int in_use;
    s32 state;
    CellSailPlayerCallback callback;
    void* callbackArg;
} SailPlayer;

static SailPlayer s_players[CELL_SAIL_PLAYER_MAX];

/* Players registered by cellSailPlayerInitialize2, keyed by the guest struct EA
 * the title passed as `pSelf`. Declared here because the adapter setters below
 * need it -- they take that same pointer, not an index into s_players[]. */
static struct {
    u32 self_ea, allocator_ea, callback_ea, arg_ea; int in_use; int state;
    u32 alloc_opd, free_opd, alloc_arg;     /* the title's allocator */
    u32 desc;                               /* the descriptor added last, 0: none */
    int repeat, paused;
    SailMovie* movie;                       /* under s_movie_lock: the title's sound thread is not the one that ends it */
    volatile LONG running;                  /* started, its end not reported yet */
} s_sail_players[CELL_SAIL_PLAYER_MAX];
static SRWLOCK s_movie_lock = SRWLOCK_INIT;

/* A CellSailPlayer is a GUEST POINTER, not a small integer handle.
 *
 * Every player entry point below used to validate its first argument as an
 * index (`handle >= CELL_SAIL_PLAYER_MAX`) into the handle-keyed s_players[]
 * table, which rejects every real call: a guest pointer is always larger than
 * the table. cellSailPlayerInitialize2 has always registered the player by its
 * `pSelf` EA, so the two halves of this file disagreed about what a handle is.
 *
 * That is not a harmless error return. Tokyo Jungle sets its sound adapter
 * during audio init; on failure it abandons the path, closes a resource it
 * never opened ("sgxResClose unknown ID (0)"), terminates its SGX sound system
 * and then blocks forever joining an audio thread that will not exit.
 *
 * One lookup, used by all of them, so the disagreement cannot come back. */
static int sail_player_slot(u32 self_ea)
{
    for (int i = 0; i < CELL_SAIL_PLAYER_MAX; i++)
        if (s_sail_players[i].in_use && s_sail_players[i].self_ea == self_ea)
            return i;
    return -1;
}

/* Lifecycle */

s32 cellSailInit(void)
{
    printf("[cellSail] Init()\n");
    if (s_initialized)
        return (s32)CELL_SAIL_ERROR_ALREADY_INITIALIZED;
    memset(s_players, 0, sizeof(s_players));
    s_initialized = 1;
    return CELL_OK;
}

s32 cellSailTerm(void)
{
    printf("[cellSail] Term()\n");
    s_initialized = 0;
    return CELL_OK;
}

/* Player management */

s32 cellSailPlayerCreate(const CellSailPlayerAttribute* attr,
                           const CellSailPlayerResource* resource,
                           CellSailPlayerCallback callback,
                           void* callbackArg,
                           CellSailPlayerHandle* handle)
{
    (void)attr; (void)resource;
    printf("[cellSail] PlayerCreate()\n");

    if (!s_initialized) return (s32)CELL_SAIL_ERROR_NOT_INITIALIZED;
    if (!handle) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;

    for (int i = 0; i < CELL_SAIL_PLAYER_MAX; i++) {
        if (!s_players[i].in_use) {
            memset(&s_players[i], 0, sizeof(SailPlayer));
            s_players[i].in_use = 1;
            s_players[i].state = CELL_SAIL_PLAYER_STATE_INITIALIZED;
            s_players[i].callback = callback;
            s_players[i].callbackArg = callbackArg;
            vm_write32((u32)(uintptr_t)handle, (u32)i);   /* guest out-param */
            return CELL_OK;
        }
    }
    return (s32)CELL_SAIL_ERROR_OUT_OF_MEMORY;
}

s32 cellSailPlayerDestroy(CellSailPlayerHandle handle)
{
    printf("[cellSail] PlayerDestroy(%u)\n", handle);
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    s_sail_players[_sp].in_use = 0;
    s_sail_players[_sp].state = CELL_SAIL_PLAYER_STATE_CLOSED;
    return CELL_OK;
}

/* CellSailEvent is {be32 major; be32 minor} -- one 64-bit register, major in
 * the high half. Async player calls report completion as major=2
 * (CALL_COMPLETED) with minor = the CellSailPlayerCall id that finished; a
 * title that drives SAIL asynchronously blocks until its handler sees that.
 * We run every call synchronously, so notify right after each one. */
#define SAIL_EV_CALL_COMPLETED 2
enum { SAIL_CALL_BOOT = 1, SAIL_CALL_OPEN_STREAM = 2, SAIL_CALL_CLOSE_STREAM = 3,
       SAIL_CALL_START = 10, SAIL_CALL_STOP = 11 };

static void sail_notify(int slot, u32 major, u32 minor, u64 arg0, u64 arg1)
{
    if (slot < 0 || !g_ps3_guest_caller) return;
    const u32 cb = s_sail_players[slot].callback_ea;
    if (!cb) return;
    g_ps3_guest_caller(cb, s_sail_players[slot].arg_ea,
                       ((u64)major << 32) | minor, arg0, arg1, 0, 0, 0, 0);
}

/* The player also reports every state it passes through: major=3
 * (PLAYER_STATE_CHANGED), minor 0, arg0 = the new state in the SDK's
 * numbering -- not the CELL_SAIL_PLAYER_STATE_* values in cellSail.h, which
 * are this file's own bookkeeping. Midway Arcade Origins maps arg0 through a
 * nine-entry table (CLOSED=2, OPENED=4, RUNNING=6, ...) and opens nothing until
 * boot has reported CLOSED; without these events it boots the player and then
 * waits on a black screen for good. */
#define SAIL_EV_STATE_CHANGED 3
enum { SAIL_ST_BOOT_TRANSITION = 1, SAIL_ST_CLOSED = 2, SAIL_ST_OPEN_TRANSITION = 3,
       SAIL_ST_OPENED = 4, SAIL_ST_START_TRANSITION = 5, SAIL_ST_RUNNING = 6,
       SAIL_ST_STOP_TRANSITION = 7, SAIL_ST_CLOSE_TRANSITION = 8 };

/* One synchronous call: transition state, completion, settled state.
 * The call token belongs to completion arg1, not either state notification. */
static void sail_call(int slot, u32 call, u32 via, u32 to, u64 userParam)
{
    sail_notify(slot, SAIL_EV_STATE_CHANGED, 0, via, 0);
    sail_notify(slot, SAIL_EV_CALL_COMPLETED, call, 0, userParam);
    sail_notify(slot, SAIL_EV_STATE_CHANGED, 0, to, 0);
}

#define MAX_DESCRIPTORS 16

typedef struct {
    int in_use;
    s32 streamType;
    CellSailPlayerHandle player;
    char uri[512];
} SailDescriptor;

static SailDescriptor s_descs[MAX_DESCRIPTORS];

/* An adapter is how a title gets at the decoded stream. Known by its guest address, as the player is. */
#define SAIL_MAX_ADAPTERS 32
#define SAIL_FRAMES       3
#define SAIL_BLOCKS       8               /* of sound, each handed out in turn */
#define SAIL_BLOCK_BYTES  (256u * 2 * 4)

typedef struct {
    u32 self_ea;
    int graphics;
    u32 func[5], arg;                     /* makeup, cleanup, format changed; for graphics also allocate and free */
    int player, index;
    u8  format[0x20];                     /* graphics: CellSailGraphicsFormat as the title gave it, big-endian */
    u32 buf[SAIL_BLOCKS];
    int from_title;                       /* buf came from the title's allocate function */
    u32 tag;
    int shown;                            /* graphics: the picture of tag - 1 is on screen, at shown_pts */
    u64 shown_pts;
} SailAdapter;
static SailAdapter s_adapters[SAIL_MAX_ADAPTERS];

static SailAdapter* sail_adapter(u32 self_ea)
{
    for (int i = 0; self_ea && i < SAIL_MAX_ADAPTERS; i++)
        if (s_adapters[i].self_ea == self_ea) return &s_adapters[i];
    return NULL;
}

static void sail_adapter_new(u32 self_ea, int graphics, u32 funcs_ea, int nfuncs, u32 arg)
{
    SailAdapter* a = sail_adapter(self_ea);
    for (int i = 0; !a && i < SAIL_MAX_ADAPTERS; i++)
        if (!s_adapters[i].self_ea) a = &s_adapters[i];
    if (!a) return;
    memset(a, 0, sizeof *a);
    a->self_ea = self_ea;
    a->graphics = graphics;
    a->arg = arg;
    a->player = -1;
    for (int i = 0; funcs_ea && i < nfuncs; i++) a->func[i] = vm_read32(funcs_ea + 4 * (u32)i);
}

static u32 sail_alloc(int slot, u32 boundary, u32 size)
{
    const u32 opd = s_sail_players[slot].alloc_opd;
    return opd ? (u32)ppu_guest_call(opd, s_sail_players[slot].alloc_arg, boundary, size, 0, 0, 0, 0, 0) : 0;
}

static void sail_free(int slot, u32 boundary, u32 ea)
{
    const u32 opd = s_sail_players[slot].free_opd;
    if (opd && ea) ppu_guest_call(opd, s_sail_players[slot].alloc_arg, boundary, ea, 0, 0, 0, 0, 0);
}

/* Memory for what the player's adapters hand out. */
static void sail_buffers(int slot)
{
    for (int i = 0; i < SAIL_MAX_ADAPTERS; i++) {
        SailAdapter* a = &s_adapters[i];
        if (!a->self_ea || a->player != slot || a->buf[0]) continue;
        if (!a->graphics) {
            const u32 ea = sail_alloc(slot, 128, SAIL_BLOCKS * SAIL_BLOCK_BYTES);
            for (u32 b = 0; ea && b < SAIL_BLOCKS; b++) a->buf[b] = ea + b * SAIL_BLOCK_BYTES;
            continue;
        }
        const u32 size = 1280 * 720 * 4;
        if (a->func[3]) {
            /* (arg, bytes a frame, frames, u32 out[frames]); the array is in the adapter, which is the title's memory. */
            const u32 out = a->self_ea + 0x80;
            const s32 r = (s32)ppu_guest_call(a->func[3], a->arg, size, SAIL_FRAMES, out, 0, 0, 0, 0);
            for (u32 b = 0; r >= 0 && b < SAIL_FRAMES; b++) a->buf[b] = vm_read32(out + 4 * b);
            a->from_title = 1;
        } else {
            const u32 ea = sail_alloc(slot, 1u << 20, SAIL_FRAMES * size);
            for (u32 b = 0; ea && b < SAIL_FRAMES; b++) a->buf[b] = ea + b * size;
        }
        if (!a->buf[0]) printf("[cellSail] no memory for the pictures\n");
    }
}

static void sail_buffers_free(int slot, SailAdapter* a)
{
    if (!a->buf[0]) return;
    if (a->from_title) {
        const u32 out = a->self_ea + 0x80;
        for (u32 b = 0; b < SAIL_FRAMES; b++) vm_write32(out + 4 * b, a->buf[b]);
        if (a->func[4]) ppu_guest_call(a->func[4], a->arg, SAIL_FRAMES, out, 0, 0, 0, 0, 0);
    } else if (slot >= 0) {
        sail_free(slot, a->graphics ? 1u << 20 : 128, a->buf[0]);
    }
    memset(a->buf, 0, sizeof a->buf);
    a->from_title = 0;
}

static void sail_close_movie(int slot)
{
    AcquireSRWLockExclusive(&s_movie_lock);
    SailMovie* m = s_sail_players[slot].movie;
    s_sail_players[slot].movie = NULL;
    ReleaseSRWLockExclusive(&s_movie_lock);
    sail_movie_close(m);
}

static void sail_open_movie(int slot)
{
    sail_close_movie(slot);
    const u32 d = s_sail_players[slot].desc;
    if (!d || d >= MAX_DESCRIPTORS || !s_descs[d].in_use || !g_ps3_vfs_path_hook) return;
    const char* path = s_descs[d].uri;
    if (!strncmp(path, "x-cell-fs://", 12)) path += 12;
    char host[1100];
    g_ps3_vfs_path_hook(host, sizeof host, path);
    SailMovie* m = sail_movie_open(host);
    AcquireSRWLockExclusive(&s_movie_lock);
    s_sail_players[slot].movie = m;
    ReleaseSRWLockExclusive(&s_movie_lock);
}

int cellSail_playing(void)
{
    for (int i = 0; i < CELL_SAIL_PLAYER_MAX; i++)
        if (s_sail_players[i].running) return 1;
    return 0;
}

static unsigned long long s_sail_started[CELL_SAIL_PLAYER_MAX];   /* PlayerStart, in the PC's milliseconds */

static int sail_start_movie(int slot)
{
    if (!s_sail_players[slot].movie) return 0;
    sail_buffers(slot);
    for (int i = 0; i < SAIL_MAX_ADAPTERS; i++)
        if (s_adapters[i].player == slot) s_adapters[i].shown = 0;
    sail_movie_wait(s_sail_players[slot].movie, 2000);
    s_sail_players[slot].paused = 0;
    InterlockedExchange(&s_sail_players[slot].running, 1);
    s_sail_started[slot] = GetTickCount64();
    sail_movie_start(s_sail_players[slot].movie, s_sail_players[slot].repeat);
    return 1;
}

/* From the calls a title makes for each block and picture: the stream's end takes the player back to OPENED. */
static void sail_check_end(int slot)
{
    if (!s_sail_players[slot].running) return;
    AcquireSRWLockShared(&s_movie_lock);
    const int done = s_sail_players[slot].movie && sail_movie_done(s_sail_players[slot].movie);
    ReleaseSRWLockShared(&s_movie_lock);
    if (!done || !InterlockedExchange(&s_sail_players[slot].running, 0)) return;
    /* The two agree, or the sound is being taken at the wrong rate. */
    printf("[cellSail] the stream has ended: %.1f s of it in %.1f s\n",
           s_sail_players[slot].movie ? sail_movie_played(s_sail_players[slot].movie) / 90000.0 : 0.0,
           (GetTickCount64() - s_sail_started[slot]) / 1000.0);
    s_sail_players[slot].state = CELL_SAIL_PLAYER_STATE_FINISHED;
    sail_notify(slot, SAIL_EV_STATE_CHANGED, 0, SAIL_ST_STOP_TRANSITION, 0);
    sail_notify(slot, SAIL_EV_STATE_CHANGED, 0, SAIL_ST_OPENED, 0);
}

s32 cellSailPlayerBoot(CellSailPlayerHandle handle, u64 userParam)
{
    printf("[cellSail] PlayerBoot(%u)\n", handle);
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    s_sail_players[_sp].state = CELL_SAIL_PLAYER_STATE_RUNNING;
    sail_call(_sp, SAIL_CALL_BOOT, SAIL_ST_BOOT_TRANSITION, SAIL_ST_CLOSED, userParam);
    return CELL_OK;
}

s32 cellSailPlayerOpenStream(CellSailPlayerHandle handle, u64 userParam)
{
    printf("[cellSail] PlayerOpenStream(0x%08X)\n", handle);
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    sail_open_movie(_sp);
    sail_call(_sp, SAIL_CALL_OPEN_STREAM, SAIL_ST_OPEN_TRANSITION, SAIL_ST_OPENED, userParam);
    return CELL_OK;
}

s32 cellSailPlayerCloseStream(CellSailPlayerHandle handle, u64 userParam)
{
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    sail_close_movie(_sp);
    sail_call(_sp, SAIL_CALL_CLOSE_STREAM, SAIL_ST_CLOSE_TRANSITION, SAIL_ST_CLOSED, userParam);
    return CELL_OK;
}

/* pCommand: how to play (NULL: from the start at normal speed). The other modes are not here: they play too. */
s32 cellSailPlayerStart(CellSailPlayerHandle handle, u32 pCommand, u64 userParam)
{
    printf("[cellSail] PlayerStart(0x%08X, command=0x%08X)\n", handle, pCommand);
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    s_sail_players[_sp].state = CELL_SAIL_PLAYER_STATE_RUNNING;
    const int movie = sail_start_movie(_sp);
    sail_call(_sp, SAIL_CALL_START, SAIL_ST_START_TRANSITION, SAIL_ST_RUNNING, userParam);
    if (!movie) {
        /* Nothing decodes the stream, so it has already ended: a finished stream
         * drops the player back to OPENED, which is what a title waiting out a
         * movie (Midway's logo AVIs) watches for. */
        s_sail_players[_sp].state = CELL_SAIL_PLAYER_STATE_FINISHED;
        sail_notify(_sp, SAIL_EV_STATE_CHANGED, 0, SAIL_ST_STOP_TRANSITION, 0);
        sail_notify(_sp, SAIL_EV_STATE_CHANGED, 0, SAIL_ST_OPENED, 0);
    }
    return CELL_OK;
}

s32 cellSailPlayerStop(CellSailPlayerHandle handle, u64 userParam)
{
    printf("[cellSail] PlayerStop(0x%08X)\n", handle);
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    s_sail_players[_sp].state = CELL_SAIL_PLAYER_STATE_FINISHED;
    InterlockedExchange(&s_sail_players[_sp].running, 0);
    sail_close_movie(_sp);
    sail_call(_sp, SAIL_CALL_STOP, SAIL_ST_STOP_TRANSITION, SAIL_ST_OPENED, userParam);
    return CELL_OK;
}

s32 cellSailPlayerPause(CellSailPlayerHandle handle)
{
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    s_sail_players[_sp].state = CELL_SAIL_PLAYER_STATE_PAUSE;
    return CELL_OK;
}

s32 cellSailPlayerGetState(CellSailPlayerHandle handle, s32* state)
{
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    if (!state) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    vm_write32((u32)(uintptr_t)state, (u32)s_sail_players[_sp].state);
    return CELL_OK;
}

s32 cellSailPlayerGetStreamNum(CellSailPlayerHandle handle, u32* streamNum)
{
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    if (!streamNum) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    vm_write32((u32)(uintptr_t)streamNum, 0);   /* no streams in stub */
    return CELL_OK;
}

s32 cellSailPlayerGetStreamInfo(CellSailPlayerHandle handle, u32 streamIndex,
                                  CellSailStreamInfo* info)
{
    (void)streamIndex;
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    if (!info) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    return (s32)CELL_SAIL_ERROR_NOT_FOUND;
}

/* r3 is a CellSailPlayer* -- a GUEST POINTER, the same `pSelf` that
 * cellSailPlayerInitialize2 registered -- not a small integer handle. Validating
 * it as an index (`handle >= CELL_SAIL_PLAYER_MAX`) rejects every real call,
 * because a guest pointer is always larger than the table size.
 *
 * That is not a harmless error return: Tokyo Jungle sets its sound adapter
 * during audio init, and on failure abandons the whole path -- it closes a
 * resource it never opened ("sgxResClose unknown ID (0)"), terminates its SGX
 * sound system, and then blocks forever joining an audio thread that is not
 * going to exit. Look the player up the way Initialize2 stored it. */
s32 cellSailPlayerSetSoundAdapter(CellSailPlayerHandle handle, u32 index, void* adapter)
{
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    SailAdapter* a = sail_adapter(GUEST_EA(adapter));
    if (a) {
        a->player = _sp;
        a->index = (int)index;
    }
    return CELL_OK;
}

/* r3 is a CellSailPlayer* -- a GUEST POINTER, the same `pSelf` that
 * cellSailPlayerInitialize2 registered -- not a small integer handle. Validating
 * it as an index (`handle >= CELL_SAIL_PLAYER_MAX`) rejects every real call,
 * because a guest pointer is always larger than the table size.
 *
 * That is not a harmless error return: Tokyo Jungle sets its sound adapter
 * during audio init, and on failure abandons the whole path -- it closes a
 * resource it never opened ("sgxResClose unknown ID (0)"), terminates its SGX
 * sound system, and then blocks forever joining an audio thread that is not
 * going to exit. Look the player up the way Initialize2 stored it. */
s32 cellSailPlayerSetGraphicsAdapter(CellSailPlayerHandle handle, u32 index, void* adapter)
{
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    SailAdapter* a = sail_adapter(GUEST_EA(adapter));
    if (a) {
        a->player = _sp;
        a->index = (int)index;
    }
    return CELL_OK;
}

s32 cellSailPlayerCancel(CellSailPlayerHandle handle)
{
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    s_sail_players[_sp].state = CELL_SAIL_PLAYER_STATE_FINISHED;
    return CELL_OK;
}

s32 cellSailPlayerIsPaused(CellSailPlayerHandle handle)
{
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return 0;
    return (s_sail_players[_sp].state == CELL_SAIL_PLAYER_STATE_PAUSE) ? 1 : 0;
}

s32 cellSailPlayerSetRepeatMode(CellSailPlayerHandle handle, s32 repeatMode, void* command)
{
    (void)command;
    printf("[cellSail] SetRepeatMode(0x%08X, %d)\n", handle, repeatMode);
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    s_sail_players[_sp].repeat = repeatMode != 0;
    AcquireSRWLockShared(&s_movie_lock);
    if (s_sail_players[_sp].movie) sail_movie_repeat(s_sail_players[_sp].movie, repeatMode != 0);
    ReleaseSRWLockShared(&s_movie_lock);
    /* Real ABI returns the (now-set) repeat mode in r3, not an error code. */
    return repeatMode;
}

/* ---------------------------------------------------------------------------
 * Descriptor management
 * -----------------------------------------------------------------------*/



s32 cellSailPlayerCreateDescriptor(CellSailPlayerHandle handle,
                                     s32 streamType, void* mediaInfo,
                                     char* uri,
                                     CellSailDescriptorHandle* desc)
{
    (void)mediaInfo;

    /* uri is a GUEST address. Printing it as a host char* faulted the moment
     * the title opened a movie -- the log line stopped mid-token at
     * 'uri="' and the process died with 0xC0000005. Copy it out of guest
     * memory first. The descriptor has always had a uri[512] field; nothing
     * ever filled it, so the URI was discarded even when it did not crash. */
    char uri_host[512];
    uri_host[0] = '\0';
    if (uri) {
        u32 ea = (u32)(uintptr_t)uri;
        size_t n = 0;
        while (n < sizeof(uri_host) - 1) {
            char c = (char)vm_read8(ea + (u32)n);
            if (!c) break;
            uri_host[n++] = c;
        }
        uri_host[n] = '\0';
    }

    printf("[cellSail] CreateDescriptor(player=%u, type=%d, uri=\"%s\")\n", handle,
           streamType, uri ? uri_host : "null");
    if (!desc) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;

    for (int i = 1; i < MAX_DESCRIPTORS; i++) {
        if (!s_descs[i].in_use) {
            memset(&s_descs[i], 0, sizeof(SailDescriptor));
            s_descs[i].in_use = 1;
            s_descs[i].streamType = streamType;
            s_descs[i].player = handle;
            snprintf(s_descs[i].uri, sizeof(s_descs[i].uri), "%s", uri_host);
            vm_write32((u32)(uintptr_t)desc, (u32)i);   /* guest out-param; never 0, which a title takes for none */
            return CELL_OK;
        }
    }
    return (s32)CELL_SAIL_ERROR_OUT_OF_MEMORY;
}

s32 cellSailPlayerDestroyDescriptor(CellSailPlayerHandle handle,
                                      CellSailDescriptorHandle desc)
{
    (void)handle;
    if (desc >= MAX_DESCRIPTORS || !s_descs[desc].in_use)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    s_descs[desc].in_use = 0;
    return CELL_OK;
}

s32 cellSailPlayerAddDescriptor(CellSailPlayerHandle handle,
                                  CellSailDescriptorHandle desc)
{
    printf("[cellSail] AddDescriptor(player=0x%08X, desc=%u)\n", handle, desc);
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0 || desc >= MAX_DESCRIPTORS || !s_descs[desc].in_use)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    s_sail_players[_sp].desc = desc;
    return CELL_OK;
}

s32 cellSailPlayerRemoveDescriptor(CellSailPlayerHandle handle,
                                     CellSailDescriptorHandle desc)
{
    (void)handle;
    if (desc >= MAX_DESCRIPTORS || !s_descs[desc].in_use)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    return CELL_OK;
}

s32 cellSailDescriptorCreateDatabase(CellSailDescriptorHandle desc,
                                       void* dbAddr, u32 dbSize, u64 arg)
{
    (void)dbSize; (void)arg;
    printf("[cellSail] DescriptorCreateDatabase(desc=%u)\n", desc);
    if (desc >= MAX_DESCRIPTORS || !s_descs[desc].in_use)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    /* A PAMF stream's database is a CellPamfReader. */
    const int _sp = sail_player_slot((u32)s_descs[desc].player);
    if (_sp >= 0) {
        AcquireSRWLockShared(&s_movie_lock);
        if (s_sail_players[_sp].movie) {
            u64 start, end;
            sail_movie_times(s_sail_players[_sp].movie, &start, &end);
            cellPamf_reader_times(GUEST_EA(dbAddr), start, end);
        }
        ReleaseSRWLockShared(&s_movie_lock);
    }
    return CELL_OK;
}

s32 cellSailDescriptorDestroyDatabase(CellSailDescriptorHandle desc)
{
    if (desc >= MAX_DESCRIPTORS || !s_descs[desc].in_use)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    return CELL_OK;
}

s32 cellSailDescriptorGetStreamType(CellSailDescriptorHandle desc, s32* type)
{
    if (desc >= MAX_DESCRIPTORS || !s_descs[desc].in_use || !type)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    vm_write32((u32)(uintptr_t)type, (u32)s_descs[desc].streamType);
    return CELL_OK;
}

s32 cellSailDescriptorSetAutoSelection(CellSailDescriptorHandle desc, s32 enable)
{
    (void)enable;
    if (desc >= MAX_DESCRIPTORS || !s_descs[desc].in_use)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    return CELL_OK;
}

s32 cellSailDescriptorGetUri(CellSailDescriptorHandle desc, char* uri, u32 maxLen)
{
    if (desc >= MAX_DESCRIPTORS || !s_descs[desc].in_use || !uri)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    strncpy(GUEST_PTR(uri, char*), s_descs[desc].uri, maxLen - 1);
    uri[maxLen - 1] = '\0';
    return CELL_OK;
}

/* Memory allocator */

/* cellSailPlayerInitialize2(pSelf, pAllocator, pCallback, pUserParam,
 *                          pAttribute, pResource)  -- NID 0x23654375
 *
 * This was unimplemented, so it took the generic "return success and touch
 * nothing" path. That is the worst answer for an initialiser: the guest
 * believes its player struct is set up and reads whatever happened to be in
 * that memory. Tokyo Jungle then dereferenced one of those stale words and
 * faulted reading guest 0x10F000B4, well past the end of main memory.
 *
 * The struct fields are not documented here, and guessing offsets to write
 * would just trade one wrong value for another. What IS safe and sufficient is
 * to ZERO it: every pointer the guest reads out is then NULL, which callers
 * check, instead of a garbage address that faults. The handles we were given
 * are kept on our side, keyed by the struct EA, so no guest layout is assumed.
 */
#define SAIL_PLAYER_CLEAR   0x200u   /* well clear of the caller's next object */
#define SAIL_ADAPTER_CLEAR  0x100u


static void sail_zero_guest(u32 ea, u32 n)
{
    for (u32 i = 0; i < n; i += 4) vm_write32(ea + i, 0);
}

s32 cellSailPlayerInitialize2(u32 pSelf, u32 pAllocator, u32 pCallback,
                              u32 pUserParam, u32 pAttribute, u32 pResource)
{
    (void)pAttribute; (void)pResource;
    printf("[cellSail] PlayerInitialize2(self=0x%08X alloc=0x%08X cb=0x%08X)\n",
           pSelf, pAllocator, pCallback);
    if (!pSelf) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;

    /* PS3_NO_SAIL=1: report that the player cannot be created. On hardware
     * this call spawns the SAIL player's own worker threads, and a title that
     * then waits for one of them to signal readiness will wait forever against
     * a stub that spawns nothing. Failing cleanly lets a title take its
     * "no video" path instead of deadlocking during setup. */
    if (getenv("PS3_NO_SAIL")) {
        printf("[cellSail] PS3_NO_SAIL -- reporting player creation failure\n");
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    }

    sail_zero_guest(pSelf, SAIL_PLAYER_CLEAR);

    for (int i = 0; i < CELL_SAIL_PLAYER_MAX; i++) {
        if (!s_sail_players[i].in_use) {
            memset(&s_sail_players[i], 0, sizeof s_sail_players[i]);
            s_sail_players[i].in_use       = 1;
            if (pAllocator) {
                s_sail_players[i].alloc_opd = vm_read32(pAllocator + 0);
                s_sail_players[i].free_opd  = vm_read32(pAllocator + 4);
                s_sail_players[i].alloc_arg = vm_read32(pAllocator + 8);
            }
            s_sail_players[i].self_ea      = pSelf;
            s_sail_players[i].allocator_ea = pAllocator;
            s_sail_players[i].callback_ea  = pCallback;
            s_sail_players[i].arg_ea       = pUserParam;
            break;
        }
    }
    return CELL_OK;
}

/* cellSailSoundAdapterInitialize(pSelf, pCallbacks, pArg) -- NID 0x3D0D3B72.
 * Same reasoning: zero it rather than leave the guest reading stale memory. */
s32 cellSailSoundAdapterInitialize(u32 pSelf, u32 pCallbacks, u32 pArg)
{
    printf("[cellSail] SoundAdapterInitialize(self=0x%08X funcs=0x%08X)\n",
           pSelf, pCallbacks);
    if (!pSelf) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    sail_zero_guest(pSelf, SAIL_ADAPTER_CLEAR);
    sail_adapter_new(pSelf, 0, pCallbacks, 3, pArg);
    return CELL_OK;
}

/* cellSailGraphicsAdapterInitialize(pSelf, pCallbacks, pArg)
 *
 * The video-side twin of cellSailSoundAdapterInitialize, and it was missing --
 * so the import returned whatever was in r3 and the guest read an adapter it
 * believed was initialised. Same treatment as the sound adapter: zero the guest
 * struct so every pointer the title reads back is NULL (which callers check)
 * rather than a stale address that faults or is silently followed. */
s32 cellSailGraphicsAdapterInitialize(u32 pSelf, u32 pCallbacks, u32 pArg)
{
    printf("[cellSail] GraphicsAdapterInitialize(self=0x%08X funcs=0x%08X)\n",
           pSelf, pCallbacks);
    if (!pSelf) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    sail_zero_guest(pSelf, SAIL_ADAPTER_CLEAR);
    sail_adapter_new(pSelf, 1, pCallbacks, 5, pArg);
    return CELL_OK;
}

/* CellSailGraphicsFormat: s8 surface type, s8 tiled, s16 width at +4, s16 height at +6, u32 pitch at +8, u32 alpha at
 * +0xC. What the title prefers is what the pictures are stored as; it is not told apart from what the stream has.
 * God of War Origins Collection asks for type 1, RGBA, and its texture's remap undoes that order: given ARGB, a movie
 * was dark red all over. */
s32 cellSailGraphicsAdapterSetPreferredFormat(u32 pSelf, u32 pFormat)
{
    SailAdapter* a = sail_adapter(pSelf);
    if (!a || !pFormat) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    for (u32 i = 0; i < 0x20; i++) a->format[i] = vm_read8(pFormat + i);
    printf("[cellSail] GraphicsAdapterSetPreferredFormat(self=0x%08X surface=%d %ux%u alpha=%u)\n", pSelf, (s8)a->format[0],
           a->format[4] << 8 | a->format[5], a->format[6] << 8 | a->format[7], a->format[15]);
    return CELL_OK;
}

s32 cellSailMemAllocatorInitialize(CellSailMemAllocator* allocator,
                                     CellSailMemAllocatorFuncs* pFuncs, u32 pArg)
{
    /* Both parameters are GUEST addresses, and both structs live in GUEST
     * memory with 32-bit big-endian pointers. Dereferencing them as host
     * structs was wrong twice over: the address was never translated, and the
     * host struct has 64-bit fields, so even the offsets did not line up. The
     * values stored here are guest OPD addresses that SAIL calls back into. */
    u32 alloc_ea = (u32)(uintptr_t)allocator;
    u32 funcs_ea = (u32)(uintptr_t)pFuncs;
    printf("[cellSail] MemAllocatorInitialize(allocator=0x%08X funcs=0x%08X)\n",
           alloc_ea, funcs_ea);
    if (!alloc_ea) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    if (funcs_ea) {
        vm_write32(alloc_ea + 0, vm_read32(funcs_ea + 0));   /* pAlloc */
        vm_write32(alloc_ea + 4, vm_read32(funcs_ea + 4));   /* pFree  */
        vm_write32(alloc_ea + 8, pArg);
    }
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Futures: what a title waits on for a call's completion
 * -----------------------------------------------------------------------*/

/* CellSailFuture, 0x18 bytes: u32 mutex, u32 cond, u32 flags, s32 result, u64 userParam. The title sets it from the
 * player's callback, which runs inside the call here, so there is nothing to wait for by the time it asks. */
#define SAIL_FUTURE_SET 1u

s32 cellSailFutureInitialize(u32 pSelf)
{
    if (!pSelf) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    sail_zero_guest(pSelf, 0x18);
    return CELL_OK;
}

s32 cellSailFutureFinalize(u32 pSelf) { return pSelf ? CELL_OK : (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT; }

s32 cellSailFutureReset(u32 pSelf, s32 wait)
{
    (void)wait;
    if (!pSelf) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    vm_write32(pSelf + 8, 0);
    return CELL_OK;
}

s32 cellSailFutureSet(u32 pSelf, s32 result)
{
    if (!pSelf) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    vm_write32(pSelf + 0xC, (u32)result);
    vm_write32(pSelf + 8, SAIL_FUTURE_SET);
    return CELL_OK;
}

/* timeout: microseconds, 0 for no end */
s32 cellSailFutureGet(u32 pSelf, u64 timeout, u32 pResult)
{
    if (!pSelf) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    const ULONGLONG t0 = GetTickCount64();
    int said = 0;
    while (!vm_read32(pSelf + 8)) {
        const ULONGLONG ms = GetTickCount64() - t0;
        if (timeout && ms * 1000 >= timeout) return (s32)0x8001000B;   /* CELL_ETIMEDOUT */
        if (ms > 5000 && !said) { said = 1; printf("[cellSail] FutureGet(0x%08X): nothing sets it\n", pSelf); }
        Sleep(1);
    }
    if (pResult) vm_write32(pResult, vm_read32(pSelf + 0xC));
    return CELL_OK;
}

s32 cellSailFutureIsDone(u32 pSelf, u32 pResult)
{
    if (!pSelf || !vm_read32(pSelf + 8)) return 0;
    if (pResult) vm_write32(pResult, vm_read32(pSelf + 0xC));
    return 1;
}

/* ---------------------------------------------------------------------------
 * Player: the rest
 * -----------------------------------------------------------------------*/

s32 cellSailPlayerFinalize(CellSailPlayerHandle handle)
{
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    InterlockedExchange(&s_sail_players[_sp].running, 0);
    sail_close_movie(_sp);
    for (int i = 0; i < SAIL_MAX_ADAPTERS; i++)
        if (s_adapters[i].self_ea && s_adapters[i].player == _sp) {
            sail_buffers_free(_sp, &s_adapters[i]);
            s_adapters[i].player = -1;
        }
    s_sail_players[_sp].in_use = 0;
    printf("[cellSail] PlayerFinalize(0x%08X)\n", handle);
    return CELL_OK;
}

s32 cellSailPlayerSetParameter(CellSailPlayerHandle handle, s32 parameterType, u64 param0, u64 param1)
{
    (void)param0; (void)param1;
    printf("[cellSail] SetParameter(0x%08X, %d)\n", handle, parameterType);
    return sail_player_slot((u32)handle) < 0 ? (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT : CELL_OK;
}

#define SAIL_EV_PAUSE_CHANGED 7

s32 cellSailPlayerSetPaused(CellSailPlayerHandle handle, s32 paused)
{
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    paused = paused != 0;
    s_sail_players[_sp].paused = paused;
    AcquireSRWLockShared(&s_movie_lock);
    if (s_sail_players[_sp].movie) sail_movie_pause(s_sail_players[_sp].movie, paused);
    ReleaseSRWLockShared(&s_movie_lock);
    sail_notify(_sp, SAIL_EV_PAUSE_CHANGED, 0, (u64)paused, 0);
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Adapters: the title takes the sound and the pictures
 * -----------------------------------------------------------------------*/

/* CellSailAudioFrameInfo and CellSailGraphicsFrameInfo: u32 buffer, u32 session, u32 tag, s32 status, u64 pts, u64 0 */
static void sail_frame_info(u32 info, u32 buffer, u32 tag, u64 pts)
{
    vm_write32(info + 0x00, buffer);
    vm_write32(info + 0x04, 1);
    vm_write32(info + 0x08, tag);
    vm_write32(info + 0x0C, 0);
    vm_write64(info + 0x10, pts);
    vm_write64(info + 0x18, 0);
}

/* Microseconds from the stream's start (God of War Origins Collection divides by 1000 and compares the result with a
 * length it has in milliseconds; its subtitles are timed by it). */
static s32 sail_time_position(u32 self, u64 pts, u32 pTime)
{
    SailAdapter* a = sail_adapter(self);
    if (!a || a->player < 0 || !pTime) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    u64 start = 0, end = 0;
    AcquireSRWLockShared(&s_movie_lock);
    if (s_sail_players[a->player].movie) sail_movie_times(s_sail_players[a->player].movie, &start, &end);
    ReleaseSRWLockShared(&s_movie_lock);
    vm_write64(pTime, pts > start ? (pts - start) * 100 / 9 : 0);
    return CELL_OK;
}

static s32 sail_adapter_end(u32 self)
{
    SailAdapter* a = sail_adapter(self);
    if (!a) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    sail_buffers_free(a->player, a);
    memset(a, 0, sizeof *a);
    return CELL_OK;
}

s32 cellSailSoundAdapterFinalize(u32 pSelf) { return sail_adapter_end(pSelf); }

/* 256 float samples a block at 48 kHz is all there is; a title that asks for something else is told in GetFormat. */
s32 cellSailSoundAdapterSetPreferredFormat(u32 pSelf, u32 pFormat)
{
    return sail_adapter(pSelf) && pFormat ? CELL_OK : (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
}

/* CellSailAudioFormat: s8 coding, s8 channels, s16 samples, s32 rate, s32 layout, s32 0, s64 0 */
s32 cellSailSoundAdapterGetFormat(u32 pSelf, u32 pFormat)
{
    if (!sail_adapter(pSelf) || !pFormat) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    vm_write8(pFormat + 0, 1);             /* 32-bit float */
    vm_write8(pFormat + 1, 2);
    vm_write16(pFormat + 2, 256);
    vm_write32(pFormat + 4, 48000);
    vm_write32(pFormat + 8, 2);            /* left, right */
    vm_write32(pFormat + 0xC, 0);
    vm_write64(pFormat + 0x10, 0);
    return CELL_OK;
}

/* How many samples there are: `samples`, or 0. */
s32 cellSailSoundAdapterGetFrame(u32 pSelf, u32 samples, u32 pInfo)
{
    SailAdapter* a = sail_adapter(pSelf);
    if (!a || a->player < 0 || !pInfo) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    float pcm[512];
    u64 pts = 0;
    int got = 0;
    AcquireSRWLockShared(&s_movie_lock);
    SailMovie* m = s_sail_players[a->player].movie;
    if (m && samples == 256 && a->buf[0]) got = sail_movie_audio(m, a->index, pcm, &pts);
    if (got) {
        const u32 ea = a->buf[a->tag % SAIL_BLOCKS];
        for (u32 i = 0; i < 512; i++) {
            u32 w;
            memcpy(&w, &pcm[i], 4);
            vm_write32(ea + 4 * i, w);
        }
        sail_frame_info(pInfo, ea, a->tag++, pts);
    }
    ReleaseSRWLockShared(&s_movie_lock);
    if (!got) sail_check_end(a->player);
    return got ? 256 : 0;
}

/* The block `tag` is heard at `time`. The picture follows the sound as it is taken (sail_movie.c), which is a few
 * milliseconds ahead of that. */
s32 cellSailSoundAdapterUpdateAvSync(u32 pSelf, u32 tag, u64 time)
{
    (void)tag; (void)time;
    return sail_adapter(pSelf) ? CELL_OK : (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
}

s32 cellSailSoundAdapterPtsToTimePosition(u32 pSelf, u64 pts, u32 pTime) { return sail_time_position(pSelf, pts, pTime); }

s32 cellSailGraphicsAdapterFinalize(u32 pSelf) { return sail_adapter_end(pSelf); }

s32 cellSailGraphicsAdapterGetFormat(u32 pSelf, u32 pFormat)
{
    SailAdapter* a = sail_adapter(pSelf);
    if (!a || !pFormat) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    for (u32 i = 0; i < 0x20; i++) vm_write8(pFormat + i, a->format[i]);
    return CELL_OK;
}

/* 0x100 when there is a picture to show: the one that is due, given again for as long as it is. A title that draws
 * more often than the stream has pictures binds its texture only then (God of War Origins Collection: in between,
 * whatever it drew last was stretched over the screen). */
s32 cellSailGraphicsAdapterGetFrame(u32 pSelf, u32 pInfo)
{
    SailAdapter* a = sail_adapter(pSelf);
    if (!a || a->player < 0 || !pInfo) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    sail_check_end(a->player);
    int got = 0;
    AcquireSRWLockShared(&s_movie_lock);
    SailMovie* m = s_sail_players[a->player].movie;
    u32 w = 0, h = 0;
    u64 pts = 0;
    const u8* yuv = m && a->buf[0] ? sail_movie_picture(m, &w, &h, &pts) : NULL;
    if (yuv && w * h <= 1280 * 720) {
        /* Three frames in turn: the RSX may still be reading the one before. */
        const u32 ea = a->buf[a->tag % SAIL_FRAMES];
        const u8 type = a->format[0];   /* taken for cellVdec's numbers, of which 1, RGBA, was seen */
        vdec_store_picture(ea, yuv, w, h, type <= 3 ? type : 0, 1, 255);
        sail_frame_info(pInfo, ea, a->tag++, pts);
        a->shown = 1;
        a->shown_pts = pts;
        got = 1;
    } else if (m && a->shown) {
        sail_frame_info(pInfo, a->buf[(a->tag - 1) % SAIL_FRAMES], a->tag - 1, a->shown_pts);
        got = 1;
    }
    ReleaseSRWLockShared(&s_movie_lock);
    return got ? 0x100 : 0;
}

s32 cellSailGraphicsAdapterUpdateAvSync(u32 pSelf, u32 tag, u64 time)
{
    (void)tag; (void)time;
    return sail_adapter(pSelf) ? CELL_OK : (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
}

s32 cellSailGraphicsAdapterPtsToTimePosition(u32 pSelf, u64 pts, u32 pTime) { return sail_time_position(pSelf, pts, pTime); }
