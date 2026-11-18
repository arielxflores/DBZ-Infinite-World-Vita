/*
 * Movies, the player (see movie.h), on the render thread: it takes the game side's requests after drawing the
 * list of the frame they were made in, keeps the newest picture in a GL texture for the game's movie sprite, and
 * says where the playback is.
 *   Vita: sceAvPlayer (the hardware H.264 decoder) on the MP4 copy. Its pictures stay in the player's own
 *         buffers (YUV 4:2:0, sampled with the GPU's colour conversion, no copy); the sound goes out on its own
 *         port from a thread of its own. Physically contiguous memory for the pictures is left free for it by
 *         plat_gl_init.
 *   PC:   a stand-in that keeps time against the MP4's duration and shows a flat picture (host tests of the
 *         game side: start, end, subtitles, skipping).
 */
#include <stdlib.h>
#include <string.h>
#include "../rt.h"
#include "../movie.h"

#ifdef PLATFORM_VITA
#include <malloc.h>
#include <psp2/avplayer.h>
#include <psp2/audioout.h>
#include <psp2/sysmodule.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/gxm.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/dmac.h>
#include <vitaGL.h>
#else
#include <GLES2/gl2.h>
#endif

static unsigned s_taken;          /* the last request seq taken */
static uint64_t s_open_us;        /* when the current player was opened */

#ifdef PLATFORM_VITA
/* ------------------------------------------------------------------------------------------------ Vita */
#define FRAMES 4                  /* the player's picture buffers (4 since build 198: a movies/hd copy's 4 fit 3 MB of
                                     physically contiguous memory, 5 took 4; at least COPIES: s_tex / s_gxm) */
#define COPIES 4                  /* our copies of its pictures (the GPU may still read the last few) */
static uint8_t *s_copy[COPIES];
static uint32_t s_copy_size;
#define PHY_ALIGN (1024 * 1024)

static SceAvPlayerHandle s_pl;
static int s_open;
static int s_loop;
static GLuint s_tex[FRAMES];
static SceGxmTexture *s_gxm[FRAMES];
static int s_idx = -1;            /* the texture with the current picture (-1 none) */
static int s_frames_seen;
/* (build 196: the time the copies take, logged when the player stops; IW_MOVIE_ROWDMA=1: a picture narrower than its
   copy (the 960-wide movies/hd ones in 1024) copied row by row with the DMA controller, not the CPU) */
static uint64_t s_copy_us, s_copy_max_us;
static unsigned s_copy_n;
static int s_row_dma = -1;
static void copy_stats(const char *when) {
    if (s_copy_n)
        rt_log("movie: %s: %u pictures copied, %u us each on average, %u at most%s", when, s_copy_n,
               (unsigned)(s_copy_us / s_copy_n), (unsigned)s_copy_max_us, s_row_dma > 0 ? " (rows by DMA)" : "");
    s_copy_us = s_copy_max_us = 0;
    s_copy_n = 0;
}
static volatile int s_audio_run, s_audio_busy;
static int s_audio_vol = -1;

/* (diagnostics: the player's allocations, to see how it lays its pictures out) */
static struct { uintptr_t base; uint32_t size; } s_blk[32];
static int s_nblk, s_nlog;
static void *mem_alloc(void *p, uint32_t align, uint32_t size) {
    (void)p;
    void *r = memalign(align < 16 ? 16 : align, size);
    if (size >= 65536 && s_nlog++ < 24)
        rt_log("movie: player memory %u bytes (alignment %u) at %p", size, align, r);
    return r;
}
static void mem_free(void *p, void *ptr) { (void)p; free(ptr); }
/* The player's picture memory (its pictures, its decoder's memory): physically contiguous memory, mapped for the GPU.
   (build 200) From a block of it kept from the start (plat_vita.c plat_phycont_keep, 18 MB when there is a block that
   big: a movies/hd copy, 960 x 544, takes 3 MB of pictures, 14 MB for the decoder and 1 more; r197e / r199a: that
   14 MB block was refused once the 3 were given, the movie showed nothing for 8 s), handed out in order and taken
   back all at once when the player has given it all back; otherwise a block of its own each. When there is none,
   the movie fails at once (s_alloc_fail: movie.c plays the 512 x 448 copy instead; r199a: the decoder given
   vitaGL's CDRAM never made a picture). */
