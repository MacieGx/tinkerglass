// SPDX-License-Identifier: AGPL-3.0-or-later
/* radio.c: samples from the Sparrow2 radio (its receive hook on USB bulk interface 10). A thread
 * of its own keeps reading, so a late decoder never holds up the radio, which can only buffer
 * a few milliseconds. */
#ifndef ANALOG_RADIO_H
#define ANALOG_RADIO_H
#include <stdint.h>
#include "iq_pack.h"

#define RADIO_RATE      15360000u
#define RADIO_FRAME     8192u           /* header + samples, 0.5 ms: the radio looks at the antennas once per frame */
#define RADIO_FLAGS     (IQP_F_CACHED | IQP_F_HOLD | IQP_F_BW(4))

typedef struct {
    uint64_t t_us;                      /* when it had arrived */
    union { struct iqp_frame_hdr h; uint8_t bytes[RADIO_FRAME]; } u;
} radio_frame_t;

/* Counted since radio_start; backlog_max and ring_max since the last radio_stats_take */
typedef struct {
    uint32_t frames, overruns, restarts; int failed;
    uint32_t hook_pauses, backlog_max, ring_max;
    uint64_t hook_paused, hook_lost;        /* the hook's own counts, summed over its requests */
    uint64_t hook_samples, hook_frames;     /* what it sent */
    uint64_t pack_cycles, usb_cycles;       /* core cycles in its packer and in its USB writes (0 if the counter is stuck) */
    uint64_t hook_ticks, hook_cycles;       /* RTOS ticks its requests took, and the core cycles in them (ticks * cycles_per_tick) */
} radio_stats_t;

int  radio_open(void);                  /* 0, or -1: no radio, or no hook in it */
int  radio_hooked(void);                /* only looks */
int  radio_park(int wait_ms, const volatile int *stop);     /* just after its start: its search away from O4's channels */
int  radio_ready(void);                 /* the hook, and the firmware's tables are filled in */
int  radio_tune(int mhz);               /* only while not streaming */
#define RADIO_ALL       0x0f            /* the radio sends the best antenna, millisecond by millisecond (IQP_FMT_ANT) */
int  radio_start(int antennas, uint32_t flags);     /* RADIO_ALL, or 1, 2, 4 or 8 for one of them */
/* Receive gain in dB on the radio's own scale; a change while streaming costs a few ms of samples */
#define RADIO_GAIN_MIN  (-40)
#define RADIO_GAIN_MAX  40
#define RADIO_GAIN_NONE 1000
void radio_gain(int db);
/* The oldest frame not taken yet (NULL after timeout_ms); valid until radio_done(). */
radio_frame_t *radio_next(int timeout_ms);
void radio_done(void);
void radio_stats(radio_stats_t *s);
void radio_stats_take(radio_stats_t *s);    /* as radio_stats, and the maxima start over */
void radio_stop(void);                  /* stream off, the O4 search runs again */
void radio_close(void);                 /* stop, and the stock channels back */
uint64_t now_us(void);
#endif
