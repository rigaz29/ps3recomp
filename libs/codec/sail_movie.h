/*
 * ps3recomp - the movie behind a cellSail player
 *
 * Reads a PAMF file on a thread of its own: the program stream taken apart, H.264 pictures decoded into a short queue
 * (vdec_ffmpeg.h) and every ATRAC3plus track into a ring of float samples. The consumer asks for the next 256 samples of
 * a track and for the picture that is due; the time is the sound's, as far as it has been taken.
 *
 * Without PS3RECOMP_FFMPEG_RUNTIME, or with no FFmpeg to load, sail_movie_open fails and the player has no movie.
 */
#ifndef PS3RECOMP_SAIL_MOVIE_H
#define PS3RECOMP_SAIL_MOVIE_H

#include "ps3emu/ps3types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SailMovie SailMovie;

/* NULL: no such file, not a PAMF file this can play, or no decoder. */
SailMovie* sail_movie_open(const char* host_path);
void sail_movie_close(SailMovie* m);

/* First and last presentation time, 90 kHz. */
void sail_movie_times(const SailMovie* m, u64* start, u64* end);
int  sail_movie_tracks(const SailMovie* m);

/* Wait, ms at most, until the first picture is there. */
void sail_movie_wait(SailMovie* m, u32 ms);
void sail_movie_start(SailMovie* m, int repeat);
void sail_movie_repeat(SailMovie* m, int repeat);
void sail_movie_pause(SailMovie* m, int paused);

/* The next 256 stereo samples of a track into out (512 floats) and their time. 0: not decoded yet, paused, or past the
 * track's end. */
int sail_movie_audio(SailMovie* m, int track, float* out, u64* pts);

/* The newest picture whose time has come, if it has not been handed out yet: I420 without padding, valid until the next
 * call. NULL: none. */
const u8* sail_movie_picture(SailMovie* m, u32* width, u32* height, u64* pts);

/* Everything decoded has been handed out and the last picture has had its time. Never while repeating. */
int sail_movie_done(SailMovie* m);

/* Counts so far. late: replaced by a newer one before it was asked for; lost: no room in the queue; uneven: not one
 * picture's length after the one before. */
typedef struct { u32 decoded, shown, late, lost, uneven; } SailMovieCounts;
void sail_movie_counts(SailMovie* m, SailMovieCounts* out);
u64  sail_movie_played(SailMovie* m);   /* how far the media time has come, 90 kHz */

#ifdef __cplusplus
}
#endif

#endif
