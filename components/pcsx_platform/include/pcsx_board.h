/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_BOARD_H
#define PCSX_BOARD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

esp_err_t pcsx_board_init(void);

enum pcsx_panel_format
{
    PCSX_PANEL_RGB565,
    PCSX_PANEL_XRGB8888
};

/* The display as the board drives it. */
struct pcsx_panel
{
    /* Shown size in pixels, after rotation */
    uint16_t width, height;
    /* Degrees: 0, 90, 180 or 270, done by the panel or the board */
    uint16_t rotation;
    enum pcsx_panel_format format;
    /* Bytes that panel buffers and their rows are aligned to */
    uint16_t align;
    /* True: DMA scans whole frame buffers; false: rows are written to it */
    bool scanout;
};

void pcsx_board_panel_info(struct pcsx_panel *panel);

/* Logical UI scale: 2 for panels at least 640x480, otherwise 1. */
static inline unsigned pcsx_panel_ui_scale(const struct pcsx_panel *panel)
{
    return panel->width >= 640 && panel->height >= 480 ? 2 : 1;
}

/* The game picture keeps 4:3: the largest 4:3 area centred on the panel,
   with borders on the other axis. */
static inline void pcsx_panel_game_area(const struct pcsx_panel *panel, unsigned *x,
        unsigned *y, unsigned *width, unsigned *height)
{
    unsigned w = panel->width, h = panel->height;

    if (w * 3 > h * 4)
        w = h * 4 / 3;
    else
        h = w * 3 / 4;
    *x = (panel->width - w) / 2;
    *y = (panel->height - h) / 2;
    *width = w;
    *height = h;
}

/* The panel size in pixels. */
static inline void pcsx_board_panel(unsigned *width, unsigned *height)
{
    struct pcsx_panel panel;

    pcsx_board_panel_info(&panel);
    *width = panel.width;
    *height = panel.height;
}

/* On panels narrower than 512 the core's scale_hires makes 512- and
   640-wide frames 320 wide and halves frames of more than 256 lines. */
static inline bool pcsx_frame_halved(unsigned panel_width)
{
    return panel_width < 512;
}

/* The largest frame the frontend passes for a panel: widths are 256, 320,
   368, 512 or 640, heights 240 or 256, doubled when interlaced. */
static inline void pcsx_frame_max(unsigned panel_width, unsigned *width, unsigned *height)
{
    bool halved = pcsx_frame_halved(panel_width);

    *width = halved ? 368 : 640;
    *height = halved ? 256 : 512;
}
esp_err_t pcsx_board_connect(char *game_path, size_t capacity);
/* Slot zero path, or ESP_ERR_NOT_SUPPORTED without writable state storage. */
esp_err_t pcsx_board_state_path(const char *game_path, char *path, size_t capacity);
/* Memory card 1 file, or ESP_ERR_NOT_SUPPORTED without writable storage.
   ESP_ERR_INVALID_STATE: card files may be in the middle of a change. */
esp_err_t pcsx_board_card_path(const char *game_path, char *path, size_t capacity);
/* Automatic state save on a game change and load at boot: the settings,
   both false without CONFIG_PCSX_STATE_AUTO. */
void pcsx_board_state_auto(bool *save, bool *load);
/* Raw deflate of size bytes into out (size bytes); 0 when not smaller or
   not possible. */
size_t pcsx_board_deflate(const uint8_t *data, size_t size, uint8_t *out);
/* Supplies the RGB565 buffer the core renders the next frame into. False
   leaves the core on its own buffer. */
bool pcsx_board_framebuffer(unsigned width, unsigned height, void **pixels, size_t *pitch);
esp_err_t pcsx_board_video(const void *pixels, unsigned width, unsigned height, size_t pitch);
/* Output of RGB565 frames converted on the GPU thread. Acquire returns a
   buffer index, or -1 without this output; submit queues the buffer. frame
   is the frame count when the frame was requested; field is 1 when the rows
   of a 480-line frame shown as one field (Bob) are its odd display rows,
   which go one panel row lower, else 0. */
bool pcsx_board_frame_output(void);
int pcsx_board_frame_acquire(unsigned width, unsigned height, void **pixels, size_t *pitch);
void pcsx_board_frame_submit(int index, unsigned width, unsigned height, size_t pitch,
        uint32_t frame, unsigned field);
/* Converts h rows of w BGR555 pixels to RGB565 with other hardware. Row i
   is at vram + ((offset + i * stride) & 0xfffff), does not wrap at the
   right edge of VRAM, and goes to dst + i * pitch, in a buffer that starts
   and ends on a 64-byte boundary. False leaves the rows to the CPU; they may
   be partly written then. Called from the GPU thread. */
bool pcsx_board_convert_bgr555(uint8_t *dst, size_t pitch, const uint8_t *vram,
        unsigned offset, unsigned stride, int w, int h);
/* The same convert in two steps: start returns true when the transfer runs;
   until finish no CPU writes the output rows or the VRAM rows it reads.
   done tells without waiting whether the transfer ended. finish waits for
   it, 20 ms from the start at most (2 ticks more when the end is seen and
   its semaphore give has not come yet), and returns false when the CPU must
   convert the rows (they may be partly written); dma_us (if not NULL) gets
   the time from the start to the end of the transfer, or 0. One run at a
   time and one caller at a time: the GPU thread, or the flip helper on CPU0
   from the post of a pending field to its end. */
