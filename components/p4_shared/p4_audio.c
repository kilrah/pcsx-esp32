/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Codec setup follows the ES8311 register specification, revision 10. */

#include "pcsx_board.h"
#include "p4_audio.h"

#include "sdkconfig.h"

#if CONFIG_PCSX_P4_AUDIO

#include "p4_audio_dot.h"
#include "p4_audio_play.h"
#if CONFIG_PCSX_P4_VIRTUAL_PAD
#include "p4_i2c.h"
#endif
#include "p4_settings.h"
#include "pcsx_profile.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define AUDIO_I2C_ADDRESS 0x18
#define AUDIO_PIN_AMPLIFIER CONFIG_PCSX_P4_AUDIO_AMPLIFIER_GPIO
/* I2S DMA: 2 buffers of AUDIO_I2S_FRAMES. */
#define AUDIO_DMA_COUNT 2
/* Bytes of all DMA buffers, also the size of the slots' frames */
#define AUDIO_DMA_BYTES (AUDIO_DMA_COUNT * AUDIO_I2S_FRAMES * 4)
/* Settings are saved this long after the last change. */
#define AUDIO_SAVE_DELAY_MS 2000

#if CONFIG_PCSX_P4_AUDIO_STRETCH_WSOLA
#define AUDIO_STRETCH AUDIO_STRETCH_WSOLA
#elif CONFIG_PCSX_P4_AUDIO_STRETCH_RATE
#define AUDIO_STRETCH AUDIO_STRETCH_RATE
#else
#define AUDIO_STRETCH AUDIO_STRETCH_OFF
#endif

static const char *const stretch_names[] = {
    [AUDIO_STRETCH_OFF] = "off", [AUDIO_STRETCH_RATE] = "rate", [AUDIO_STRETCH_WSOLA] = "wsola",
};

#define AUDIO_CLOCKS ((1u << 5) | (1u << 4) | (1u << 2) | (1u << 0))
#define AUDIO_MUTE ((1u << 6) | (1u << 5))
#define AUDIO_POWER ((1u << 5) | (1u << 4) | (1u << 2))

/* Addresses and bit fields are hardware facts from datasheet section 8. */
enum es8311_register
{
    ES_RESET = 0x00,
    ES_CLOCK_GATE = 0x01,
    ES_CLOCK_PRE = 0x02,
    ES_DAC_OSR = 0x04,
    ES_CLOCK_DIV = 0x05,
    ES_LRCK_HIGH = 0x07,
    ES_LRCK_LOW = 0x08,
    ES_DAC_SERIAL = 0x09,
    ES_ADC_SERIAL = 0x0a,
    ES_ANALOG_POWER = 0x0d,
    ES_ADC_POWER = 0x0e,
    ES_DAC_POWER = 0x12,
    ES_OUTPUT_DRIVE = 0x13,
    ES_INPUT_SELECT = 0x14,
    ES_DAC_CONTROL = 0x31,
    ES_DAC_VOLUME = 0x32,
    ES_DAC_RAMP = 0x37,
    ES_REGISTER_RESET = 0xfa,
    ES_ID_HIGH = 0xfd,
    ES_ID_LOW = 0xfe,
};

static const char *TAG = "p4_nano_audio";
static i2c_master_bus_handle_t bus;
static i2c_master_dev_handle_t codec;
/* No codec answered (CONFIG_PCSX_P4_AUDIO_CODEC_OPTIONAL). */
static bool codec_absent;
static i2s_chan_handle_t channel;
static bool channel_enabled;
static struct audio_queue queue;
/* The player's state, its block and the stereo frames of the I2S writes */
static struct audio_player *player;
static int16_t *block;
static struct audio_slots slots;
static TaskHandle_t task;
/* CPU0 beside the emulator when the GPU thread holds CPU1, where the
   renderer limits the frame; CPU1 without it. */
#if CONFIG_PCSX_GPU_THREAD
#define AUDIO_CORE 0
#else
#define AUDIO_CORE 1
#endif
static atomic_uint i2s_overflows;
/* Requested DAC volume, stretch and speaker on or off; the player task
   owns the codec and applies them. */