static volatile int s_alloc_fail;
static volatile int s_closing;   /* (player_close under way: no more memory handed out) */
static uint8_t s_blk_kept[32];
static uint32_t s_keep_used;   /* (bytes handed out of the kept block) */
static int s_keep_live;        /* (pieces of it the player holds) */
static void *gpu_alloc(void *p, uint32_t align, uint32_t size) {
    (void)p;
    extern void *plat_phycont_kept(uint32_t *size);
    extern void plat_phycont_probe(const char *when);
    uint32_t req = size, ksize = 0;
    if (s_closing) {
        rt_log("movie: player picture memory %u bytes asked while the player closes: refused", req);
        return NULL;
    }
    uint8_t *kb = (uint8_t *)plat_phycont_kept(&ksize);
    void *res = NULL;
    int kept = 0;
    if (kb) {
        uint32_t a = align < 128 ? 128 : align;
        uint32_t at = (s_keep_used + a - 1) & ~(a - 1);
        if (at + req <= ksize) {
            res = kb + at;
            s_keep_used = at + req;
            s_keep_live++;
            kept = 1;
            if (s_nlog++ < 24)
                rt_log("movie: player picture memory %u bytes asked (alignment %u), from the kept block at %p (%u of %u KB used)",
                       req, align, res, s_keep_used >> 10, ksize >> 10);
        }
    }
    if (!res) {
        size = (size + PHY_ALIGN - 1) & ~(uint32_t)(PHY_ALIGN - 1);
        SceUID blk = sceKernelAllocMemBlock("iw_movie", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, size, NULL);
        if (blk < 0) {
            rt_log("movie: no physically contiguous memory for the player (%u bytes asked, alignment %u: %08x)", req, align, blk);
            plat_phycont_probe("the player refused");
            s_alloc_fail = 1;
            return NULL;
        }
        sceKernelGetMemBlockBase(blk, &res);
        sceGxmMapMemory(res, size, SCE_GXM_MEMORY_ATTRIB_RW);
        if (s_nlog++ < 24)
            rt_log("movie: player picture memory %u bytes asked (alignment %u), %u given at %p", req, align, size, res);
    }
    if (s_nblk < 32) {
        s_blk[s_nblk].base = (uintptr_t)res;
        s_blk[s_nblk].size = size;
        s_blk_kept[s_nblk] = (uint8_t)kept;
        s_nblk++;
    }
    return res;
}
static void gpu_free(void *p, void *addr) {
    (void)p;
    glFinish();   /* the GPU is done with it (this runs on the render thread: the player is closed there) */
    int kept = 0;
    for (int i = 0; i < s_nblk; i++)
        if (s_blk[i].base == (uintptr_t)addr) {
            kept = s_blk_kept[i];
            s_blk[i] = s_blk[--s_nblk];
            s_blk_kept[i] = s_blk_kept[s_nblk];
            break;
        }
    if (kept) {
        if (--s_keep_live <= 0) {
            s_keep_live = 0;
            s_keep_used = 0;
        }
        return;
    }
    SceUID blk = sceKernelFindMemBlockByAddr(addr, 0);
    sceGxmUnmapMemory(addr);
    sceKernelFreeMemBlock(blk);
}

