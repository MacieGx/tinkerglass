// SPDX-License-Identifier: AGPL-3.0-or-later
/* trim.c: the panel's pixel clock, moved by parts per million so that the panel follows the camera (pace.h). */
#ifndef ANALOG_TRIM_H
#define ANALOG_TRIM_H
#include "../gen/tg_analog_contract.h"
int  trim_open(void);           /* 0: the clock can be moved, and runs at its own rate; -1: not on this firmware, and nothing was touched */
void trim_set(double ppm);      /* faster by that much than its own rate; within TRIM_MOST */
void trim_close(void);          /* its own rate again */
void trim_back(void);           /* the same without having opened it: after a picture that did not end by itself */
#define TRIM_MOST ((double)TG_CLOCK_MOST_PPM)
#endif