static atomic_int volume_db, stretch;
static atomic_bool speaker_on;
/* Mute: the DAC muted while sound, pacing and the volume go on */
static atomic_bool muted;
static atomic_uint changed_ms;
/* As in the settings file; frontend task only */
static int volume_saved, stretch_saved;
static bool speaker_saved, mute_saved;
/* WSOLA blocks, their time and the longest since the last stats read, and
   the ratio now (16.16) */
static atomic_uint wsola_blocks, wsola_us, wsola_max_us, ratio;
#if CONFIG_PCSX_P4_AUDIO_HIGH_PASS
static struct audio_high_pass high_pass;
#endif

/* The I2S send queue overflowed: the player fell behind the DMA, which
   then plays a cleared (silent) buffer. */
static bool i2s_overflow(i2s_chan_handle_t handle, i2s_event_data_t *event, void *arg)
{
    atomic_fetch_add(&i2s_overflows, 1);
    return false;
}

/* At least ms: rounds up, plus one tick for the partial current tick. */
static void delay_ms(unsigned ms)
{
    vTaskDelay((ms * configTICK_RATE_HZ + 999) / 1000 + 1);
}

static esp_err_t codec_transfer(uint8_t reg, uint8_t *value, bool read)
{
    esp_err_t result = ESP_ERR_INVALID_STATE;

    for (unsigned attempt = 0; codec && attempt < 3; attempt++)
    {
        if (read)
            result = i2c_master_transmit_receive(codec, &reg, 1, value, 1, 100);
        else
        {
            uint8_t message[2] = {reg, *value};
            result = i2c_master_transmit(codec, message, sizeof(message), 100);
        }
        if (result == ESP_OK)
            return result;
        delay_ms(5);
    }
    ESP_LOGE(TAG, "Codec %s at 0x%02x failed: %s", read ? "read" : "write", reg,
            esp_err_to_name(result));
    return result;
}

static esp_err_t codec_expect(uint8_t reg, uint8_t mask, uint8_t expected)
{
    uint8_t actual;
    esp_err_t result = codec_transfer(reg, &actual, true);

    if (result != ESP_OK)
        return result;
    if ((actual & mask) == expected)
        return ESP_OK;
    ESP_LOGE(TAG, "Codec 0x%02x masked=0x%02x expected=0x%02x", reg, actual & mask, expected);
    return ESP_ERR_INVALID_RESPONSE;
}

static esp_err_t codec_set(uint8_t reg, uint8_t value)
{
    return codec_transfer(reg, &value, false);
}

static esp_err_t codec_field(uint8_t reg, uint8_t mask, uint8_t value)
{
    uint8_t current;
    esp_err_t result = codec_transfer(reg, &current, true);

    if (result != ESP_OK)
        return result;
    result = codec_set(reg, (uint8_t)((current & ~mask) | (value & mask)));
    if (result != ESP_OK)
        return result;
    return codec_expect(reg, mask, value & mask);
}

/* DAC volume is -95.5 dB + register / 2 dB. */
static esp_err_t codec_volume(int db)
{
    if (codec_absent)
        return ESP_OK;
    return codec_set(ES_DAC_VOLUME, (uint8_t)(2 * db + 191));
}

/* One short write while playing; a failure retries on a later block, so
   the DMA keeps its data. */
static bool codec_try_volume(int db)
{
    uint8_t message[2] = {ES_DAC_VOLUME, (uint8_t)(2 * db + 191)};

    if (codec_absent)
        return true;
    return i2c_master_transmit(codec, message, sizeof(message), 5) == ESP_OK;
}

static esp_err_t codec_mute(bool mute)
{
    if (codec_absent)
        return ESP_OK;
    return codec_field(ES_DAC_CONTROL, AUDIO_MUTE, mute ? AUDIO_MUTE : 0);
}

#define CODEC_TRY(call) do { result = (call); if (result != ESP_OK) return result; } while (0)

