/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "pcsx_board.h"
#include "pcsx_memcard.h"
#include "p4_menu.h"
#include "p4_nano_audio.h"
#include "p4_nano_board.h"
#include "p4_nano_cache.h"
#include "p4_nano_console.h"
#include "p4_nano_lcd.h"
#include "p4_nano_sdmount.h"
#include "p4_nano_sdread.h"
#include "p4_ui.h"
#include "pcsx_serial.h"

#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_partition.h"
#include "esp_psram.h"
#include "esp_system.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"
#include "sdkconfig.h"
#include "sdmmc_cmd.h"
#include "soc/sdmmc_struct.h"

#define SD_MOUNT_PATH "/sdcard"
#define SD_GAME_DIR SD_MOUNT_PATH "/roms"
#define SD_STATE_DIR SD_MOUNT_PATH "/states/ps1"
#define SD_SAVE_DIR SD_MOUNT_PATH "/saves/ps1"
#define PATH_BYTES 512
/* The core keeps the CUE and every BIN open while it parses a CUE, and the
   BINs stay open while the game runs. The VFS has 64 descriptors in total,
   so a few are left for other files. */
#define SD_MAX_FILES 48
/* Slot 0: D0-D3 on GPIO39-42, CLK on GPIO43, CMD on GPIO44 */
#define SD_PIN_D0 39
#define SD_PIN_CMD 44
/* The card supply switch: high turns it off; a pull-down keeps it on. */
#define SD_POWER_GATE GPIO_NUM_45
/* Matches the core's CUE line buffer. */
#define CUE_LINE_BYTES 256

/* The game folder chosen with the console "game" command, then "keep" on a
   second line when it applies to every boot. */
#define SD_GAME_FILE SD_MOUNT_PATH "/game.txt"

static const char *TAG = "p4_nano";
static sdmmc_card_t *card;
/* Set after the mount and the read cache; console file commands wait for it. */
static atomic_bool sd_ready;
static atomic_int sd_error = ESP_ERR_INVALID_STATE;
static StaticSemaphore_t sd_retry_buffer;
static SemaphoreHandle_t sd_retry;
/* The CUE of this boot and where its folder came from. */
static char game_cue[PATH_BYTES];
static const char *game_source = "none";

/* Reads into an autoload area drop the lines loaded during the DMA. cmd->data
   is the DMA buffer, also the driver's bounce buffer. */
static esp_err_t sd_transaction(int slot, sdmmc_command_t *cmd)
{
    esp_err_t result = sdmmc_host_do_transaction(slot, cmd);

    if (result != ESP_OK || cmd->error != ESP_OK || !(cmd->flags & SCF_CMD_READ) ||
            !cmd->data || !cmd->buflen || !esp_ptr_external_ram(cmd->data) ||
            !p4_nano_cache_covers(cmd->data, cmd->buflen))
        return result;
    if ((uintptr_t)cmd->data % 64 || cmd->buflen % 64)
        return ESP_ERR_INVALID_ARG;
    result = p4_nano_cache_settle(cmd->data, cmd->buflen);
    if (result != ESP_OK)
        ESP_LOGE(TAG, "SD read cache sync failed: %s", esp_err_to_name(result));
    return result;
}

