/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* The frontend's boot load (main/pcsx_frontend.c, taken by test_state.py)
   with pcsx_state_restarted() from main/pcsx_state.c: after a load restarted
   the board, the next boot skips its load once and says why; the boot after
   it loads; a mark that is not intact is ignored and cleared. The
   configured slot wins over the auto slot, which loads when chosen. */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "pcsx_state.c"

void *heap_caps_malloc(size_t size, unsigned caps) { (void)size; (void)caps; return NULL; }
void heap_caps_free(void *p) { (void)p; }
void vTaskDelay(unsigned ticks) { (void)ticks; }
void pcsx_sleep_us(uint32_t us) { (void)us; }
void esp_restart(void) { assert(!"restart"); for (;;); }
esp_err_t pcsx_memcard_commit(void) { assert(!"card commit"); return ESP_FAIL; }
void mock_log(const char *format, ...) { (void)format; }
uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *p, uint32_t n) { (void)p; (void)n; return crc; }
size_t retro_serialize_size(void) { return 0x440000; }
bool retro_serialize(void *data, size_t size) { (void)data; (void)size; return false; }
bool retro_unserialize(const void *data, size_t size) { (void)data; (void)size; return false; }
void retro_reset(void) {}
struct PcsxSaveFuncs SaveFuncs;
size_t pcsx_board_deflate(const uint8_t *data, size_t size, uint8_t *out)
{
    (void)data; (void)size; (void)out; assert(!"deflate"); return 0;
}
void pcsx_png_rows(const uint8_t *rgb, uint8_t *raw) { (void)rgb; (void)raw; assert(!"png"); }
size_t pcsx_png_encode(const uint8_t *raw, const uint8_t *deflated, size_t deflated_size,
        uint32_t state_crc, uint8_t *out)
{
    (void)raw; (void)deflated; (void)deflated_size; (void)state_crc; (void)out;
    assert(!"png");
    return 0;
}

static int boot_slot, loaded_slot;
static bool auto_load;
static unsigned loads, warnings, infos;
static esp_err_t load_result;
static char warning[200];

#define CONFIG_PCSX_STATE_LOAD_SLOT boot_slot
#define STATE_AUTO_KCONFIG "on"
static esp_err_t boot_load(unsigned slot)
{
    loaded_slot = slot;
    loads++;
    return load_result;
}
void pcsx_board_state_auto(bool *save, bool *load)
{
    *save = true;
    *load = auto_load;
}
static void drain_work(void) {}
static void pcsx_vout_reset(void) {}
#undef ESP_LOGW
#define ESP_LOGW(tag, ...) (warnings++, snprintf(warning, sizeof(warning), __VA_ARGS__))
#undef ESP_LOGI
#define ESP_LOGI(tag, ...) (infos++, snprintf(NULL, 0, __VA_ARGS__))
#define pcsx_state_load boot_load

/* The boot steps from the frontend */
static void boot(void)
{
    esp_err_t state_result = ESP_OK;
#include "boot_block.inc"
    (void)state_result;
}

static void mark(uint32_t a, uint32_t b)
{
    restart_mark[0] = a;
    restart_mark[1] = b;
}

int main(void)
{
    static const struct { enum restart_reason reason; const char *text; } cases[] = {
        {RESTART_READ, "a chunk was unreadable"}, {RESTART_PAST, "a read past the state size"},
    };

    boot_slot = 9;
    for (unsigned k = 0; k < 2; k++)
    {
        mark(RESTART_MAGIC | cases[k].reason, ~(RESTART_MAGIC | cases[k].reason));
        loads = warnings = 0;
        boot();
        char expected[200];
        snprintf(expected, sizeof(expected), "Boot state load skipped after a failed load: %s",
                cases[k].text);
        assert(!loads && warnings == 1 && !strcmp(warning, expected));
        boot();
        assert(loads == 1 && loaded_slot == 9 && warnings == 1);
    }
    /* No boot load set: the mark is still taken, so a later boot loads. */
    boot_slot = -1;
    mark(RESTART_MAGIC | RESTART_READ, ~(RESTART_MAGIC | RESTART_READ));
    loads = warnings = 0;
    boot();
    assert(!loads && !warnings && !restart_mark[0] && !restart_mark[1]);
    /* Marks that are not intact: a load as usual, and the mark cleared */
    boot_slot = 9;
    const uint32_t bad[][2] = {
        {RESTART_MAGIC | RESTART_READ, RESTART_MAGIC | RESTART_READ},
        {(RESTART_MAGIC ^ 0x100) | RESTART_READ, ~((RESTART_MAGIC ^ 0x100) | RESTART_READ)},
        {RESTART_MAGIC | 7, ~(RESTART_MAGIC | 7)},
        {RESTART_MAGIC, ~RESTART_MAGIC},
    };
    for (unsigned k = 0; k < sizeof(bad) / sizeof(bad[0]); k++)
    {
        mark(bad[k][0], bad[k][1]);
        loads = warnings = 0;
        boot();
        assert(loads == 1 && !warnings && !restart_mark[0] && !restart_mark[1]);
    }

    /* The auto slot: loaded when chosen and no slot is configured, with the
       same guard; a missing auto state is no warning. */
    for (int k = 0; k < 2; k++)
    {
        auto_load = k;
        boot_slot = -1;
        loads = warnings = 0;
        boot();
        assert(loads == (unsigned)k && warnings == 0 && (!k || loaded_slot == PCSX_STATE_AUTO_SLOT));
        boot_slot = 4;
        boot();
        assert(loads == (unsigned)k + 1 && loaded_slot == 4);
    }
    boot_slot = -1;
    mark(RESTART_MAGIC | RESTART_READ, ~(RESTART_MAGIC | RESTART_READ));
    loads = warnings = 0;
    boot();
    assert(!loads && warnings == 1);
    load_result = ESP_ERR_NOT_FOUND;
    infos = warnings = 0;
    boot();
    assert(loads == 1 && !warnings && infos == 2);
    load_result = ESP_ERR_INVALID_RESPONSE;
    boot();
    assert(loads == 2 && warnings == 1);
    puts("PASS boot load after a state restart");
    return 0;
}
