// The decoder's verdict on each line's colour burst (line_color, line_burst, line_perr) on a synthetic NTSC signal: with a
// burst the lines lock, without one they are killed as too low, and a burst far over nominal is killed as too high.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../view/fm_cvbs_demod.c"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __func__, __LINE__, #c); fails++; } } while (0)

#define RATE 15360000.0
static fm_cvbs_demod_t D;

typedef struct { unsigned locked, low, high, none, perr_n; double burst_sum, perr_max; unsigned fields; } tally_t;

/* Fields 20 on are counted. amp: the burst's amplitude in sync heights (0.5 is nominal for this signal) */
static tally_t run(double amp, int fields) {
    tally_t t = { 0 };
    static uint8_t buf[8192];
    const double line = RATE / 15734.2657;
    double ph = 0;
    unsigned long samp = 0, rng = 12345;
    int field = 0;
    memset(&D, 0, sizeof D);
    fm_cvbs_init(&D, (uint32_t)RATE, 1);
    while (field < fields) {
        for (int i = 0; i < 8192; i++, samp++) {
            const double ft = (double)samp / line, pos = ft - floor(ft);
            const int l = (int)ft % 263;
            double v;
            if (l < 9) v = (pos < 0.07 || (l >= 3 && l < 6 && pos < 0.45)) ? -1.0 : 0.0;
            else if (pos < 0.075) v = -1.0;
            else if (pos < 0.16) v = (pos > 0.095 && pos < 0.135) ? amp * sin(2 * M_PI * 3579545.0 * (double)samp / RATE) : 0.0;
            else v = 0.3 + 0.5 * sin(ft * 0.05 + pos * 6);
            rng = rng * 1103515245UL + 12345UL;
            ph += 0.25 * (v * 0.5 + 0.1) + (((rng >> 16) & 0x7fff) / 32768.0 - 0.5) * 0.006;
            buf[i] = (uint8_t)((int)floor(ph * 256));
        }
        if (fm_cvbs_process_phase8(&D, buf, 8192) > 0) {
            if (++field > 20)
                for (int y = 0; y < D.out_h; y++) {
                    const int c = D.line_color[y];
                    t.locked += c == CVBS_BURST_LOCKED; t.low += c == CVBS_BURST_WEAK; t.high += c == CVBS_BURST_STRONG; t.none += c == CVBS_BURST_NONE;
                    if (c == CVBS_BURST_LOCKED) {
                        t.burst_sum += sqrt(D.line_burst[y]);
                        if (D.line_perr[y] != -128) { t.perr_n++; if (fabs(D.line_perr[y] / 127.0) > t.perr_max) t.perr_max = fabs(D.line_perr[y] / 127.0); }
                    }
                }
            t.fields += field > 20;
            memset(D.line_color, 0, sizeof D.line_color);
        }
    }
    return t;
}

int main(void) {
    tally_t a = run(0.5, 50);
    const unsigned all = a.locked + a.low + a.high + a.none;
    CHECK(a.fields == 30 && all > 30 * 200);
    CHECK(a.locked * 10 > all * 9);                              /* a burst: nearly every line locks */
    CHECK(a.burst_sum / a.locked > 0.55 && a.burst_sum / a.locked < 2.0);
    CHECK(a.perr_n * 10 > a.locked * 9 && a.perr_max < 0.2);     /* and its phase is steady */

    tally_t faint = run(0.15, 50);
    CHECK(faint.locked * 10 > all * 9);
    CHECK(faint.burst_sum / faint.locked > 0.2 && faint.burst_sum / faint.locked < 0.55);

    tally_t b = run(0.0, 50);
    CHECK(b.locked == 0 && b.low * 10 > (b.locked + b.low + b.high + b.none) * 9);     /* none: killed as too low, not "not measured" */

    tally_t c = run(4.0, 50);
    CHECK(c.locked == 0 && c.high * 10 > (c.locked + c.low + c.high + c.none) * 9);

    puts(fails ? "FAILED" : "ok");
    return fails != 0;
}
