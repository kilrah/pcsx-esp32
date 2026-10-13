/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "pcsx_board.h"
#include "pcsx_control.h"
#include "p4_nano_lcd.h"

#include <dirent.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "driver/sdmmc_host.h"
#include "driver/uart.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"
#include "sdkconfig.h"
#include "sdmmc_cmd.h"

#define SD_MOUNT_PATH "/sdcard"
#define SD_GAME_DIR SD_MOUNT_PATH "/roms"
#define PATH_BYTES 512
/* The core keeps the CUE and every BIN open while it parses a CUE, and the
   BINs stay open while the game runs. The VFS has 64 descriptors in total,
   so a few are left for other files. */
#define SD_MAX_FILES 48
/* Matches the core's CUE line buffer. */
#define CUE_LINE_BYTES 256

static const char *TAG = "p4_nano";
static sdmmc_card_t *card;

/* Slot 0 has fixed pins on the P4. */
static esp_err_t sd_mount(void)
{
    const esp_vfs_fat_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = SD_MAX_FILES,
        .allocation_unit_size = 16 * 1024,
    };
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT();
    esp_err_t result;

#if CONFIG_PCSX_SD_LDO_CHAN >= 0
    const sd_pwr_ctrl_ldo_config_t ldo_config = {
        .ldo_chan_id = CONFIG_PCSX_SD_LDO_CHAN,
    };
    sd_pwr_ctrl_handle_t power;

    result = sd_pwr_ctrl_new_on_chip_ldo(&ldo_config, &power);
    if (result != ESP_OK)
        return result;
    host.pwr_ctrl_handle = power;
#endif

    host.slot = SDMMC_HOST_SLOT_0;
    /* 40 MHz high speed; card init falls back when a card lacks it. */
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
    slot_config.width = 4;
    slot_config.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    result = esp_vfs_fat_sdmmc_mount(SD_MOUNT_PATH, &host, &slot_config,
            &mount_config, &card);
    if (result == ESP_OK)
        ESP_LOGI(TAG, "SD card mounted: %s, %llu MiB", card->cid.name,
                (unsigned long long)card->csd.capacity * card->csd.sector_size
                        / (1024 * 1024));
#if CONFIG_PCSX_SD_LDO_CHAN >= 0
    else
        sd_pwr_ctrl_del_on_chip_ldo(power);
#endif
    return result;
}

/* Keeps the first CUE file by path name, in the directory or one level below. */
static void find_cue(const char *dir, bool nested, char *best, size_t capacity)
{
    char path[PATH_BYTES];
    struct dirent *entry;
    DIR *handle = opendir(dir);

    if (!handle)
        return;
    while ((entry = readdir(handle)) != NULL)
    {
        size_t length = strlen(entry->d_name);
        int used;

        if (entry->d_name[0] == '.')
            continue;
        used = snprintf(path, sizeof(path), "%s/%s", dir, entry->d_name);
        if (used < 0 || used >= sizeof(path))
            continue;
        if (entry->d_type == DT_DIR)
        {
            if (!nested)
                find_cue(path, true, best, capacity);
        }
        else if (length > 4 && strcasecmp(entry->d_name + length - 4, ".cue") == 0
                && used < capacity && (!best[0] || strcmp(path, best) < 0))
        {
            strcpy(best, path);
        }
    }
    closedir(handle);
}

/* Counts FILE lines the way the core's CUE parser reads them. */
static int count_cue_files(const char *path)
{
    char line[CUE_LINE_BYTES];
    int count = 0;
    FILE *file = fopen(path, "r");

    if (!file)
        return -1;
    while (fgets(line, sizeof(line), file))
    {
        char *token = strtok(line, " ");
        if (token && strcmp(token, "FILE") == 0)
            count++;
    }
    fclose(file);
    return count;
}

#if CONFIG_ESP_CONSOLE_UART
/* Console commands, one per line. */
static void console_task(void *arg)
{
    char line[32];
    size_t length = 0;

    for (;;)
    {
        char c;
        if (uart_read_bytes(CONFIG_ESP_CONSOLE_UART_NUM, &c, 1, portMAX_DELAY) != 1)
            continue;
        if (c != '\r' && c != '\n')
        {
            if (length < sizeof(line) - 1)
                line[length++] = c;
            continue;
        }
        line[length] = '\0';
        length = 0;
        if (strcmp(line, "screenshot") == 0)
        {
            esp_err_t result = p4_nano_lcd_screenshot();
            if (result != ESP_OK)
                ESP_LOGW(TAG, "Screenshot failed: %s", esp_err_to_name(result));
        }
        else if (strcmp(line, "stop") == 0)
            pcsx_control_set_running(false);
        else if (strcmp(line, "resume") == 0)
            pcsx_control_set_running(true);
        else if (strcmp(line, "status") == 0)
            pcsx_control_status();
    }
}

static void console_start(void)
{
    if (uart_driver_install(CONFIG_ESP_CONSOLE_UART_NUM, 256, 0, 0, NULL, 0) != ESP_OK ||
            xTaskCreatePinnedToCore(console_task, "pcsx_console", 3072, NULL,
                    tskIDLE_PRIORITY + 1, NULL, tskNO_AFFINITY) != pdPASS)
        ESP_LOGW(TAG, "Console commands unavailable");
}
#endif

esp_err_t pcsx_board_init(void)
{
    esp_err_t result;

    if (!esp_psram_is_initialized())
        return ESP_ERR_INVALID_STATE;
    ESP_LOGI(TAG, "PSRAM %zu MiB, free %zu KiB", esp_psram_get_size() / (1024 * 1024),
            heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024);

    result = p4_nano_lcd_init();
    if (result != ESP_OK)
        return result;
#if CONFIG_ESP_CONSOLE_UART
    console_start();
#endif
    result = sd_mount();
    if (result != ESP_OK)
        ESP_LOGE(TAG, "SD card mount failed: %s", esp_err_to_name(result));
    return result;
}

esp_err_t pcsx_board_connect(char *game_path, size_t capacity)
{
    if (!capacity)
        return ESP_ERR_INVALID_SIZE;
    game_path[0] = '\0';
    find_cue(SD_GAME_DIR, false, game_path, capacity);
    if (!game_path[0])
    {
        ESP_LOGE(TAG, "No CUE file in " SD_GAME_DIR);
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGI(TAG, "Game: %s", game_path);

    /* Files past the limit fail to open, and the core would still start
       with a wrong track list. */
    int files = count_cue_files(game_path);
    if (files < 0)
    {
        ESP_LOGE(TAG, "Cannot read %s", game_path);
        return ESP_FAIL;
    }
    if (files > SD_MAX_FILES - 1)
    {
        ESP_LOGE(TAG, "CUE lists %d files; at most %d are supported", files,
                SD_MAX_FILES - 1);
        return ESP_ERR_NOT_SUPPORTED;
    }
    return ESP_OK;
}

bool pcsx_board_framebuffer(unsigned width, unsigned height, void **pixels, size_t *pitch)
{
    return p4_nano_lcd_framebuffer(width, height, pixels, pitch);
}

esp_err_t pcsx_board_video(const void *pixels, unsigned width, unsigned height, size_t pitch)
{
    return p4_nano_lcd_present(pixels, width, height, pitch);
}

/* No input device yet. */
int pcsx_board_input(void)
{
    return 0;
}

/* The profiler already logs each report. */
esp_err_t pcsx_board_profile(const char *json, size_t size)
{
    return ESP_OK;
}