/* <dir>/<folders>/<CUE name><suffix> for a CUE in SD_GAME_DIR. */
static esp_err_t game_file_path(const char *game_path, const char *dir, const char *suffix,
        char *path, size_t capacity)
{
    const char *prefix = SD_GAME_DIR "/";
    if (strncmp(game_path, prefix, strlen(prefix)) != 0)
        return ESP_ERR_NOT_SUPPORTED;
    const char *relative = game_path + strlen(prefix);
    const char *base = strrchr(relative, '/');
    base = base ? base + 1 : relative;
    const char *dot = strrchr(base, '.');
    if (!relative[0] || !dot || dot == base || strcasecmp(dot, ".cue"))
        return ESP_ERR_INVALID_ARG;
    /* Mirror the ROM folders so identical CUE names keep separate slots. */
    for (const char *p = relative; *p; p++)
        if ((p == relative || p[-1] == '/') && (*p == '/' || *p == '.'))
            return ESP_ERR_INVALID_ARG;
    int n = snprintf(path, capacity, "%s/%.*s%s", dir, (int)(dot - relative), relative, suffix);
    return n > 0 && (size_t)n < capacity ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

esp_err_t pcsx_board_state_path(const char *game_path, char *path, size_t capacity)
{
    return game_file_path(game_path, SD_STATE_DIR, ".state", path, capacity);
}

esp_err_t pcsx_board_card_path(const char *game_path, char *path, size_t capacity)
{
    return game_file_path(game_path, SD_SAVE_DIR, ".mcd", path, capacity);
}

/* Logs the host state when the card clock does not change. */
static esp_err_t sd_set_card_clk(int slot, uint32_t freq_khz)
{
    esp_err_t result = sdmmc_host_set_card_clk(slot, freq_khz);

    if (result != ESP_OK)
        ESP_LOGW(TAG, "SD clock %"PRIu32" kHz failed: %s; cmd %08"PRIx32" status %08"PRIx32
                " rintsts %08"PRIx32" clkena %08"PRIx32" clkdiv %08"PRIx32" D0 %d", freq_khz,
                esp_err_to_name(result), SDMMC.cmd.val, SDMMC.status.val, SDMMC.rintsts.val,
                SDMMC.clkena.val, SDMMC.clkdiv.val, gpio_get_level(SD_PIN_D0));
    return result;
}

/* One attempt; slot 0 has fixed pins on the P4. */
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
    /* Kept on: the LDO also supplies the SD pins and the supply switch. */
    static sd_pwr_ctrl_handle_t power;

    if (!power)
    {
        result = sd_pwr_ctrl_new_on_chip_ldo(&ldo_config, &power);
        if (result != ESP_OK)
        {
            power = NULL;
            return result;
        }
    }
    host.pwr_ctrl_handle = power;
#endif

    host.slot = SDMMC_HOST_SLOT_0;
    host.do_transaction = sd_transaction;
    host.set_card_clk = sd_set_card_clk;
    /* 40 MHz high speed; card init falls back when a card lacks it. */
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
    slot_config.width = 4;
    slot_config.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    result = esp_vfs_fat_sdmmc_mount(SD_MOUNT_PATH, &host, &slot_config,
            &mount_config, &card);
    if (result == ESP_OK)
    {
        ESP_LOGI(TAG, "SD card mounted: %s, %llu MiB", card->cid.name,
                (unsigned long long)card->csd.capacity * card->csd.sector_size
                        / (1024 * 1024));
        esp_err_t cache = p4_nano_sdread_init(card);
        if (cache != ESP_OK)
            ESP_LOGW(TAG, "SD read cache off: %s", esp_err_to_name(cache));
    }
    return result;
}

/* Drives the SD pins to 0 or releases them. gpio_reset_pin() also ends the
   host's hold on D3. */
static void sd_pins_low(bool low)
{
    const gpio_config_t pins = {
        .pin_bit_mask = 0x3fULL << SD_PIN_D0,
        .mode = GPIO_MODE_OUTPUT,
    };

    for (int pin = SD_PIN_D0; pin <= SD_PIN_CMD; pin++)
    {
        gpio_reset_pin(pin);
        if (low)
            gpio_set_level(pin, 0);
    }
    if (low)
        gpio_config(&pins);
}

static void sd_power(bool on)
{
    const gpio_config_t gate = {
        .pin_bit_mask = 1ULL << SD_POWER_GATE,
        .mode = GPIO_MODE_OUTPUT,
    };
    /* Once: gpio_config() reserves the pin on each call and warns of a
       conflict when it was reserved before. */
    static bool configured;

    gpio_set_level(SD_POWER_GATE, !on);
    if (!configured)
        configured = gpio_config(&gate) == ESP_OK;
}

/* At least ms: rounds up, plus one tick for the partial current tick. */
static void sd_delay_ms(unsigned ms)
{
    vTaskDelay((ms * configTICK_RATE_HZ + 999) / 1000 + 1);
}

