/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* The speaker task's I2S stop and restart (p4_audio.c write_block and
   player_task, taken from the source by test_audio.py as audio_task.inc)
   against an I2S model: the DMA buffers keep their frames over a disable,
   a preload goes on from where the last one stopped, and an enable plays
   the buffers first. */
#include <assert.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "p4_audio_play.h"

#define ESP_OK 0
#define ESP_FAIL -1
#define CONFIG_PCSX_P4_AUDIO_HIGH_PASS 0
#define CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ 360
#define AUDIO_PIN_AMPLIFIER 53
#define AUDIO_DMA_COUNT 2
#define AUDIO_DMA_BYTES (AUDIO_DMA_COUNT * AUDIO_I2S_FRAMES * 4)
#define pdMS_TO_TICKS(ms) (ms)
#define ESP_LOGW(tag, ...) (warnings++)

typedef int esp_err_t;
static const char *esp_err_to_name(esp_err_t error) { return error ? "ESP_FAIL" : "ESP_OK"; }
static const char *TAG = "audio_restart_test";
static int channel;
static bool channel_enabled;
static struct audio_queue queue;
static struct audio_player state, *player = &state;
static int16_t samples[AUDIO_QUEUE], mono[AUDIO_BLOCK], frames[AUDIO_DMA_BYTES / 2];
static int16_t *block = mono;
static struct audio_slots slots = {frames, 0};
static atomic_uint i2s_overflows, ratio, wsola_blocks, wsola_us, wsola_max_us;
static atomic_int volume_db, stretch;
static atomic_bool speaker_on, muted;
static unsigned warnings;

/* The I2S model and the case: after the speaker comes on at tick ON, the
   preloads up to tick STUCK load nothing (FAIL: with an error), each
   preload loads at most CHUNK bytes, and the first ENABLE_FAILS enables
   fail. */
#define ON 3
static int16_t dma[AUDIO_DMA_BYTES / 2];
static size_t dma_pos;
static bool running, fail;
static unsigned ticks, stuck, enable_fails, enables, preloads, writes, cycles, old;
static size_t chunk;
static jmp_buf done;

static bool p4_audio_dot_check(void) { return false; }
static int32_t audio_dot_esp_pie(const int16_t *a, const int16_t *b, unsigned n)
{
    return audio_dot(a, b, n);
}
static bool dac_mute(bool on) { (void)on; return true; }
static bool dac_volume(int db) { (void)db; return true; }
static bool codec_try_volume(int db) { (void)db; return true; }
static void gpio_set_level(int pin, bool on) { (void)pin; (void)on; }
static unsigned esp_cpu_get_cycle_count(void) { return 0; }

static esp_err_t i2s_channel_disable(int handle)
{
    (void)handle;
    assert(running);
    running = false;
    dma_pos = 0;
    return ESP_OK;
}

static esp_err_t i2s_channel_preload_data(int handle, const void *src, size_t size, size_t *loaded)
{
    (void)handle;
    assert(!running && size);
    preloads++;
    *loaded = 0;
    if (ticks < stuck)
        return fail ? ESP_FAIL : ESP_OK;
    size_t room = sizeof(dma) - dma_pos * 2;
    *loaded = size < room ? size : room;
    if (*loaded > chunk)
        *loaded = chunk;
    memcpy((uint8_t *)dma + dma_pos * 2, src, *loaded);
    dma_pos += *loaded / 2;
    return ESP_OK;
}

static esp_err_t i2s_channel_enable(int handle)
{
    (void)handle;
    assert(!running);
    if (enable_fails)
    {
        enable_fails--;
        return ESP_FAIL;
    }
    running = true;
    enables++;
    /* The first frames played after the restart */
    for (size_t i = 0; i < sizeof(dma) / 2; i++)
        if (dma[i])
        {
            old++;
            break;
        }
    if (enables == cycles)
        longjmp(done, old ? 2 : 1);
    writes = 0;
    return ESP_OK;
}

static esp_err_t i2s_channel_write(int handle, const void *src, size_t size, size_t *written,
        int timeout)
{
    (void)handle;
    (void)timeout;
    assert(running && size <= sizeof(dma));
    (void)src;
    /* Sound in the buffers; the speaker goes off after a few writes. */
    for (size_t i = 0; i < size / 2; i++)
        dma[i] = 1234;
    *written = size;
    if (++writes == 4)
    {
        atomic_store(&speaker_on, false);
        ticks = 0;
    }
    return ESP_OK;
}

static void vTaskDelay(unsigned n)
{
    (void)n;
    if (++ticks == ON)
        atomic_store(&speaker_on, true);
    assert(ticks < 1000);
}

#include "audio_task.inc"

/* 1 when the restart plays silence first, 2 when old frames */
static int restart(size_t load, unsigned stuck_ticks, bool error, unsigned failed_enables,
        unsigned restarts)
{
    audio_queue_init(&queue, samples);
    audio_player_init(player, AUDIO_STRETCH_OFF);
    atomic_store(&speaker_on, false);
    /* Sound played before the stop is still in the DMA buffers and the
       slots. */
    for (size_t i = 0; i < sizeof(dma) / 2; i++)
        dma[i] = frames[i] = 1234;
    running = channel_enabled = true;
    chunk = load;
    stuck = ON + stuck_ticks;
    fail = error;
    enable_fails = failed_enables;
    ticks = warnings = enables = preloads = writes = old = 0;
    cycles = restarts;
    int result = setjmp(done);
    if (!result)
        player_task(NULL);
    return result;
}

int main(void)
{
    /* One preload fills both buffers. */
    assert(restart(AUDIO_DMA_BYTES, 0, false, 0, 1) == 1 && preloads == 1 && !warnings);
    /* Each of three restarts after sound */
    assert(restart(AUDIO_DMA_BYTES, 0, false, 0, 3) == 1 && preloads == 3 && !warnings);
    /* Short loads go on where they stopped. */
    assert(restart(AUDIO_DMA_BYTES / 4, 0, false, 0, 2) == 1 && preloads == 8 && !warnings);
    /* No enable while a load fails or loads nothing; one warning each */
    assert(restart(AUDIO_DMA_BYTES, 5, true, 0, 1) == 1 && preloads == 6 && warnings == 1);
    assert(restart(AUDIO_DMA_BYTES / 2, 5, false, 0, 1) == 1 && preloads == 7 && warnings == 1);
    /* A failed enable keeps the silence loaded. */
    assert(restart(AUDIO_DMA_BYTES, 0, false, 2, 1) == 1 && preloads == 1 && enables == 1);
    printf("PASS\n");
    return 0;
}
