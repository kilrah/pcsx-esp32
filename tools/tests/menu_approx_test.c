/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Settings without the menu, with the Flat default for GPU Approx. */
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "pcsx_control.h"
#include "pcsx_profile.h"

static char setting_approx[12], setting_rate[8], setting_threshold[8];
static const char *old_rate, *old_threshold;
static bool quiet, fail_threshold;
static unsigned writes;
static enum pcsx_gpu_approx approx_mode = PCSX_GPU_APPROX_FULL;

void mock_log(const char *format, ...) {}

bool p4_setting_get(const char *key, char *value, size_t size)
{
    const char *text = !strcmp(key, "gpu_approx") ? setting_approx
            : !strcmp(key, "frame_rate") ? setting_rate
            : !strcmp(key, "frame_rate_threshold") ? setting_threshold
            : !strcmp(key, "frameskip") ? old_rate
            : !strcmp(key, "frameskip_threshold") ? old_threshold : NULL;
    if (!text || !*text)
        return false;
    return snprintf(value, size, "%s", text) < (int)size;
}

bool p4_setting_set(const char *key, const char *value)
{
    if (!strcmp(key, "frame_rate"))
        snprintf(setting_rate, sizeof(setting_rate), "%s", value);
    else
    {
        assert(!strcmp(key, "frame_rate_threshold"));
        if (fail_threshold)
            return false;
        snprintf(setting_threshold, sizeof(setting_threshold), "%s", value);
    }
    writes++;
    return true;
}

bool pcsx_profile_quiet(void) { return quiet; }
void pcsx_profile_disturb(enum pcsx_profile_disturbance event) {}
int64_t esp_timer_get_time(void) { return 0; }

void pcsx_control_set_gpu_approx(enum pcsx_gpu_approx mode) { approx_mode = mode; }
enum pcsx_gpu_approx pcsx_control_gpu_approx(void) { return approx_mode; }
static int flat_diff = 16;
void pcsx_control_set_gpu_approx_flat(int max_diff) { flat_diff = max_diff; }
int pcsx_control_gpu_approx_flat(void) { return flat_diff; }

#include "p4_menu.c"

void pcsx_board_panel_info(struct pcsx_panel *panel) { memset(panel, 0, sizeof(*panel)); }

static void test_frame_rate(void)
{
    unsigned threshold;

    assert(pcsx_board_frame_rate(&threshold, NULL) == PCSX_FRAME_RATE_GAME && threshold == 50);
    old_rate = "1";
    old_threshold = "40";
    strcpy(setting_rate, "24");
    strcpy(setting_threshold, "70");
    p4_menu_init();
    assert(pcsx_board_frame_rate(&threshold, NULL) == 24 && threshold == 70);
    p4_menu_upkeep();
    assert(!writes);

    assert(p4_menu_set_frame_rate("30") && p4_menu_set_frame_rate_threshold(60));
    assert(!p4_menu_set_frame_rate("off") && !p4_menu_set_frame_rate_threshold(61));
    assert(pcsx_board_frame_rate(&threshold, NULL) == 30 && threshold == 60);
    quiet = true;
    p4_menu_upkeep();
    assert(!writes);
    quiet = false;
    p4_menu_upkeep();
    assert(writes == 2 && !strcmp(setting_rate, "30") && !strcmp(setting_threshold, "60"));

    setting_rate[0] = setting_threshold[0] = '\0';
    old_rate = "9";
    p4_menu_init();
    assert(pcsx_board_frame_rate(&threshold, NULL) == 20 && threshold == 40);
    fail_threshold = true;
    assert(!p4_menu_settings_save() && writes == 3 && !strcmp(setting_rate, "20"));
    fail_threshold = false;
    p4_menu_upkeep();
    assert(writes == 3 && !setting_threshold[0]);
    assert(p4_menu_settings_save() && writes == 4 && !strcmp(setting_threshold, "40"));
    p4_menu_init();
    p4_menu_upkeep();
    assert(writes == 4);
}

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
    test_frame_rate();
    puts("no menu settings OK");
    return 0;
}