static void audio_thread(void *arg) {
    (void)arg;
    int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, 1024, 48000, SCE_AUDIO_OUT_MODE_STEREO);
    if (port < 0) {
        rt_log("movie: no MAIN sound port (%08x), trying a VOICE one", port);
        port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_VOICE, 1024, 48000, SCE_AUDIO_OUT_MODE_STEREO);
    }
    if (port < 0) {
        rt_log("movie: no sound port (%08x): movies play silent", port);
        return;
    }
    int grain = 1024, rate = 48000, mode = SCE_AUDIO_OUT_MODE_STEREO;
    for (;;) {
        s_audio_busy = 1;
        __sync_synchronize();
        int played = 0;
        if (s_audio_run) {
            SceAvPlayerFrameInfo fi;
            memset(&fi, 0, sizeof fi);
            if (sceAvPlayerGetAudioData(s_pl, &fi) && fi.pData) {
                int ch = fi.details.audio.channelCount ? fi.details.audio.channelCount : 2;
                int g = fi.details.audio.size ? (int)(fi.details.audio.size / (2u * (unsigned)ch)) : 1024;
                int r = fi.details.audio.sampleRate ? (int)fi.details.audio.sampleRate : 48000;
                int md = ch == 1 ? SCE_AUDIO_OUT_MODE_MONO : SCE_AUDIO_OUT_MODE_STEREO;
                if (g != grain || r != rate || md != mode) {
                    grain = g;
                    rate = r;
                    mode = md;
                    sceAudioOutSetConfig(port, grain, rate, mode);
                }
                if (g_movie.volume != s_audio_vol) {
                    s_audio_vol = g_movie.volume;
                    int vol[2] = {s_audio_vol, s_audio_vol};
                    sceAudioOutSetVolume(port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vol);
                }
                sceAudioOutOutput(port, fi.pData);
                played = 1;
            }
        }
        s_audio_busy = 0;
        if (!played)
            sceKernelDelayThread(2000);
    }
}

static void player_close(void) {
    if (!s_open)
        return;
    copy_stats("closed");
    s_audio_run = 0;
    __sync_synchronize();
    for (int i = 0; i < 200 && s_audio_busy; i++)
        sceKernelDelayThread(1000);
    s_closing = 1;   /* (no more memory for it: one asked for while it closes would be kept, r199o) */
    sceAvPlayerStop(s_pl);
    sceAvPlayerClose(s_pl);
    if (s_nblk > 0) {   /* (build 203) what it did not give back, taken back here */
        uint32_t kb = 0;
        for (int i = 0; i < s_nblk; i++) kb += s_blk[i].size >> 10;
        rt_log("movie: the player closed holding %d pieces of its picture memory (%u KB): taken back", s_nblk, kb);
        while (s_nblk > 0)
            gpu_free(NULL, (void *)s_blk[s_nblk - 1].base);
    }
    s_keep_used = 0;
    s_keep_live = 0;
    s_open = 0;
    s_idx = -1;
    g_movie.have_frame = 0;
}

