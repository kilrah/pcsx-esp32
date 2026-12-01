/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_CONTROL_H
#define PCSX_CONTROL_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/* The automatic state slot */
#define PCSX_CONTROL_AUTO_SLOT 10

esp_err_t pcsx_control_init(void);
void pcsx_control_set_running(bool running);
/* True while a resume is requested (the game runs or will). */
bool pcsx_control_running(void);
/* Single holder: stops between frames until release, preserving run state.
   Returns false if busy or refused at a measured frame boundary. timeout_ms
   bounds acceptance, not quiescence; once accepted, waits for the hold.
   While held, save/load/reset and further holds are busy. */
bool pcsx_control_hold(uint32_t timeout_ms);
void pcsx_control_release(void);
/* The holder only: a save or load run by the frontend task during the hold;
   returns its result. */
esp_err_t pcsx_control_held_state(bool load, unsigned slot);
void pcsx_control_status(void);
/* Slots 0-9 and PCSX_CONTROL_AUTO_SLOT. Returns a ticket, or 0 if busy or
   invalid. Requests also run while stopped.
   A single owner uses keep; its result stays until the next kept completion. */
uint32_t pcsx_control_request_state(bool load, unsigned slot, bool keep);
/* Shares the state queue; stays busy until reset has run in a resumed frame. */
uint32_t pcsx_control_request_reset(void);
/* Finds the ticket in the last four results or the kept result.
   Returns false during a concurrent write; callers retry. Reset yields ESP_OK. */
bool pcsx_control_result(uint32_t ticket, esp_err_t *result);
/* Handles requests between frames and while stopped. Returns true after a
   request or resume so the caller can reset its timing window. state returns
   the result of a save or load. */
bool pcsx_control_wait(void (*quiesce)(void), esp_err_t (*state)(bool load, unsigned slot),
        void (*reset)(void));

/* Rule pins: -1 (auto), 0 (off), 1 (on). The GPU thread applies prefetch
   at the next frame. */
enum pcsx_control_rule
{
    PCSX_RULE_PREFETCH,
    PCSX_RULES
};
void pcsx_control_pin_rule(enum pcsx_control_rule rule, int pin);
int pcsx_control_rule_pin(enum pcsx_control_rule rule);

/* With CONFIG_PCSX_GPU_APPROX: one texel per pixel pair in the 4 bpp
   polygon rows and vector passes (half horizontal texture resolution),
   in all of them (FULL) or where the texture is magnified along x (AUTO
   and AUTO_PLUS: u and v steps per pixel along x at most
   CONFIG_PCSX_GPU_APPROX_STEP or CONFIG_PCSX_GPU_APPROX_STEP_PLUS / 1024
   texel). In FULL and AUTO_PLUS the Gouraud vector passes also light
   each pair once (the pair has one color). The FLAT modes alone or with
   AUTO_PLUS and FULL also draw a Gouraud polygon, textured or not, whose
   vertex colors differ by at most Flat Max Diff (of 255) in every channel
   as the flat polygon of their mean color. Off until set
   (the menu sets the saved mode at boot); applies from the next half
   triangle, command or span. */
enum pcsx_gpu_approx
{
    PCSX_GPU_APPROX_OFF,
    PCSX_GPU_APPROX_AUTO,
    PCSX_GPU_APPROX_AUTO_PLUS,
    PCSX_GPU_APPROX_FULL,
    PCSX_GPU_APPROX_FLAT,
    PCSX_GPU_APPROX_AUTO_PLUS_FLAT,
    PCSX_GPU_APPROX_FULL_FLAT,
    PCSX_GPU_APPROX_MODES
};
void pcsx_control_set_gpu_approx(enum pcsx_gpu_approx mode);
enum pcsx_gpu_approx pcsx_control_gpu_approx(void);
/* Flat Max Diff of the FLAT modes: a Gouraud polygon whose vertex colors
   differ by at most max_diff (0..255; clamped) in every channel is drawn
   flat. CONFIG_PCSX_GPU_APPROX_FLAT until set; applies from the next
   Gouraud polygon command, and in the FLAT modes only. */
void pcsx_control_set_gpu_approx_flat(int max_diff);
int pcsx_control_gpu_approx_flat(void);
/* CONFIG_PCSX_PACE_GPU_TUNE (measurement): the hold's margin and cap (us),
   set by the console, read by the frontend task each frame; 0 keeps a
   value. Starts at main/pcsx_pace.h's constants. */
void pcsx_control_set_pace(uint32_t margin_us, uint32_t cap_us);
void pcsx_control_pace(uint32_t *margin_us, uint32_t *cap_us);

#endif