/* Mounts the card and marks it ready. */
static esp_err_t sd_start(void)
{
    const struct p4_nano_sd_ops ops = {
        .mount = sd_mount,
        .pins_low = sd_pins_low,
        .power = sd_power,
        .delay_ms = sd_delay_ms,
    };
    esp_err_t result = p4_nano_sd_mount(&ops);

    atomic_store(&sd_error, result);
    if (result != ESP_OK)
    {
        ESP_LOGE(TAG, "SD card mount failed: %s", esp_err_to_name(result));
        return result;
    }
    atomic_store_explicit(&sd_ready, true, memory_order_release);
    return ESP_OK;
}

bool p4_sd_ready(void)
{
    return atomic_load_explicit(&sd_ready, memory_order_acquire);
}

void p4_nano_sd_command(const char *args)
{
    if (!strcmp(args, "retry"))
    {
        esp_err_t error = atomic_load(&sd_error);

        if (p4_sd_ready())
            ESP_LOGI(TAG, "SD card already mounted");
        else if (!p4_nano_sd_can_remount(error))
            ESP_LOGW(TAG, "SD card unavailable: %s; restart the board", esp_err_to_name(error));
        else
        {
            xSemaphoreGive(sd_retry);
            ESP_LOGI(TAG, "SD card retry requested");
        }
    }
    else if (args[0])
        ESP_LOGW(TAG, "Use sd or sd retry");
    else if (p4_sd_ready())
        ESP_LOGI(TAG, "SD card mounted: %s, %llu MiB", card->cid.name,
                (unsigned long long)card->csd.capacity * card->csd.sector_size
                        / (1024 * 1024));
    else
        ESP_LOGI(TAG, "SD card unavailable: %s", esp_err_to_name(atomic_load(&sd_error)));
}

/* Two centered lines on black */
static void show_message(const char *first, const char *second)
{
    struct pcsx_panel panel;
    void *pixels;
    size_t pitch;

    pcsx_board_panel_info(&panel);
    if (!p4_nano_lcd_framebuffer(panel.width, panel.height, &pixels, &pitch))
        return;
    p4_ui_message(pixels, pitch, panel.width, panel.height, first, second);
    p4_nano_lcd_present(pixels, panel.width, panel.height, pitch);
}

/* Without a card: a message on the LCD until "sd retry" mounts one. After
   a failure that may leave the card registered only a restart helps. */
