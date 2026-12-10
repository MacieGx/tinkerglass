// SPDX-License-Identifier: AGPL-3.0-or-later
/* DJI's HAL as PC Display uses it (mods/pcdisplay/bridge/dispout.c and hwdec.c, which say where
 * each offset comes from), reduced to one NV12 plane fed from the CPU. */
#include "screen.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <math.h>
#include <unistd.h>
#include "tg_contract.h"
#include "quickkey.h"

#define PANEL_W 1920
#define PANEL_H 1080
#define VIDEO0  4
#define PLANE_MS    200
#define PLANE_TRIES 125                 /* 25 s */
#define BUFS    5

#define FRM_SIZE 0x330
#define U32(p, o) (*(uint32_t *)((uint8_t *)(p) + (o)))
#define PTR(p, o) (*(void **)((uint8_t *)(p) + (o)))
enum { FRM_MEM = 0x20, FRM_FMT = 0x28, FRM_W = 0x38, FRM_H = 0x3c, FRM_STRIDE = 0x40, FRM_LUMA_H = 0x4c,
       FRM_LUMA_SIZE = 0x50, FRM_UV_STRIDE = 0x5c, FRM_UV_OFF = 0x60, FRM_UV_H = 0x68, FRM_UV_SIZE = 0x6c,
       FRM_PLANES = 0xb0, FMT_NV12 = 2 };

typedef struct { const char *name; void *attach, *detach, *rsv; } hal_dev_t;
typedef struct __attribute__((packed)) {
    uint8_t enable, global_alpha, pre_blend, pad0;
    uint32_t alpha;
    uint8_t alg, order, pad1[2];
    uint32_t pos;
    int32_t x, y;
} blend_t;
typedef struct __attribute__((packed)) { uint8_t enable, vfirst, pad[2]; uint32_t type, w, h; } scale_t;
typedef int (*pop_cb_t)(void *inst, int8_t plane, void *fb, void *user);

static struct {
    int (*initialize)(hal_dev_t *);
    int (*device_open)(const char *, void *, void **);
    int (*device_start)(void *, void *);
    int (*device_close)(void *);
    int (*mem_alloc)(void *, void **, uint32_t, uint32_t, uint32_t, uint32_t);
    int (*mem_map)(void *, void **);
    int (*mem_sync)(void *, uint32_t);
    int (*display_open)(void *, void **, uint8_t);
    int (*display_close)(void *, void **);
    int (*aquire_plane)(void *, uint8_t, int8_t *);
    int (*release_plane)(void *, int8_t);
    int (*on_frame_cycle)(void *, int8_t, pop_cb_t, void *);
    int (*push_frame)(void *, int8_t, void *);
    int (*blending_set)(void *, int8_t, void *);
    int (*wait_sync)(void *);
    int (*output)(void *, uint8_t);
    int (*timing_get)(void *, void *);
    int (*timing_set)(void *, void *);
    int (*mode_get)(void *, void *);
    int (*mode_set)(void *, void *);
    int (*c2d_create)(void *, uint8_t *, void **);
    int (*c2d_destroy)(void *, void **);
    int (*c2d_draw)(void *, void *);
    int (*plane_scale)(void *, int8_t, void *);
    int (*c2d_coef)(void *, void *);
} H;

enum { FREE, OURS, QUEUED };
typedef struct { screen_buf_t b; void *fb; int state; uint32_t seq; } buf_t;

static struct {
    void *ion, *dev, *disp;
    int8_t plane;
    buf_t buf[BUFS], *last;             /* last: pushed, so on the panel or next */
    int width, h, v;                    /* h, v: the panel's timing, 0: not known */
    uint32_t mode;                      /* the panel's when we came, MODE_PANEL if it was ours */
    pthread_mutex_t mu;
    screen_stats_t st;
    int lease;
    int scaled;                         /* the plane's scaler is on: off again before it goes back */
} S = { .mu = PTHREAD_MUTEX_INITIALIZER, .lease = -1 };

