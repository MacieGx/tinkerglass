// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * analog_view: analog video from the goggles' own radio on the panels.
 *
 *   radio thread    samples from USB into a ring                             radio.c
 *   cleaning thread the receiver's DC offset, 1 ms at a time                 offset.c
 *   main thread     FM and video decoding, line by line                      fm_cvbs_demod.c
 *   scaler thread   each line into the panel-sized picture as it comes in,   picture.c
 *                   right into the one that is on the panel
 *   pacing thread   the panel's refresh, kept just behind those lines         pace.h
 *   display         VIDEO0 plane below the stock UI                          screen.c
 */
#include <fcntl.h>
#include <getopt.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "alog.h"
#include "antenna.h"
#include "fm_cvbs_demod.h"
#include "load.h"
#include "offset.h"
#include "pace.h"
#include "picture.h"
#include "radio.h"
#include "scan.h"
#include "screen.h"
#include "service.h"
#include "stats.h"
#include "tg_contract.h"


/* Ahead of the goggles' other programs, which keep all four cores busy: with normal priority half of a
 * field's time went by waiting for a core. Below the radio's thread (radio.c); together the threads
 * need less than two cores. */
static void first_in_line(int prio) {
    const struct sched_param sp = { .sched_priority = prio };
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0) setpriority(PRIO_PROCESS, 0, -10);
}

static volatile int g_exit, g_sig;
static void on_signal(int s) { g_sig = s; g_exit = 1; }

/* ---- decoder → scaler: fields that are still growing ---- */
#define FIELDS 3
static struct {
    pthread_mutex_t mu; pthread_cond_t cv;
    field_t f[FIELDS];
    unsigned begun, taken;      /* fields started by the decoder / finished by the scaler */
    int lines[FIELDS];          /* decoded so far */
    uint64_t t_us[FIELDS];      /* when the last of them arrived */
    int state[FIELDS];          /* GROWING, SHOW, or DROP */
    int clear[FIELDS];          /* SHOW: a clear picture */
    int quit;
} P = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };
enum { GROWING, SHOW, DROP };

static struct { unsigned shown, no_buffer, late; uint64_t lat_sum, lat_max, scale_us; } g_out;

/* What the scaler thread adds for the log's window, once per field */
static struct {
    pthread_mutex_t mu;
    mma_t scale, push, lat, chunks, cache;      /* chunks: row batches per field; cache: ms in screen_rows per field */
    unsigned chased, whole;             /* fields written into the picture on the panel / pushed whole */
    unsigned torn, held;                /* lines of the grain filter, since the start */
    uint64_t first_us;                  /* the first picture on the plane */
} SS = { .mu = PTHREAD_MUTEX_INITIALIZER };

/* ---- the panel's refresh (pace.h) ---- */
static struct {
    pthread_mutex_t mu;
    pace_t p;
    int on, quit;               /* on: the panel can follow */
    unsigned sets, n, tears; double sum, max;           /* of the rows: from the radio to the panel */
} G = { .mu = PTHREAD_MUTEX_INITIALIZER };

/* The log's window of what the pacing counts, under G.mu */
static struct {
    mma_t wait, panel;                  /* per chunk of rows: until the panel shows them; radio to panel (as G.sum) */
    unsigned tears, vsyncs, vsync_resets, vsync_fails;
} GW;

#define STARTS 4
#define SYNCS  7
static void pace_now(void) {
    int h, v, ok = 0, tries = 0;
    double missed = 0, first = 0, t[SYNCS];
    const uint64_t began = now_us();
    pthread_mutex_lock(&G.mu);
    h = G.p.h1; v = G.p.v1;
    const double at = G.p.at, T = h * (double)v / PACE_PIXELS, warm = G.p.warm;
    pthread_mutex_unlock(&G.mu);
    do {
        int h0, v0;
        screen_timing(&h0, &v0);
        const double takes = h0 * (double)v0 / PACE_PIXELS + (h == h0 && v == v0 ? SCREEN_START : SCREEN_START_NEW);
        ok = screen_stop(h, v) == 0;
        const double soon = (double)now_us() + 300 + takes, start = at + ceil((soon - at) / T) * T - takes;
        for (double d; (d = start - (double)now_us()) > 0;) if (d > 200) usleep((useconds_t)(d - 100));
        ok = screen_start() == 0 && ok;
        int n = 0;
        screen_vsync();                 /* the first one is not always one */
        for (int i = 0; ok && i < 2 * SYNCS && n < SYNCS; i++) if (screen_vsync() == 0) t[n++] = (double)now_us();
        ok = ok && n == SYNCS;
        if (ok) missed = pace_missed(at, T, t, n);
        if (!tries) first = missed;
    } while (++tries < STARTS && ok && (missed < -PACE_EARLY || missed > PACE_LATER));
    pthread_mutex_lock(&G.mu);
    pace_set(&G.p);
    G.on = ok; G.sets += (unsigned)tries;
    pthread_mutex_unlock(&G.mu);
    fprintf(stderr, "panel: %dx%d, %.2f Hz, after %d tries, off by %.1f ms (at first %.1f), camera to slow down by %.1f ppm%s\n", h, v, 1e6 / T, tries, missed / 1e3, first / 1e3, warm * 1e6, ok ? "" : ", failed");
    alog("panel_set", "ok=%d h=%d v=%d tries=%d hz=%.2f missed_ms=%.1f first_ms=%.1f warm_ppm=%.1f took_ms=%d", ok, h, v, tries, 1e6 / T, missed / 1e3, first / 1e3, warm * 1e6, (int)((now_us() - began) / 1000));
}

static void *pacer(void *arg) {
    (void)arg;
    first_in_line(7);
    for (;;) {
        pthread_mutex_lock(&G.mu);
        const int on = G.on, quit = G.quit, due = G.p.due;
        pthread_mutex_unlock(&G.mu);
        if (quit) return NULL;
        if (on && due) pace_now();
        if (!on) { usleep(20000); continue; }
        if (screen_vsync() < 0) {
            pthread_mutex_lock(&G.mu); GW.vsync_fails++; pthread_mutex_unlock(&G.mu);
            usleep(20000);
            continue;
        }
        const double t = (double)now_us();
        pthread_mutex_lock(&G.mu);
        const double was = G.p.vsync;
        pace_vsync(&G.p, t);
        GW.vsyncs++; GW.vsync_resets += was > 0 && G.p.vsync == t;
        pthread_mutex_unlock(&G.mu);
    }
}

/* The skew belongs to the goggles, not to the camera: it is kept next to the status file */
static char g_clock[300];
static skew_t g_skew;                   /* the cleaner's */
static unsigned g_seconds;              /* measured */

