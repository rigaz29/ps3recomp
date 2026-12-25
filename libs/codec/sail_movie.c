/*
 * ps3recomp - the movie behind a cellSail player (see sail_movie.h)
 */
#include "sail_movie.h"

#ifdef PS3RECOMP_FFMPEG_RUNTIME

#include "../../runtime/platform/win32_compat.h"
#include "ps3emu/thread_name.h"
#include "cellVdec.h"
#include "ffmpeg_runtime.h"
#include "vdec_ffmpeg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_TRACKS    16
#define PACK          0x800u          /* the file's sectors: one pack each */
#define READ_AT_ONCE  (PACK * 512u)
#define PICTURES      64              /* queue; read ahead stops well before (WANT_PICTURES) */
#define WANT_PICTURES 8
#define RING          96000u          /* samples a track: 2 s */
#define WANT_SAMPLES  19200u          /* 0.4 s */
#define AT3P_SAMPLES  2048u
#define NO_PTS        0xFFFFFFFFu     /* an access unit the stream gives no time */
#define TICKS(samples) ((u64)(samples) * 15 / 8)   /* 48 kHz -> 90 kHz */

typedef struct {
    AVCodecContext* ctx;
    u8*  es;                          /* bytes of frames not complete yet */
    u32  es_len, es_cap;
    int  timed;                       /* next_pts is known */
    u64  next_pts;                    /* the next frame's */
    float* ring;                      /* stereo */
    u64  wr, rd;                      /* samples since the start (or the last wrap) */
    u64  rd_pts;                      /* the time of the sample at rd */
} Track;

typedef struct { u8* yuv; u32 w, h; u64 pts; } Picture;

struct SailMovie {
    const PS3FFmpeg* ff;
    FILE* f;
    u64   data_off;
    u64   start_pts, end_pts;
    int   ntracks;
    int   video_id;

    SRWLOCK lock;                     /* everything below that both sides touch */
    CONDITION_VARIABLE wake;          /* the reader, when the consumer has made room */
    HANDLE thread;
    int   quit, playing, paused, repeat, eof, rewind;

    /* the reader's own */
    u8*   chunk;
    u32   chunk_len, chunk_pos;
    VdecFf* vdec;
    u8*   ves;                        /* video bytes from the current access unit's start */
    u32   ves_len, ves_cap, ves_scan;
    u32   au_pts;                     /* the unit's */
    int   au_open;
    u32   pes_pts, pes_pts_at;        /* the newest time seen, and where in ves its packet began */
    int   pes_pts_new;
    AVPacket* pkt;
    AVFrame*  frame;

    Track   track[MAX_TRACKS];
    Picture q[PICTURES];
    unsigned q_head, q_tail;
    Picture shown;                    /* handed out */
    u32   ticks;                      /* a picture's length */
    u64   last_pts;                   /* the last picture decoded */
    SailMovieCounts n;

    /* the clock: media time `at` when the counter read `when` */
    int   clock_set;
    u64   at;
    long long when, freq;
};

