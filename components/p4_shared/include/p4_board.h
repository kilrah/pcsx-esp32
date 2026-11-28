/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Functions each board provides to the shared code. */

#ifndef P4_BOARD_H
#define P4_BOARD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/* True once the SD card is mounted. Commands that use the card wait for it. */
bool p4_sd_ready(void);
/* The FatFs drive number of the mounted card, or 0xff */
uint8_t p4_sd_drive(void);

/* Bytes of a game folder name in p4_game_folders() */
#define P4_GAME_NAME 128

/* Without a folder, logs the saved game folder and the folders in
   /sdcard/roms. With one, saves it in /sdcard/game.txt for the next boot
   ("keep FOLDER": every boot) and restarts; "-" removes the file, which
   returns to CONFIG_PCSX_P4_GAME_DIR. Before that, with the game held
   (pcsx_control_hold()): the memory card is stored (a failure keeps the
   game), then the auto state slot if chosen (a failure is logged). */
void p4_game(const char *folder);
/* p4_game() that also shows an auto save failure with notice, 2 s before
   the restart. */
void p4_game_change(const char *folder, void (*notice)(const char *message));
/* The folders of /sdcard/roms that hold a CUE file, in name order; returns
   how many, at most max. Longer names are left out. */
int p4_game_folders(char (*names)[P4_GAME_NAME], int max);
/* Restarts with the game of this boot: kept for every boot if it was, else
   for the next boot; no auto state is saved. Returns only when that choice
   cannot be saved. */
void p4_game_restart(void);
/* The CUE file of this boot, or "" */
const char *p4_game_path(void);
/* The size of this game's state file in a slot (0-9, 10 auto), or -1
   without one. The file is the one a load reads: the slot file, else its
   .bak. */
long p4_state_size(unsigned slot);
/* Bytes of work for p4_state_picture() */
size_t p4_state_picture_bytes(void);
/* The picture of that state file: <slot file>.png, else its .bak, when its
   tag names that file's checksum. Returns its rows in work (see
   pcsx_png_decode()), or NULL. */
const uint8_t *p4_state_picture(unsigned slot, uint8_t *work);

/* Moves the DAC volume by steps of 3 dB, between -60 and 0 dB; 0 steps
   reads it. False without a speaker. The volume is saved 2 s after the
   last change. */
bool p4_audio_volume(int steps, int *db);
/* Mute: on 1 mutes the DAC, 0 unmutes, -1 only reads; state is the result.
   Sound, pacing and the volume go on. False without a speaker. Saved 2 s
   after the last change. */
bool p4_audio_mute(int on, bool *state);
/* Whether the speaker is on, and the stretch name. False without a speaker. */
bool p4_audio_state(bool *on, const char **stretch);

/* Menu mode: frames from the game are dropped, also converted ones that
   wait, so the GPU thread gets its buffers back. Menu pictures are RGB565
   at the UI size (p4_ui_width x p4_ui_height), scaled to the panel by the
   UI scale. Open copies the screen as sent into saved at the UI size;
   close shows saved again and ends the mode. */
esp_err_t p4_lcd_menu_open(uint16_t *saved);
esp_err_t p4_lcd_menu_present(const uint16_t *picture);
void p4_lcd_menu_close(const uint16_t *saved);
/* With CONFIG_PCSX_P4_VIRTUAL_PAD: the menu's layers, for showing the touch
   pad above the dimmed screen and below the menu: background (RGB565) and
   the menu alone (ARGB8888), both at the UI size, filled before each
   p4_lcd_menu_present(). NULL: the composed picture only, also until the
   pad first shows. */
uint32_t *p4_lcd_menu_layer(uint16_t **background);

/* The 480-line modes the board shows, as bits 1 << enum pcsx_interlace */
unsigned p4_board_interlace_modes(void);
/* The board's panel output (frames, menu pictures, captures) */
struct pcsx_panel;

esp_err_t p4_lcd_init(void);
/* Gives the core an RGB565 buffer that the PPA is not reading. */
bool p4_lcd_framebuffer(unsigned width, unsigned height, void **pixels, size_t *pitch);
/* The panel as pcsx_board_panel_info gives it. */
void p4_lcd_panel(struct pcsx_panel *panel);
/* Scales an RGB565 frame to the panel and queues it for sending. */
esp_err_t p4_lcd_present(const void *pixels, unsigned width, unsigned height,
        size_t pitch);

/* Converted frames from CPU1: acquire returns a source buffer index, or -1
   without output. A frame waiting for the PPA can be dropped for a new one. */
int p4_lcd_frame_acquire(unsigned width, unsigned height, void **pixels, size_t *pitch);
/* Queues an acquired buffer for scaling; frame is the request frame, field
   as in pcsx_board_frame_submit(). */
void p4_lcd_frame_submit(int index, unsigned width, unsigned height, size_t pitch,
        uint32_t frame, unsigned field);
/* The task that sends panel buffers. */
void *p4_lcd_task(void);
/* See pcsx_board_gpu_wait_begin() and pcsx_board_gpu_wait(). */
void p4_lcd_gpu_wait_begin(void);
void p4_lcd_gpu_wait(uint32_t wait_us, void *gpu_task, bool reset);

/* The card supply, off or on, for a power cycle after a failed mount.
   Boards without a switch do nothing. */
void p4_board_sd_power(bool on);

/* Captures a completed panel frame and prints it as base64 RGB565; with
   deflate, as a raw deflate stream when that is smaller. */
esp_err_t p4_lcd_screenshot(bool deflate);
/* Captures like a screenshot and logs the CRC32 of the RGB565 picture and of
   the rows between the status bars as 8-bit RGB. */
esp_err_t p4_lcd_screen_crc(void);

/* Logs the build version, ELF SHA256 prefix and app partition, and the game
   of this boot with the source of its folder. */
void p4_info(void);
/* "sd": logs the card state. "sd retry": asks the waiting main task to mount
   the card again. */
void p4_sd_command(const char *args);

/* Touch virtual pad, on boards that select CONFIG_PCSX_P4_VIRTUAL_PAD.
   Without a working panel: unavailable, and the rest do nothing or return 0
   (opacity: 25). */
/* Before p4_menu_init(), which applies the saved choice. */
void p4_board_virtual_pad_init(void);
bool p4_board_virtual_pad_available(void);
bool p4_board_virtual_pad_enabled(void);
void p4_board_set_virtual_pad(bool enabled);
/* 25, 50 or 100 percent */
unsigned p4_board_virtual_pad_opacity(void);
void p4_board_set_virtual_pad_opacity(unsigned percent);
/* One atomic snapshot: buttons in bits 0..15, P4_VIRTUAL_PAD_MENU in bit 16. */
uint32_t p4_board_virtual_input(void);
/* Bits pressed since the last call, for the console task only. */
uint32_t p4_board_virtual_pressed(void);
/* With CONFIG_PCSX_P4_USB_PAD, in p4_board.c: USB pad buttons held now
   reach the game only after their release. */
void p4_board_usb_pad_cancel(void);
/* Releases all contacts; they count again once all are lifted. */
void p4_board_virtual_pad_cancel(void);

/* Prints console data unfiltered, without splitting log lines. */
int p4_console_printf(const char *format, ...)
        __attribute__((format(printf, 1, 2)));
/* Prints "TAG <base64>" lines with up to 57 input bytes each. */
void p4_console_base64(const char *tag, const uint8_t *data, size_t size);

#endif
