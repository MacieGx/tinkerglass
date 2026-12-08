// SPDX-License-Identifier: AGPL-3.0-or-later
/* alog.c: the analog mod's diagnostic log, one line per event (README.md, Log).
 *
 *   <t> <who> <tag> key=value ...
 *
 * t is the monotonic clock in seconds, who the process (svc, view, scan, cli). Lines go to
 * TG_ANALOG_LOG_FILE in the run folder by append, so the service and its children can share it; a
 * process writes at most TG_ANALOG_LOG_LINES_PER_MIN lines a minute, and the file moves to .1 at
 * TG_LIMIT_LOG_BYTES. */
#ifndef ANALOG_ALOG_H
#define ANALOG_ALOG_H
#include <stddef.h>

#define ALOG_LINE 512

/* path NULL: the lines go to stderr, for a run by hand. Without a call nothing is written. */
void alog_init(const char *who, const char *path);
void alog_close(void);

/* The line that opens a new file after a rotation, so that a file read alone says what is running */
void alog_context(const char *text);

void alog(const char *tag, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* What used to be a bare fprintf(stderr, "<prefix>: ..."): both there and here, as `msg` */
void alog_say(const char *prefix, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* The monotonic clock in ms: the same one the lines carry */
long long alog_now_ms(void);
#endif
