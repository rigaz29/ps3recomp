/*
 * Plays PAMF movies through libs/codec/sail_movie.c as fast as they decode, the way a title takes them (a block of
 * every sound track, then the picture that is due), and prints a line for each: what came out against what the header
 * promises. No window, no title. Not part of the build: link it with
 * sail_movie.c, vdec_ffmpeg.c and ffmpeg_runtime.c (PS3RECOMP_FFMPEG_RUNTIME).
 *
 *   sail_movies -r <file.pam> ...                repeat and pause instead: two rounds, a second's pause in each
 *   sail_movies [-w <prefix>] <file.pam> ...     -w: each track's samples to <prefix><track>.f32 (stereo, 48 kHz)
 */
#include "../libs/codec/sail_movie.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#define TRACKS 16

/* vdec_ffmpeg.c also stores pictures in guest memory for cellVdec; nothing here goes that way. */
u8* vm_base;
void spu_lockline_lock_ea(void)   { abort(); }
void spu_lockline_unlock_ea(void) { abort(); }
void spu_coh_notify_write(void)   { abort(); }
int  spu_coh_is_reserved(void)    { abort(); }

static const char* s_write;

static int play(const char* path)
{
    FILE* out[TRACKS] = {0};
    const char* name = strrchr(path, '/');
    name = name ? name + 1 : path;
    SailMovie* m = sail_movie_open(path);
    if (!m) { printf("RESULT %s FAIL open\n", name); return 1; }
    u64 start, end;
    sail_movie_times(m, &start, &end);
    const int n = sail_movie_tracks(m);
    for (int i = 0; s_write && i < n; i++) {
        char f[1024];
        snprintf(f, sizeof f, "%s%d.f32", s_write, i);
        out[i] = fopen(f, "wb");
    }
    sail_movie_wait(m, 5000);
    sail_movie_start(m, 0);

    u64 blocks[TRACKS] = {0}, first[TRACKS] = {0}, next[TRACKS] = {0}, lastv = 0, firstv = 0;
    double sum[TRACKS] = {0};
    u32 hash[TRACKS] = {0}, holes[TRACKS] = {0};
    u32 pictures = 0, gaps = 0, back = 0, w = 0, h = 0, w0 = 0, h0 = 0, sizes = 0, worst = 0;
    float s[512];
    ULONGLONG moved = GetTickCount64();
    int stuck = 0;
    for (;;) {
        int got = 0;
        u64 pts;
        for (int i = 0; i < n; i++) {
            if (!sail_movie_audio(m, i, s, &pts)) continue;
            got = 1;
            if (!blocks[i]) first[i] = pts;
            else if (pts != next[i]) holes[i]++;
            next[i] = pts + 480;
            blocks[i]++;
            if (out[i]) fwrite(s, sizeof s, 1, out[i]);
            for (int k = 0; k < 512; k++) {
                u32 b;
                memcpy(&b, &s[k], 4);
                hash[i] = (hash[i] ^ b) * 16777619u;
                sum[i] += (double)s[k] * s[k];
            }
        }
        const u8* yuv = sail_movie_picture(m, &w, &h, &pts);
        if (yuv) {
            got = 1;
            if (!pictures++) { firstv = pts; w0 = w; h0 = h; }
            else {
                if (pts <= lastv) back++;
                else if (pts - lastv > 4600) { gaps++; if (pts - lastv > worst) worst = (u32)(pts - lastv); }
            }
            if (w != w0 || h != h0) sizes++;
            lastv = pts;
        }
        if (got) { moved = GetTickCount64(); continue; }
        if (sail_movie_done(m)) break;
        if (GetTickCount64() - moved > 10000) { stuck = 1; break; }
        Sleep(0);
    }
    const double len = (double)(end - start) / 90000.0;
    const double vend = pictures ? (double)(lastv - start) / 90000.0 : 0.0;
    int same = 0, silent = 0, holed = 0;
    double amin = 1e9, amax = 0.0;
    for (int i = 0; i < n; i++) {
        const double e = blocks[i] ? ((double)next[i] - (double)start) / 90000.0 : 0.0;
        if (e < amin) amin = e;
        if (e > amax) amax = e;
        holed += holes[i] != 0;
        silent += !blocks[i] || sqrt(sum[i] / (512.0 * (double)blocks[i])) < 1e-4;
        for (int k = 0; k < i; k++) if (hash[k] == hash[i]) { same++; break; }
    }
    /* Taken this fast, a decoder that falls behind makes pictures late; none may be missing from what it decoded. */
    SailMovieCounts c;
    sail_movie_counts(m, &c);
    const u32 want = (u32)(len * 30000.0 / 1001.0 + 0.5);
    const int ok = pictures && !stuck && !back && !c.lost && !c.uneven && c.decoded + 1 >= want && c.decoded <= want + 1 &&
                   c.shown + c.late == c.decoded && !sizes && !holed && n && silent == 0 &&
                   fabs(vend - len) < 0.25 && fabs(amax - len) < 0.5 && amax - amin < 0.25;
    printf("RESULT %s %s len=%.2f decoded=%u/%u shown=%u late=%u lost=%u uneven=%u %ux%u first=%.3f last=%.2f gaps=%u(%.2fs) back=%u sizes=%u tracks=%d sound=%.2f..%.2f "
           "from=%.3f holes=%d silent=%d same=%d%s\n", name, ok ? "ok" : "LOOK", len, c.decoded, want, c.shown, c.late, c.lost, c.uneven, w0, h0,
           pictures ? ((double)firstv - (double)start) / 90000.0 : 0.0, vend, gaps, worst / 90000.0, back, sizes, n,
           n ? amin : 0.0, amax, n ? ((double)first[0] - (double)start) / 90000.0 : 0.0, holed, silent, same,
           stuck ? " STUCK" : "");
    fflush(stdout);
    for (int i = 0; i < TRACKS; i++) if (out[i]) fclose(out[i]);
    sail_movie_close(m);
    return !ok;
}

