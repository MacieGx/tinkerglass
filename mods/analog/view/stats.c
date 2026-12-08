// SPDX-License-Identifier: AGPL-3.0-or-later
#include "stats.h"
#include "fm_cvbs_demod.h"
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { char *o; size_t n, len; } out_t;

static void add(out_t *w, const char *f, ...) {
    va_list a;
    va_start(a, f);
    if (w->len + 1 < w->n) {
        const int k = vsnprintf(w->o + w->len, w->n - w->len, f, a);
        if (k > 0) w->len += (size_t)k < w->n - w->len ? (size_t)k : w->n - w->len - 1;
    }
    va_end(a);
}

static void mma(out_t *w, const char *key, const mma_t *m, int digits) {
    if (!m->n) { add(w, " %s=-", key); return; }
    add(w, " %s=%.*f/%.*f/%.*f", key, digits, m->min, digits, m->sum / m->n, digits, m->max);
}

static double per(double v, double secs) { return secs > 0 ? v / secs : 0; }
static double pct(double part, double whole) { return whole > 0 ? 100 * part / whole : 0; }

int stat_fmt_radio(char *out, size_t n, const stat_radio_t *s) {
    out_t w = { out, n, 0 };
    if (n) out[0] = 0;
    const double all = (double)(s->samples + s->lost);
    add(&w, "dt=%.2f rate=%.2f lost=%.2f gaps=%u maxgap=%u overruns=%u restarts=%u hook_pauses=%u hook_paused=%.2f backlog=%u",
        s->secs, per((double)s->samples, s->secs) / 1e6, pct((double)s->lost, all), s->gaps, s->max_gap, s->overruns, s->restarts,
        s->hook_pauses, pct((double)s->hook_paused, all), s->backlog_max);
    mma(&w, "level", &s->level, 0);
    add(&w, " gain=%d gain_changes=%d", s->gain, s->gain_changes);
    /* the radio's own core: whether it keeps up. Cycles per sample packed, per frame written to USB, and its share of the core. */
    if (s->pack_cycles && s->hook_samples) add(&w, " pack_cyc=%.1f", (double)s->pack_cycles / (double)s->hook_samples);
    else add(&w, " pack_cyc=-");
    if (s->usb_cycles && s->hook_frames) add(&w, " usb_cyc=%.0f", (double)s->usb_cycles / (double)s->hook_frames);
    else add(&w, " usb_cyc=-");
    if (s->hook_cycles && (s->pack_cycles || s->usb_cycles)) add(&w, " hook_busy=%.0f", pct((double)(s->pack_cycles + s->usb_cycles), (double)s->hook_cycles));
    else add(&w, " hook_busy=-");
    return (int)w.len;
}

int stat_fmt_ant(char *out, size_t n, const stat_ant_t *s) {
    out_t w = { out, n, 0 };
    unsigned all = 0;
    if (n) out[0] = 0;
    for (int a = 0; a < 4; a++) all += s->blocks[a];
    add(&w, "use=");
    for (int a = 0; a < 4; a++) add(&w, "%s%u", a ? "/" : "", all ? s->blocks[a] * 100 / all : 0);
    add(&w, " switches=%u rssi_db=", s->switches);
    for (int a = 0; a < 4; a++) {
        if (s->rssi_n[a] && s->rssi_sum[a] > 0) add(&w, "%s%.1f", a ? "/" : "", 20 * log10(s->rssi_sum[a] / s->rssi_n[a] / 2047.0) - 30);
        else add(&w, "%s-", a ? "/" : "");
    }
    add(&w, " cur=%d", s->current);
    return (int)w.len;
}

