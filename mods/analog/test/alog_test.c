#include "../view/fm_cvbs_demod.h"
// The analog log on the host: the text of the summary lines, the per-minute line quota, the move to .1 at the cap, and
// two processes writing one file.
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
static long long g_now = 1000000;
static int g_per_min = 120;
#define ALOG_NOW_MS() g_now
#define ALOG_LINES_PER_MIN g_per_min
#include "../view/alog.c"
#include "../view/stats.c"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __func__, __LINE__, #c); fails++; } } while (0)

static char g_dir[64], g_path[96], g_prev[100];

static size_t slurp(const char *path, char *b, size_t n) {
    FILE *f = fopen(path, "r");
    size_t k = f ? fread(b, 1, n - 1, f) : 0;
    if (f) fclose(f);
    b[k] = 0;
    return k;
}
static long size_of(const char *path) { struct stat s; return stat(path, &s) == 0 ? (long)s.st_size : -1; }
static int count(const char *text, const char *what) { int n = 0; for (const char *p = text; (p = strstr(p, what)); p += strlen(what)) n++; return n; }
static void fresh(void) { unlink(g_path); unlink(g_prev); alog_init("view", g_path); g_per_min = 120; }

/* One line is "<seconds>.<ms> <who> <tag> [rest]\n", whole */
static int well_formed(const char *line, int len) {
    int i = 0;
    while (i < len && line[i] >= '0' && line[i] <= '9') i++;
    if (!i || i >= len || line[i++] != '.') return 0;
    if (i + 3 >= len || line[i] < '0' || line[i + 1] < '0' || line[i + 2] < '0' || line[i + 3] != ' ') return 0;
    return line[len - 1] == '\n' && !memchr(line, '\n', (size_t)len - 1);
}
static int all_whole(const char *path) {
    FILE *f = fopen(path, "r");
    char line[2048];
    int ok = f != NULL;
    while (f && fgets(line, sizeof line, f)) ok &= well_formed(line, (int)strlen(line));
    if (f) fclose(f);
    return ok;
}

