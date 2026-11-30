/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_PROFILE_H
#define PCSX_PROFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "pcsx_board.h"

enum pcsx_profile_phase
{
    PCSX_PROFILE_RUN,
    PCSX_PROFILE_CORE,
    /* Parts of core, once per frame. */
    PCSX_PROFILE_CPU,
    PCSX_PROFILE_GTE,
    PCSX_PROFILE_GPU,
    PCSX_PROFILE_SPU,
    PCSX_PROFILE_MDEC,
    PCSX_PROFILE_CD,
    PCSX_PROFILE_VOUT,
    PCSX_PROFILE_HW,
    PCSX_PROFILE_RCNT,
    PCSX_PROFILE_WAIT,
    /* Frontend mutex/condition waits, included in GPU time during frames. */
    PCSX_PROFILE_GPU_WAIT,
    PCSX_PROFILE_COPY,
    PCSX_PROFILE_SCALE,
    PCSX_PROFILE_SCALE_WAIT,
    /* Submission of a scale job on the frontend task. */
    PCSX_PROFILE_SCALE_SUBMIT,
    PCSX_PROFILE_VIDEO_RPC,
    PCSX_PROFILE_INPUT_RPC,
    PCSX_PROFILE_DISC_RPC,
    PCSX_PROFILE_REPORT,
    PCSX_PROFILE_PHASES
};

enum pcsx_profile_disc_op
{
    PCSX_PROFILE_FILE_OTHER,
    PCSX_PROFILE_FILE_READ,
    PCSX_PROFILE_FILE_SEEK
};

/* Output of frames converted on the GPU thread, and GPU thread yields.
   Values are microseconds, or frontend frames finished since the request for
   the ages. */
enum pcsx_profile_output
{
    PCSX_PROFILE_OUT_CONVERT,
    PCSX_PROFILE_OUT_CONVERT_AGE,
    /* Parts of a conversion; BLIT_RUN subtracts CPU1 idle, LCD and speaker task time. */
    PCSX_PROFILE_OUT_WAIT,
    PCSX_PROFILE_OUT_CLEAR,
    PCSX_PROFILE_OUT_BLIT,
    PCSX_PROFILE_OUT_BLIT_RUN,
    PCSX_PROFILE_OUT_DROP,
    PCSX_PROFILE_OUT_SUBMIT,
    PCSX_PROFILE_OUT_LCD_DROP,
    PCSX_PROFILE_OUT_SENT_AGE,
    PCSX_PROFILE_OUT_GPU_YIELD,
    /* VRAM prefetch: 1 or 0 per window of the GPU limit check, the time of
       each change, and the wait for the GPU thread per frame in windows
       without prefetch. */
    PCSX_PROFILE_OUT_VRAM_WINDOW,
    PCSX_PROFILE_OUT_VRAM_CHANGE,
    PCSX_PROFILE_OUT_VRAM_OFF_WAIT,
    /* 1 or 0 per frame: converted by other hardware or by the CPU */
    PCSX_PROFILE_OUT_CONVERT_HW,
    /* Bob fields whose convert by other hardware went on while the GPU
       thread drew (one per field): the time from the start to the finish,
       the transfer time, the polygons and words drawn meanwhile, and 1 at
       the entry of the end (enum pl_vout_end: convert done, drawing command,
       queue command, empty queue, thread exit). */
    PCSX_PROFILE_OUT_OVERLAP,
    PCSX_PROFILE_OUT_OVERLAP_DMA,
    PCSX_PROFILE_OUT_OVERLAP_CMDS,
    PCSX_PROFILE_OUT_OVERLAP_WORDS,
    PCSX_PROFILE_OUT_OVERLAP_END,
    /* Flip helper jobs (one per pending field it served): busy is the wall
       time of its start and submit calls (preemption and the touch
       overlay's waits included; the settle in the finish and the wait for
       the transfer not; TASKS pcsx_flip has its run time), post to done,
       and the time the GPU thread's finish still waited for it */
    PCSX_PROFILE_OUT_FLIP_HELPER = PCSX_PROFILE_OUT_OVERLAP_END + 5,
    PCSX_PROFILE_OUT_FLIP_HELPER_SPAN,
    PCSX_PROFILE_OUT_FLIP_HELPER_WAIT,
    /* The hold before a frame while the GPU limits (pcsx_pace.h), one per
       frame the rule ran: the hold asked, the wait in the flip requests
       (the rule's); 1 for frames that waited less than half the margin
       there, were held the most, or did not wait there; the GPU thread's
       wait for commands meanwhile (frames it waited in); all of
       retro_run's GPU wait; the time the hold took beyond the one asked
       (the timer, then the task's turn on CPU0; frames with it); 1 for a
       next hold cut by the ceiling learned from late frames; the part of
       the GPU thread's wait that fell in the hold (frames) */
    PCSX_PROFILE_OUT_PACE_HOLD,
    PCSX_PROFILE_OUT_PACE_WAIT,
    PCSX_PROFILE_OUT_PACE_LATE,
    PCSX_PROFILE_OUT_PACE_CAP,
    PCSX_PROFILE_OUT_PACE_ZERO,
    PCSX_PROFILE_OUT_PACE_IDLE,
    PCSX_PROFILE_OUT_PACE_RAW,
    PCSX_PROFILE_OUT_PACE_OVER,
    PCSX_PROFILE_OUT_PACE_CEILED,
    PCSX_PROFILE_OUT_PACE_HOLD_IDLE,
    PCSX_PROFILE_OUTPUTS
};
#define PCSX_PROFILE_OVERLAP_ENDS 5