int stat_fmt_dec(char *out, size_t n, const stat_dec_t *s) {
    out_t w = { out, n, 0 };
    const double f = s->fields;
    if (n) out[0] = 0;
    add(&w, "dt=%.2f fields=%.1f std=%s colour=%.0f sync=%.0f hlock=%.0f hloss=%u", s->secs, per(f, s->secs), s->pal ? "PAL" : "NTSC",
        s->colour_pct, pct(s->synced, f), pct(s->hlocked, f), s->hloss);
    mma(&w, "lines", &s->lines, 0);
    add(&w, " short=%u missing=%.1f torn=%.1f repaired=%.1f noise=%u link=%d video=%d",
        s->short_fields, f > 0 ? s->missing / f : 0, f > 0 ? s->torn / f : 0, f > 0 ? s->repaired / f : 0, s->noise_pct, s->link, s->video);
    return (int)w.len;
}

int stat_fmt_perf(char *out, size_t n, const stat_perf_t *s) {
    out_t w = { out, n, 0 };
    if (n) out[0] = 0;
    add(&w, "dt=%.2f", s->secs);
    mma(&w, "dec_ms", &s->dec_ms, 1);
    mma(&w, "scale_ms", &s->scale_ms, 1);
    mma(&w, "push_ms", &s->push_ms, 2);
    mma(&w, "lat_ms", &s->lat_ms, 1);
    add(&w, " clean_ms=%.3f busy=%.0f/%.0f/%.0f cpu=%.0f shown=%.1f pushed=%u dropped=%u no_buffer=%u late=%u disp_err=%u q=%u/%u/%u",
        s->clean_ms, s->busy_dec, s->busy_scale, s->busy_clean, s->cpu_pct, per(s->shown, s->secs), s->pushed, s->dropped, s->no_buffer,
        s->late, s->errors, s->q_blocks, s->q_ring, s->q_fields);
    return (int)w.len;
}

int stat_fmt_pace(char *out, size_t n, const stat_pace_t *s) {
    out_t w = { out, n, 0 };
    if (n) out[0] = 0;
    add(&w, "dt=%.2f mode=%s panel=%dx%d set=%d off=%d sets=%u field_us=%.1f skew_ppm=%.1f warm_ppm=%.1f ahead_ms=%.1f looks=%u bad=%u chased=%u whole=%u",
        s->secs, s->mode, s->h, s->v, s->set, s->off, s->sets, s->field_us, s->skew_ppm, s->warm_ppm, s->ahead_ms, s->looks, s->bad, s->chased, s->whole);
    mma(&w, "chunks", &s->chunks, 0);
    mma(&w, "cache_ms", &s->cache_ms, 2);
    mma(&w, "wait_ms", &s->wait_ms, 1);
    mma(&w, "to_panel_ms", &s->panel_ms, 1);
    add(&w, " tears=%u vsync=%u vsync_reset=%u vsync_miss=%u", s->tears, s->vsyncs, s->vsync_resets, s->vsync_fails);
    return (int)w.len;
}

/* ---- colour ---- */
void col_field(col_acc_t *a, const uint8_t *color, const float *burst2, const int8_t *perr, int h) {
    unsigned locked = 0, measured = 0;
    int first = -1, last = -1;
    a->fields++;
    for (int y = 0; y < h; y++) {
        const int c = color[y], t = y * 10 / h;
        if (!c) { a->unmeasured++; continue; }
        measured++;
        a->tenth_n[t]++;
        const double r = sqrt(burst2[y] > 0 ? burst2[y] : 0);
        int bin = (int)(r * 20);
        a->burst[bin >= COL_BINS ? COL_BINS - 1 : bin]++;
        switch (c) {
        case CVBS_BURST_WEAK:    a->weak++;    continue;
        case CVBS_BURST_STRONG:  a->strong++;  continue;
        case CVBS_BURST_PENDING: a->pending++; continue;
        case CVBS_BURST_LOCKED: break;
        default: continue;
        }
        locked++;
        a->tenth_lock[t]++;
        if (first < 0) first = y;
        last = y;
        if (perr[y] != -128) {
            const int e = perr[y] < 0 ? -perr[y] : perr[y];
            a->perr[e >= COL_PERR ? COL_PERR - 1 : e]++;
            a->perr2 += (e / 127.0) * (e / 127.0);
            a->perr_n++;
        }
    }
    a->lines += measured; a->locked += locked;
    if (locked) {
        a->fields_any++;
        if (a->nfirst < COL_FIELDS) { a->first[a->nfirst] = (int16_t)first; a->last[a->nfirst] = (int16_t)last; a->nfirst++; }
    }
    if (measured && locked * 2 >= measured) a->fields_col++;
}

