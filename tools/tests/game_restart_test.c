/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* p4_game_restart() as cut out of components/p4_shared/p4_board.c by
   test_wifi.py: a kept game stays kept, a game of one boot or a default
   game in a folder runs for the next boot, a CUE outside a folder restarts
   as at boot, and a choice that cannot be saved returns. */

#include <assert.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#define TAG "test"
#define ESP_LOGI(tag, ...) ((void)(tag))
#define PATH_BYTES 512
#define SD_MOUNT_PATH "/sdcard"
#define SD_GAME_DIR SD_MOUNT_PATH "/roms"

static char game_cue[PATH_BYTES];
static bool game_kept;
static char chosen[PATH_BYTES + 8];
static bool save_fails;
static unsigned restarts;
static jmp_buf restarted;

/* Writes the choice and restarts, or returns when it cannot be saved. The
   files File Transfer changed stay: no auto state is saved. */
static void game_change(const char *folder, bool auto_save, void (*notice)(const char *))
{
    assert(!auto_save && !notice);
    snprintf(chosen, sizeof(chosen), "%s", folder);
    if (!save_fails)
        longjmp(restarted, 1);
}

static void p4_console_drain(void)
{
}

static void esp_restart(void)
{
    restarts++;
    longjmp(restarted, 1);
}

#include "board_restart.inc"

/* Restarts with this boot's game; false when it returned. */
static bool restart(const char *cue, bool kept)
{
    snprintf(game_cue, sizeof(game_cue), "%s", cue);
    game_kept = kept;
    chosen[0] = '\0';
    if (!setjmp(restarted))
    {
        p4_game_restart();
        return false;
    }
    return true;
}

int main(void)
{
    assert(restart("/sdcard/roms/Gran Turismo 2/GT2.cue", true));
    assert(!strcmp(chosen, "keep Gran Turismo 2") && !restarts);
    assert(restart("/sdcard/roms/T3/T3.cue", false) && !strcmp(chosen, "T3"));
    /* A CUE in the games folder itself is found as at boot. */
    assert(restart("/sdcard/roms/Game.cue", true) && !chosen[0] && restarts == 1);
    assert(restart("/sdcard/other/Game.cue", false) && restarts == 2);
    save_fails = true;
    assert(!restart("/sdcard/roms/T3/T3.cue", true) && !strcmp(chosen, "keep T3"));
    assert(restarts == 2);
    printf("PASS\n");
    return 0;
}