static int player_open(const char *path, int loop) {
    static int init;
    if (!init) {
        init = 1;
        int r = sceSysmoduleLoadModule(SCE_SYSMODULE_AVPLAYER);
        if (r < 0)
            rt_log("movie: loading the player module: %08x", r);
        glGenTextures(FRAMES, s_tex);
        for (int i = 0; i < FRAMES; i++) {
            glBindTexture(GL_TEXTURE_2D, s_tex[i]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            /* (the texture's own memory goes: its data will be the player's pictures) */
            s_gxm[i] = vglGetGxmTexture(GL_TEXTURE_2D);
            vglFree(vglGetTexDataPointer(GL_TEXTURE_2D));
        }
        plat_thread_create("mvaudio", audio_thread, NULL, 64, 0);
    }
    SceAvPlayerInitData in;
    memset(&in, 0, sizeof in);
    in.memoryReplacement.allocate = mem_alloc;
    in.memoryReplacement.deallocate = mem_free;
    in.memoryReplacement.allocateTexture = gpu_alloc;
    in.memoryReplacement.deallocateTexture = gpu_free;
    in.basePriority = 0xA0;
    in.numOutputVideoFrameBuffers = FRAMES;
    in.autoStart = 1;
    s_pl = sceAvPlayerInit(&in);
    /* (the handle is an address, above 0x80000000 as often as not: only 0 or an SCE error code is a failure) */
    if (s_pl == 0 || ((uint32_t)s_pl & 0xFF000000u) == 0x80000000u) {
        rt_log("movie: sceAvPlayerInit: %08x", (unsigned)s_pl);
        return -1;
    }
    int r = sceAvPlayerAddSource(s_pl, path);
    if (r < 0) {
        rt_log("movie: sceAvPlayerAddSource(%s): %08x", path, r);
        sceAvPlayerClose(s_pl);
        return -1;
    }
    if (loop)
        sceAvPlayerSetLooping(s_pl, 1);
    s_open = 1;
    s_loop = loop;
    s_idx = -1;
    s_frames_seen = 0;
    __sync_synchronize();
    s_audio_run = 1;
    return 0;
}

void movie_render_begin(void) {
    if (!s_open)
        return;
    if (sceAvPlayerIsActive(s_pl)) {
        SceAvPlayerFrameInfo fi;
        memset(&fi, 0, sizeof fi);
        if (sceAvPlayerGetVideoData(s_pl, &fi) && fi.pData) {
            int k = (s_idx + 1) % COPIES;
            int w = (int)fi.details.video.width, h = (int)fi.details.video.height;
            /* The picture is copied out of the player's buffer into one of ours, laid out for the GPU's YUV
               sampling: the GPU finds the colour plane after a luma plane of power-of-two size (512 rows for the
               448-row movies; taking the colours from 64 rows into them shifted every colour up by 128 lines and
               read past the plane's end for the bottom 128), so the copy's planes are power-of-two in both
               directions, the picture in their top-left corner, the rest black. The copies also outlive the
               player's buffer, which it decodes ahead into while the GPU may still be drawing a frame or two
               behind. COPIES of them go round, one per new picture. */
            uint32_t tw = movie_pot((uint32_t)w), th = movie_pot((uint32_t)h);
            uint32_t size = tw * th * 3u / 2u;
            if (size != s_copy_size) {
                if (s_copy_size) {
                    glFinish();
                    for (int i = 0; i < COPIES; i++)
                        vglFree(s_copy[i]);
                }
                s_copy_size = 0;
                int ok = 1;
                for (int i = 0; i < COPIES && ok; i++) {
                    s_copy[i] = vglAlloc(size, VGL_MEM_VRAM);
                    if (!s_copy[i])
                        s_copy[i] = vglAlloc(size, VGL_MEM_RAM);
                    ok = s_copy[i] != NULL;
                    if (ok) {   /* black around the picture: luma 0, colour 128 */
                        memset(s_copy[i], 0, tw * th);
                        memset(s_copy[i] + tw * th, 128, tw * th / 2);
                    }
                }
                if (ok)
                    s_copy_size = size;
                else
                    rt_log("movie: no memory for the picture copies (%u bytes each)", size);
            }
            const uint8_t *src = fi.pData;
            const void *pic = fi.pData;
            uint32_t gw = (uint32_t)w, gh = (uint32_t)h;
            if (s_copy_size == size) {
                uint8_t *dst = s_copy[k];
                uint64_t t0 = rt_now_us();
                if (s_row_dma < 0) {
                    const char *e = getenv("IW_MOVIE_ROWDMA");
                    s_row_dma = e && *e == '1';
                }
                if (tw == (uint32_t)w) {   /* rows the same width: each plane in one go */
                    if (sceDmacMemcpy(dst, src, (uint32_t)w * h) < 0)
                        memcpy(dst, src, (size_t)w * h);
                    if (sceDmacMemcpy(dst + tw * th, src + w * h, (uint32_t)w * h / 2) < 0)
                        memcpy(dst + tw * th, src + w * h, (size_t)w * h / 2);
                } else if (s_row_dma) {
                    for (int y = 0; y < h; y++)
                        if (sceDmacMemcpy(dst + (uint32_t)y * tw, src + (size_t)y * w, (uint32_t)w) < 0)
                            memcpy(dst + (uint32_t)y * tw, src + (size_t)y * w, (size_t)w);
                    for (int y = 0; y < h / 2; y++)
                        if (sceDmacMemcpy(dst + tw * th + (uint32_t)y * tw, src + (size_t)w * h + (size_t)y * w, (uint32_t)w) < 0)
                            memcpy(dst + tw * th + (uint32_t)y * tw, src + (size_t)w * h + (size_t)y * w, (size_t)w);
                } else {
                    for (int y = 0; y < h; y++)
                        memcpy(dst + (uint32_t)y * tw, src + (size_t)y * w, (size_t)w);
                    for (int y = 0; y < h / 2; y++)
                        memcpy(dst + tw * th + (uint32_t)y * tw, src + (size_t)w * h + (size_t)y * w, (size_t)w);
                }
                uint64_t dt = rt_now_us() - t0;
                s_copy_us += dt;
                if (dt > s_copy_max_us)
                    s_copy_max_us = dt;
                s_copy_n++;
                pic = dst;
                gw = tw;
                gh = th;
            }
            sceGxmTextureInitLinear(s_gxm[k], pic, SCE_GXM_TEXTURE_FORMAT_YVU420P2_CSC1, gw, gh, 0);
            sceGxmTextureSetMinFilter(s_gxm[k], SCE_GXM_TEXTURE_FILTER_LINEAR);
            sceGxmTextureSetMagFilter(s_gxm[k], SCE_GXM_TEXTURE_FILTER_LINEAR);
            s_idx = k;
            if (!s_frames_seen++)
                rt_log("movie: first picture %dx%d after %u ms (%s %ux%u)", w, h, (unsigned)((rt_now_us() - s_open_us) / 1000),
                       pic == fi.pData ? "drawn from the player's buffer," : "copied into", gw, gh);
            g_movie.w = w;
            g_movie.h = h;
            g_movie.time_ms = (uint32_t)fi.timeStamp;
            g_movie.have_frame = 1;
            g_movie.state = MV_PLAYING;
        }
        uint64_t t = sceAvPlayerCurrentTime(s_pl);
        if (t)
            g_movie.time_ms = (uint32_t)t;
    } else if (s_frames_seen && !s_loop) {
        if (g_movie.state != MV_ENDED) {
            rt_log("movie: the player finished (%d pictures)", s_frames_seen);
            copy_stats("finished");
        }
        g_movie.state = MV_ENDED;
    }
    if (g_movie.state == MV_LOADING && s_alloc_fail) {
        rt_log("movie: the player has no memory for its pictures: giving up on it");
        g_movie.state = MV_FAILED;
    }
    if (g_movie.state == MV_LOADING && rt_now_us() - s_open_us > 8000000) {
        rt_log("movie: no picture after 8 s: giving up on it");
        g_movie.state = MV_FAILED;
    }
}

unsigned movie_gl_texture(void) { return s_open && s_idx >= 0 ? s_tex[s_idx] : 0; }

#else
/* ------------------------------------------------------------------------------------------------ PC stand-in */
static int s_open, s_loop;
static uint32_t s_dur_ms;
static GLuint s_tex;

static uint32_t mp4_duration_ms(const char *path) {
    void *f = plat_file_open(path);
    if (!f)
        return 0;
    enum { N = 512 * 1024 };
    uint8_t *b = malloc(N);
    long n = b ? plat_file_pread(f, b, N, 0) : 0;
    plat_file_close(f);
    uint32_t ms = 0;
    for (long i = 4; i + 24 < n; i++)
        if (!memcmp(b + i, "mvhd", 4)) {
            const uint8_t *c = b + i + 4;
            uint32_t ts, du;
            if (c[0] == 1) {
                ts = (uint32_t)c[20] << 24 | c[21] << 16 | c[22] << 8 | c[23];
                du = (uint32_t)c[28] << 24 | c[29] << 16 | c[30] << 8 | c[31];
            } else {
                ts = (uint32_t)c[12] << 24 | c[13] << 16 | c[14] << 8 | c[15];
                du = (uint32_t)c[16] << 24 | c[17] << 16 | c[18] << 8 | c[19];
            }
            if (ts)
                ms = (uint32_t)((uint64_t)du * 1000 / ts);
            break;
        }
    free(b);
    return ms;
}

static void player_close(void) {
    s_open = 0;
    g_movie.have_frame = 0;
}

static int player_open(const char *path, int loop) {
    /* (IW_MOVIE_HD_FAIL=1, a test: a movies/hd copy cannot be played, as the Vita's r197e) */
    if (strstr(path, "/hd/") && getenv("IW_MOVIE_HD_FAIL") && atoi(getenv("IW_MOVIE_HD_FAIL"))) {
        rt_log("movie: %s: not played (IW_MOVIE_HD_FAIL)", path);
        return -1;
    }
    s_dur_ms = mp4_duration_ms(path);
    if (!s_dur_ms) {
        rt_log("movie: %s: no duration found", path);
        return -1;
    }
    if (!s_tex) {
        /* IW_MOVIE_STILL=file: a picture of the movie's size (RGBA, rows top first) shown for every movie */
        uint32_t px[4] = {0xFF603010u, 0xFF402008u, 0xFF402008u, 0xFF603010u};
        glGenTextures(1, &s_tex);
        glBindTexture(GL_TEXTURE_2D, s_tex);
        const char *still = getenv("IW_MOVIE_STILL");
        size_t n = (size_t)g_movie_w * (size_t)g_movie_h * 4;
        uint8_t *img = still ? malloc(n) : NULL;
        FILE *f = img ? fopen(still, "rb") : NULL;
        if (f && fread(img, 1, n, f) == n)
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, g_movie_w, g_movie_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
        else
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
        if (f)
            fclose(f);
        free(img);
    }
    rt_log("movie: (PC stand-in: %u ms, no picture or sound)", s_dur_ms);
    s_open = 1;
    s_loop = loop;
    return 0;
}

void movie_render_begin(void) {
    if (!s_open)
        return;
    uint64_t t = (rt_now_us() - s_open_us) / 1000;
    if (t < 150)
        return;
    t -= 150;
    if (s_loop)
        t %= s_dur_ms;
    g_movie.have_frame = 1;
    g_movie.time_ms = (uint32_t)t;
    if (t >= s_dur_ms) {
        if (g_movie.state != MV_ENDED)
            rt_log("movie: the player finished");
        g_movie.state = MV_ENDED;
    } else
        g_movie.state = MV_PLAYING;
}

unsigned movie_gl_texture(void) { return s_open ? s_tex : 0; }
#endif

/* ------------------------------------------------------------------------------------------------ requests */
static int s_full;   /* the movie playing fills the screen (not one of the menus' previews, AFS0_*) */
int movie_gl_fullscreen(void) {
    int st = g_movie.state;
    return s_full && (st == MV_LOADING || st == MV_PLAYING);
}
void movie_render_end(unsigned list_frame) {
    if (g_movie.req_seq == s_taken)
        return;
    movie_lock();
    unsigned seq = g_movie.req_seq;
    if ((int)(list_frame - g_movie.req_frame) < 0) {
        movie_unlock();
        return;   /* made while a later frame was being recorded: after that frame's list */
    }
    int play = g_movie.req_play, loop = g_movie.req_loop;
    char path[256];
    memcpy(path, g_movie.req_path, sizeof path);
    path[sizeof path - 1] = 0;
    movie_unlock();
    s_taken = seq;
    player_close();
    g_movie.have_frame = 0;
    g_movie.time_ms = 0;
    {
        const char *base = path;
        for (const char *q = path; *q; q++)
            if (*q == '/' || *q == '\\' || *q == ':')
                base = q + 1;
        s_full = play && strncmp(base, "AFS0_", 5) != 0;
    }
    if (play) {
        s_open_us = rt_now_us();
#ifdef PLATFORM_VITA
        s_alloc_fail = 0;
        s_closing = 0;
#endif
        g_movie.state = MV_LOADING;
        if (player_open(path, loop) != 0)
            g_movie.state = MV_FAILED;
    } else
        g_movie.state = MV_IDLE;
    __sync_synchronize();
    g_movie.done_seq = seq;
}