static u32 rd32(const u8* p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static u32 rd16(const u8* p) { return (u32)p[0] << 8 | p[1]; }
static u32 pes_time(const u8* p)
{
    return (u32)((u64)((p[0] >> 1) & 7) << 30 | (u32)p[1] << 22 | (u32)(p[2] >> 1) << 15 | (u32)p[3] << 7 | p[4] >> 1);
}

static long long now_ticks(void) { LARGE_INTEGER c; QueryPerformanceCounter(&c); return c.QuadPart; }

static int grow(u8** b, u32* cap, u32 need)
{
    if (need <= *cap) return 1;
    u32 n = *cap ? *cap : 65536;
    while (n < need) n *= 2;
    u8* p = (u8*)realloc(*b, n);
    if (!p) return 0;
    *b = p;
    *cap = n;
    return 1;
}

/* ---- the reader's side ---- */

static void picture_out(void* arg, const VdecFfPicture* pic)
{
    SailMovie* m = (SailMovie*)arg;
    AcquireSRWLockExclusive(&m->lock);
    if (pic->frame_ticks) m->ticks = pic->frame_ticks;
    /* A packet's time is that of the first unit starting in it; a second one has none. Here the pictures are in the
     * order they are shown, so it follows the one before; counted on in the units' order, a B picture's was too late
     * and the next one's before it. */
    const u64 pts = pic->token != NO_PTS ? pic->token : m->last_pts + m->ticks;
    if (m->n.decoded++ && pts != m->last_pts + m->ticks) m->n.uneven++;
    m->last_pts = pts;
    if (m->q_tail - m->q_head < PICTURES) {
        Picture* p = &m->q[m->q_tail++ % PICTURES];
        p->yuv = pic->yuv;
        p->w = pic->width;
        p->h = pic->height;
        p->pts = pts;
    } else {
        free(pic->yuv);
        m->n.lost++;
    }
    ReleaseSRWLockExclusive(&m->lock);
}

static void video_unit(SailMovie* m, u32 len)
{
    if (m->au_open && len) vdec_ff_decode(m->vdec, m->ves, len, m->au_pts, picture_out, m);
}

/* An access unit starts at its delimiter (00 00 00 01 09), and takes the time of the packet it starts in. */
static void video_bytes(SailMovie* m, const u8* p, u32 n, int timed, u32 pts)
{
    if (!grow(&m->ves, &m->ves_cap, m->ves_len + n)) return;
    if (timed) {
        m->pes_pts = pts;
        m->pes_pts_at = m->ves_len;
        m->pes_pts_new = 1;
    }
    memcpy(m->ves + m->ves_len, p, n);
    m->ves_len += n;
    while (m->ves_scan + 5 <= m->ves_len) {
        const u8* s = m->ves + m->ves_scan;
        if (s[3] > 1) { m->ves_scan += 4; continue; }
        if (!(s[0] == 0 && s[1] == 0 && s[2] == 0 && s[3] == 1 && s[4] == 9)) { m->ves_scan++; continue; }
        const u32 at = m->ves_scan;
        video_unit(m, at);
        if (m->pes_pts_new && at >= m->pes_pts_at) {
            m->au_pts = m->pes_pts;
            m->pes_pts_new = 0;
        } else {
            m->au_pts = NO_PTS;
        }
        m->au_open = 1;
        memmove(m->ves, m->ves + at, m->ves_len - at);
        m->ves_len -= at;
        m->pes_pts_at = m->pes_pts_at > at ? m->pes_pts_at - at : 0;
        m->ves_scan = 5;
    }
}

static void audio_frame(SailMovie* m, Track* t, const u8* frame, u32 size)
{
    if (!t->ctx) {
        /* The frame header's second half: the rate, the channels and the frame's size, as in an AT3+ file's header. */
        const AVCodec* codec = m->ff->avcodec_find_decoder(AV_CODEC_ID_ATRAC3P);
        t->ctx = codec ? m->ff->avcodec_alloc_context3(codec) : NULL;
        if (!t->ctx) return;
        t->ctx->sample_rate = 48000;
        t->ctx->ch_layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO;
        t->ctx->block_align = (int)size;
        t->ctx->thread_count = 1;
        if (m->ff->avcodec_open2(t->ctx, codec, NULL) < 0) {
            printf("[cellSail] could not open the ATRAC3plus decoder\n");
            m->ff->avcodec_free_context(&t->ctx);
            return;
        }
    }
    const u64 pts = t->next_pts;
    t->next_pts += TICKS(AT3P_SAMPLES);

    float pcm[AT3P_SAMPLES * 2];
    memset(pcm, 0, sizeof pcm);
    m->pkt->data = (u8*)frame;        /* the caller's buffer has the padding */
    m->pkt->size = (int)size;
    if (m->ff->avcodec_send_packet(t->ctx, m->pkt) >= 0)
        while (m->ff->avcodec_receive_frame(t->ctx, m->frame) >= 0) {
            const AVFrame* f = m->frame;
            if (f->format == AV_SAMPLE_FMT_FLTP && f->nb_samples <= (int)AT3P_SAMPLES) {
                const float* l = (const float*)f->data[0];
                const float* r = f->ch_layout.nb_channels > 1 ? (const float*)f->data[1] : l;
                for (int i = 0; i < f->nb_samples; i++) { pcm[2 * i] = l[i]; pcm[2 * i + 1] = r[i]; }
            }
            m->ff->av_frame_unref(m->frame);
        }

    u32 skip = 0;                     /* the frames before the movie's first time only prime the decoder */
    if (pts < m->start_pts) {
        const u64 s = (m->start_pts - pts) * 8 / 15;
        skip = s > AT3P_SAMPLES ? AT3P_SAMPLES : (u32)s;
    }
    AcquireSRWLockExclusive(&m->lock);
    if (skip < AT3P_SAMPLES && t->wr - t->rd + AT3P_SAMPLES <= RING) {
        if (t->wr == t->rd) t->rd_pts = pts + TICKS(skip);
        for (u32 i = skip; i < AT3P_SAMPLES; i++, t->wr++) {
            float* o = t->ring + (t->wr % RING) * 2;
            o[0] = pcm[2 * i];
            o[1] = pcm[2 * i + 1];
        }
    }
    ReleaseSRWLockExclusive(&m->lock);
}

/* Frames follow each other across the packets: 0F D0, two bytes of configuration, four of zero, the frame. */
static void audio_bytes(SailMovie* m, Track* t, const u8* p, u32 n, int timed, u32 pts)
{
    if (timed && !t->timed) { t->next_pts = pts; t->timed = 1; }
    if (!t->timed || !grow(&t->es, &t->es_cap, t->es_len + n + AV_INPUT_BUFFER_PADDING_SIZE)) return;
    memcpy(t->es + t->es_len, p, n);
    t->es_len += n;
    u32 at = 0;
    while (t->es_len - at >= 8) {
        const u8* h = t->es + at;
        if (h[0] != 0x0F || h[1] != 0xD0) { at++; continue; }
        const u32 size = (rd16(h + 2) & 0x3FF) * 8 + 8;
        if (t->es_len - at < 8 + size) break;
        audio_frame(m, t, h + 8, size);
        at += 8 + size;
    }
    memmove(t->es, t->es + at, t->es_len - at);
    t->es_len -= at;
}

/* One packet of the program stream. 0 at its end. */
static int read_packet(SailMovie* m)
{
    if (m->chunk_len - m->chunk_pos < PACK) {
        m->chunk_len = (u32)fread(m->chunk, 1, READ_AT_ONCE, m->f);
        m->chunk_pos = 0;
        if (m->chunk_len < PACK) return 0;
    }
    const u8* s = m->chunk + m->chunk_pos;
    const u8* end = s + PACK;
    m->chunk_pos += PACK;
    if (rd32(s) != 0x1BA) return rd32(s) != 0x1B9;
    s += 14 + (s[13] & 7);
    while (s + 9 <= end && s[0] == 0 && s[1] == 0 && s[2] == 1) {
        const u8 id = s[3];
        if (id == 0xB9) return 0;
        const u8* next = s + 6 + rd16(s + 4);
        if (next > end) next = end;
        if (id == m->video_id || id == 0xBD) {
            const int timed = (s[7] & 0x80) != 0;
            const u32 pts = timed ? pes_time(s + 9) : 0;
            const u8* data = s + 9 + s[8];
            if (id == m->video_id) {
                if (data < next) video_bytes(m, data, (u32)(next - data), timed, pts);
            } else if (data + 4 < next && data[0] < m->ntracks) {
                audio_bytes(m, &m->track[data[0]], data + 4, (u32)(next - data - 4), timed, pts);
            }
        }
        s = next;
    }
    return 1;
}

static void drop_pictures(SailMovie* m)
{
    while (m->q_head != m->q_tail) free(m->q[m->q_head++ % PICTURES].yuv);
}

/* Back to the first packet. With the lock held. */
static void to_start(SailMovie* m)
{
    fseek(m->f, (long)m->data_off, SEEK_SET);
    m->chunk_len = m->chunk_pos = 0;
    m->ves_len = m->ves_scan = 0;
    m->au_open = m->pes_pts_new = 0;
    vdec_ff_reset(m->vdec);
    drop_pictures(m);
    for (int i = 0; i < m->ntracks; i++) {
        Track* t = &m->track[i];
        t->es_len = 0;
        t->timed = 0;
        t->wr = t->rd = 0;
        if (t->ctx) m->ff->avcodec_flush_buffers(t->ctx);
    }
    m->last_pts = m->start_pts;
    m->clock_set = 0;
    m->eof = m->rewind = 0;
}

static int has_enough(const SailMovie* m)
{
    if (m->q_tail - m->q_head >= PICTURES - 20) return 1;   /* some sound track has ended early */
    if (m->q_tail - m->q_head < WANT_PICTURES) {
        for (int i = 0; i < m->ntracks; i++)
            if (m->track[i].wr - m->track[i].rd > RING - 4 * AT3P_SAMPLES) return 1;
        return 0;
    }
    for (int i = 0; i < m->ntracks; i++)
        if (m->track[i].wr - m->track[i].rd < WANT_SAMPLES) return 0;
    return 1;
}

static DWORD WINAPI reader(LPVOID arg)
{
    SailMovie* m = (SailMovie*)arg;
    ps3_thread_name("movie reader");
    /* SAIL_MAX_SECS=<n>: every movie ends there, to test what comes after one. */
    const char* e = getenv("SAIL_MAX_SECS");
    const u64 max_secs = e ? strtoull(e, NULL, 10) : 0;
    for (;;) {
        AcquireSRWLockExclusive(&m->lock);
        while (!m->quit && !m->rewind && (m->eof || has_enough(m)))
            SleepConditionVariableSRW(&m->wake, &m->lock, INFINITE, 0);
        const int quit = m->quit;
        if (m->rewind) to_start(m);
        ReleaseSRWLockExclusive(&m->lock);
        if (quit) return 0;
        if ((max_secs && m->last_pts >= m->start_pts + max_secs * 90000) || !read_packet(m)) {
            video_unit(m, m->ves_len);
            m->ves_len = m->ves_scan = 0;
            m->au_open = 0;
            vdec_ff_drain(m->vdec, picture_out, m);
            AcquireSRWLockExclusive(&m->lock);
            m->eof = 1;
            ReleaseSRWLockExclusive(&m->lock);
        }
    }
}

/* ---- the consumer's side ---- */

SailMovie* sail_movie_open(const char* host_path)
{
    const PS3FFmpeg* ff = ps3_ffmpeg_get();
    if (!ff) return NULL;
    FILE* f = fopen(host_path, "rb");
    if (!f) { printf("[cellSail] no file %s\n", host_path); return NULL; }
    u8 h[PACK];
    if (fread(h, 1, sizeof h, f) != sizeof h || memcmp(h, "PAMF", 4)) {
        printf("[cellSail] %s is not a PAMF file\n", host_path);
        fclose(f);
        return NULL;
    }
    SailMovie* m = (SailMovie*)calloc(1, sizeof *m);
    if (!m) { fclose(f); return NULL; }
    m->ff = ff;
    m->f = f;
    m->data_off = (u64)rd32(h + 8) * PACK;
    m->start_pts = (u64)rd16(h + 0x56) << 32 | rd32(h + 0x58);
    m->end_pts   = (u64)rd16(h + 0x5C) << 32 | rd32(h + 0x5E);
    m->ticks = 3003;
    m->video_id = 0xE0;
    /* The stream table: 48 bytes each; the coding, then the stream's ids in the program stream. */
    const u32 n = rd16(h + 0x86);
    int video = 0;
    for (u32 i = 0; i < n && 0x88 + 48 * (i + 1) <= PACK; i++) {
        const u8* s = h + 0x88 + 48 * i;
        if (s[0] == 0x1B && !video) { video = 1; m->video_id = s[4]; }
        else if (s[0] == 0xDC && s[5] < MAX_TRACKS && s[5] >= m->ntracks) m->ntracks = s[5] + 1;
    }
    m->vdec = video ? vdec_ff_open(CELL_VDEC_CODEC_TYPE_AVC) : NULL;
    m->chunk = (u8*)malloc(READ_AT_ONCE);
    m->pkt = ff->av_packet_alloc();
    m->frame = ff->av_frame_alloc();
    int ok = m->vdec && m->chunk && m->pkt && m->frame;
    for (int i = 0; ok && i < m->ntracks; i++)
        ok = (m->track[i].ring = (float*)malloc(RING * 2 * sizeof(float))) != NULL;
    if (!ok) {
        printf("[cellSail] %s: %u streams, no way to play them\n", host_path, n);
        sail_movie_close(m);
        return NULL;
    }
    InitializeSRWLock(&m->lock);
    InitializeConditionVariable(&m->wake);
    LARGE_INTEGER q;
    QueryPerformanceFrequency(&q);
    m->freq = q.QuadPart;
    to_start(m);
    printf("[cellSail] %s: %.2f s, %d sound tracks\n", host_path, (double)(m->end_pts - m->start_pts) / 90000.0, m->ntracks);
    m->thread = CreateThread(NULL, 0, reader, m, 0, NULL);
    if (!m->thread) { sail_movie_close(m); return NULL; }
    return m;
}

void sail_movie_close(SailMovie* m)
{
    if (!m) return;
    if (m->thread) {
        AcquireSRWLockExclusive(&m->lock);
        m->quit = 1;
        ReleaseSRWLockExclusive(&m->lock);
        WakeAllConditionVariable(&m->wake);
        WaitForSingleObject(m->thread, INFINITE);
        CloseHandle(m->thread);
        printf("[cellSail] movie closed: %u pictures decoded, %u shown, %u late, %u lost, %u uneven\n",
               m->n.decoded, m->n.shown, m->n.late, m->n.lost, m->n.uneven);
    }
    drop_pictures(m);
    free(m->shown.yuv);
    for (int i = 0; i < MAX_TRACKS; i++) {
        if (m->track[i].ctx) m->ff->avcodec_free_context(&m->track[i].ctx);
        free(m->track[i].es);
        free(m->track[i].ring);
    }
    vdec_ff_close(m->vdec);
    if (m->pkt) m->ff->av_packet_free(&m->pkt);
    if (m->frame) m->ff->av_frame_free(&m->frame);
    free(m->ves);
    free(m->chunk);
    fclose(m->f);
    free(m);
}

void sail_movie_times(const SailMovie* m, u64* start, u64* end) { *start = m->start_pts; *end = m->end_pts; }
int  sail_movie_tracks(const SailMovie* m) { return m->ntracks; }

/* The media time. The sound's position is set each time a block is taken; between blocks it runs on by itself, a little
 * way: with the sound stopped, the picture stops too. Without a sound track, or once the sound is over (it may end
 * before the picture does), it is the PC's clock alone. */
static int sound_over(const SailMovie* m)
{
    if (!m->ntracks) return 1;
    if (!m->eof) return 0;
    for (int i = 0; i < m->ntracks; i++)
        if (m->track[i].wr - m->track[i].rd >= 256) return 0;
    return 1;
}

static u64 clock_now(SailMovie* m)
{
    if (!m->clock_set) return m->start_pts;
    if (m->paused) return m->at;
    long long d = (now_ticks() - m->when) * 90000 / m->freq;
    if (d > 9000 && !sound_over(m)) d = 9000;
    return m->at + (u64)(d > 0 ? d : 0);
}

void sail_movie_wait(SailMovie* m, u32 ms)
{
    for (;; ms--) {
        AcquireSRWLockShared(&m->lock);
        const int there = m->q_head != m->q_tail || m->eof;
        ReleaseSRWLockShared(&m->lock);
        if (there || !ms) return;
        Sleep(1);
    }
}

void sail_movie_start(SailMovie* m, int repeat)
{
    AcquireSRWLockExclusive(&m->lock);
    m->playing = 1;
    m->paused = 0;
    m->repeat = repeat;
    if (!m->ntracks) { m->clock_set = 1; m->at = m->start_pts; m->when = now_ticks(); }
    ReleaseSRWLockExclusive(&m->lock);
}

void sail_movie_repeat(SailMovie* m, int repeat)
{
    AcquireSRWLockExclusive(&m->lock);
    m->repeat = repeat;
    ReleaseSRWLockExclusive(&m->lock);
}

void sail_movie_pause(SailMovie* m, int paused)
{
    AcquireSRWLockExclusive(&m->lock);
    if (paused != m->paused) {
        m->at = clock_now(m);
        m->when = now_ticks();
        m->paused = paused;
    }
    ReleaseSRWLockExclusive(&m->lock);
}

int sail_movie_audio(SailMovie* m, int track, float* out, u64* pts)
{
    if (track < 0 || track >= m->ntracks) return 0;
    Track* t = &m->track[track];
    int got = 0;
    AcquireSRWLockExclusive(&m->lock);
    /* The first block waits for a picture, so that the two start together. */
    if (m->playing && !m->paused && !m->rewind && t->wr - t->rd >= 256 &&
        (m->clock_set || m->eof || m->q_head != m->q_tail)) {
        for (int i = 0; i < 256; i++, t->rd++) {
            const float* s = t->ring + (t->rd % RING) * 2;
            out[2 * i] = s[0];
            out[2 * i + 1] = s[1];
        }
        *pts = t->rd_pts;
        t->rd_pts += TICKS(256);
        m->clock_set = 1;
        m->at = *pts;
        m->when = now_ticks();
        got = 1;
    }
    ReleaseSRWLockExclusive(&m->lock);
    if (got) WakeAllConditionVariable(&m->wake);
    return got;
}

const u8* sail_movie_picture(SailMovie* m, u32* width, u32* height, u64* pts)
{
    int got = 0;
    AcquireSRWLockExclusive(&m->lock);
    if (m->playing && !m->paused && !m->rewind) {
        if (!m->clock_set && sound_over(m)) {    /* not one block of sound to set it by */
            m->clock_set = 1;
            m->at = m->start_pts;
            m->when = now_ticks();
        }
        const u64 now = clock_now(m);
        /* The first one goes out at once: it stands until the sound starts. */
        while (m->q_head != m->q_tail && (!m->shown.yuv || m->q[m->q_head % PICTURES].pts <= now + m->ticks / 4)) {
            free(m->shown.yuv);
            m->shown = m->q[m->q_head++ % PICTURES];
            m->n.late += got;
            got = 1;
        }
        m->n.shown += got;
    }
    ReleaseSRWLockExclusive(&m->lock);
    if (!got) return NULL;
    WakeAllConditionVariable(&m->wake);
    *width = m->shown.w;
    *height = m->shown.h;
    *pts = m->shown.pts;
    return m->shown.yuv;
}

void sail_movie_counts(SailMovie* m, SailMovieCounts* out)
{
    AcquireSRWLockShared(&m->lock);
    *out = m->n;
    ReleaseSRWLockShared(&m->lock);
}

u64 sail_movie_played(SailMovie* m)
{
    AcquireSRWLockShared(&m->lock);
    const u64 t = clock_now(m) - m->start_pts;
    ReleaseSRWLockShared(&m->lock);
    return t;
}

int sail_movie_done(SailMovie* m)
{
    int done = 0;
    AcquireSRWLockExclusive(&m->lock);
    if (m->playing && !m->paused && !m->rewind && m->eof && m->q_head == m->q_tail) {
        /* What is left of the sound is under a block; the clock stops at the last one taken. */
        done = 1;
        for (int i = 0; i < m->ntracks; i++)
            if (m->track[i].wr - m->track[i].rd >= 256) done = 0;
        if (!done && m->clock_set && clock_now(m) >= m->last_pts + 90000) done = 1;   /* a track nobody takes */
        if (done && m->repeat) {
            m->rewind = 1;
            done = 0;
        }
    }
    ReleaseSRWLockExclusive(&m->lock);
    if (m->rewind) WakeAllConditionVariable(&m->wake);
    return done;
}

#else   /* no FFmpeg in this build */

#include <stddef.h>
SailMovie* sail_movie_open(const char* host_path) { (void)host_path; return NULL; }
void sail_movie_close(SailMovie* m) { (void)m; }
void sail_movie_times(const SailMovie* m, u64* start, u64* end) { (void)m; *start = *end = 0; }
int  sail_movie_tracks(const SailMovie* m) { (void)m; return 0; }
void sail_movie_wait(SailMovie* m, u32 ms) { (void)m; (void)ms; }
void sail_movie_start(SailMovie* m, int repeat) { (void)m; (void)repeat; }
void sail_movie_repeat(SailMovie* m, int repeat) { (void)m; (void)repeat; }
void sail_movie_pause(SailMovie* m, int paused) { (void)m; (void)paused; }
int  sail_movie_audio(SailMovie* m, int track, float* out, u64* pts) { (void)m; (void)track; (void)out; (void)pts; return 0; }
const u8* sail_movie_picture(SailMovie* m, u32* w, u32* h, u64* pts) { (void)m; (void)w; (void)h; (void)pts; return NULL; }
int  sail_movie_done(SailMovie* m) { (void)m; return 1; }
u64  sail_movie_played(SailMovie* m) { (void)m; return 0; }
void sail_movie_counts(SailMovie* m, SailMovieCounts* out) { (void)m; SailMovieCounts z = {0}; *out = z; }

#endif