bool pcsx_board_convert_start(uint8_t *dst, size_t pitch, const uint8_t *vram,
        unsigned offset, unsigned stride, int w, int h);
bool pcsx_board_convert_done(void);
bool pcsx_board_convert_finish(uint32_t *dma_us);
/* The start in two parts: the write-back of the VRAM rows (false: the
   convert is off or the rows do not fit), then the start without it, maybe
   from another task. Between them no CPU writes those VRAM rows. */
bool pcsx_board_convert_write_back(const uint8_t *vram, unsigned offset, unsigned stride, int w,
        int h);
bool pcsx_board_convert_start_clean(uint8_t *dst, size_t pitch, const uint8_t *vram,
        unsigned offset, unsigned stride, int w, int h);
/* Board task on the core of the GPU thread, or NULL; for run time stats. */
void *pcsx_board_frame_task(void);
/* Around each emulated frame: begin right before it; then CPU0's wait for the
   GPU thread in it and the GPU thread task (NULL without one). reset starts a
   new series (start, resume, state, reset, stop, unload). */
void pcsx_board_gpu_wait_begin(void);
void pcsx_board_gpu_wait(uint32_t wait_us, void *gpu_task, bool reset);
int pcsx_board_input(void);
esp_err_t pcsx_board_profile(const char *json, size_t size);
/* Waits until earlier console output is sent. */
void pcsx_board_drain_output(void);
/* Writes color to columns x .. x + w - 1 of the rows y .. y + h - 1 that are
   multiples of step (1 or 2) in the 1024 x 512 vram, with other hardware.
   With step 2, column x + the row stride of row y is column x of row y + 1.
   False leaves the fill to the CPU. */
bool pcsx_board_vram_fill(uint16_t *vram, int x, int y, int w, int h, uint16_t color, int step);
/* PS1 RAM and VRAM of the loaded game, for hardware prefetch. */
void pcsx_board_prefetch(const void *ram, size_t ram_size, const void *vram, size_t vram_size);
/* Adds VRAM to the prefetch areas or takes it out. Called from the
   renderer's thread, between VRAM fills. False: not supported, or VRAM
   stays as it was. */
bool pcsx_board_prefetch_vram(bool on);
/* Speaker output; without a speaker, false or 0 and sound is dropped.
   Write queues interleaved stereo frames from the frontend task and
   returns the frames taken. Balance is the queue level against its target
   (-1 empty, 0 on target, at most +1), averaged while playing; fill is the
   level now as a multiple of the target. Stretch is how much longer the
   sound plays now than its written length, 1 for none and without a
   speaker. Flush drops queued sound; play restarts muted once the target
   is queued again. */
bool pcsx_board_audio(void);
/* True while the speaker plays (audio on) */
bool pcsx_board_audio_on(void);
size_t pcsx_board_audio_write(const int16_t *stereo, size_t frames);
float pcsx_board_audio_balance(void);
float pcsx_board_audio_fill(void);
float pcsx_board_audio_stretch(void);
void pcsx_board_audio_flush(void);
/* Queued sound; queue shortages, I2S send queue overflows, stretched
   blocks and their time since boot; the longest stretched block since the
   last call; the stretch ratio now (1000 for none). */
struct pcsx_board_audio_stats
{
    unsigned queued_ms, underruns, overflows;
    unsigned stretch_blocks, stretch_us, stretch_max_us, ratio_milli;
};
bool pcsx_board_audio_stats(struct pcsx_board_audio_stats *stats);
/* The speaker task, or NULL; for run time stats. */
void *pcsx_board_audio_task(void);
/* Board upkeep between frames on the frontend task, such as saving
   changed settings. */
void pcsx_board_frame_end(void);
/* The frameskip chosen on the board: 0 off, PCSX_BOARD_FRAMESKIP_AUTO (skip
   while the speaker queue is below threshold percent of its target; with
   the speaker off, while the frame starts late against the wall clock), or
   1-9 frames skipped after each drawn one. changes, if given, moves with each
   change. */
#define PCSX_BOARD_FRAMESKIP_AUTO (-1)
int pcsx_board_frameskip(unsigned *threshold, uint32_t *changes);
/* True while CPU and GTE stalls are emulated, as chosen on the board; on at
   first. */
bool pcsx_board_stalls(void);
/* How 480-line (interlaced) frames are drawn and shown */
enum pcsx_interlace
{
    /* Both fields each frame, shown as 480 lines */
    PCSX_INTERLACE_PROGRESSIVE,
    /* The even field, shown as 240 lines */
    PCSX_INTERLACE_DISCARD,
    /* The field just drawn, shown as 240 lines at its own position */
    PCSX_INTERLACE_BOB,
    /* VRAM as it is: the new field with the one before, 480 lines */
    PCSX_INTERLACE_WEAVE,
    PCSX_INTERLACE_MODES
};
/* The 480-line mode chosen on the board; any task. */
enum pcsx_interlace pcsx_board_interlace(void);

/* The mode until a choice is saved: Discard on panels of fewer than 480
   rows, Bob on the others. */
static inline enum pcsx_interlace pcsx_interlace_default(unsigned panel_height)
{
    return panel_height < 480 ? PCSX_INTERLACE_DISCARD : PCSX_INTERLACE_BOB;
}

#endif