/* ---- the text of the summary ---- */
static void radio_line(void) {
    char b[ALOG_LINE];
    stat_radio_t s = { .secs = 5, .samples = 76800000, .lost = 0, .gain = -3, .gain_changes = 1, .backlog_max = 40960 };
    mma_add(&s.level, 400); mma_add(&s.level, 500); mma_add(&s.level, 450);
    stat_fmt_radio(b, sizeof b, &s);
    CHECK(!strcmp(b, "dt=5.00 rate=15.36 lost=0.00 gaps=0 maxgap=0 overruns=0 restarts=0 hook_pauses=0 hook_paused=0.00 backlog=40960 level=400/450/500 gain=-3 gain_changes=1 pack_cyc=- usb_cyc=- hook_busy=-"));
    s.hook_samples = 1000000; s.hook_frames = 125; s.pack_cycles = 30000000; s.usb_cycles = 25000000; s.hook_cycles = 200000000;
    stat_fmt_radio(b, sizeof b, &s);
    CHECK(strstr(b, " gain=-3 gain_changes=1 pack_cyc=30.0 usb_cyc=200000 hook_busy=28"));
    s.hook_samples = s.hook_frames = 0; s.pack_cycles = s.usb_cycles = s.hook_cycles = 0;
    s.samples = 69120000; s.lost = 7680000; s.gaps = 4; s.max_gap = 3000; s.hook_pauses = 2; s.hook_paused = 7680000;
    stat_fmt_radio(b, sizeof b, &s);
    CHECK(strstr(b, "rate=13.82 lost=10.00 gaps=4 maxgap=3000") && strstr(b, "hook_pauses=2 hook_paused=10.00"));
}
static void ant_line(void) {
    char b[ALOG_LINE];
    stat_ant_t s = { .blocks = { 10, 70, 0, 20 }, .switches = 7, .current = 1 };
    s.rssi_sum[0] = 1000.0 * 10; s.rssi_n[0] = 10;
    s.rssi_sum[1] = 2047.0 * 70; s.rssi_n[1] = 70;
    s.rssi_sum[3] = 100.0 * 20; s.rssi_n[3] = 20;
    stat_fmt_ant(b, sizeof b, &s);
    CHECK(!strcmp(b, "use=10/70/0/20 switches=7 rssi_db=-36.2/-30.0/-/-56.2 cur=1"));
    memset(&s, 0, sizeof s);
    stat_fmt_ant(b, sizeof b, &s);
    CHECK(!strcmp(b, "use=0/0/0/0 switches=0 rssi_db=-/-/-/- cur=0"));
}
static void dec_line(void) {
    char b[ALOG_LINE];
    stat_dec_t s = { .secs = 5, .fields = 300, .synced = 270, .hlocked = 300, .hloss = 1, .pal = 0, .short_fields = 3,
                     .missing = 30, .torn = 60, .repaired = 15, .noise_pct = 4, .colour_pct = 50, .link = 1, .video = 1 };
    mma_add(&s.lines, 250); mma_add(&s.lines, 262); mma_add(&s.lines, 262);
    stat_fmt_dec(b, sizeof b, &s);
    CHECK(!strcmp(b, "dt=5.00 fields=60.0 std=NTSC colour=50 sync=90 hlock=100 hloss=1 lines=250/258/262 short=3 missing=0.1 torn=0.2 repaired=0.1 noise=4 link=1 video=1"));
    memset(&s, 0, sizeof s);
    s.pal = 1;
    stat_fmt_dec(b, sizeof b, &s);                  /* nothing decoded: no NaN, no division by zero */
    CHECK(!strcmp(b, "dt=0.00 fields=0.0 std=PAL colour=0 sync=0 hlock=0 hloss=0 lines=- short=0 missing=0.0 torn=0.0 repaired=0.0 noise=0 link=0 video=0"));
}
static void perf_line(void) {
    char b[ALOG_LINE];
    stat_perf_t s = { .secs = 5, .clean_ms = 0.05, .busy_dec = 31.4, .busy_scale = 12.2, .busy_clean = 5.0, .cpu_pct = 134.6, .shown = 299,
                      .pushed = 299, .dropped = 2, .no_buffer = 1, .late = 3, .errors = 0, .q_blocks = 12, .q_ring = 40, .q_fields = 2 };
    mma_add(&s.dec_ms, 4.0); mma_add(&s.dec_ms, 9.5);
    mma_add(&s.scale_ms, 2.0); mma_add(&s.push_ms, 0.1); mma_add(&s.lat_ms, 3.0);
    stat_fmt_perf(b, sizeof b, &s);
    CHECK(!strcmp(b, "dt=5.00 dec_ms=4.0/6.8/9.5 scale_ms=2.0/2.0/2.0 push_ms=0.10/0.10/0.10 lat_ms=3.0/3.0/3.0 clean_ms=0.050 busy=31/12/5 cpu=135 shown=59.8 pushed=299 dropped=2 no_buffer=1 late=3 disp_err=0 q=12/40/2"));
}
static int sounds_bad(const char *t);