static void wait_for_card(void)
{
    bool remount = p4_nano_sd_can_remount(atomic_load(&sd_error));

    while (!p4_sd_ready())
    {
        /* Drawn again after each attempt, whose error may allow no retry. */
        show_message("SD card unavailable", remount ? "Console: sd retry" : "Restart the board");
        if (remount)
            ESP_LOGW(TAG, "SD card unavailable; waiting for \"sd retry\"");
        else
            ESP_LOGW(TAG, "SD card unavailable; restart the board");
        xSemaphoreTake(sd_retry, portMAX_DELAY);
        /* A request queued during an attempt that ended in such a failure
           must not mount again. */
        if (remount)
            sd_start();
        remount = p4_nano_sd_can_remount(atomic_load(&sd_error));
    }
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

/* The folder saved by p4_game(), or an empty string. */
static void chosen_game(char *folder, size_t capacity, bool *keep)
{
    char mode[8] = "";
    FILE *file = fopen(SD_GAME_FILE, "r");

    folder[0] = '\0';
    *keep = false;
    if (!file)
        return;
    if (!fgets(folder, capacity, file))
        folder[0] = '\0';
    folder[strcspn(folder, "\r\n")] = '\0';
    if (fgets(mode, sizeof(mode), file))
        *keep = strncmp(mode, "keep", 4) == 0;
    fclose(file);
}

static int compare_names(const void *a, const void *b)
{
    return strcmp(a, b);
}

int p4_game_folders(char (*names)[P4_GAME_NAME], int max)
{
    char path[PATH_BYTES], cue[PATH_BYTES];
    struct dirent *entry;
    DIR *dir = opendir(SD_GAME_DIR);
    int count = 0;

    while (dir && count < max && (entry = readdir(dir)) != NULL)
    {
        size_t length = strlen(entry->d_name);
        int n = snprintf(path, sizeof(path), SD_GAME_DIR "/%s", entry->d_name);

        if (entry->d_type != DT_DIR || entry->d_name[0] == '.' || length >= P4_GAME_NAME
                || n < 0 || (size_t)n >= sizeof(path))
            continue;
        cue[0] = '\0';
        find_cue(path, true, cue, sizeof(cue));
        if (cue[0])
            memcpy(names[count++], entry->d_name, length + 1);
    }
    if (dir)
        closedir(dir);
    qsort(names, count, sizeof(*names), compare_names);
    return count;
}

const char *p4_game_path(void)
{
    return game_cue;
}

long p4_state_size(unsigned slot)
{
    char path[PATH_BYTES + 1];
    struct stat info;

    if (slot > 9 || pcsx_board_state_path(game_cue, path, sizeof(path) - 1) != ESP_OK)
        return -1;
    /* Slots 1 to 9 add their digit to the slot 0 name. */
    if (slot)
        snprintf(path + strlen(path), 2, "%u", slot);
    return stat(path, &info) == 0 ? (long)info.st_size : -1;
}

void p4_nano_info(void)
{
    char elf[17];

    esp_app_get_elf_sha256(elf, sizeof(elf));
    ESP_LOGI(TAG, "Build %s ELF %s", esp_app_get_description()->version, elf);
    /* The bootloader's table lines may use another console rate. */
    const esp_partition_t *app = esp_partition_find_first(ESP_PARTITION_TYPE_APP,
            ESP_PARTITION_SUBTYPE_ANY, NULL);
    if (app)
        ESP_LOGI(TAG, "App partition %s at 0x%"PRIx32", %"PRIu32" KiB", app->label,
                app->address, app->size / 1024);
    ESP_LOGI(TAG, "Game: %s", game_cue[0] ? game_cue : "none");
    ESP_LOGI(TAG, "Game source: %s", game_source);
}

void p4_game(const char *folder)
{
    char path[PATH_BYTES], cue[PATH_BYTES] = "";
    bool keep = folder && strncmp(folder, "keep ", 5) == 0;
    bool clear = folder && strcmp(folder, "-") == 0;

    if (!folder)
    {
        chosen_game(path, sizeof(path), &keep);
        ESP_LOGI(TAG, "Game folder: %s%s", path[0] ? path : "default", keep ? " (kept)" : "");
        DIR *dir = opendir(SD_GAME_DIR);
        struct dirent *entry;
        while (dir && (entry = readdir(dir)) != NULL)
            if (entry->d_type == DT_DIR && entry->d_name[0] != '.')
                ESP_LOGI(TAG, "  %s", entry->d_name);
        if (dir)
            closedir(dir);
        return;
    }
    if (keep)
        folder += 5;
    if (!clear)
    {
        int n = snprintf(path, sizeof(path), SD_GAME_DIR "/%s", folder);
        if (n > 0 && (size_t)n < sizeof(path) && !strchr(folder, '/'))
            find_cue(path, true, cue, sizeof(cue));
        if (!cue[0])
        {
            ESP_LOGW(TAG, "No CUE file in " SD_GAME_DIR "/%s", folder);
            return;
        }
    }
    /* The card is stored before the restart; a failure keeps this game. */
    if (pcsx_memcard_commit() != ESP_OK)
    {
        ESP_LOGW(TAG, "Memory card not saved; game not changed");
        return;
    }
    bool saved;
    if (clear)
        saved = remove(SD_GAME_FILE) == 0 || errno == ENOENT;
    else
    {
        FILE *file = fopen(SD_GAME_FILE, "w");
        saved = file && fprintf(file, "%s\n%s", folder, keep ? "keep\n" : "") > 0;
        if (file && fclose(file) != 0)
            saved = false;
    }
    if (!saved)
    {
        ESP_LOGW(TAG, "Cannot write " SD_GAME_FILE);
        return;
    }
    ESP_LOGI(TAG, "Game folder %s%s; restarting", clear ? "default" : folder,
            keep ? " for every boot" : clear ? "" : " for the next boot");
    p4_nano_console_drain();
    esp_restart();
}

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
    sd_retry = xSemaphoreCreateBinaryStatic(&sd_retry_buffer);
    /* Without a card, pcsx_board_connect() waits for one. */
    sd_start();
    /* Before the console, which uses them; they read their settings only
       from a mounted card. Without the speaker the game runs silent. */
    p4_nano_audio_init();
    struct pcsx_panel panel;
    pcsx_board_panel_info(&panel);
    unsigned scale = pcsx_panel_ui_scale(&panel);
    p4_ui_set_size(panel.width / scale, panel.height / scale);
    p4_menu_init();
#if CONFIG_ESP_CONSOLE_UART || CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    p4_nano_console_start();
#endif
    return ESP_OK;
}

