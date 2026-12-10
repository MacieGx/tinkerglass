// SPDX-License-Identifier: AGPL-3.0-or-later
/* screen.c: our pictures on the display's VIDEO0 plane, below the stock UI. */
#ifndef ANALOG_SCREEN_H
#define ANALOG_SCREEN_H
#include <stdint.h>

typedef struct screen_buf { uint8_t *y, *uv; int stride; } screen_buf_t;
typedef struct { uint32_t pushed, shown, dropped, errors; } screen_stats_t;

/* Centred on the panel; also makes the UI see-through. While the screen is taken it waits as long as wait() is not 0 */
int  screen_open(int w, int h, int (*wait)(void));
screen_buf_t *screen_get(void);         /* a buffer to draw into, NULL while the display has all */
void screen_put_back(screen_buf_t *b);  /* not shown after all */
int  screen_push(screen_buf_t *b);
void screen_stats(screen_stats_t *s);
/* The picture that is on the panel: what is written to it shows at the panel's next pass over those rows, once
 * screen_rows() has brought it out of the cache. Never given back. */
screen_buf_t *screen_front(void);
void screen_rows(screen_buf_t *b, int row0, int row1);
int  screen_vsync(void);                /* waits for the panel's next vertical sync; -1: cannot tell */
/* The panel's refresh: pixels in a row and rows, both with blanking, at 237.6 MHz. Near 59.94 or 50 Hz after
 * screen_open(), which changes it if need be; screen_close() puts it back. -1: it is not known how. */
int  screen_timing(int *h, int *v);
/* A new one takes effect while the panel stands still: stop, then start. The first vertical sync that screen_vsync()
 * sees comes one refresh of the timing before and about SCREEN_START us after the call to start, or SCREEN_START_NEW if the
 * new one differs (measured with the picture running). With the radio running too, 28 of 62 came SCREEN_START_FAST us after
 * it instead, to 0.2 ms, and the others up to 2.5 ms later than that; which of the two comes next cannot be told. */
#define SCREEN_START      7870
#define SCREEN_START_NEW  8670
#define SCREEN_START_FAST 100
int  screen_stop(int h, int v);
int  screen_start(void);
/* The 2D engine scales a doubled field (NV12, src_w x src_h at most) into the picture: NULL if it cannot. The CPU writes
 * the source rows, then screen_c2d_slice() scales rows [sa, sb) of a doubled field `rows` tall into a scratch frame and
 * copies the picture's part of source rows [a, a + n) into b. All row numbers multiples of 16. */
typedef struct { uint8_t *y, *uv; int stride, w, h; } screen_c2d_t;
screen_c2d_t *screen_c2d_open(int src_w, int src_h, int scratch_h);
void screen_c2d_clean(void);              /* before the engine writes buffers the CPU wrote */
#define C2D_TOP 3                       /* rows a direct slice reads above its own */
int  screen_c2d_direct(screen_buf_t *b, int rows, int a, int crop);   /* rows from a, crop rows read */
int  screen_c2d_slice(screen_buf_t *b, int rows, int sa, int sb, int a, int n);
void screen_c2d_stats(uint32_t *jobs, uint32_t *fails);
/* The plane shows src_w x src_h of each buffer scaled to out_w x out_h, centred (a test) */
int  screen_plane_scale(int src_w, int src_h, int out_w, int out_h, int type);
void screen_close(void);
#endif