static void clock_read(void) {
    double ppm;
    FILE *f = g_clock[0] ? fopen(g_clock, "r") : NULL;
    const int good = f && fscanf(f, "skew_ppm=%lf", &ppm) == 1 && fabs(ppm) * 1e-6 < PACE_SKEW_MAX;
    if (f) fclose(f);
    if (good) skew_init(&g_skew, ppm * 1e-6, SKEW_KNOWN); else skew_init(&g_skew, PACE_SKEW, SKEW_GUESS);
}

static void clock_frame(const radio_frame_t *r) {
    if (r->u.h.lost) skew_gap(&g_skew);
    if (!skew_frame(&g_skew, r->u.h.n * 1e6 / RADIO_RATE, (double)r->t_us)) return;
    pthread_mutex_lock(&G.mu);
    G.p.skew = skew_now(&g_skew);
    g_seconds++;
    pthread_mutex_unlock(&G.mu);
}

/* Once a second */
static void clock_keep(void) {
    static unsigned next = 15;          /* s: good to 0.3 ppm by then */
    static int off;
    char tmp[320];
    pthread_mutex_lock(&G.mu);
    const pace_t p = G.p;
    const unsigned s = g_seconds;
    pthread_mutex_unlock(&G.mu);
    if (p.off && !off) { off = 1; fprintf(stderr, "panel: %.1f ms ahead, given up: whole fields from now on\n", p.ahead / 1e3); alog("panel_off", "ahead_ms=%.1f sets=%d", p.ahead / 1e3, p.sets); }
    if (s < next || !g_clock[0]) return;
    next = s + 60;
    fprintf(stderr, "panel: skew %.2f ppm, field %.3f us, rows %.1f ms ahead\n", p.skew * 1e6, p.field, p.ahead / 1e3);
    alog("panel_skew", "skew_ppm=%.2f field_us=%.3f ahead_ms=%.1f measured_s=%u", p.skew * 1e6, p.field, p.ahead / 1e3, s);
    snprintf(tmp, sizeof tmp, "%s.tmp", g_clock);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    const int good = fprintf(f, "skew_ppm=%.2f\n", p.skew * 1e6) > 0;
    if (fclose(f) == 0 && good) rename(tmp, g_clock);
}

/* With a clear picture the panel can follow it. Otherwise whole fields, as they are done. */
static int g_follow;

/* Picture rows whose source lines are all there (text: and one more) */
static int rows_ready(const field_t *f, int lines, int complete) {
    if (complete || lines >= f->h) return PIC_H;
    double frame_line = (lines - 3) * 2 + 0.5 + (f->lower ? 1 : 0);
    int chroma = (int)floor(frame_line * (PIC_H / 2) / (2 * f->h) - 0.5);
    return chroma < 0 ? 0 : chroma * 2 > PIC_H ? PIC_H : chroma * 2;
}

static void show_black(void) {
    screen_buf_t *b = screen_get();
    if (!b) return;
    memset(b->y, 16, (size_t)b->stride * PIC_H);
    memset(b->uv, 128, (size_t)b->stride * PIC_H / 2);
    screen_push(b);
}

static void *scaler(void *arg) {
    (void)arg;
    static scaler_t s;
    static calm_t calm;
    first_in_line(4);
    for (;;) {
        pthread_mutex_lock(&P.mu);
        while (P.taken == P.begun && !P.quit) pthread_cond_wait(&P.cv, &P.mu);
        const int quit = P.quit;
        const unsigned i = P.taken % FIELDS;
        pthread_mutex_unlock(&P.mu);
        if (quit) return NULL;

        field_t *f = &P.f[i];
        picture_begin(&s, f);
        screen_buf_t *b = NULL;
        int lines = 0, rows = 0, state, chunks = 0;
        uint64_t busy = 0, cache = 0;
        pthread_mutex_lock(&G.mu);
        const int follow = G.on && !G.p.off && __atomic_load_n(&g_follow, __ATOMIC_RELAXED);
        const int chase = follow && G.p.set && (f->h == 288) == (pace_period(&G.p) > 18000);
        pace_begin(&G.p);
        if (!follow) G.p.n = 0;
        pthread_mutex_unlock(&G.mu);
        if (chase) b = screen_front();
        do {
            pthread_mutex_lock(&P.mu);
            while (P.lines[i] == lines && P.state[i] == GROWING && !P.quit) pthread_cond_wait(&P.cv, &P.mu);
            const int have = P.lines[i];
            const uint64_t came = P.t_us[i];
            state = P.quit ? DROP : P.state[i];
            pthread_mutex_unlock(&P.mu);
            if (state == DROP) break;
            if (!b && !(b = screen_get())) { g_out.no_buffer++; state = DROP; }
            const uint64_t t0 = now_us();
            if (b) {
                /* a few lines at a time: their scaled copies are still in the cache when used */
                for (int l = lines; l < have || (state == SHOW && rows < PIC_H);) {
                    const int e = l + 8 < have ? l + 8 : have;
                    field_calm(&calm, f, l, e);
                    picture_across(&s, f, l, e);
                    l = e;
                    const int r = rows_ready(f, l, state == SHOW && l >= have);
                    if (r > rows) {
                        picture_down(&s, f, b->y, b->uv, b->stride, rows, r);
                        const uint64_t c0 = chase ? now_us() : 0;
                        if (chase) screen_rows(b, rows, r);
                        chunks++;
                        if (follow) {
                            const double t = (double)now_us();
                            if (chase) cache += (uint64_t)t - c0;
                            pthread_mutex_lock(&G.mu);
                            if (G.p.vsync > 0) {
                                const double w = pace_rows(&G.p, rows, t), all = t - (double)came + w;
                                if (chase) {
                                    if (w > pace_period(&G.p) - 2000) { G.tears++; GW.tears++; }
                                    G.n++; G.sum += all; if (all > G.max) G.max = all;
                                    mma_add(&GW.wait, w / 1e3); mma_add(&GW.panel, all / 1e3);
                                }
                            }
                            pthread_mutex_unlock(&G.mu);
                        }
                        rows = r;
                    }
                }
            }
            lines = have;
            busy += now_us() - t0;
        } while (state == GROWING);

        if (follow && state == SHOW && P.clear[i]) {
            pthread_mutex_lock(&G.mu);
            pace_end(&G.p);
            pthread_mutex_unlock(&G.mu);
        }
        if (chase) {
            if (state == SHOW) {
                g_out.shown++; g_out.scale_us += busy;
                pthread_mutex_lock(&SS.mu);
                mma_add(&SS.scale, (double)busy / 1e3); mma_add(&SS.chunks, chunks); mma_add(&SS.cache, (double)cache / 1e3);
                SS.chased++;
                if (!SS.first_us) SS.first_us = now_us();
                SS.torn = calm.torn_lines; SS.held = calm.held_lines;
                pthread_mutex_unlock(&SS.mu);
            }
        } else if (b && state == SHOW) {
            const uint64_t p0 = now_us();
            const int ok = screen_push(b) == 0;
            const uint64_t p1 = now_us(), lat = p1 - f->t_us;
            if (ok) { g_out.shown++; g_out.lat_sum += lat; if (lat > g_out.lat_max) g_out.lat_max = lat; }
            g_out.scale_us += busy;
            pthread_mutex_lock(&SS.mu);
            mma_add(&SS.scale, (double)busy / 1e3); mma_add(&SS.push, (double)(p1 - p0) / 1e3);
            mma_add(&SS.chunks, chunks);
            SS.whole++;
            if (ok) { mma_add(&SS.lat, (double)lat / 1e3); if (!SS.first_us) SS.first_us = p1; }
            SS.torn = calm.torn_lines; SS.held = calm.held_lines;
            pthread_mutex_unlock(&SS.mu);
        } else if (b) screen_put_back(b);
        pthread_mutex_lock(&P.mu);
        /* a field we gave up on (no buffer) may still be growing: it is ours until it ends */
        while (P.state[i] == GROWING && !P.quit) pthread_cond_wait(&P.cv, &P.mu);
        P.taken++;
        pthread_mutex_unlock(&P.mu);
    }
}