esp_err_t pcsx_board_connect(char *game_path, size_t capacity)
{
    if (!capacity)
        return ESP_ERR_INVALID_SIZE;
    if (!p4_sd_ready())
        wait_for_card();
    char chosen[PATH_BYTES], path[PATH_BYTES];
    bool keep;
    game_path[0] = '\0';
    chosen_game(chosen, sizeof(chosen), &keep);
    /* A choice for one boot is used up even when it fails. */
    if (chosen[0] && !keep)
        remove(SD_GAME_FILE);
    if (chosen[0])
    {
        int n = snprintf(path, sizeof(path), SD_GAME_DIR "/%s", chosen);
        if (n > 0 && (size_t)n < sizeof(path))
            find_cue(path, true, game_path, capacity);
        game_source = keep ? SD_GAME_FILE " (every boot)" : SD_GAME_FILE " (this boot)";
        if (!game_path[0])
            ESP_LOGW(TAG, "No CUE file in the chosen folder %s; using the default", chosen);
    }
    if (!game_path[0] && CONFIG_PCSX_P4_GAME_DIR[0])
    {
        find_cue(SD_GAME_DIR "/" CONFIG_PCSX_P4_GAME_DIR, true, game_path, capacity);
        game_source = "CONFIG_PCSX_P4_GAME_DIR";
    }
    else if (!game_path[0])
    {
        find_cue(SD_GAME_DIR, false, game_path, capacity);
        game_source = "first CUE";
    }
    if (!game_path[0])
    {
        ESP_LOGE(TAG, "No CUE file in " SD_GAME_DIR);
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGI(TAG, "Game: %s", game_path);
    ESP_LOGI(TAG, "Game source: %s", game_source);
    strlcpy(game_cue, game_path, sizeof(game_cue));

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

void pcsx_board_panel_info(struct pcsx_panel *panel)
{
    p4_nano_lcd_panel(panel);
}

bool pcsx_board_framebuffer(unsigned width, unsigned height, void **pixels, size_t *pitch)
{
    return p4_nano_lcd_framebuffer(width, height, pixels, pitch);
}

esp_err_t pcsx_board_video(const void *pixels, unsigned width, unsigned height, size_t pitch)
{
    return p4_nano_lcd_present(pixels, width, height, pitch);
}

bool pcsx_board_frame_output(void)
{
#if CONFIG_PCSX_GPU_THREAD_VOUT
    return true;
#else
    return false;
#endif
}

/* A 240-line panel: one field of 480-line frames, or both averaged
   (Progressive) */
unsigned p4_board_interlace_modes(void)
{
    return 1u << PCSX_INTERLACE_PROGRESSIVE | 1u << PCSX_INTERLACE_DISCARD
            | 1u << PCSX_INTERLACE_BOB;
}

int pcsx_board_frame_acquire(unsigned width, unsigned height, void **pixels, size_t *pitch)
{
    return p4_nano_lcd_frame_acquire(width, height, pixels, pitch);
}

void pcsx_board_frame_submit(int index, unsigned width, unsigned height, size_t pitch,
        uint32_t frame, unsigned field)
{
    p4_nano_lcd_frame_submit(index, width, height, pitch, frame, field);
}

void *pcsx_board_frame_task(void)
{
    return p4_nano_lcd_task();
}

/* Buttons from binary console messages. */
int pcsx_board_input(void)
{
    return pcsx_serial_buttons();
}

void pcsx_board_drain_output(void)
{
#if CONFIG_ESP_CONSOLE_UART || CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    p4_nano_console_drain();
#else
    fflush(stdout);
#endif
}

void pcsx_board_frame_end(void)
{
    p4_nano_audio_upkeep();
    p4_menu_upkeep();
}

/* The profiler already logs each report. */
esp_err_t pcsx_board_profile(const char *json, size_t size)
{
    return ESP_OK;
}