/* The register values depend only on MCLK / Fs = 256, not on the rate. */
static esp_err_t codec_start(void)
{
    esp_err_t result;

    CODEC_TRY(codec_expect(ES_ID_HIGH, 0xff, 0x83));
    CODEC_TRY(codec_expect(ES_ID_LOW, 0xff, 0x11));
    /* Reset registers as well as digital logic after an MCU-only reset. */
    CODEC_TRY(codec_set(ES_RESET, 0x1f));
    CODEC_TRY(codec_set(ES_REGISTER_RESET, 1));
    CODEC_TRY(codec_set(ES_REGISTER_RESET, 0));
    delay_ms(5);
    CODEC_TRY(codec_mute(true));
    CODEC_TRY(codec_volume(AUDIO_VOLUME_MIN_DB));

    /* DAC clock = MCLK, DAC oversampling = 64 * Fs. */
    CODEC_TRY(codec_field(ES_CLOCK_PRE, 0xf8, 0));
    CODEC_TRY(codec_field(ES_CLOCK_DIV, 0x0f, 0));
    CODEC_TRY(codec_field(ES_DAC_OSR, 0x7f, 64 / 4));
    CODEC_TRY(codec_field(ES_LRCK_HIGH, 0x3f, 1u << 4));
    CODEC_TRY(codec_set(ES_LRCK_LOW, 256 - 1));
    CODEC_TRY(codec_field(ES_DAC_SERIAL, 0xff, 3u << 2));

    /* Only the DAC path is used; reserved bits in analog registers stay. */
    CODEC_TRY(codec_field(ES_ADC_SERIAL, 1u << 6, 1u << 6));
    CODEC_TRY(codec_field(ES_ADC_POWER, 0x70, 0x70));
    CODEC_TRY(codec_field(ES_INPUT_SELECT, 0x50, 0));
    CODEC_TRY(codec_field(ES_OUTPUT_DRIVE, 1u << 4, 0));
    CODEC_TRY(codec_field(ES_DAC_RAMP, 0xf8, (4u << 4) | (1u << 3)));
    CODEC_TRY(codec_field(ES_CLOCK_GATE, 0x3f, AUDIO_CLOCKS));
    CODEC_TRY(codec_field(ES_ANALOG_POWER, 0xff, AUDIO_POWER | 3));
    CODEC_TRY(codec_field(ES_DAC_POWER, 0x03, 0));
    /* Slave port; ADC and unused master logic stay in reset. */
    CODEC_TRY(codec_set(ES_RESET, (1u << 7) | (1u << 2) | (1u << 1)));
    delay_ms(100);
    CODEC_TRY(codec_field(ES_ANALOG_POWER, 0x03, 2));
    CODEC_TRY(codec_expect(ES_RESET, 0xff, 0x86));
    return ESP_OK;
}

#undef CODEC_TRY

/* Adds one block of mono as the stereo frames the ES8311 reads; writes each
   whole DMA buffer. */
static void write_block(const int16_t *mono)
{
    size_t written = 0;

    for (bool ready = audio_slots_add(&slots, mono); ready; ready = audio_slots_take(&slots))
    {
        /* A stalled I2S must not stop the player for good. */
        if (i2s_channel_write(channel, slots.frames, AUDIO_I2S_FRAMES * 4, &written, 1000)
                != ESP_OK)
            ESP_LOGW(TAG, "I2S write timed out");
    }
}

static bool dac_mute(bool on)
{
    return codec_mute(on) == ESP_OK;
}

static bool dac_volume(int db)
{
    return codec_volume(db) == ESP_OK;
}

/* AUDIO_CORE: blocks on the I2S DMA, so the speaker clock paces the queue. The
   DAC is muted after a flush until sound plays again. A stretch change or
   the speaker turned on takes effect at a flush; turned off, the speaker
   plays silence with the DAC muted and the amplifier off. */