/* ---- decoding ---- */
static fm_cvbs_demod_t D;
static struct {
    field_t *f; unsigned slot; int lines;       /* the field being decoded; NULL: nobody wants it */
    parity_t parity;
    uint32_t hsync0;                            /* the decoder's line sync count when it began */
    unsigned jumps, steps;                      /* noise(), of this field */
    unsigned fields, synced;
    uint64_t busy, t_us;                        /* t_us: when what is being decoded arrived */
} V;

/* What the main thread counts for the log's window */
static struct {
    mma_t dec_ms, lines;                /* per field */
    unsigned fields, synced, hlocked, hloss, short_fields, queue_max;
    double missing;
    uint64_t fbusy, mark;               /* decoding time of the field being decoded; where the last piece began */
    int prev_hlock;
} W;
static col_acc_t CA;                    /* the colour burst, line by line, for the window */
static stat_col_t g_col;                /* the last window's, for the status file (main thread) */

/* Where the camera's fields begin, in the radio's samples: the decoder knows a line's begin to a fraction of one */
static struct { uint64_t samples; double at[2]; int have, done, pal; rate_t r; } K;

static void camera_rate(void) {
    if (K.done || D.cur_line < 30 || !D.hsync_locked) return;
    K.done = 1;
    const int pal = D.out_h == 288;
    const double line = RADIO_RATE / (pal ? 15625.0 : 15734.2657);
    if (pal != K.pal) {                 /* the camera was switched: nothing of the other standard fits */
        K.pal = pal; K.have = 0; K.r.n = 0;
        pthread_mutex_lock(&G.mu);
        pace_new(&G.p);
        G.p.set = 0;
        pthread_mutex_unlock(&G.mu);
    }
    const double at = (double)(K.samples - (uint64_t)D.ph_pend_n) - (D.vb_len - (double)D.line_start) - D.cur_line * line;
    if (K.have == 2) {
        const double d = at - K.at[0];
        if (fabs(d / ((pal ? 625 : 525) * line) - 1) < 0.005) rate_pair(&K.r, d);
    } else K.have++;
    K.at[0] = K.at[1]; K.at[1] = at;
    double field, warm;
    if (K.r.n % 8 || !rate_now(&K.r, &field, &warm)) return;
    pthread_mutex_lock(&G.mu);
    G.p.field = field * 1e6 / RADIO_RATE;
    G.p.warm = warm;
    pthread_mutex_unlock(&G.mu);
}

static void field_begin(void) {
    K.done = 0;
    memset(D.line_color, 0, sizeof D.line_color);
    const int lower = parity_next(&V.parity, D.vs_frac);
    V.hsync0 = D.hsync_count; V.lines = 0; V.f = NULL;
    pthread_mutex_lock(&P.mu);
    if (P.begun - P.taken < FIELDS) {
        V.slot = P.begun % FIELDS;
        V.f = &P.f[V.slot];
        V.f->h = D.out_h == 288 ? 288 : 240;
        V.f->lower = lower;
        P.lines[V.slot] = 0; P.state[V.slot] = GROWING;
        P.begun++;
        if (P.begun - P.taken > W.queue_max) W.queue_max = P.begun - P.taken;
        pthread_cond_broadcast(&P.cv);
    } else g_out.late++;
    pthread_mutex_unlock(&P.mu);
}

static void field_grow(int lines) {
    if (!V.f || lines <= V.lines) return;
    if (lines > V.f->h) lines = V.f->h;
    field_lines_from_argb(V.f, D.fb, V.lines, lines);
    memcpy(V.f->noise + V.lines, D.line_noise + V.lines, (size_t)(lines - V.lines));
    V.lines = lines;
    pthread_mutex_lock(&P.mu);
    P.lines[V.slot] = lines; P.t_us[V.slot] = V.t_us;
    pthread_cond_broadcast(&P.cv);
    pthread_mutex_unlock(&P.mu);
}

/* Fields with and without a clear picture in a row, for the offset's measurement: what it finds in noise is
 * nonsense, and written to the radio it would keep the picture from coming back. */
#define SURE_AFTER   8                  /* fields */
#define FORGET_AFTER 45
#define GONE_AFTER   180                /* 3 s: the picture that comes next is a new one (pace_new) */
static int g_good, g_bad, g_chase = 1;
static unsigned g_fields, g_synced;     /* since the start */

/* As in an FM squelch: how many of the steps from sample to sample are longer than the video's
 * deviation allows (3.8 MHz). The line syncs cannot tell, the decoder finds about 200 a field in plain noise.
 * A recording with noise added in the receiver's 10 MHz: 0 % for a good picture, 7 % at 3 dB, 13 % at
 * 0 dB, where shapes can still be made out, 19 % at -3 dB, hardly anything; 28 % for noise alone. */
#define NOISE_CLEAR 8           /* %, at most, with the line syncs */
#define NOISE_ONLY  17
static void noise(const uint8_t *ph, int n) {
    unsigned k = 0;
    for (int i = 1; i < n; i++) k += (uint8_t)(ph[i] - ph[i - 1] + 64) > 128;
    V.jumps += k; V.steps += (unsigned)n;
}
static uint64_t g_jumps, g_steps;       /* since the start, as g_fields */
static unsigned g_lines;