/* Emulation state after a frame range, taken outside its time on the
   frontend task: CRC32 of video RAM and main RAM, and the MDEC output
   checksum when the build keeps one. */
struct pcsx_profile_state
{
    uint32_t vram_crc, ram_crc;
    bool mdec;
    uint32_t mdec_sum;
    uint64_t mdec_bytes;
};
typedef void (*pcsx_profile_check)(struct pcsx_profile_state *state);
/* Receives each JSON report. */
typedef esp_err_t (*pcsx_profile_sink)(const char *json, size_t size);
/* Waits until earlier console output is sent. */
typedef void (*pcsx_profile_drain)(void);

/* Events that make a frame range unsuitable for comparison. */
enum pcsx_profile_disturbance
{
    PCSX_PROFILE_INPUT = 1,
    PCSX_PROFILE_SCREENSHOT = 2,
    PCSX_PROFILE_COMMAND = 4,
    PCSX_PROFILE_LOG = 8,
    PCSX_PROFILE_WATCHDOG = 16,
    PCSX_PROFILE_CARD = 32
};

/* All counters belong to the frontend task. Times use the guest clock. */
void pcsx_profile_record(enum pcsx_profile_phase phase, uint32_t duration_us);
uint64_t pcsx_profile_io_time(void);
void pcsx_profile_disc(enum pcsx_profile_disc_op op, int result);
void pcsx_profile_video(bool duplicate, unsigned width, unsigned height);
void pcsx_profile_audio(unsigned frames);
/* Speaker stats after a frame; logged as AUDIO with each window. */
void pcsx_profile_speaker(const struct pcsx_board_audio_stats *stats);
void pcsx_profile_av(double fps, double sample_rate, unsigned region);
esp_err_t pcsx_profile_start(pcsx_profile_sink sink, pcsx_profile_drain drain);
/* Discards the current interval after a stop without resetting frame totals.
   A frame range in progress is reported as interrupted. Takes a requested
   range (pcsx_profile_measure). */
void pcsx_profile_reset_window(void);
esp_err_t pcsx_profile_frame(void);
/* Requests one frame range from any task. The frontend task takes it
   between frames: on a resume or state load, else after the current frame.
   warmup frames run, then frames are measured and reported, and the game
   stops. During configured ranges it starts when they end. False while a
   request is pending or measured, or for 0 frames. */
bool pcsx_profile_measure(uint32_t warmup, uint32_t frames);
/* Logs "CRC vram= ram=" (and "mdec=") with each range report; NULL turns
   it off. */
void pcsx_profile_set_check(pcsx_profile_check check);
/* Readable from any task. */
uint32_t pcsx_profile_frame_count(void);
/* Frames so far, with the time the last one ended and the count of
   interruptions (stops, state requests) before it, read together; an
   interruption is counted from the end of the first frame after it. */
uint32_t pcsx_profile_progress(int64_t *last_us, uint32_t *interruptions);
/* Frames frameskip did not draw: the frontend task adds them, any task
   reads the total. */
void pcsx_profile_skipped_add(uint32_t frames);
uint32_t pcsx_profile_skipped(void);
/* The frontend task stopped or served a request between frames. */
void pcsx_profile_interrupted(void);
uint32_t pcsx_profile_rate_millihz(void);
/* Code cache bytes in use and available, flushes because it was full,
   code regions dropped to make room, and blocks and step blocks
   translated. The getter returns the size, 0 without generated code;
   readable from any task. */
void pcsx_profile_code_cache(uint32_t used, uint32_t size, uint32_t flushes, uint32_t drops,
        uint32_t compiles);
uint32_t pcsx_profile_code_cache_usage(uint32_t *used, uint32_t *flushes);
/* True while a frame range is measured; optional logs are skipped. */
bool pcsx_profile_quiet(void);
void pcsx_profile_skip_log(void);
/* Marks the frame range in progress. Callable from any task. */
void pcsx_profile_disturb(enum pcsx_profile_disturbance event);
/* Counts a task watchdog timeout. Current and later ranges are disturbed
   until reboot. Callable from interrupts. */
void pcsx_profile_watchdog(void);
/* Paired calls track log or screenshot output across range boundaries. */
void pcsx_profile_output_begin(bool screenshot);
void pcsx_profile_output_end(bool screenshot);
/* Adds an output event. Callable from any task or interrupt. */
void pcsx_profile_output(enum pcsx_profile_output event, uint32_t value);
/* Adds values[i] to event first + i under one lock, skipping
   PCSX_PROFILE_OUTPUT_NONE. Callable from any task. */
#define PCSX_PROFILE_OUTPUT_NONE UINT32_MAX
void pcsx_profile_outputs(enum pcsx_profile_output first, const uint32_t *values, unsigned count);
/* Sets the guest frame count after each frontend frame. */
void pcsx_profile_output_clock(uint32_t frame);
/* Frontend frames finished since a request at this guest frame count.
   Readable from any task. */
uint32_t pcsx_profile_output_age(uint32_t frame);
/* Adds a frontend GPU wait to the totals of its call site. */
void pcsx_profile_gpu_wait(const void *caller, bool cond, uint32_t duration_us);

#endif