/* Colour: a field whose burst is accepted on the first 24 lines only, then too low a burst */
static void col_line(void) {
    static col_acc_t a;
    uint8_t color[240];
    float burst2[240];
    int8_t perr[240];
    stat_col_t r;
    char b[ALOG_LINE];
    for (int y = 0; y < 240; y++) {
        color[y] = y < 24 ? 1 : 2;
        burst2[y] = y < 24 ? 1.0f : 0.0529f;            /* amplitude 1.0 and 0.23 of nominal */
        perr[y] = y < 24 ? (y & 1 ? 10 : -10) : -128;
    }
    for (int f = 0; f < 3; f++) col_field(&a, color, burst2, perr, 240);
    col_result(&a, 5, &r);
    CHECK(r.fields == 3 && r.lines == 720 && r.locked_pct > 9.9 && r.locked_pct < 10.1);
    CHECK(r.first_med == 0 && r.last_med == 23 && r.tenth[0] == 100 && r.tenth[1] == 0 && r.tenth[9] == 0);
    CHECK(r.fields_col_pct == 0 && r.fields_any_pct == 100);        /* colour on a tenth of the lines is not "colour" */
    stat_fmt_col(b, sizeof b, &r);
    CHECK(!strcmp(b, "dt=5.00 fields=3 locked=10 low=90 high=0 pending=0 unmeasured=0 fields_col=0 fields_any=100 burst=0.23/0.23/0.23 perr_deg=4.5/4.7 col_lines=0/23 tenth=100/0/0/0/0/0/0/0/0/0"));
    /* a field the decoder did not decode at all, and one with a burst that is too high */
    memset(color, 0, sizeof color);
    col_field(&a, color, burst2, perr, 240);
    for (int y = 0; y < 240; y++) { color[y] = 3; burst2[y] = 9.0f; }
    col_field(&a, color, burst2, perr, 240);
    col_result(&a, 5, &r);
    CHECK(r.fields == 5 && r.unmeasured_pct > 19.9 && r.unmeasured_pct < 20.1 && r.strong_pct > 24.9 && r.strong_pct < 25.1);
    memset(color, CVBS_BURST_PENDING, sizeof color);
    col_field(&a, color, burst2, perr, 240);
    col_result(&a, 5, &r);
    CHECK(r.pending_pct == 20 && r.strong_pct == 20);
    memset(&a, 0, sizeof a);
    col_result(&a, 5, &r);
    stat_fmt_col(b, sizeof b, &r);
    CHECK(!strcmp(b, "dt=5.00 fields=0 locked=0 low=0 high=0 pending=0 unmeasured=0 fields_col=0 fields_any=0 burst=- perr_deg=- col_lines=- tenth=0/0/0/0/0/0/0/0/0/0"));
    CHECK(!sounds_bad(b));      /* "low" and "high", not the words the console colours */
    for (int y = 0; y < 240; y++) { color[y] = 1; burst2[y] = 1.0f; perr[y] = y < 5 ? 127 : 0; }
    for (int f = 0; f < COL_FIELDS + 50; f++) col_field(&a, color, burst2, perr, 240);      /* more fields than medians are kept for */
    col_result(&a, 5, &r);
    CHECK(r.fields == COL_FIELDS + 50 && r.first_med == 0 && r.last_med == 239 && r.fields_col_pct == 100);
}

static void pace_line(void) {
    char b[ALOG_LINE];
    stat_pace_t s = { .secs = 5, .mode = "chase", .h = 3465, .v = 1144, .set = 1, .sets = 1, .field_us = 16683.5, .skew_ppm = 18.24, .warm_ppm = 10,
                      .ahead_ms = 1.04, .looks = 12, .chased = 299, .tears = 2, .vsyncs = 299, .vsync_resets = 1 };
    mma_add(&s.chunks, 28); mma_add(&s.chunks, 31);
    mma_add(&s.cache_ms, 0.3); mma_add(&s.wait_ms, 0.5); mma_add(&s.wait_ms, 15.5);
    mma_add(&s.panel_ms, 1.2); mma_add(&s.panel_ms, 3.0);
    stat_fmt_pace(b, sizeof b, &s);
    CHECK(!strcmp(b, "dt=5.00 mode=chase panel=3465x1144 set=1 off=0 sets=1 field_us=16683.5 skew_ppm=18.2 warm_ppm=10.0 ahead_ms=1.0 looks=12 bad=0 chased=299 whole=0 chunks=28/30/31 cache_ms=0.30/0.30/0.30 wait_ms=0.5/8.0/15.5 to_panel_ms=1.2/2.1/3.0 tears=2 vsync=299 vsync_reset=1 vsync_miss=0"));
    memset(&s, 0, sizeof s);
    s.mode = "whole";
    stat_fmt_pace(b, sizeof b, &s);                 /* a window without a picture on the panel's own timing */
    CHECK(strstr(b, " mode=whole panel=0x0 set=0 off=0 ") && strstr(b, " chunks=- cache_ms=- wait_ms=- to_panel_ms=- tears=0 "));
    stat_pace_t t = { .secs = 5, .mode = "follow" };
    stat_fmt_pace(b, sizeof b, &t); CHECK(!sounds_bad(b));
}