/* Every field is shown, however bad: a pilot gets out from behind an obstacle with what is left in the snow. */
static void field_end(uint64_t t_us) {
    V.fields++;
    const unsigned lines = D.hsync_count - V.hsync0;
    const int clear = lines > 200 && V.jumps * 100ull < V.steps * (uint64_t)NOISE_CLEAR;
    g_jumps += V.jumps; g_steps += V.steps; g_lines += lines;
    V.jumps = V.steps = 0;
    V.synced += (unsigned)clear;
    if (!clear || !K.done) K.have = 0;
    if (g_bad == GONE_AFTER) {
        K.r.n = 0;
        pthread_mutex_lock(&G.mu);
        pace_new(&G.p);
        pthread_mutex_unlock(&G.mu);
    }
    __atomic_store_n(&g_bad, clear ? 0 : g_bad + 1, __ATOMIC_RELAXED);
    __atomic_store_n(&g_good, clear ? g_good + 1 : 0, __ATOMIC_RELAXED);
    g_fields++;
    g_synced += (unsigned)clear;
    const unsigned nominal = D.out_h == 288 ? 312 : 262;
    W.fields++; W.synced += (unsigned)clear;
    col_field(&CA, D.line_color, D.line_burst, D.line_perr, D.out_h);
    W.hlocked += (unsigned)D.hsync_locked; W.hloss += (unsigned)(W.prev_hlock && !D.hsync_locked); W.prev_hlock = D.hsync_locked;
    mma_add(&W.lines, lines);
    W.short_fields += lines + 8 < nominal; W.missing += lines < nominal ? nominal - lines : 0;
    const uint64_t at = now_us();
    mma_add(&W.dec_ms, (double)(W.fbusy + at - W.mark) / 1e3);
    W.fbusy = 0; W.mark = at;
    __atomic_store_n(&g_follow, g_chase && (g_good >= 10 || (g_follow && g_bad < 30)), __ATOMIC_RELAXED);
    if (V.f) {
        field_grow(V.f->h);
        V.f->t_us = t_us;
    }
    pthread_mutex_lock(&P.mu);
    if (V.f) { P.state[V.slot] = SHOW; P.clear[V.slot] = clear; }
    pthread_cond_broadcast(&P.cv);
    pthread_mutex_unlock(&P.mu);
    V.f = NULL;
}

/* ---- radio → decoder: blocks of 1 ms ---- */
static FILE *g_file;                    /* a recording instead of the radio */
#define BLOCKS 64u
typedef struct { uint64_t t_us; uint32_t lost; int n, ant; uint8_t ph[OFFSET_BLOCK]; } block_t;
static struct {
    pthread_mutex_t mu; pthread_cond_t cv;
    block_t b[BLOCKS];
    unsigned wr, rd;
    int end;                    /* 1: no more input, 2: it broke */
    uint64_t busy; double sum; unsigned count;          /* of offset_remove */
    unsigned ant[4], changes;                           /* blocks from each antenna; changes between them */
} C = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

static int g_peak[4], g_ant;            /* by antenna; the one in use */

/* What the cleaning thread counts for the log's window, under C.mu; the summary takes it and starts over */
typedef struct {
    uint64_t samples, lost, clean_us;
    uint32_t gaps, max_gap, blocks, depth_max;
    unsigned ant[4], switches, rssi_n[4];
    double rssi_sum[4];
    mma_t level;
} cw_t;
static cw_t CW;
static double g_gscale = 1;             /* 10^(-gain/20): a peak at the receiver's level 0 dB */
static int g_gain_changes;              /* by the cleaning thread */

/* No picture for a while: what was learnt of the offset may be noise */
static void offset_doubt(void) {
    if (!g_file && __atomic_load_n(&g_bad, __ATOMIC_RELAXED) >= FORGET_AFTER) for (int a = 0; a < 4; a++) offset_forget(a);
}

static void block_done(block_t *b, uint64_t t_us) {
    const uint64_t t0 = now_us();
    float d[2];
    const int sure = g_file || __atomic_load_n(&g_good, __ATOMIC_RELAXED) >= SURE_AFTER;
    static antenna_join_t join;
    const int change = b->ant != join.ant;
    offset_remove(b->ph, b->n, b->ant, sure, d);
    offset_doubt();
    antenna_join(&join, b->ph, b->n, b->ant, !b->lost);
    const float a = sqrtf(d[0] * d[0] + d[1] * d[1]);
    b->t_us = t_us;
    pthread_mutex_lock(&C.mu);
    const uint64_t spent = now_us() - t0;
    C.busy += spent; C.sum += (double)(a * a); C.count++; C.ant[b->ant]++; C.changes += (unsigned)change;
    CW.clean_us += spent; CW.blocks++; CW.ant[b->ant]++; CW.switches += (unsigned)change;
    C.wr++;
    if (C.wr - C.rd > CW.depth_max) CW.depth_max = C.wr - C.rd;
    pthread_cond_broadcast(&C.cv);
    while (C.wr - C.rd >= BLOCKS && !C.end) pthread_cond_wait(&C.cv, &C.mu);
    pthread_mutex_unlock(&C.mu);
}

static void clean(const radio_frame_t *r) {
    static uint8_t iq44[256];
    static uint32_t lost; static int n, ant;            /* of the block being filled */
    const int from = (int)IQP_FMT_ANT(r->u.h.fmt);
    const int is44 = (r->u.h.fmt & IQP_FMT_MASK) == IQP_FMT_IQ44;
    if (is44 && !iq44[0]) iqp_build_iq44_lut(iq44);
    if (r->u.h.lost || from != ant) {                   /* a block is from one antenna */
        if (n) { C.b[C.wr % BLOCKS].n = n; block_done(&C.b[C.wr % BLOCKS], r->t_us); }
        n = 0;
        lost += r->u.h.lost;
        ant = from;
    }
    const uint8_t *src = r->u.bytes + sizeof r->u.h;
    for (int left = r->u.h.n; left;) {
        block_t *b = &C.b[C.wr % BLOCKS];
        const int room = OFFSET_BLOCK - n, k = left < room ? left : room;
        if (!n) { b->lost = lost; b->ant = ant; lost = 0; }
        if (is44) for (int i = 0; i < k; i++) b->ph[n + i] = iq44[src[i]];
        else memcpy(b->ph + n, src, (size_t)k);
        n += k; src += k; left -= k;
        if (k == room) { b->n = n; n = 0; block_done(b, r->t_us); }
    }
}

static void decode(const block_t *b) {
    const uint64_t t0 = now_us();
    W.mark = t0;
    V.t_us = b->t_us;
    const uint8_t *ph = b->ph;
    noise(ph, b->n);
    K.samples += b->lost;
    if (b->lost && fm_cvbs_skip(&D, b->lost) > 0) { field_end(b->t_us); field_begin(); }
    /* Pieces shorter than the vertical blanking (20 lines): when one ends a field, the decoder has
     * not started to draw the next one over it. */
    for (unsigned n = (unsigned)b->n, k; n; n -= k, ph += k) {
        k = n < 8192 ? n : 8192;
        if (fm_cvbs_process_phase8(&D, ph, k) > 0) { field_end(b->t_us); field_begin(); }
        else field_grow(D.cur_line - (D.out_h == 288 ? 23 : 20));
        K.samples += k;
        camera_rate();
    }
    const uint64_t e = now_us();
    V.busy += e - t0;
    W.fbusy += e - W.mark;
}