static double hist_at(const uint32_t *h, int n, double step, double p) {
    uint64_t all = 0, run = 0;
    for (int i = 0; i < n; i++) all += h[i];
    if (!all) return -1;
    for (int i = 0; i < n; i++) {
        run += h[i];
        if ((double)run >= p * (double)all) return (i + 0.5) * step;
    }
    return (n - 0.5) * step;
}

static int cmp16(const void *x, const void *y) { return *(const int16_t *)x - *(const int16_t *)y; }
static int median16(const int16_t *v, uint32_t n) {
    int16_t c[COL_FIELDS];
    if (!n) return -1;
    for (uint32_t i = 0; i < n; i++) c[i] = v[i];
    qsort(c, n, sizeof c[0], cmp16);
    return c[n / 2];
}

void col_result(const col_acc_t *a, double secs, stat_col_t *o) {
    const double all = (double)(a->lines + a->unmeasured);
    memset(o, 0, sizeof *o);
    o->secs = secs; o->fields = a->fields; o->lines = a->lines;
    o->locked_pct = pct(a->locked, a->lines); o->weak_pct = pct(a->weak, a->lines); o->strong_pct = pct(a->strong, a->lines);
    o->unmeasured_pct = pct(a->unmeasured, all);
    o->pending_pct = pct(a->pending, a->lines);
    o->fields_col_pct = pct(a->fields_col, a->fields); o->fields_any_pct = pct(a->fields_any, a->fields);
    o->burst_p10 = hist_at(a->burst, COL_BINS, 0.05, 0.1);
    o->burst_p50 = hist_at(a->burst, COL_BINS, 0.05, 0.5);
    o->burst_p90 = hist_at(a->burst, COL_BINS, 0.05, 0.9);
    o->perr_rms = a->perr_n ? asin(fmin(1.0, sqrt(a->perr2 / a->perr_n))) * 180 / M_PI : -1;
    const double p90 = hist_at(a->perr, COL_PERR, 1.0, 0.9);
    o->perr_p90 = p90 < 0 ? -1 : asin(fmin(1.0, p90 / 127.0)) * 180 / M_PI;
    o->first_med = median16(a->first, a->nfirst); o->last_med = median16(a->last, a->nfirst);
    for (int t = 0; t < 10; t++) o->tenth[t] = a->tenth_n[t] ? (unsigned)(100.0 * a->tenth_lock[t] / a->tenth_n[t] + 0.5) : 0;
}

static void ratio3(out_t *w, const char *key, double a, double b, double c, int digits) {
    if (a < 0) { add(w, " %s=-", key); return; }
    add(w, " %s=%.*f/%.*f/%.*f", key, digits, a, digits, b, digits, c);
}

int stat_fmt_col(char *out, size_t n, const stat_col_t *s) {
    out_t w = { out, n, 0 };
    if (n) out[0] = 0;
    add(&w, "dt=%.2f fields=%u locked=%.0f low=%.0f high=%.0f pending=%.0f unmeasured=%.0f fields_col=%.0f fields_any=%.0f", s->secs, s->fields, s->locked_pct,
        s->weak_pct, s->strong_pct, s->pending_pct, s->unmeasured_pct, s->fields_col_pct, s->fields_any_pct);
    ratio3(&w, "burst", s->burst_p10, s->burst_p50, s->burst_p90, 2);
    if (s->perr_rms < 0) add(&w, " perr_deg=-");
    else add(&w, " perr_deg=%.1f/%.1f", s->perr_rms, s->perr_p90);
    if (s->first_med < 0) add(&w, " col_lines=-");
    else add(&w, " col_lines=%d/%d", s->first_med, s->last_med);
    add(&w, " tenth=");
    for (int t = 0; t < 10; t++) add(&w, "%s%u", t ? "/" : "", s->tenth[t]);
    return (int)w.len;
}
