/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* GPU Approx in pcsx_control.c: the values the renderer reads for each mode
   and Flat Max Diff. pcsx_gpu_approx_flat is Flat Max Diff plus one in the
   Flat modes and 0 in the others; a new Flat Max Diff applies at once in a
   Flat mode and from the next Flat mode otherwise; values are clamped to
   0..255; the board's value before any is set. */

#include <assert.h>
#include <stdio.h>

#include "pcsx_control.c"

void mock_log(const char *format, ...) {}
uint32_t pcsx_profile_frame_count(void) { return 0; }

EventGroupHandle_t xEventGroupCreate(void) { return NULL; }
EventBits_t xEventGroupGetBits(EventGroupHandle_t group) { return 0; }
EventBits_t xEventGroupSetBits(EventGroupHandle_t group, EventBits_t set) { return 0; }
EventBits_t xEventGroupClearBits(EventGroupHandle_t group, EventBits_t clear) { return 0; }
EventBits_t xEventGroupWaitBits(EventGroupHandle_t group, EventBits_t wait, int clear, int all,
        unsigned ticks)
{
    return 0;
}

int main(void)
{
    assert(pcsx_control_gpu_approx_flat() == CONFIG_PCSX_GPU_APPROX_FLAT);
    for (int mode = 0; mode < PCSX_GPU_APPROX_MODES; mode++)
    {
        pcsx_control_set_gpu_approx((enum pcsx_gpu_approx)mode);
        int flat = mode >= PCSX_GPU_APPROX_FLAT;
        assert(pcsx_gpu_approx_flat == (flat ? CONFIG_PCSX_GPU_APPROX_FLAT + 1 : 0));
        pcsx_control_set_gpu_approx_flat(32);
        assert(pcsx_control_gpu_approx_flat() == 32);
        assert(pcsx_gpu_approx_flat == (flat ? 33 : 0));
        pcsx_control_set_gpu_approx_flat(CONFIG_PCSX_GPU_APPROX_FLAT);
    }
    pcsx_control_set_gpu_approx(PCSX_GPU_APPROX_OFF);
    pcsx_control_set_gpu_approx_flat(48);
    assert(pcsx_gpu_approx_flat == 0);
    pcsx_control_set_gpu_approx(PCSX_GPU_APPROX_FULL_FLAT);
    assert(pcsx_gpu_approx_flat == 49 && pcsx_gpu_approx == -1);
    pcsx_control_set_gpu_approx_flat(300);
    assert(pcsx_control_gpu_approx_flat() == 255 && pcsx_gpu_approx_flat == 256);
    pcsx_control_set_gpu_approx_flat(-5);
    assert(pcsx_control_gpu_approx_flat() == 0 && pcsx_gpu_approx_flat == 1);
    puts("control approx OK");
    return 0;
}