/* ---- */
static void level_report(void);
static void report(double s) {
    level_report();
    pthread_mutex_lock(&G.mu);
    if (G.n) printf("radio to panel %.1f ms (max %.1f), ahead %.1f ms, missed %.1f%%, panel %dx%d, field %.3f us, skew %.1f ppm, set %u times | ", G.sum / G.n / 1e3, G.max / 1e3, G.p.ahead / 1e3,
                    100.0 * G.tears / G.n, G.p.h, G.p.v, G.p.field, G.p.skew * 1e6, G.sets);
    G.n = G.tears = 0; G.sum = G.max = 0;
    pthread_mutex_unlock(&G.mu);
    static unsigned f0, y0, sh0, n0, l0; static uint64_t b0, sc0, lost0;
    extern uint64_t g_lost;
    radio_stats_t r; screen_stats_t d;
    radio_stats(&r); screen_stats(&d);
    const unsigned f = V.fields - f0, sh = g_out.shown - sh0;
    printf("%.1f fields/s (%u%% synced) %s%s, shown %.1f/s, after the last line %.1f ms (max %.1f), decode %.1f ms, scale %.1f ms"
           " | lost %.2f%%, ring overruns %u, restarts %u | no buffer %u, late %u, display skipped %u, errors %u\n",
           f / s, f ? (V.synced - y0) * 100 / f : 0, D.detected_std == CVBS_STD_PAL ? "PAL" : "NTSC",
           D.color_locked ? " colour" : "", sh / s, sh ? g_out.lat_sum / 1e3 / sh : 0, g_out.lat_max / 1e3,
           f ? (V.busy - b0) / 1e3 / f : 0, sh ? (g_out.scale_us - sc0) / 1e3 / sh : 0,
           (g_lost - lost0) * 100.0 / (RADIO_RATE * s), r.overruns, r.restarts, g_out.no_buffer - n0, g_out.late - l0, d.dropped, d.errors);
    fflush(stdout);
    f0 = V.fields; y0 = V.synced; sh0 = g_out.shown; n0 = g_out.no_buffer; l0 = g_out.late;
    b0 = V.busy; sc0 = g_out.scale_us; lost0 = g_lost;
    g_out.lat_sum = g_out.lat_max = 0;
}
uint64_t g_lost;
static struct { uint32_t min, max, n; uint64_t sum; } g_level;     /* the frames' peak, full scale 2047 */

/* ---- gain ----
 * FM carries nothing in its amplitude, so the gain only has to keep the signal between the
 * samples' resolution and clipping: measured, milliseconds break up above a level of about 1600 and
 * below about 50. A change costs a few lines of picture, so it waits until the level is well off,
 * longer for a weak signal than for a clipped one. */
#define LEVEL_GOOD 450.0
#define LEVEL_HIGH 1200.0
#define LEVEL_LOW  110.0
#define SETTLE ((int)(RADIO_RATE / 8))          /* samples: what is still in the ring, and the change itself */
static int g_gain, g_auto = 1;

static void gain_follow(const struct iqp_frame_hdr *h) {
    static double sum; static int n, low, seen, settle = SETTLE;
    if (!h->n) return;
    if (settle > 0) { settle -= h->n; sum = 0; n = seen = 0; return; }
    sum += h->peak; n++;
    if ((seen += h->n) < (int)(RADIO_RATE / 40)) return;        /* 25 ms */
    const double level = sum / n;
    sum = 0; n = seen = 0;
    low = level < LEVEL_LOW ? low + 1 : 0;
    if (level < LEVEL_HIGH && low < 12) return;
    int step = (int)lrint(20 * log10(LEVEL_GOOD / (level < 1 ? 1 : level)));
    if (level > 1600) step = -20;               /* clipped: how far over is unknown */
    const int g = g_gain + step < RADIO_GAIN_MIN ? RADIO_GAIN_MIN : g_gain + step > RADIO_GAIN_MAX ? RADIO_GAIN_MAX : g_gain + step;
    low = 0;
    if (g == g_gain) return;
    alog("gain", "from=%d to=%d level=%.0f", g_gain, g, level);
    radio_gain(g_gain = g);
    g_gscale = pow(10, -g_gain / 20.0);
    g_gain_changes++;
    settle = SETTLE;
}

static void level_report(void) {
    pthread_mutex_lock(&C.mu);
    if (g_level.n) printf("level %u..%u, mean %u, gain %d | ", g_level.min, g_level.max, (unsigned)(g_level.sum / g_level.n), g_gain);
    memset(&g_level, 0, sizeof g_level);
    if (C.count) printf("offset %.1f%% (%.2f ms per ms) | ", 100 * sqrt(C.sum / C.count), C.busy / 1e3 / C.count);
    if (C.count) printf("antennas %u/%u/%u/%u%%, %u changes | ", C.ant[0] * 100 / C.count, C.ant[1] * 100 / C.count, C.ant[2] * 100 / C.count, C.ant[3] * 100 / C.count, C.changes);
    C.busy = 0; C.sum = 0; C.count = 0; C.changes = 0; memset(C.ant, 0, sizeof C.ant);
    pthread_mutex_unlock(&C.mu);
}

/* A recorded stream (header + samples per frame) at its own pace, over and over */
static int replay(FILE *fp, radio_frame_t *r) {
    if (fread(&r->u.h, sizeof r->u.h, 1, fp) != 1) {
        rewind(fp);
        if (fread(&r->u.h, sizeof r->u.h, 1, fp) != 1) return -1;
    }
    if (r->u.h.magic != IQP_MAGIC || r->u.h.n + sizeof r->u.h > sizeof r->u.bytes ||
        fread(r->u.bytes + sizeof r->u.h, 1, r->u.h.n, fp) != r->u.h.n) return -1;
    static uint64_t start, samples;
    if (!start) start = now_us();
    samples += r->u.h.n + r->u.h.lost;
    const uint64_t due = start + samples * 1000000u / RADIO_RATE;
    for (uint64_t t; (t = now_us()) < due;) usleep((useconds_t)(due - t));
    r->t_us = now_us();
    return 0;
}

static void *cleaner(void *arg) {
    (void)arg;
    static radio_frame_t rec;
    first_in_line(6);
    int end = 0;
    while (!end && !__atomic_load_n(&C.end, __ATOMIC_RELAXED)) {
        radio_frame_t *r = g_file ? (replay(g_file, &rec) == 0 ? &rec : NULL) : radio_next(500);
        if (!r) {
            radio_stats_t st; radio_stats(&st);
            if (g_file || st.failed) end = 2;
            continue;
        }
        pthread_mutex_lock(&C.mu);
        g_lost += r->u.h.lost;
        CW.samples += r->u.h.n; CW.lost += r->u.h.lost;
        if (r->u.h.lost) { CW.gaps++; if (r->u.h.lost > CW.max_gap) CW.max_gap = r->u.h.lost; }
        if (r->u.h.n) {
            const uint32_t pk = r->u.h.peak;
            g_ant = (int)IQP_FMT_ANT(r->u.h.fmt);
            g_peak[g_ant] = (int)pk;
            CW.rssi_sum[g_ant] += pk * g_gscale; CW.rssi_n[g_ant]++;
            mma_add(&CW.level, pk);
            if (!g_level.n || pk < g_level.min) g_level.min = pk;
            if (pk > g_level.max) g_level.max = pk;
            g_level.sum += pk; g_level.n++;
        }
        pthread_mutex_unlock(&C.mu);
        clock_frame(r);
        if (!g_file && g_auto) gain_follow(&r->u.h);
        clean(r);
        if (!g_file) radio_done();
    }
    pthread_mutex_lock(&C.mu);
    if (!C.end) C.end = end;
    pthread_cond_broadcast(&C.cv);
    pthread_mutex_unlock(&C.mu);
    return NULL;
}

