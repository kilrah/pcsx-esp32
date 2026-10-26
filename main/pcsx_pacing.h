/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_PACING_H
#define PCSX_PACING_H

#include <stdint.h>

/* Frame deadlines at the game's rate */
struct pcsx_pacing
{
    double next_us, period_us;
};

void pcsx_pacing_init(struct pcsx_pacing *pacing, double fps, int64_t now_us);
/* Starts the deadlines again from now, after a stop or a state load. */
void pcsx_pacing_restart(struct pcsx_pacing *pacing, int64_t now_us);
/* Moves the deadline past a finished frame and returns the wait before the
   next one, 0 when it is due. balance and fill are the speaker queue's
   (pcsx_board_audio_balance and _fill), 0 without a speaker. */
int64_t pcsx_pacing_next(struct pcsx_pacing *pacing, int64_t now_us, float balance, float fill);
/* How late a frame starting now is against its deadline, in us; 0 or less
   on time. */
double pcsx_pacing_late(const struct pcsx_pacing *pacing, int64_t now_us);

#endif
