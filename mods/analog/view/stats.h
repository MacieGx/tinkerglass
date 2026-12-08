// SPDX-License-Identifier: AGPL-3.0-or-later
/* stats.c: the numbers and text of one summary window (README.md, Log).
 * Nothing here knows a thread or a file: the picture program fills the structs and logs the text. */
#ifndef ANALOG_STATS_H
#define ANALOG_STATS_H
#include <stddef.h>
#include <stdint.h>

/* min / mean / max of what was added since the window began */
typedef struct { uint32_t n; double sum, min, max; } mma_t;

static inline void mma_add(mma_t *m, double v) {
    if (!m->n || v < m->min) m->min = v;
    if (!m->n || v > m->max) m->max = v;
    m->sum += v;
    m->n++;
}

typedef struct {
    double secs;                            /* the window */
    uint64_t samples, lost;                 /* delivered by the radio; missing from the stream */
    uint32_t gaps;                          /* frames that came after a loss */
    uint32_t max_gap;                       /* the longest loss, in samples */
    uint32_t overruns, restarts;            /* frames dropped for a full ring; stream restarts */
    uint32_t hook_pauses;                   /* the hook's own count of receiver pauses */
    uint64_t hook_paused;                   /* ... and the samples they took */
    uint32_t backlog_max;                   /* most unread bytes in the hook's ring */
    uint64_t hook_samples, hook_frames;     /* what the hook sent in the window */
    uint64_t pack_cycles, usb_cycles, hook_cycles;  /* its core's cycles: packing, USB writes, all (0: not counted) */
    mma_t level;                            /* frames' peak, full scale 2047 */
    int gain, gain_changes;
} stat_radio_t;

typedef struct {
    unsigned blocks[4];                     /* 1 ms blocks from each antenna */
    unsigned switches;                      /* changes of antenna between blocks */
    double rssi_sum[4];                     /* peak, with the gain taken out */
    unsigned rssi_n[4];
    int current;
} stat_ant_t;

typedef struct {
    double secs;
    unsigned fields, synced, hlocked, hloss;
    double colour_pct;                      /* % of the lines with a burst measured whose colour was locked */
    int pal;                                /* the standard in use */
    mma_t lines;                            /* per field */
    unsigned short_fields;                  /* fields that lost more than a few lines */
    double missing, torn, repaired;         /* lines, summed over the window's fields */
    unsigned noise_pct;
    int link, video;
} stat_dec_t;

typedef struct {
    double secs;
    mma_t dec_ms, scale_ms, push_ms, lat_ms;/* per field */
    double clean_ms;                        /* offset removal, per block of 1 ms */
    double busy_dec, busy_scale, busy_clean;/* share of the window's time, in percent */
    double cpu_pct;                         /* of the program, 100 = one core */
    unsigned shown, pushed, dropped, no_buffer, late, errors;
    unsigned q_blocks, q_ring, q_fields;    /* deepest the queues were */
} stat_perf_t;

/* Colour, line by line (the decoder's line_color, line_burst and line_perr, filled in at the end of each field) */
#define COL_BINS   64                       /* burst amplitude, in 0.05 of nominal */
#define COL_PERR   128                      /* |phase error|, in 1/127 of a sine */
#define COL_FIELDS 600                      /* fields remembered for the medians: 10 s at 60 fields/s */
typedef struct {
    uint32_t lines, locked, weak, strong, pending;
    uint32_t fields, fields_any, fields_col;/* fields; with a locked line; with at least half of their measured lines locked */
    uint32_t burst[COL_BINS], perr[COL_PERR], perr_n;
    double perr2;
    uint32_t tenth_lock[10], tenth_n[10];   /* by tenth of the field's height: locked, measured */
    uint32_t nfirst;
    int16_t first[COL_FIELDS], last[COL_FIELDS];    /* of the fields with a locked line: first and last locked line */
    uint32_t unmeasured;                    /* lines of the fields without a verdict */
} col_acc_t;

void col_field(col_acc_t *a, const uint8_t *color, const float *burst2, const int8_t *perr, int h);

typedef struct {
    double secs;
    unsigned fields, lines;
    double locked_pct, weak_pct, strong_pct, pending_pct, unmeasured_pct;
    double fields_col_pct, fields_any_pct;
    double burst_p10, burst_p50, burst_p90; /* amplitude as a part of nominal; -1: no line */
    double perr_rms, perr_p90;              /* degrees; -1: none */
    int first_med, last_med;                /* lines; -1: no field had colour */
    unsigned tenth[10];                     /* % locked by tenth of the field, 0 where nothing was measured */
} stat_col_t;
void col_result(const col_acc_t *a, double secs, stat_col_t *out);
int stat_fmt_col(char *out, size_t n, const stat_col_t *s);

/* The panel following the camera (pace.h): rows written into the picture on the panel as they come in */
typedef struct {
    double secs;
    const char *mode;                       /* chase: rows written ahead of the panel; follow: whole fields while the panel's timing is
                                             * still being found; whole: whole fields (no panel control, or given up) */
    int h, v, set, off;                     /* the panel's timing; set once; given up */
    double field_us, skew_ppm, warm_ppm, ahead_ms;
    unsigned looks, bad, sets;
    unsigned chased, whole;                 /* fields of the window written into the panel's picture / pushed whole */
    mma_t chunks, cache_ms;                 /* per field: batches of rows; ms making them visible to the panel */
    mma_t wait_ms, panel_ms;                /* per batch: until the panel shows it; from the radio to the panel */
    unsigned tears, vsyncs, vsync_resets, vsync_fails;
} stat_pace_t;

/* Each writes "key=value ..." into out and returns its length (out is cut at n - 1) */
int stat_fmt_radio(char *out, size_t n, const stat_radio_t *s);
int stat_fmt_ant(char *out, size_t n, const stat_ant_t *s);
int stat_fmt_dec(char *out, size_t n, const stat_dec_t *s);
int stat_fmt_perf(char *out, size_t n, const stat_perf_t *s);
int stat_fmt_pace(char *out, size_t n, const stat_pace_t *s);
#endif