static const char *g_status, *g_name = "";

/* ---- the log: events as they come, and a summary of five lines every TG_ANALOG_LOG_SUMMARY_S seconds ---- */
static uint64_t g_t0_us;
static int g_link, g_video = 1;

static void sync_event(int link, int video) {
    static int was_link = -1, was_video = -1, was_pal = -1;
    static uint64_t at;
    const int pal = D.out_h == 288;
    if (link == was_link && video == was_video && pal == was_pal) return;
    const uint64_t t = now_us();
    alog("sync", "link=%d video=%d std=%s colour=%d after_s=%.1f", link, video, pal ? "PAL" : "NTSC", D.color_locked, at ? (double)(t - at) / 1e6 : 0.0);
    was_link = link; was_video = video; was_pal = pal; at = t;
}

/* What the picture is doing about the panel: written into the one on it as the rows come in, or pushed whole */
static const char *pace_mode(void) {
    pthread_mutex_lock(&G.mu);
    const int on = G.on && !G.p.off, set = G.p.set;
    pthread_mutex_unlock(&G.mu);
    if (!on) return "whole";
    return __atomic_load_n(&g_follow, __ATOMIC_RELAXED) ? (set ? "chase" : "follow") : "whole";
}

static void mode_event(void) {
    static const char *was = "";
    const char *now = pace_mode();
    if (strcmp(was, now)) { alog("pace_mode", "mode=%s was=%s", now, *was ? was : "-"); was = now; }
}