static int load(void) {
    void *h = dlopen("libduml_hal.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) { fprintf(stderr, "screen: %s\n", dlerror()); return -1; }
#define L(f, n) if (!(*(void **)&H.f = dlsym(h, n))) { fprintf(stderr, "screen: no %s\n", n); return -1; }
    L(initialize, "duss_hal_initialize")
    L(device_open, "duss_hal_device_open")
    L(device_start, "duss_hal_device_start")
    L(device_close, "duss_hal_device_close")
    L(mem_alloc, "duss_hal_mem_alloc")
    L(mem_map, "duss_hal_mem_map")
    L(mem_sync, "duss_hal_mem_sync")
    L(display_open, "duss_hal_display_open")
    L(display_close, "duss_hal_display_close")
    L(aquire_plane, "duss_hal_display_aquire_plane")
    L(release_plane, "duss_hal_display_release_plane")
    L(on_frame_cycle, "duss_hal_display_register_frame_cycle_callback")
    L(push_frame, "duss_hal_display_push_frame")
    L(blending_set, "duss_hal_display_plane_blending_set")
    L(wait_sync, "duss_hal_display_wait_sync_signal")
    L(output, "duss_hal_display_output_ctrl")
    L(timing_get, "duss_hal_display_timing_detail_get")
    L(timing_set, "duss_hal_display_timing_detail_set")
    L(mode_get, "duss_hal_display_timing_get")
    L(mode_set, "duss_hal_display_timing_set")
#undef L
    *(void **)&H.c2d_create = dlsym(h, "duss_hal_2d_create_instance");
    *(void **)&H.c2d_destroy = dlsym(h, "duss_hal_2d_destroy_instance");
    *(void **)&H.c2d_draw = dlsym(h, "duss_hal_2d_draw");
    *(void **)&H.plane_scale = dlsym(h, "duss_hal_display_plane_scale_set");
    *(void **)&H.c2d_coef = dlsym(h, "duss_hal_2d_set_scaler_coef");
    static hal_dev_t devs[4];
    devs[0] = (hal_dev_t){ "/dev/ion0", dlsym(h, "duss_hal_attach_ion_mem"), dlsym(h, "duss_hal_detach_ion_mem"), NULL };
    devs[1] = (hal_dev_t){ "/dev/dji_display", dlsym(h, "duss_hal_attach_disp"), dlsym(h, "duss_hal_detach_disp"), NULL };
    devs[2] = (hal_dev_t){ "/dev/dji_c2d0", dlsym(h, "duss_hal_attach_c2d"), dlsym(h, "duss_hal_detach_c2d"), NULL };
    if (!devs[2].attach) devs[2].name = NULL;
    if (!devs[0].attach || !devs[1].attach) { fprintf(stderr, "screen: HAL devices missing\n"); return -1; }
    int r = H.initialize(devs);
    if (r) fprintf(stderr, "screen: HAL: %d\n", r);
    return r ? -1 : 0;
}

/* ---- the UI above us (core.display's lease, docs/mods.md) ---- */
static char g_lease_path[256], g_ack_path[256];

static int lease_take(void) {
    const char *root = getenv("TG_RUN_ROOT");
    if (!root || !*root) root = TG_PATH_RUN;
    snprintf(g_lease_path, sizeof g_lease_path, "%s/%s", root, TG_FILE_GUI_HIDE);
    snprintf(g_ack_path, sizeof g_ack_path, "%s/%s", root, TG_FILE_GUI_HIDDEN);
    for (int tries = 0; tries < 10; tries++) {
        int fd = open(g_lease_path, O_RDWR | O_CREAT | O_CLOEXEC, 0666);
        if (fd < 0) return -1;
        if (flock(fd, LOCK_EX | LOCK_NB) < 0) { close(fd); return -1; }     /* another app shows its picture */
        struct stat a, b;       /* core.display removes unheld files: is ours still the named one? */
        if (fstat(fd, &a) || stat(g_lease_path, &b) || a.st_ino != b.st_ino || a.st_dev != b.st_dev) { close(fd); continue; }
        char line[64];
        memset(line, ' ', sizeof line);
        /* the joystick pushed up is ours while the UI shows nothing that takes the buttons: the quick bar (quickkey.c) */
        int n = snprintf(line, sizeof line, "%d alpha=255 keys=%d", (int)getpid(), TG_KEY_UP_CODE);
        line[n] = ' '; line[sizeof line - 1] = '\n';
        if (ftruncate(fd, 0) < 0 || pwrite(fd, line, sizeof line, 0) < 0) { close(fd); return -1; }
        for (int i = 0; i < 50; i++) {
            if (access(g_ack_path, F_OK) == 0) { S.lease = fd; quickkey_start(); return 0; }
            usleep(20000);
        }
        unlink(g_lease_path); close(fd);
        return -1;
    }
    return -1;
}

static void lease_give(void) {
    if (S.lease < 0) return;
    quickkey_stop();
    unlink(g_lease_path);
    close(S.lease);
    S.lease = -1;
}

/* ---- the plane ---- */
/* Frames come back in order, but the ones the display skipped do not come back at all: when
 * one returns, everything queued before it is free too. */
static int on_pop(void *inst, int8_t plane, void *fb, void *user) {
    (void)inst; (void)plane; (void)user;
    pthread_mutex_lock(&S.mu);
    for (int i = 0; i < BUFS; i++) {
        if (S.buf[i].fb != fb || S.buf[i].state != QUEUED) continue;
        const uint32_t seq = S.buf[i].seq;
        S.buf[i].state = FREE; S.st.shown++;
        for (int k = 0; k < BUFS; k++)
            if (S.buf[k].state == QUEUED && (int32_t)(S.buf[k].seq - seq) < 0) { S.buf[k].state = FREE; S.st.dropped++; }
        break;
    }
    pthread_mutex_unlock(&S.mu);
    return 0;
}

static int make_buffers(int w, int h) {
    uint32_t zero = 0;
    int r = H.device_open("/dev/ion0", &zero, &S.ion);
    if (!r) r = H.device_start(S.ion, &zero);
    if (r) { fprintf(stderr, "screen: ion: %d\n", r); return -1; }
    const uint32_t stride = (uint32_t)(w + 255) & ~255u, size = (stride * (uint32_t)h * 3 / 2 + 4095) & ~4095u;
    for (int i = 0; i < BUFS; i++) {
        uint8_t *f = calloc(1, FRM_SIZE);
        void *va = NULL;
        if (!f || H.mem_alloc(S.ion, &PTR(f, FRM_MEM), size, 0x80, 0, 0) || H.mem_map(PTR(f, FRM_MEM), &va) || !va) {
            fprintf(stderr, "screen: no memory for buffer %d\n", i); return -1;
        }
        U32(f, FRM_FMT) = FMT_NV12;
        U32(f, FRM_W) = (uint32_t)w; U32(f, FRM_H) = (uint32_t)h;
        U32(f, FRM_STRIDE) = stride; U32(f, FRM_LUMA_H) = (uint32_t)h;
        U32(f, FRM_LUMA_SIZE) = stride * (uint32_t)h;
        U32(f, FRM_UV_STRIDE) = stride; U32(f, FRM_UV_OFF) = stride * (uint32_t)h;
        U32(f, FRM_UV_H) = (uint32_t)h / 2; U32(f, FRM_UV_SIZE) = stride * (uint32_t)h / 2;
        U32(f, FRM_PLANES) = 2;
        S.buf[i] = (buf_t){ { va, (uint8_t *)va + stride * (uint32_t)h, (int)stride }, f, FREE, 0 };
    }
    return 0;
}

/* kHz; pixels: shown, sync from, to, all; skew; rows: the same; flags */
enum { T_WORDS = 13, T_H = 4, T_VSYNC = 7, T_VSYNC_END = 8, T_V = 9 };
static const uint32_t NTSC[T_WORDS] = { 237600, 1920, 2040, 2084, 3465, 0, 1080, 1128, 1130, 1144, 0, 0, 0 };

/* Blank rows are added before the sync: from there to the first row shown it stays 16 */
static int timing_set(int h, int v) {
    uint32_t w[64] = { 0 };
    memcpy(w, NTSC, sizeof NTSC);
    w[T_H] = (uint32_t)h; w[T_V] = (uint32_t)v;
    w[T_VSYNC] = (uint32_t)v - 16; w[T_VSYNC_END] = (uint32_t)v - 14;
    if (H.timing_set(S.disp, w)) return -1;
    S.h = h; S.v = v;
    return 0;
}

/* A timing of one's own makes the panel's mode MODE_OWN, also with the numbers of another mode. DJI's player notes the mode, sets
 * its own and goes back to the one noted: to MODE_OWN without any numbers, 0 Hz. The panel stands still, the media
 * service aborts again and again, and in the end the kernel with it (seen after a video from the Album). So we never
 * leave it like that. */
#define MODE_OWN   1000u
#define MODE_PANEL 0u                   /* the panel's default: it reads as 2026 then, 100 Hz */
static int mode_set(uint32_t mode) { uint32_t w[64] = { mode }; return H.mode_set(S.disp, w); }

static void timing_open(void) {
    uint32_t w[64] = { 0 };
    S.h = S.v = 0;
    S.mode = H.mode_get(S.disp, w) || w[0] == MODE_OWN ? MODE_PANEL : w[0];
    memset(w, 0, sizeof w);
    if (H.timing_get(S.disp, w)) return;
    if (!w[T_H]) {
        fprintf(stderr, "screen: the panel stands still: started again, %d\n", mode_set(MODE_PANEL));
        usleep(200000);
        if (H.timing_get(S.disp, w)) return;
    }
    if (w[0] != NTSC[0] || w[1] != NTSC[1] || w[6] != NTSC[6]) {
        fprintf(stderr, "screen: unknown timing: %u kHz, %u of %u, %u of %u\n", w[0], w[1], w[T_H], w[6], w[T_V]);
        return;
    }
    /* near 59.94 Hz: DJI's, or ours from a run that was killed; 50 Hz with our blanking: ours. Else 100 Hz, the panel's own */
    const double hz = NTSC[0] * 1e3 / ((double)w[T_H] * w[T_V]);
    if ((fabs(hz - 59.94) < 0.6 || fabs(hz - 50) < 0.5) && w[T_VSYNC] + 16 == w[T_V]) { S.h = (int)w[T_H]; S.v = (int)w[T_V]; return; }
    timing_set((int)NTSC[T_H], (int)NTSC[T_V]);
}

int screen_timing(int *h, int *v) { *h = S.h; *v = S.v; return S.h ? 0 : -1; }

int screen_stop(int h, int v) {
    H.wait_sync(S.disp);
    return H.output(S.disp, 0) || timing_set(h, v) ? -1 : 0;
}

int screen_start(void) {
    int r = -1;
    for (int i = 0; i < 5 && (r = H.output(S.disp, 1)) != 0; i++) usleep(2000);
    if (r) fprintf(stderr, "screen: the panel does not start again: %d\n", r);
    return r ? -1 : 0;
}

int screen_open(int w, int h, int (*wait)(void)) {
    S.width = w;
    if (load() < 0 || make_buffers(w, h) < 0) return -1;
    if (lease_take() < 0) { fprintf(stderr, "screen: no tinkerglass session, or another app has the screen\n"); return -1; }
    uint32_t zero = 0;
    int r = H.device_open("/dev/dji_display", &zero, &S.dev);
    if (!r) r = H.display_open(S.dev, &S.disp, 0);
    /* DJI's liveview keeps the plane for some seconds after the link with an aircraft is gone */
    int tries = 0;
    do {
        S.plane = VIDEO0;
        if (!r) r = H.aquire_plane(S.disp, 6, &S.plane);
        if (!r || !S.disp || ++tries > PLANE_TRIES || !wait()) break;
        r = 0;
        usleep(PLANE_MS * 1000);
    } while (1);
    if (tries) fprintf(stderr, "screen: waited %.1f s for the video plane\n", tries * PLANE_MS / 1e3);
    if (r || S.plane != VIDEO0) { fprintf(stderr, "screen: video plane: %d (in use?)\n", r); S.plane = -1; return -1; }
    blend_t b = { .enable = 1, .global_alpha = 1, .alpha = 255, .x = ((PANEL_W - w) / 2) & ~1, .y = ((PANEL_H - h) / 2) & ~1 };
    if ((r = H.blending_set(S.disp, S.plane, &b)) || (r = H.on_frame_cycle(S.disp, S.plane, on_pop, NULL))) {
        fprintf(stderr, "screen: plane setup: %d\n", r); return -1;
    }
    timing_open();
    return 0;
}

screen_buf_t *screen_get(void) {
    screen_buf_t *b = NULL;
    pthread_mutex_lock(&S.mu);
    for (int i = 0; i < BUFS && !b; i++)
        if (S.buf[i].state == FREE) { S.buf[i].state = OURS; b = &S.buf[i].b; }
    pthread_mutex_unlock(&S.mu);
    return b;
}

void screen_put_back(screen_buf_t *b) {
    pthread_mutex_lock(&S.mu);
    ((buf_t *)b)->state = FREE;
    pthread_mutex_unlock(&S.mu);
}

int screen_push(screen_buf_t *sb) {
    buf_t *b = (buf_t *)sb;
    H.mem_sync(PTR(b->fb, FRM_MEM), 1);
    pthread_mutex_lock(&S.mu);
    b->state = QUEUED; b->seq = S.st.pushed++; S.last = b;
    pthread_mutex_unlock(&S.mu);
    int r = H.push_frame(S.disp, S.plane, b->fb);
    if (r) {
        if (S.st.errors++ < 5) fprintf(stderr, "screen: push: %d\n", r);
        screen_put_back(sb);
    }
    return r ? -1 : 0;
}

screen_buf_t *screen_front(void) {
    pthread_mutex_lock(&S.mu);
    buf_t *b = S.last;
    pthread_mutex_unlock(&S.mu);
    return b ? &b->b : NULL;
}

void screen_rows(screen_buf_t *b, int row0, int row1) {
    for (int r = row0; r < row1; r++) {
        for (int k = 0; k < (r & 1 ? 1 : 2); k++) {
            const uint8_t *p = k ? b->uv + (size_t)b->stride * (r / 2) : b->y + (size_t)b->stride * r;
            for (int x = 0; x < S.width; x += 64) __asm__ volatile("dc cvac, %0" :: "r"(p + x));
        }
    }
    __asm__ volatile("dsb sy");
}

int screen_vsync(void) { return H.wait_sync(S.disp) ? -1 : 0; }

void screen_stats(screen_stats_t *s) {
    pthread_mutex_lock(&S.mu);
    *s = S.st;
    pthread_mutex_unlock(&S.mu);
}

/* ---- the 2D engine (C2D): scaling a doubled field instead of the CPU ----
 * Its command and the frame descriptor: ~/goggles-fw/analog-tools/c2d/notes.md (from DJI's HAL and its display sink, which
 * scales the O4 picture with it). Measured 2026-12-10: a whole doubled field 640x480 to 1440x1080 in 1.4 ms, about 0.1 ms of
 * the calling thread's CPU a job whatever its size; the output window needs an even height inside its frame; a filter
 * reads nothing outside its crop, so slices are scaled with an overlap into a scratch frame and their middle copied 1:1
 * (exact) into the picture: that gave the whole job's bytes. */
enum { CMD_SIZE = 0x100, CMD_PLANE0_ON = 0x05, CMD_CAPS = 0x08, CMD_CROP = 0x0c, CMD_SRC = 0x38, CMD_DST_WIN = 0x7c,
       CMD_OUT_FMT = 0x8c, CMD_OWN_LAYOUT = 0xb8, CMD_OUT = 0xc0, CMD_STATUS = 0xc8, CAP_SCALE = 2, CAP_CROP = 4,
       FRM_Y_OFF = 0x44 };
static struct { void *dev, *inst, *inst2; uint8_t *src_f, *scr_f; screen_c2d_t src; int scr_h, rows; uint32_t jobs, fails; } C;

static uint8_t *c2d_frame(int w, int h, uint8_t **va, int *stride) {
    const uint32_t st = (uint32_t)(w + 255) & ~255u, size = (st * (uint32_t)h * 3 / 2 + 4095) & ~4095u;
    uint8_t *f = calloc(1, FRM_SIZE);
    void *p = NULL;
    if (!f || H.mem_alloc(S.ion, &PTR(f, FRM_MEM), size, 0x80, 0, 0) || H.mem_map(PTR(f, FRM_MEM), &p) || !p) { free(f); return NULL; }
    U32(f, FRM_FMT) = FMT_NV12;
    U32(f, FRM_W) = (uint32_t)w; U32(f, FRM_H) = (uint32_t)h;
    U32(f, FRM_STRIDE) = st; U32(f, FRM_LUMA_H) = (uint32_t)h; U32(f, FRM_LUMA_SIZE) = st * (uint32_t)h;
    U32(f, FRM_UV_STRIDE) = st; U32(f, FRM_UV_OFF) = st * (uint32_t)h;
    U32(f, FRM_UV_H) = (uint32_t)h / 2; U32(f, FRM_UV_SIZE) = st * (uint32_t)h / 2;
    U32(f, FRM_PLANES) = 2;
    *va = p; *stride = (int)st;
    return f;
}

/* The engine's own filter is a soft windowed sinc. Its table (mode 2, measured 2026-12-10 with DJI's c2d_ut layout): u32 2,
 * u32 0 (int32 weights; 1 = float), then 128 rows of 11 int32 in 1/1024 (a single weight must stay below 1024): rows 0-31
 * luma across, 32-63 chroma across, 64-95 luma down, 96-127 chroma down. The engine places output pixel o at
 * x = o * in / out, row p is used for the fraction p / 32 of it and weight j for source pixel floor(x) + 5 - j.
 * Filled here with picture.c's Catmull-Rom at its centre-aligned positions. */
static void c2d_rows(int32_t (*t)[11], double scale, int shift) {
    const double d = 0.5 / scale - 0.5 + shift;
    for (int p = 0; p < 32; p++) {
        const double f = p / 32.0 + d, k0 = floor(f), u = f - k0;
        const double w[4] = { -0.5 * u * (1 - u) * (1 - u), 1 - 2.5 * u * u + 1.5 * u * u * u,
                              0.5 * u * (1 + 4 * u - 3 * u * u), -0.5 * u * u * (1 - u) };
        int iw[4], sum = 0;
        for (int i = 0; i < 4; i++) sum += iw[i] = (int)lround(w[i] * 1024);
        iw[u < 0.5 ? 1 : 2] += 1024 - sum;
        memset(t[p], 0, sizeof t[p]);
        for (int i = 0; i < 4; i++) {
            const int j = 5 - ((int)k0 - 1 + i);
            if (j >= 0 && j < 11) t[p][j] = iw[i] > 1023 ? 1023 : iw[i];
        }
    }
}

/* shift: the rows of the crop above the first one the output starts at (C2D_TOP for the second instance) */
static int c2d_filter(void *inst, double across, double down, int shift) {
    static struct { uint32_t mode, flt; int32_t t[128][11]; } tab;
    tab.mode = 2; tab.flt = 0;
    c2d_rows(tab.t, across, 0); c2d_rows(tab.t + 32, across, 0);
    c2d_rows(tab.t + 64, down, shift); c2d_rows(tab.t + 96, down, shift);
    return H.c2d_coef ? H.c2d_coef(inst, &tab) : -1;
}

static void c2d_clean(void) {
    /* the picture buffers may hold lines the CPU wrote: out of the cache now, or a later eviction would overwrite what the
     * engine writes */
    for (int i = 0; i < BUFS; i++) {
        const size_t n = (size_t)S.buf[i].b.stride * 1080u * 3u / 2u;
        for (size_t o = 0; o < n; o += 64) __asm__ volatile("dc civac, %0" :: "r"(S.buf[i].b.y + o));
    }
    __asm__ volatile("dsb sy");
}
void screen_c2d_clean(void) { c2d_clean(); }

screen_c2d_t *screen_c2d_open(int src_w, int src_h, int scratch_h) {
    uint32_t zero[4] = { 0 };
    uint8_t cfg[3] = { 0, 1, 0 };       /* blocking, as DJI's display sink */
    if (!H.c2d_create || !S.ion) return NULL;
    if (H.device_open("/dev/dji_c2d0", zero, &C.dev) || H.c2d_create(C.dev, cfg, &C.inst) || H.c2d_create(C.dev, cfg, &C.inst2)) {
        fprintf(stderr, "screen: no 2D engine\n"); return NULL;
    }
    uint8_t *va, *sva; int st, sst;
    if (!(C.src_f = c2d_frame(src_w, src_h, &va, &st)) || !(C.scr_f = c2d_frame(PANEL_W > S.width ? S.width : PANEL_W, scratch_h, &sva, &sst))) {
        fprintf(stderr, "screen: no memory for the 2D engine\n"); return NULL;
    }
    (void)sva; (void)sst;
    C.scr_h = scratch_h;
    C.src = (screen_c2d_t){ va, va + (size_t)st * (size_t)src_h, st, src_w, src_h };
    c2d_clean();
    return &C.src;
}

static int c2d_job(void *inst, uint8_t *src_f, int src_w, int sy, int sh, uint8_t *dst_template, int dst_w, int dst_h, int dy, int dh) {
    uint8_t c[CMD_SIZE] = { 0 }, out[FRM_SIZE];
    memcpy(out, dst_template, FRM_SIZE);    /* the window placed by the plane offsets, in a copy: the panel may be using it */
    const uint32_t st = U32(out, FRM_STRIDE);
    U32(out, FRM_Y_OFF) = (uint32_t)dy * st;
    U32(out, FRM_UV_OFF) = ((uint32_t)dst_h + (uint32_t)dy / 2u) * st;
    c[CMD_PLANE0_ON] = 1;
    U32(c, CMD_CAPS) = (uint32_t)((src_w != dst_w || sh != dh ? CAP_SCALE : 0) | CAP_CROP);
    U32(c, CMD_CROP + 4) = (uint32_t)sy; U32(c, CMD_CROP + 8) = (uint32_t)src_w; U32(c, CMD_CROP + 12) = (uint32_t)sh;
    PTR(c, CMD_SRC) = src_f;
    U32(c, CMD_DST_WIN + 8) = (uint32_t)dst_w; U32(c, CMD_DST_WIN + 12) = (uint32_t)dh;
    U32(c, CMD_OUT_FMT) = FMT_NV12;
    c[CMD_OWN_LAYOUT] = 1;
    PTR(c, CMD_OUT) = out;
    C.jobs++;
    const int r = H.c2d_draw(inst, c);
    if (r || U32(c, CMD_STATUS)) { if (C.fails++ < 5) fprintf(stderr, "screen: 2D job: %d %u\n", r, U32(c, CMD_STATUS)); return -1; }
    return 0;
}

static int c2d_prepare(int rows, int sa, int sb_) {
    /* the CPU wrote these source rows: out of its cache */
    for (int r = sa; r < sb_; r++) {
        const uint8_t *py = C.src.y + (size_t)C.src.stride * (size_t)r, *pc = C.src.uv + (size_t)C.src.stride * (size_t)(r / 2);
        for (int x = 0; x < C.src.w; x += 64) { __asm__ volatile("dc cvac, %0" :: "r"(py + x)); if (!(r & 1)) __asm__ volatile("dc cvac, %0" :: "r"(pc + x)); }
    }
    __asm__ volatile("dsb sy");
    if (rows != C.rows) {               /* the down scale follows the field's height */
        const double across = (double)S.width / C.src.w, down = 1080.0 / rows;
        const int r = c2d_filter(C.inst, across, down, 0) || c2d_filter(C.inst2, across, down, C2D_TOP);
        fprintf(stderr, "screen: the 2D engine's filter for %d rows: %s\n", rows, r ? "its own" : "Catmull-Rom");
        if (r) return -1;
        C.rows = rows;
    }
    U32(C.src_f, FRM_H) = (uint32_t)rows;   /* the crop's frame: as tall as the doubled field */
    return 0;
}

int screen_c2d_slice(screen_buf_t *sb, int rows, int sa, int sb_, int a, int n) {
    buf_t *b = (buf_t *)sb;
    const int w = S.width, dn = (sb_ - sa) * 1080 / rows, off = (a - sa) * 1080 / rows, dy = a * 1080 / rows, on = n * 1080 / rows;
    if (dn > C.scr_h || c2d_prepare(rows, sa, sb_)) return -1;
    if (c2d_job(C.inst, C.src_f, C.src.w, sa, sb_ - sa, C.scr_f, w, C.scr_h, 0, dn)) return -1;
    return c2d_job(C.inst, C.scr_f, w, off, on, b->fb, w, 1080, dy, on);
}

/* Straight into the picture: the crop starts C2D_TOP rows above a (none for a = 0) and the second instance's table reads
 * that much lower, so the window starts at a's first row; its last rows, from a crop that ends too early, lie in the next
 * slice's place and are overwritten by it before the panel gets there. */
int screen_c2d_direct(screen_buf_t *sb, int rows, int a, int crop) {
    buf_t *b = (buf_t *)sb;
    const int sa = a ? a - C2D_TOP : 0, dy = a * 1080 / rows, dh = crop * 1080 / rows;
    if (dy + dh > 1080 || sa + crop > rows || c2d_prepare(rows, sa, sa + crop)) return -1;
    return c2d_job(a ? C.inst2 : C.inst, C.src_f, C.src.w, sa, crop, b->fb, S.width, 1080, dy, dh);
}

/* The plane's own scaler, as DJI's liveview display sink uses it (enable 1, vertical first 1, type 0, the size shown):
 * not in /proc/display/feature, but there. */
int screen_plane_scale(int src_w, int src_h, int out_w, int out_h, int type) {
    if (!H.plane_scale || S.plane < 0) return -1;
    pthread_mutex_lock(&S.mu);
    for (int i = 0; i < BUFS; i++) {
        uint8_t *f = S.buf[i].fb;
        U32(f, FRM_W) = (uint32_t)src_w; U32(f, FRM_H) = (uint32_t)src_h; U32(f, FRM_LUMA_H) = (uint32_t)src_h;
        U32(f, FRM_UV_H) = (uint32_t)src_h / 2;
    }
    S.width = src_w;
    pthread_mutex_unlock(&S.mu);
    blend_t b = { .enable = 1, .global_alpha = 1, .alpha = 255, .x = ((PANEL_W - out_w) / 2) & ~1, .y = ((PANEL_H - out_h) / 2) & ~1 };
    int r = H.blending_set(S.disp, S.plane, &b);
    scale_t s = { 1, 1, { 0, 0 }, (uint32_t)type, (uint32_t)out_w, (uint32_t)out_h };
    if (!r) r = H.plane_scale(S.disp, S.plane, &s);
    if (!r) S.scaled = 1;
    fprintf(stderr, "screen: the plane scales %dx%d to %dx%d (type %d): %d\n", src_w, src_h, out_w, out_h, type, r);
    return r ? -1 : 0;
}

void screen_c2d_stats(uint32_t *jobs, uint32_t *fails) { *jobs = C.jobs; *fails = C.fails; }

void screen_close(void) {
    if (S.disp) {
        if (S.h && mode_set(S.mode)) fprintf(stderr, "screen: the panel keeps our timing\n");
        if (S.scaled) { scale_t off = { 0 }; H.plane_scale(S.disp, S.plane, &off); S.scaled = 0; }
        if (S.plane >= 0) H.release_plane(S.disp, S.plane);
        H.display_close(S.dev, &S.disp);
    }
    if (C.inst) H.c2d_destroy(C.dev, &C.inst);
    if (C.inst2) H.c2d_destroy(C.dev, &C.inst2);
    if (C.dev) H.device_close(C.dev);
    C.inst = C.inst2 = C.dev = NULL;
    if (S.dev) H.device_close(S.dev);
    S.disp = S.dev = NULL;
    lease_give();
}