/* The console's Logs shows a line with one of these words in red or amber (device/core/settings): a healthy window must not */
static int sounds_bad(const char *t) {
    static const char *const W[] = { "error", "fail", "refus", "cannot", "warn", "weak", "stale", "retry" };
    for (unsigned i = 0; i < sizeof W / sizeof *W; i++) if (strstr(t, W[i])) return 1;
    return 0;
}
static void healthy_summaries_are_not_flagged(void) {
    char b[ALOG_LINE];
    stat_radio_t r = { .secs = 5, .samples = 76800000 };
    stat_ant_t a = { .blocks = { 1, 1, 1, 1 } };
    stat_dec_t d = { .secs = 5, .fields = 300, .synced = 300 };
    stat_perf_t p = { .secs = 5, .shown = 300 };
    mma_add(&p.dec_ms, 3);
    stat_fmt_radio(b, sizeof b, &r); CHECK(!sounds_bad(b));
    stat_fmt_ant(b, sizeof b, &a); CHECK(!sounds_bad(b));
    stat_fmt_dec(b, sizeof b, &d); CHECK(!sounds_bad(b));
    stat_fmt_perf(b, sizeof b, &p); CHECK(!sounds_bad(b));
}
static void summary_text_is_cut_not_overrun(void) {
    char b[24] = "xxxxxxxxxxxxxxxxxxxxxxx";
    stat_dec_t s = { .secs = 5, .fields = 300 };
    const int n = stat_fmt_dec(b, sizeof b, &s);
    CHECK(n == (int)strlen(b) && n < (int)sizeof b);
    CHECK(stat_fmt_dec(b, 0, &s) == 0);
}

/* ---- the file ---- */
static void lines_have_time_who_tag(void) {
    char b[4096];
    fresh();
    g_now = 1234567;
    alog("session", "start ch=R5 mhz=5806");
    alog("gain", "from=%d to=%d", 0, -6);
    g_now = 1234600;
    alog_say("radio", "cannot tune to %d MHz", 5806);
    slurp(g_path, b, sizeof b);
    CHECK(!strcmp(b, "1234.567 view session start ch=R5 mhz=5806\n1234.567 view gain from=0 to=-6\n1234.600 view msg radio: cannot tune to 5806 MHz\n"));
    CHECK(all_whole(g_path));
}
static void long_and_multiline_text_stays_one_line(void) {
    char b[8192], big[2000];
    fresh();
    memset(big, 'x', sizeof big - 1); big[sizeof big - 1] = 0;
    alog("msg", "%s", big);
    alog("msg", "a\nb\r\nc");
    slurp(g_path, b, sizeof b);
    CHECK(all_whole(g_path) && count(b, "\n") == 2 && strstr(b, " msg a b  c\n"));
    CHECK(strchr(b, '\n') - b == ALOG_LINE - 2);
}
static void nothing_before_init_and_stderr_without_a_path(void) {
    char b[256];
    int p[2], was = dup(STDERR_FILENO);
    alog_close();
    alog("x", "nothing");                           /* not opened: no file, no crash */
    CHECK(pipe(p) == 0);
    dup2(p[1], STDERR_FILENO);
    alog_init("cli", NULL);
    g_now = 5000;
    alog("stock", "ok=1");
    alog_say("scan", "hello");                      /* printed once by itself, not again by the log */
    fflush(stderr);
    dup2(was, STDERR_FILENO);
    close(p[1]); close(was);
    ssize_t k = read(p[0], b, sizeof b - 1);
    close(p[0]);
    b[k > 0 ? k : 0] = 0;
    CHECK(!strcmp(b, "5.000 cli stock ok=1\nscan: hello\n"));
    fresh();
}
static void quota_counts_what_it_leaves_out(void) {
    char b[65536];
    fresh();
    g_per_min = 10;
    g_now = 100000;
    for (int i = 0; i < 25; i++) alog("e", "n=%d", i);
    slurp(g_path, b, sizeof b);
    CHECK(count(b, "\n") == 10 && strstr(b, " e n=9\n") && !strstr(b, " e n=10\n"));
    g_now += 30000;
    alog("e", "n=100");                             /* the same minute */
    slurp(g_path, b, sizeof b);
    CHECK(count(b, "\n") == 10);
    g_now += 31000;
    alog("e", "n=200");
    slurp(g_path, b, sizeof b);
    CHECK(count(b, "\n") == 12 && strstr(b, " drop lines=16\n") && strstr(b, " e n=200\n"));
    CHECK(strstr(b, " drop lines=16\n") < strstr(b, " e n=200\n"));
    g_now += 61000;
    alog("e", "n=300");
    slurp(g_path, b, sizeof b);
    CHECK(count(b, " drop ") == 1 && count(b, "\n") == 13);     /* nothing was left out this time */
    CHECK(all_whole(g_path));
    g_per_min = 120;
}
static void file_moves_to_one_at_the_cap(void) {
    static char b[1 << 20];
    fresh();
    g_per_min = 1 << 30;
    alog_context("ch=R5 mhz=5806 pid=1");
    for (int i = 0; i < 3000; i++) alog("perf", "dt=5.00 fill=%0100d", i);
    CHECK(size_of(g_prev) > TG_LIMIT_LOG_BYTES && size_of(g_prev) < TG_LIMIT_LOG_BYTES + 512);
    CHECK(size_of(g_path) > 0 && size_of(g_path) <= TG_LIMIT_LOG_BYTES);
    slurp(g_path, b, sizeof b);
    CHECK(strstr(b, " view context ch=R5 mhz=5806 pid=1\n") && strstr(b, " view context ") < strchr(b, '\n'));   /* the new file's first line says what is running */
    CHECK(all_whole(g_path) && all_whole(g_prev));
    for (int i = 0; i < 6000; i++) alog("perf", "dt=5.00 fill=%0100d", i);
    CHECK(size_of(g_path) <= TG_LIMIT_LOG_BYTES + 512 && size_of(g_prev) <= TG_LIMIT_LOG_BYTES + 512);   /* the old .1 is replaced, not grown */
    g_per_min = 120;
}