static uint64_t cpu_us(void) {
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    return (uint64_t)(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000000u + (uint64_t)(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec);
}

static void summary(uint64_t now) {
    static struct {
        uint64_t t, cpu, vbusy, jumps, steps;
        radio_stats_t r; screen_stats_t d;
        unsigned shown, no_buffer, late, torn, held; int gain_changes, first;
    } p;
    if (!p.t) p.t = g_t0_us;
    const double secs = (double)(now - p.t) / 1e6;
    radio_stats_t r; screen_stats_t d;
    radio_stats_take(&r); screen_stats(&d);
    const uint64_t cpu = cpu_us();
    cw_t w;
    pthread_mutex_lock(&C.mu);
    w = CW;
    memset(&CW, 0, sizeof CW);
    pthread_mutex_unlock(&C.mu);
    pthread_mutex_lock(&SS.mu);
    const mma_t scale = SS.scale, push = SS.push, lat = SS.lat, chunks = SS.chunks, cache = SS.cache;
    const unsigned torn = SS.torn, held = SS.held, chased = SS.chased, whole = SS.whole;
    const uint64_t first = SS.first_us;
    SS.scale = SS.push = SS.lat = SS.chunks = SS.cache = (mma_t){ 0 };
    SS.chased = SS.whole = 0;
    pthread_mutex_unlock(&SS.mu);
    pthread_mutex_lock(&G.mu);
    const pace_t gp = G.p;
    const mma_t wait = GW.wait, to_panel = GW.panel;
    const unsigned tears = GW.tears, vsyncs = GW.vsyncs, resets = GW.vsync_resets, fails = GW.vsync_fails;
    memset(&GW, 0, sizeof GW);
    pthread_mutex_unlock(&G.mu);
    mode_event();
    const int changes = __atomic_load_n(&g_gain_changes, __ATOMIC_RELAXED);
    const double us = secs * 1e6 > 0 ? secs * 1e6 : 1;
    char b[ALOG_LINE];

    const stat_radio_t sr = { .secs = secs, .samples = w.samples, .lost = w.lost, .gaps = w.gaps, .max_gap = w.max_gap,
        .overruns = r.overruns - p.r.overruns, .restarts = r.restarts - p.r.restarts, .hook_pauses = r.hook_pauses - p.r.hook_pauses,
        .hook_paused = r.hook_paused - p.r.hook_paused, .backlog_max = r.backlog_max, .level = w.level, .gain = g_gain,
        .hook_samples = r.hook_samples - p.r.hook_samples, .hook_frames = r.hook_frames - p.r.hook_frames,
        .pack_cycles = r.pack_cycles - p.r.pack_cycles, .usb_cycles = r.usb_cycles - p.r.usb_cycles, .hook_cycles = r.hook_cycles - p.r.hook_cycles,
        .gain_changes = changes - p.gain_changes };
    stat_fmt_radio(b, sizeof b, &sr);
    alog("radio", "%s", b);

    stat_ant_t sa = { .switches = w.switches, .current = g_ant };
    memcpy(sa.blocks, w.ant, sizeof sa.blocks); memcpy(sa.rssi_sum, w.rssi_sum, sizeof sa.rssi_sum); memcpy(sa.rssi_n, w.rssi_n, sizeof sa.rssi_n);
    stat_fmt_ant(b, sizeof b, &sa);
    alog("ant", "%s", b);

    stat_col_t sc;
    col_result(&CA, secs, &sc);
    memset(&CA, 0, sizeof CA);
    g_col = sc;
    const uint64_t steps = g_steps - p.steps;
    const stat_dec_t sd = { .secs = secs, .fields = W.fields, .synced = W.synced, .hlocked = W.hlocked, .colour_pct = sc.locked_pct, .hloss = W.hloss,
        .pal = D.out_h == 288, .lines = W.lines, .short_fields = W.short_fields, .missing = W.missing, .torn = torn - p.torn,
        .repaired = held - p.held, .noise_pct = steps ? (unsigned)((g_jumps - p.jumps) * 100 / steps) : 0,
        .link = g_status ? g_link : W.synced * 2 > W.fields, .video = g_video };
    stat_fmt_dec(b, sizeof b, &sd);
    alog("dec", "%s", b);
    stat_fmt_col(b, sizeof b, &sc);
    alog("col", "%s", b);

    const stat_perf_t sp = { .secs = secs, .dec_ms = W.dec_ms, .scale_ms = scale, .push_ms = push, .lat_ms = lat,
        .clean_ms = w.blocks ? (double)w.clean_us / 1e3 / w.blocks : 0, .busy_dec = (double)(V.busy - p.vbusy) * 100 / us,
        .busy_scale = scale.sum * 1e3 * 100 / us, .busy_clean = (double)w.clean_us * 100 / us, .cpu_pct = (double)(cpu - p.cpu) * 100 / us,
        .shown = g_out.shown - p.shown, .pushed = d.pushed - p.d.pushed, .dropped = d.dropped - p.d.dropped, .no_buffer = g_out.no_buffer - p.no_buffer,
        .late = g_out.late - p.late, .errors = d.errors - p.d.errors, .q_blocks = w.depth_max, .q_ring = r.ring_max, .q_fields = W.queue_max };
    stat_fmt_perf(b, sizeof b, &sp);
    alog("perf", "%s", b);
    const stat_pace_t spc = { .secs = secs, .mode = pace_mode(), .h = gp.h, .v = gp.v, .set = gp.set, .off = gp.off, .sets = (unsigned)gp.sets,
        .field_us = gp.field, .skew_ppm = gp.skew * 1e6, .warm_ppm = gp.warm * 1e6, .ahead_ms = gp.ahead / 1e3, .looks = (unsigned)gp.looks,
        .bad = (unsigned)gp.bad, .chased = chased, .whole = whole, .chunks = chunks, .cache_ms = cache, .wait_ms = wait, .panel_ms = to_panel,
        .tears = tears, .vsyncs = vsyncs, .vsync_resets = resets, .vsync_fails = fails };
    stat_fmt_pace(b, sizeof b, &spc);
    alog("pace", "%s", b);
    if (first && !p.first) { alog("first_picture", "ms=%.0f", (double)(first - g_t0_us) / 1e3); p.first = 1; }

    p.t = now; p.cpu = cpu; p.vbusy = V.busy; p.jumps = g_jumps; p.steps = g_steps; p.r = r; p.d = d;
    p.shown = g_out.shown; p.no_buffer = g_out.no_buffer; p.late = g_out.late; p.torn = torn; p.held = held; p.gain_changes = changes;
    W.dec_ms = W.lines = (mma_t){ 0 };
    W.fields = W.synced = W.hlocked = W.hloss = W.short_fields = W.queue_max = 0;
    W.missing = 0;
}

/* Once a second, for the menu and for the service, which takes an old file for a hang */
/* While the screen is not free yet: for the service, we are alive, and it is still "starting" */
static int still_wanted(void) {
    if (g_status) utimensat(AT_FDCWD, g_status, NULL, 0);
    return !g_exit;
}

static void status(int mhz) {
    static unsigned fields, synced, lines, none;
    static int video = 1;
    static uint64_t jumps, steps;
    char t[512], tmp[300];
    static uint64_t was_us;
    pthread_mutex_lock(&C.mu);
    const int peak = g_peak[g_ant];
    pthread_mutex_unlock(&C.mu);
    const unsigned n = g_fields - fields, ok = g_synced - synced;
    const uint64_t at_us = now_us();
    const double fields_s = was_us ? n * 1e6 / (double)(at_us - was_us) : 0;
    was_us = at_us;
    screen_stats_t ds;
    screen_stats(&ds);
    fields = g_fields; synced = g_synced;
    const uint64_t s = g_steps - steps;
    const unsigned pct = s ? (unsigned)((g_jumps - jumps) * 100 / s) : 0, l = n ? (g_lines - lines) / n : 0;
    jumps = g_jumps; steps = g_steps; lines = g_lines;
    /* no noise and no lines either: a carrier without video, or the receiver's own offset */
    none = g_fields >= 60 && (pct >= NOISE_ONLY || l < 60) ? none + 1 : 0;     /* the first second is for locking */
    if (none >= 2) video = 0;
    else if (ok * 4 > n) video = 1;     /* the noise alone goes up and down while the gain finds its place */
    g_link = ok * 2 > n; g_video = video;
    sync_event(g_link, video);
    int k = snprintf(t, sizeof t, "state=viewing\nlink=%d\nvideo=%d\nnoise=%u\nsync=%u\nsignal_db=%d\nchannel=%s\nfreq_mhz=%d\nstandard=%s\n",
             ok * 2 > n, video, pct, n ? 100 * ok / n : 0, (int)lrint(20 * log10((peak < 1 ? 1 : peak) / 2047.0)) - g_gain - 30, g_name, mhz,
             D.out_h == 288 ? "PAL" : "NTSC");
    /* For whoever looks from outside: the counters the picture program prints only without -s, and the colour burst of the
     * last window of analog.log (README.md, Log) */
    k += snprintf(t + k, sizeof t - (size_t)k, "fields_s=%.1f\ndropped=%u\nno_buffer=%u\nlate=%u\n", fields_s, ds.dropped, g_out.no_buffer, g_out.late);
    if (g_col.fields)
        snprintf(t + k, sizeof t - (size_t)k, "colour_lines=%.0f\ncolour_unmeasured=%.0f\nburst_p10=%.2f\nburst_p50=%.2f\nburst_p90=%.2f\ncolour_first=%d\ncolour_last=%d\ncolour_fields=%.0f\nperr_deg=%.1f\n",
                 g_col.locked_pct, g_col.unmeasured_pct, g_col.burst_p10, g_col.burst_p50, g_col.burst_p90, g_col.first_med, g_col.last_med,
                 g_col.fields_col_pct, g_col.perr_rms);
    /* It is on flash: at once when something changed, else every 3 s (the service waits 6) */
    static int was = -1, same;
    const int now = (ok * 2 > n) | video << 1 | (D.out_h == 288) << 2;
    if (g_fields >= 60 && now == was && ++same < 3) return;
    was = now; same = 0;
    snprintf(tmp, sizeof tmp, "%s.tmp", g_status);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    const int good = fputs(t, f) >= 0;
    if (fclose(f) == 0 && good) rename(tmp, g_status);
}

#define RUN_LOG TG_PATH_RUN "/analog/" TG_ANALOG_LOG_FILE

static int elapsed_ms(uint64_t since) { return (int)((now_us() - since) / 1000); }

int main(int argc, char **argv) {
    int mhz = 0, secs = 0, antennas = RADIO_ALL;
    uint32_t flags = RADIO_FLAGS;
    const char *file = NULL;
    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGINT, &sa, NULL); sigaction(SIGTERM, &sa, NULL); sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    if (argc == 3 && !strcmp(argv[1], "serve")) { alog_init("svc", RUN_LOG); return service(TG_PATH_ANALOG_DIR, "/proc/self/exe", argv[2], &g_exit); }
    if (argc == 3 && !strcmp(argv[1], "load")) { alog_init("cli", NULL); return radio_load(argv[2], &g_exit) < 0 ? (radio_stock(1), 1) : 0; }
    if (argc == 2 && !strcmp(argv[1], "stock")) { alog_init("cli", NULL); return radio_stock(1) < 0; }
    if (argc >= 3 && !strcmp(argv[1], "scan")) { alog_init("scan", RUN_LOG); return scan(argv[2], argc > 3 && !strcmp(argv[3], "common"), &g_exit) < 0; }
    for (int c; (c = getopt(argc, argv, "f:t:r:F:g:a:s:n:w")) != -1;) {
        if (c == 'f') mhz = atoi(optarg);
        else if (c == 't') secs = atoi(optarg);
        else if (c == 'r') file = optarg;
        else if (c == 'F') flags = (uint32_t)strtoul(optarg, NULL, 0);
        else if (c == 'g') { g_gain = atoi(optarg); g_auto = 0; }
        else if (c == 'a') antennas = atoi(optarg);
        else if (c == 's') g_status = optarg;
        else if (c == 'n') g_name = optarg;
        else if (c == 'w') g_chase = 0;         /* whole fields only */
        else mhz = 0, optind = argc;
    }
    if (!mhz == !file) {
        fprintf(stderr, "usage: %s -f MHz [-a antenna: 1, 2, 4, 8; 15 = the best] | -r recording   [-t seconds] [-g gain] [-F stream flags]\n"
                        "       %s load <hook> | stock        restart the radio with the hook or without\n"
                        "       %s scan <results> [common]\n"
                        "       %s serve <hook>               what the menu starts (service.c)\n", argv[0], argv[0], argv[0], argv[0]);
        return 2;
    }
    g_gscale = pow(10, -g_gain / 20.0);
    alog_init("view", g_status ? RUN_LOG : NULL);
    g_t0_us = now_us();
    {
        char ctx[120];
        snprintf(ctx, sizeof ctx, "ch=%s mhz=%d pid=%d", *g_name ? g_name : "-", mhz, (int)getpid());
        alog_context(ctx);
        alog("session", "start %s band=%c mode=%s ant=%d gain=%s secs=%d wall=%ld", ctx, *g_name ? *g_name : '-', file ? "replay" : "live", antennas,
             g_auto ? "auto" : "fixed", secs, (long)time(NULL));
    }

    int rc = 1, scaling = 0, cleaning = 0, pacing = 0;
    const char *why = "start_failed";
    pthread_t th, cl, pa;
    uint64_t step = now_us();
    if (file && !(g_file = fopen(file, "rb"))) { perror(file); why = "open_file"; goto out; }
    if (!file && radio_open() < 0) { why = "radio_open"; goto out; }
    if (!file) radio_gain(g_gain);
    if (!file && radio_tune(mhz) < 0) { alog_say("radio", "cannot tune to %d MHz", mhz); alog("tune", "ok=0 mhz=%d ms=%d", mhz, elapsed_ms(step)); why = "tune"; goto out; }
    if (!file) alog("tune", "ok=1 mhz=%d ms=%d", mhz, elapsed_ms(step));
    picture_init();
    fm_cvbs_init(&D, RADIO_RATE, 1);
    step = now_us();
    if (screen_open(PIC_W, PIC_H, still_wanted) < 0) { alog("screen", "ok=0 ms=%d", elapsed_ms(step)); why = "screen_open"; goto out; }
    alog("screen", "ok=1 ms=%d", elapsed_ms(step));
    show_black();
    int h, v;
    if (g_status) snprintf(g_clock, sizeof g_clock, "%.*sradio-clock", (int)(strrchr(g_status, '/') ? strrchr(g_status, '/') + 1 - g_status : 0), g_status);
    clock_read();
    pace_init(&G.p, skew_now(&g_skew));
    if ((G.on = g_chase && screen_timing(&h, &v) == 0)) { G.p.h = h; G.p.v = v; }
    alog("panel", "control=%d chase_wanted=%d h=%d v=%d", G.on, g_chase, G.on ? h : 0, G.on ? v : 0);
    if (pthread_create(&pa, NULL, pacer, NULL) != 0) { why = "thread"; goto out; }
    pacing = 1;
    if (pthread_create(&th, NULL, scaler, NULL) != 0) { why = "thread"; goto out; }
    scaling = 1;
    if (!file && radio_start(antennas, flags) < 0) { why = "radio_start"; goto out; }

    const uint64_t start = now_us();
    uint64_t last = start, last_log = start;
    field_begin();
    first_in_line(5);
    if (pthread_create(&cl, NULL, cleaner, NULL) != 0) { why = "thread"; goto out; }
    cleaning = 1;
    rc = 0;
    why = "exit";
    while (!g_exit && (!secs || now_us() - start < (uint64_t)secs * 1000000u)) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec++;
        pthread_mutex_lock(&C.mu);
        while (C.wr == C.rd && !C.end) if (pthread_cond_timedwait(&C.cv, &C.mu, &ts) != 0) break;
        const int have = C.wr != C.rd, end = C.end;
        pthread_mutex_unlock(&C.mu);
        if (have) {
            decode(&C.b[C.rd % BLOCKS]);
            pthread_mutex_lock(&C.mu);
            C.rd++;
            pthread_cond_broadcast(&C.cv);
            pthread_mutex_unlock(&C.mu);
        } else if (end) { alog_say("view", "the stream broke"); rc = 1; why = "stream_broke"; break; }
        const uint64_t t = now_us();
        if (!g_status && t - last >= 2000000) { report((t - last) / 1e6); last = t; }
        if (g_status && t - last >= (g_fields < 60 ? 250000 : 1000000)) { status(mhz); clock_keep(); mode_event(); last = t; }
        if (t - last_log >= (uint64_t)TG_ANALOG_LOG_SUMMARY_S * 1000000u) { summary(t); last_log = t; }
    }
    if (rc == 0) why = g_exit ? "signal" : "time";