/* Every sound track and the pictures, taken until the movie comes round the second time. */
static int rounds(const char* path)
{
    SailMovie* m = sail_movie_open(path);
    if (!m) return 1;
    const int n = sail_movie_tracks(m);
    u64 start, end, pts, seen = 0, before = 0, last = 0;
    float s[512];
    int round = 0, paused = 0, leaks = 0, jumps = 0, done = 0;
    u32 w, h, pictures[2] = {0}, blocks[2] = {0};
    sail_movie_times(m, &start, &end);
    sail_movie_wait(m, 5000);
    sail_movie_start(m, 1);
    ULONGLONG moved = GetTickCount64();
    while (round < 2 && !done && GetTickCount64() - moved < 5000) {
        int got = 0;
        for (int i = 0; i < n; i++) {
            if (!sail_movie_audio(m, i, s, &pts)) continue;
            got = 1;
            if (i) continue;
            if (seen && pts < seen && ++round == 2) break;
            if (seen && pts > seen && pts != seen + 480) jumps++;
            seen = pts;
            blocks[round]++;
        }
        if (round == 2) break;
        if (sail_movie_picture(m, &w, &h, &last)) { got = 1; pictures[round]++; }
        if (paused == round && seen > start + (end - start) / 2) {
            paused++;
            sail_movie_pause(m, 1);
            before = sail_movie_played(m);
            for (int k = 0; k < 100; k++, Sleep(10))
                leaks += sail_movie_audio(m, 0, s, &pts) || sail_movie_picture(m, &w, &h, &pts) || sail_movie_done(m);
            leaks += sail_movie_played(m) != before;
            sail_movie_pause(m, 0);
        }
        if (got) moved = GetTickCount64();
        else if (sail_movie_done(m)) done = 1;
        else Sleep(0);
    }
    const int ok = round == 2 && paused == 2 && !leaks && !jumps && !done && blocks[0] == blocks[1];
    printf("RESULT %s %s rounds=%d pauses=%d leaks=%d jumps=%d blocks=%u,%u pictures=%u,%u\n", path, ok ? "ok" : "LOOK", round,
           paused, leaks, jumps, blocks[0], blocks[1], pictures[0], pictures[1]);
    sail_movie_close(m);
    return !ok;
}

int main(int argc, char** argv)
{
    int bad = 0;
    int i = 1;
    if (argc > 2 && !strcmp(argv[1], "-w")) { s_write = argv[2]; i = 3; }
    const int repeat = argc > 2 && !strcmp(argv[1], "-r");
    if (repeat) i = 2;
    for (; i < argc; i++) bad += repeat ? rounds(argv[i]) : play(argv[i]);
    return bad != 0;
}
