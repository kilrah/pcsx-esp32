/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* p4_menu.c without the menu (CONFIG_PCSX_P4_MENU off) and with GPU Approx:
   p4_menu_init() sets the saved gpu_approx mode, else the board's default
   (built with the Flat default). */
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "pcsx_control.h"

static char setting_approx[12];
static enum pcsx_gpu_approx approx_mode = PCSX_GPU_APPROX_FULL;

void mock_log(const char *format, ...) {}

bool p4_setting_get(const char *key, char *value, size_t size)
{
    if (strcmp(key, "gpu_approx") || !setting_approx[0])
        return false;
    snprintf(value, size, "%s", setting_approx);
    return true;
}

void pcsx_control_set_gpu_approx(enum pcsx_gpu_approx mode) { approx_mode = mode; }
enum pcsx_gpu_approx pcsx_control_gpu_approx(void) { return approx_mode; }
static int flat_diff = 16;
void pcsx_control_set_gpu_approx_flat(int max_diff) { flat_diff = max_diff; }
int pcsx_control_gpu_approx_flat(void) { return flat_diff; }

#include "p4_menu.c"

void pcsx_board_panel_info(struct pcsx_panel *panel) { memset(panel, 0, sizeof(*panel)); }

int main(void)
{
    static const struct { const char *text; enum pcsx_gpu_approx mode; } boot[] = {
        {"", PCSX_GPU_APPROX_FLAT}, {"Full", PCSX_GPU_APPROX_FLAT}, {"off", PCSX_GPU_APPROX_OFF},
        {"full+flat", PCSX_GPU_APPROX_FULL_FLAT},
    };
    for (unsigned i = 0; i < sizeof(boot) / sizeof(boot[0]); i++)
    {
        snprintf(setting_approx, sizeof(setting_approx), "%s", boot[i].text);
        approx_mode = PCSX_GPU_APPROX_FULL;
        p4_menu_init();
        assert(approx_mode == boot[i].mode);
    }
    puts("no menu approx OK");
    return 0;
}
