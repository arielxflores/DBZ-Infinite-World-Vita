/* Movies: the game's Sofdec player (CRI's MPEG-2 + ADX, decoded on the EE and the IPU) stood in for by the
   platform's video player on MP4 copies of the disc's SFD files (iw-results/movies, made by the conversion
   script): the Vita's hardware H.264 decoder plays them where emulating the PS2's decoder could not keep up.
     movie.c        the game side: Sofdec's entry points the game calls (config/hle.txt), its movie module's
                    slot told a frame is there, subtitles from the SFD's header, the texture the frame goes to
     gpu/movie_gl.c the player, on the render thread (sceAvPlayer on the Vita; a stand-in that keeps time on
                    the PC), and the texture the game's movie sprite is drawn with
   A movie without an MP4 copy plays the old way. */
#ifndef MOVIE_H
#define MOVIE_H
#include <stdint.h>

enum { MV_IDLE, MV_LOADING, MV_PLAYING, MV_ENDED, MV_FAILED };

typedef struct MovieShared {
    /* the request from the game thread (a later one replaces one not yet taken), taken by the render thread
       after it drew the list of the frame the request was made in (so that frame's draws still had the old
       movie's picture, and a stopped player's memory is never drawn from) */
    volatile int lock;            /* (held while a request is written or read) */
    volatile unsigned req_seq;
    int req_play;                 /* 1: play req_path (closing any other first), 0: stop */
    int req_loop;
    unsigned req_frame;           /* the game frame (GPU list) it was made in */
    char req_path[256];
    /* the player, from the render thread */
    volatile unsigned done_seq;   /* the last request taken */
    volatile int state;           /* MV_* */
    volatile int have_frame;      /* a picture is there to draw */
    volatile uint32_t time_ms;    /* where the playback is */
    volatile int w, h;            /* the picture's size */
    volatile int volume;          /* 0..32768 (the game's volume for the movie) */
} MovieShared;
extern MovieShared g_movie;
static inline void movie_lock(void) { while (__sync_lock_test_and_set(&g_movie.lock, 1)) ; }
static inline void movie_unlock(void) { __sync_lock_release(&g_movie.lock); }

/* render thread (gs_gles.c): before drawing a list (the newest picture), after it (requests, the end) */
void movie_render_begin(void);
void movie_render_end(unsigned list_frame);
unsigned movie_gl_texture(void);  /* the GL texture with the current picture (0: none yet) */
int movie_gl_fullscreen(void);    /* a full-screen movie (4:3) is playing (render thread) */

/* game thread (gs_gles.c, recording draws): the GS address the movie's picture is drawn from while the player
   stands in (~0 none), and its size */
extern uint32_t g_movie_tbp;
extern int g_movie_w, g_movie_h;
/* the picture's own size (the MP4's): the game's size above for the disc's movies' copies, larger for the movies/hd
   ones (build 196: the cutscenes at 960 x 544), whose pictures stand in for the game's 512 x 448 */
extern int g_movie_pw, g_movie_ph;
/* (the draw caches' keys: both sizes) */
static inline uint32_t movie_key_w(void) { return (uint32_t)g_movie_w | (uint32_t)g_movie_pw << 16; }
static inline uint32_t movie_key_h(void) { return (uint32_t)g_movie_h | (uint32_t)g_movie_ph << 16; }
/* the movie texture's size: the picture's, rounded up to powers of two (the picture is in its top-left corner) */
static inline uint32_t movie_pot(uint32_t v) { uint32_t p = 1; while (p < v) p <<= 1; return p; }
unsigned GsGpu_Frame(void);       /* the number of the list being recorded */
int GsGpu_Ready(void);
#endif