static void player_task(void *arg)
{
    static const struct audio_dac_ops ops = {
        .mute = dac_mute, .volume = dac_volume, .quick_volume = codec_try_volume,
    };
    struct audio_dac dac;
    /* Bytes of silence in the DMA buffers while the channel is off, and
       whether a stopped load was reported */
    size_t silence = 0;
    bool warned = false;

    audio_dac_init(&dac);
#if CONFIG_PCSX_P4_AUDIO_HIGH_PASS
    audio_high_pass_init(&high_pass, CONFIG_PCSX_P4_AUDIO_HIGH_PASS_HZ);
#endif
    /* On this core, where the search runs; audio_dot stays on a failure. */
    if (p4_audio_dot_check())
        player->dot = audio_dot_esp_pie;
    /* Overflows before the first write come from codec setup, not play. */
    atomic_store(&i2s_overflows, 0);
    for (;;)
    {
        if (audio_player_select(player, &queue, atomic_load(&speaker_on),
                atomic_load(&stretch)))
            gpio_set_level(AUDIO_PIN_AMPLIFIER, player->on);
        if (!player->on)
        {
            /* Nothing stays queued while off, so each start is the same. */
            audio_player_idle(player, &queue);
            atomic_store(&ratio, 65536);
#if CONFIG_PCSX_P4_AUDIO_HIGH_PASS
            audio_high_pass_reset(&high_pass);
#endif
            audio_dac_update(&dac, &ops, 0, true, atomic_load(&muted), atomic_load(&volume_db));
            /* The I2S stops while off: no DMA, interrupts or writes. The
               queue is dropped every block time. */
            if (channel_enabled && i2s_channel_disable(channel) == ESP_OK)
                channel_enabled = false;
            if (channel_enabled)
            {
                memset(block, 0, AUDIO_BLOCK * sizeof(*block));
                write_block(block);
            }
            else
                vTaskDelay(pdMS_TO_TICKS(10) ? pdMS_TO_TICKS(10) : 1);
            continue;
        }
        if (!channel_enabled)
        {
            /* The DMA buffers keep their old frames over a disable, and an
               enable plays them first: no enable before all of them hold
               silence. A short load goes on where it stopped. */
            if (silence < AUDIO_DMA_BYTES)
            {
                size_t loaded = 0;
                if (!silence)
                {
                    slots.count = 0;
                    memset(slots.frames, 0, AUDIO_DMA_BYTES);
                }
                esp_err_t result = i2s_channel_preload_data(channel,
                        (const uint8_t *)slots.frames + silence, AUDIO_DMA_BYTES - silence,
                        &loaded);
                silence += loaded;
                if (silence < AUDIO_DMA_BYTES)
                {
                    if ((result != ESP_OK || !loaded) && !warned)
                    {
                        ESP_LOGW(TAG, "I2S silence preload stopped at %u of %u bytes: %s",
                                (unsigned)silence, (unsigned)AUDIO_DMA_BYTES,
                                esp_err_to_name(result));
                        warned = true;
                    }
                    vTaskDelay(1);
                    continue;
                }
            }
            if (i2s_channel_enable(channel) != ESP_OK)
            {
                vTaskDelay(1);
                continue;
            }
            channel_enabled = true;
            silence = 0;
            warned = false;
        }
        uint32_t start = esp_cpu_get_cycle_count();
        unsigned played = audio_player_block(player, &queue, block);
        if (played & AUDIO_PLAY_SEARCHED)
        {
            unsigned us = (esp_cpu_get_cycle_count() - start) / CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
            atomic_fetch_add(&wsola_blocks, 1);
            atomic_fetch_add(&wsola_us, us);
            unsigned max = atomic_load(&wsola_max_us);
            while (us > max && !atomic_compare_exchange_weak(&wsola_max_us, &max, us))
                ;
        }
        atomic_store(&ratio, player->stretch == AUDIO_STRETCH_WSOLA && player->playing
                ? player->ratio : 65536);
#if CONFIG_PCSX_P4_AUDIO_HIGH_PASS
        audio_high_pass_block(&high_pass, block, AUDIO_BLOCK);
#endif

        write_block(block);
        audio_dac_update(&dac, &ops, played, false, atomic_load(&muted), atomic_load(&volume_db));
    }
}

