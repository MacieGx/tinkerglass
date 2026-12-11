/*
 * view.h — which rows of DJI's Select Aircraft list are left out (pure, host-tested in test/).
 *
 * DJI's list is a table of product types (DuStatusMenu::UavSwitchDataSource, filled once at UI
 * start from the registered aircraft). The mod leaves that table alone and only removes rows: a
 * row whose type is hidden, unless the radio mark is on it, so the mark always has a row to sit
 * on. Every other row stays, rows another mod adds past the table included.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef AL_VIEW_H
#define AL_VIEW_H

#define AL_LUT_MAX 13   /* DJI's table: int[13] */

/* The product types DJI's table holds on 01.00.1600, in its order; mod.json has one setting
 * "show_<type>" for each, in the same order. A type not listed here is always shown. */
static const int AL_TYPES[] = { 152, 159, 182, 158, 289, 124, 140, 141, 120, 126 };
#define AL_NTYPES ((int)(sizeof AL_TYPES / sizeof AL_TYPES[0]))

/* hide: bit i hides AL_TYPES[i] */
static inline int al_hidden(int type, unsigned hide) {
    for (int i = 0; i < AL_NTYPES; i++)
        if (AL_TYPES[i] == type) return (int)(hide >> i & 1u);
    return 0;
}

/* 1 if table index row of lut[n] is left out. selected: the index the radio mark is on (kept
 * even when hidden); outside the table (-1, analog's ANALOG at n) keeps none. A row outside the table is not DJI's and is never left out. */
static inline int al_row_hidden(const int *lut, int n, int selected, unsigned hide, int row) {
    if (n > AL_LUT_MAX) n = AL_LUT_MAX;
    if (row < 0 || row >= n || row == selected) return 0;
    return al_hidden(lut[row], hide);
}

#endif