out:
    if (cleaning) {
        pthread_mutex_lock(&C.mu); C.end = 1; pthread_cond_broadcast(&C.cv); pthread_mutex_unlock(&C.mu);
        pthread_join(cl, NULL);
    }
    if (scaling) {
        pthread_mutex_lock(&P.mu); P.quit = 1; pthread_cond_broadcast(&P.cv); pthread_mutex_unlock(&P.mu);
        pthread_join(th, NULL);
    }
    if (pacing) {
        pthread_mutex_lock(&G.mu); G.quit = 1; pthread_mutex_unlock(&G.mu);
        pthread_join(pa, NULL);
    }
    {
        radio_stats_t r;
        radio_stats(&r);
        alog("session", "end why=%s sig=%d rc=%d secs=%.1f fields=%u clear=%u shown=%u lost_samples=%llu overruns=%u restarts=%u no_buffer=%u late=%u",
             why, g_sig, rc, (double)(now_us() - g_t0_us) / 1e6, g_fields, g_synced, g_out.shown, (unsigned long long)g_lost, r.overruns, r.restarts,
             g_out.no_buffer, g_out.late);
    }
    step = now_us();
    screen_close();
    radio_close();
    alog("session", "closed ms=%d", elapsed_ms(step));
    fflush(NULL);
    _exit(rc);                  /* not through the destructors of DJI's libraries */
}