static void release(void)
{
    gpio_set_level(AUDIO_PIN_AMPLIFIER, 0);
    if (channel)
    {
        if (channel_enabled)
            i2s_channel_disable(channel);
        i2s_del_channel(channel);
        channel = NULL;
        channel_enabled = false;
    }
    if (codec)
        i2c_master_bus_rm_device(codec);
    codec = NULL;
    /* With the touch pad, the touch panel shares the bus. */
    if (bus)
#if CONFIG_PCSX_P4_VIRTUAL_PAD
        p4_i2c_release();
#else
        i2c_del_master_bus(bus);
#endif
    bus = NULL;
    heap_caps_free(queue.samples);
    heap_caps_free(player);
    heap_caps_free(block);
    heap_caps_free(slots.frames);
    queue.samples = NULL;
    player = NULL;
    block = slots.frames = NULL;
    slots.count = 0;
}

#define AUDIO_TRY(call) do { result = (call); if (result != ESP_OK) goto fail; } while (0)

esp_err_t p4_audio_init(void)
{
    const gpio_config_t amplifier = {
        .pin_bit_mask = 1ULL << AUDIO_PIN_AMPLIFIER,
        .mode = GPIO_MODE_OUTPUT,
    };
#if !CONFIG_PCSX_P4_VIRTUAL_PAD
    const i2c_master_bus_config_t bus_config = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = GPIO_NUM_7,
        .scl_io_num = GPIO_NUM_8,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
#endif
    const i2c_device_config_t device = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = AUDIO_I2C_ADDRESS,
        .scl_speed_hz = 100000,
    };
    i2s_chan_config_t dma = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    i2s_std_config_t wire = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = GPIO_NUM_13,
            .bclk = GPIO_NUM_12,
            .ws = GPIO_NUM_10,
            .dout = GPIO_NUM_9,
            .din = I2S_GPIO_UNUSED,
        },
    };
    const i2s_event_callbacks_t callbacks = {
        .on_send_q_ovf = i2s_overflow,
    };
    i2s_chan_info_t clocks;
    char text[8];
    int saved;
    esp_err_t result;

    if (task)
        return ESP_ERR_INVALID_STATE;
    int16_t *samples = heap_caps_malloc(AUDIO_QUEUE * sizeof(*samples),
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    /* Aligned for the search's dot product */
    player = heap_caps_aligned_alloc(16, sizeof(*player), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    block = heap_caps_malloc(AUDIO_BLOCK * sizeof(*block), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    slots.frames = heap_caps_malloc(AUDIO_DMA_BYTES,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    audio_queue_init(&queue, samples);
    if (!samples || !player || !block || !slots.frames)
    {
        result = ESP_ERR_NO_MEM;
        goto fail;
    }
    volume_saved = CONFIG_PCSX_P4_AUDIO_VOLUME_DB;
    if (p4_setting_get("volume", text, sizeof(text)) && audio_volume_parse(text, &saved))
        volume_saved = saved;
    atomic_store(&volume_db, volume_saved);
    stretch_saved = AUDIO_STRETCH;
    if (p4_setting_get("audio_stretch", text, sizeof(text)))
        for (int i = 0; i < 3; i++)
            if (!strcmp(text, stretch_names[i]))
                stretch_saved = i;
    atomic_store(&stretch, stretch_saved);
    speaker_saved = !p4_setting_get("audio", text, sizeof(text)) || strcmp(text, "off");
    atomic_store(&speaker_on, speaker_saved);
    mute_saved = p4_setting_get("mute", text, sizeof(text)) && !strcmp(text, "on");
    atomic_store(&muted, mute_saved);
    audio_player_init(player, stretch_saved);
    atomic_store(&ratio, 65536);

    AUDIO_TRY(gpio_set_level(AUDIO_PIN_AMPLIFIER, 0));
    AUDIO_TRY(gpio_config(&amplifier));
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    AUDIO_TRY(p4_i2c_acquire(&bus));
#else
    AUDIO_TRY(i2c_new_master_bus(&bus_config, &bus));
#endif
#if CONFIG_PCSX_P4_AUDIO_CODEC_OPTIONAL
    codec_absent = i2c_master_probe(bus, AUDIO_I2C_ADDRESS, 100) != ESP_OK;
    if (codec_absent)
        ESP_LOGW(TAG, "No codec on I2C; I2S output without a DAC");
    else
#else
    AUDIO_TRY(i2c_master_probe(bus, AUDIO_I2C_ADDRESS, 100));
#endif
        AUDIO_TRY(i2c_master_bus_add_device(bus, &device, &codec));
    dma.dma_desc_num = AUDIO_DMA_COUNT;
    dma.dma_frame_num = AUDIO_I2S_FRAMES;
    dma.auto_clear_after_cb = true;
    /* The APLL gives MCLK = 256 x 44100 Hz. */
    wire.clk_cfg.clk_src = I2S_CLK_SRC_APLL;
    AUDIO_TRY(i2s_new_channel(&dma, &channel, NULL));
    AUDIO_TRY(i2s_channel_init_std_mode(channel, &wire));
    AUDIO_TRY(i2s_channel_register_event_callback(channel, &callbacks, NULL));
    AUDIO_TRY(i2s_channel_enable(channel));
    channel_enabled = true;
    if (!codec_absent)
        AUDIO_TRY(codec_start());
    /* The DAC stays muted until the first queued sound plays. */
    AUDIO_TRY(gpio_set_level(AUDIO_PIN_AMPLIFIER, 1));
    /* Above the emulator and the LCD tasks (up to 5) on its core. The stack
       is in PSRAM; the task makes no flash calls. */
    if (xTaskCreatePinnedToCoreWithCaps(player_task, "pcsx_audio", 4096, NULL,
            tskIDLE_PRIORITY + 6, &task, AUDIO_CORE, MALLOC_CAP_SPIRAM) != pdPASS)
    {
        task = NULL;
        result = ESP_ERR_NO_MEM;
        goto fail;
    }
    if (!codec_absent && i2s_channel_get_info(channel, &clocks) == ESP_OK)
        ESP_LOGI(TAG, "Speaker: ES8311 %u Hz, MCLK %lu Hz, volume %d dB, stretch %s%s%s",
                AUDIO_RATE, (unsigned long)clocks.mclk_hz, volume_saved,
                stretch_names[stretch_saved], mute_saved ? ", muted" : "",
                speaker_saved ? "" : ", off");
    return ESP_OK;

fail:
    ESP_LOGE(TAG, "Speaker setup failed: %s", esp_err_to_name(result));
    release();
    return result;
}

#undef AUDIO_TRY

static void changed(void)
{
    atomic_store(&changed_ms, (unsigned)(esp_timer_get_time() / 1000));
}

bool p4_audio_volume(int steps, int *db)
{
    int current = atomic_load(&volume_db);

    if (!task)
        return false;
    if (steps)
        changed();
    /* Console and serial input may change the volume together. */
    while (steps && !atomic_compare_exchange_weak(&volume_db, &current,
            audio_volume_add(current, steps)))
        ;
    *db = atomic_load(&volume_db);
    return true;
}

bool p4_audio_set(int on, int mode)
{
    if (!task)
        return false;
    if (on >= 0)
        atomic_store(&speaker_on, on != 0);
    if (mode >= 0)
        atomic_store(&stretch, mode);
    changed();
    return true;
}

bool p4_audio_mute(int on, bool *state)
{
    if (!task)
        return false;
    if (on >= 0)
    {
        atomic_store(&muted, on != 0);
        changed();
    }
    *state = atomic_load(&muted);
    return true;
}

bool p4_audio_state(bool *on, const char **mode)
{
    if (!task)
        return false;
    *on = atomic_load(&speaker_on);
    *mode = stretch_names[atomic_load(&stretch)];
    return true;
}

int p4_audio_stretch(const char *name)
{
    for (int i = 0; i < 3; i++)
        if (!strcmp(name, stretch_names[i]))
            return i;
    return -1;
}

/* Writes one changed key; a failed write is not tried again until the
   next change. */
static void save(const char *key, const char *value)
{
    int64_t start = esp_timer_get_time();

    if (p4_setting_set(key, value))
        ESP_LOGI(TAG, "Setting %s=%s saved in %u ms", key, value,
                (unsigned)((esp_timer_get_time() - start + 500) / 1000));
}

void p4_audio_upkeep(void)
{
    int db = atomic_load(&volume_db), mode = atomic_load(&stretch);
    bool on = atomic_load(&speaker_on), mute = atomic_load(&muted);
    char text[8];

    if (!task || (db == volume_saved && mode == stretch_saved && on == speaker_saved
            && mute == mute_saved)
            || pcsx_profile_quiet() || (unsigned)(esp_timer_get_time() / 1000)
            - atomic_load(&changed_ms) < AUDIO_SAVE_DELAY_MS)
        return;
    pcsx_profile_disturb(PCSX_PROFILE_COMMAND);
    if (db != volume_saved)
    {
        snprintf(text, sizeof(text), "%d", db);
        save("volume", text);
        volume_saved = db;
    }
    if (mode != stretch_saved)
    {
        save("audio_stretch", stretch_names[mode]);
        stretch_saved = mode;
    }
    if (on != speaker_saved)
    {
        save("audio", on ? "on" : "off");
        speaker_saved = on;
    }
    if (mute != mute_saved)
    {
        save("mute", mute ? "on" : "off");
        mute_saved = mute;
    }
}

bool pcsx_board_audio(void)
{
    return task != NULL;
}

bool pcsx_board_audio_on(void)
{
    return task && atomic_load(&speaker_on);
}

/* With the speaker off, sound is dropped and pacing runs at the nominal
   rate. */
size_t pcsx_board_audio_write(const int16_t *stereo, size_t frames)
{
    return task && atomic_load(&speaker_on) ? audio_queue_write(&queue, stereo, frames) : 0;
}

float pcsx_board_audio_balance(void)
{
    return task && atomic_load(&speaker_on) ? audio_queue_balance(&queue) : 0.0f;
}

float pcsx_board_audio_fill(void)
{
    return task && atomic_load(&speaker_on) ? audio_queue_fill(&queue) : 0.0f;
}

/* The ratio the speaker task gives out after each block */
float pcsx_board_audio_stretch(void)
{
    return task && atomic_load(&speaker_on) ? atomic_load(&ratio) / 65536.0f : 1.0f;
}

void pcsx_board_audio_flush(void)
{
    if (task)
        audio_queue_flush(&queue);
}

bool pcsx_board_audio_stats(struct pcsx_board_audio_stats *stats)
{
    if (!task)
        return false;
    stats->queued_ms = audio_queue_ahead(&queue) * 1000u / AUDIO_RATE;
    stats->underruns = atomic_load(&queue.underruns);
    stats->overflows = atomic_load(&i2s_overflows);
    stats->stretch_blocks = atomic_load(&wsola_blocks);
    stats->stretch_us = atomic_load(&wsola_us);
    stats->stretch_max_us = atomic_exchange(&wsola_max_us, 0);
    stats->ratio_milli = (unsigned)(((uint64_t)atomic_load(&ratio) * 1000 + 32768) >> 16);
    return true;
}

void *pcsx_board_audio_task(void)
{
    return task;
}

#else

esp_err_t p4_audio_init(void)
{
    return ESP_OK;
}

bool p4_audio_volume(int steps, int *db)
{
    return false;
}

bool p4_audio_set(int on, int mode)
{
    return false;
}

bool p4_audio_mute(int on, bool *state)
{
    return false;
}

bool p4_audio_state(bool *on, const char **mode)
{
    return false;
}

int p4_audio_stretch(const char *name)
{
    return -1;
}

void p4_audio_upkeep(void)
{
}

bool pcsx_board_audio(void)
{
    return false;
}

bool pcsx_board_audio_on(void)
{
    return false;
}

size_t pcsx_board_audio_write(const int16_t *stereo, size_t frames)
{
    return 0;
}

float pcsx_board_audio_balance(void)
{
    return 0.0f;
}

float pcsx_board_audio_fill(void)
{
    return 0.0f;
}

float pcsx_board_audio_stretch(void)
{
    return 1.0f;
}

void pcsx_board_audio_flush(void)
{
}

bool pcsx_board_audio_stats(struct pcsx_board_audio_stats *stats)
{
    return false;
}

void *pcsx_board_audio_task(void)
{
    return NULL;
}

#endif