/* A service and a picture write at once: no line is torn, neither file passes the cap, and a process whose file was
 * moved follows the new one */
static void two_processes_one_file(void) {
    fresh();
    g_per_min = 1 << 30;
    const pid_t kid = fork();
    if (kid == 0) {
        alog_init("scan", g_path);
        for (int i = 0; i < 4000; i++) alog("scan", "i=%d pad=%0120d", i, i);
        alog_close();
        _exit(0);
    }
    for (int i = 0; i < 4000; i++) alog("perf", "i=%d pad=%0120d", i, i);
    int st = 1;
    waitpid(kid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CHECK(all_whole(g_path) && all_whole(g_prev));
    CHECK(size_of(g_path) <= TG_LIMIT_LOG_BYTES + 512 && size_of(g_prev) <= TG_LIMIT_LOG_BYTES + 512);
    CHECK(size_of(g_path) > 0 && size_of(g_prev) > 0);
    g_per_min = 120;
}
static void a_file_that_cannot_be_opened_is_retried_later(void) {
    char b[256];
    snprintf(b, sizeof b, "%s/nodir/analog.log", g_dir);
    alog_init("view", b);
    g_now = 9000000;
    alog("e", "lost");                              /* no directory: dropped, and no crash */
    snprintf(b, sizeof b, "%s/nodir", g_dir);
    CHECK(mkdir(b, 0755) == 0);
    g_now += 1000;
    alog("e", "too soon");
    g_now += 10000;
    alog("e", "now");
    snprintf(b, sizeof b, "%s/nodir/analog.log", g_dir);
    char t[256];
    slurp(b, t, sizeof t);
    CHECK(strstr(t, " e now\n") && !strstr(t, "too soon") && !strstr(t, "lost"));
    unlink(b);
    snprintf(b, sizeof b, "%s/nodir", g_dir);
    rmdir(b);
}

int main(void) {
    if (!freopen("/dev/null", "w", stderr)) return 1;
    setvbuf(stderr, NULL, _IONBF, 0);
    snprintf(g_dir, sizeof g_dir, "/tmp/tg-alog-XXXXXX");
    if (!mkdtemp(g_dir)) return 1;
    snprintf(g_path, sizeof g_path, "%s/analog.log", g_dir);
    snprintf(g_prev, sizeof g_prev, "%s/analog.log.1", g_dir);
    radio_line(); ant_line(); dec_line(); perf_line(); pace_line(); col_line(); healthy_summaries_are_not_flagged(); summary_text_is_cut_not_overrun();
    lines_have_time_who_tag(); long_and_multiline_text_stays_one_line(); nothing_before_init_and_stderr_without_a_path();
    quota_counts_what_it_leaves_out(); file_moves_to_one_at_the_cap(); two_processes_one_file(); a_file_that_cannot_be_opened_is_retried_later();
    char c[200];
    snprintf(c, sizeof c, "rm -rf %s", g_dir);
    if (system(c) != 0) fails++;
    puts(fails ? "FAILED" : "ok");
    return fails != 0;
}
