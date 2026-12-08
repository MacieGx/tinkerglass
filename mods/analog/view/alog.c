// SPDX-License-Identifier: AGPL-3.0-or-later
#include "alog.h"
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "tg_contract.h"

#ifndef ALOG_NOW_MS                     /* the host test runs a clock of its own */
static long long alog_mono_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
#define ALOG_NOW_MS() alog_mono_ms()
#endif
#ifndef ALOG_LINES_PER_MIN
#define ALOG_LINES_PER_MIN TG_ANALOG_LOG_LINES_PER_MIN
#endif
#define RETRY_MS 10000

static struct {
    pthread_mutex_t mu;
    int fd, on;                         /* on: init was called */
    char who[8], path[300], context[200];
    long long window_ms, retry_ms;
    int lines, left_out;
} AL = { .mu = PTHREAD_MUTEX_INITIALIZER, .fd = -1 };

long long alog_now_ms(void) { return ALOG_NOW_MS(); }

static int al_open(void) {
    AL.fd = open(AL.path, O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0644);
    return AL.fd;
}

void alog_init(const char *who, const char *path) {
    pthread_mutex_lock(&AL.mu);
    if (AL.fd >= 0) close(AL.fd);
    AL.fd = -1; AL.on = 1; AL.window_ms = 0; AL.lines = AL.left_out = 0; AL.retry_ms = 0; AL.context[0] = 0;
    snprintf(AL.who, sizeof AL.who, "%s", who);
    snprintf(AL.path, sizeof AL.path, "%s", path ? path : "");
    pthread_mutex_unlock(&AL.mu);
}

void alog_close(void) {
    pthread_mutex_lock(&AL.mu);
    if (AL.fd >= 0) close(AL.fd);
    AL.fd = -1; AL.on = 0;
    pthread_mutex_unlock(&AL.mu);
}

void alog_context(const char *text) {
    pthread_mutex_lock(&AL.mu);
    snprintf(AL.context, sizeof AL.context, "%s", text ? text : "");
    pthread_mutex_unlock(&AL.mu);
}

static int al_same(const struct stat *a, const struct stat *b) { return a->st_dev == b->st_dev && a->st_ino == b->st_ino; }

static int al_format(char *b, size_t n, long long t, const char *tag, const char *text) {
    int k = snprintf(b, n, "%lld.%03lld %s %s%s", t / 1000, t % 1000, AL.who, tag, *text ? " " : "");
    if (k < 0) return 0;
    if ((size_t)k < n) {
        const int m = snprintf(b + k, n - (size_t)k, "%s", text);
        if (m > 0) k += m;
    }
    if ((size_t)k > n - 2) k = (int)n - 2;
    for (int i = 0; i < k; i++) if (b[i] == '\n' || b[i] == '\r') b[i] = ' ';
    b[k++] = '\n';
    return k;
}

static void al_put(const char *b, int n) {
    if (write(AL.fd, b, (size_t)n) < 0) { }
}

/* Past the cap the file moves to .1, by whichever process sees it first; the others find a new file at the path
 * and reopen it. A file that cannot be replaced is not written on. */
static void al_rotate(long long t) {
    struct stat ours, cur;
    if (fstat(AL.fd, &ours) != 0 || ours.st_size <= TG_LIMIT_LOG_BYTES) return;
    flock(AL.fd, LOCK_EX);
    if (lstat(AL.path, &cur) == 0 && al_same(&ours, &cur)) {
        char prev[310];
        snprintf(prev, sizeof prev, "%s.1", AL.path);
        rename(AL.path, prev);
    }
    flock(AL.fd, LOCK_UN);
    close(AL.fd);
    if (al_open() < 0 || fstat(AL.fd, &cur) != 0 || cur.st_size > TG_LIMIT_LOG_BYTES) {
        if (AL.fd >= 0) close(AL.fd);
        AL.fd = -1;
        AL.retry_ms = t + RETRY_MS;
        return;
    }
    if (AL.context[0]) {
        char b[ALOG_LINE];
        al_put(b, al_format(b, sizeof b, t, "context", AL.context));
    }
}

static void al_emit(const char *tag, const char *text, int echo) {
    char b[ALOG_LINE];
    const long long t = ALOG_NOW_MS();
    if (!AL.on) return;
    if (!AL.path[0]) {
        const int n = al_format(b, sizeof b, t, tag, text);
        if (echo && write(STDERR_FILENO, b, (size_t)n) < 0) { }
        return;
    }
    if (AL.fd < 0) {
        if (t < AL.retry_ms) return;
        if (al_open() < 0) { AL.retry_ms = t + RETRY_MS; return; }
    }
    if (t - AL.window_ms >= 60000 || t < AL.window_ms) {
        AL.window_ms = t;
        AL.lines = 0;
        if (AL.left_out) {
            char d[48];
            snprintf(d, sizeof d, "lines=%d", AL.left_out);
            al_put(b, al_format(b, sizeof b, t, "drop", d));
            AL.lines++;
            AL.left_out = 0;
        }
    }
    if (AL.lines >= ALOG_LINES_PER_MIN) { AL.left_out++; return; }
    AL.lines++;
    al_put(b, al_format(b, sizeof b, t, tag, text));
    al_rotate(t);
}

void alog(const char *tag, const char *fmt, ...) {
    char text[ALOG_LINE];
    va_list a;
    va_start(a, fmt);
    vsnprintf(text, sizeof text, fmt, a);
    va_end(a);
    pthread_mutex_lock(&AL.mu);
    al_emit(tag, text, 1);
    pthread_mutex_unlock(&AL.mu);
}

void alog_say(const char *prefix, const char *fmt, ...) {
    char text[ALOG_LINE - 40], full[ALOG_LINE];
    va_list a;
    va_start(a, fmt);
    vsnprintf(text, sizeof text, fmt, a);
    va_end(a);
    fprintf(stderr, "%s: %s\n", prefix, text);
    snprintf(full, sizeof full, "%s: %s", prefix, text);
    pthread_mutex_lock(&AL.mu);
    al_emit("msg", full, 0);
    pthread_mutex_unlock(&AL.mu);
}
