/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* BGR555 to RGB565 frame rows through the BitScrambler: a GDMA loopback on
   the LCD_CAM trigger (AXI-GDMA), one TX item per VRAM row; output rows that
   touch (pitch equal to the row bytes) are one RX range in items of up to
   4095 bytes, else one RX item per row. Data bursts of 128 bytes.
   bgr555_rgb565.bsasm routes the bits as to_rgb565() in cspace_rgb565.c.
   The loopback uses private GDMA calls and the BitScrambler HAL as the IDF
   v6.1 loopback driver does; other IDF versions keep the CPU convert.

   Cache order for one frame:
   - The GPU thread wrote the VRAM rows through the cache: they are written
     back first, so the DMA reads them as drawn. The DMA only reads VRAM.
   - The output rows are written back and dropped, so no dirty line (such
     as a border clear sharing a line with a row) is lost and no line of
     them stays cached. No CPU writes them during the DMA.
   - Autoload can load output lines while the DMA writes them: after the
     DMA they are dropped again with autoload paused (p4_cache_settle),
     over whole cache lines as M2C needs. The bytes around the rows in those
     lines were written back before the DMA and are read again from PSRAM;
     the output buffer starts and ends on a line, so they are its own.
   Then the PPA reads the rows from PSRAM and the CPU sees them from PSRAM.

   Link lists are kept per geometry (LISTS each way, items in PSRAM): frames
   alternate between a few VRAM areas and output buffers, and mounting the
   items through uncached PSRAM costs about 1 us each. The TX channel does
   not write its items back (no owner check is used). Items are mounted
   without the alignment check: every buffer has alignment 1, and the cache
   lines around them are handled above. */

#include "pcsx_board.h"
#include "pcsx_vram.h"
#include "p4_cache.h"
#include "p4_convert_rows.h"

#include "esp_idf_version.h"
#include "sdkconfig.h"

#if CONFIG_PCSX_GPU_THREAD_VOUT && ESP_IDF_VERSION_MAJOR == 6 && ESP_IDF_VERSION_MINOR == 1

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "driver/bitscrambler.h"
#include "esp_attr.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_private/gdma.h"
#include "esp_timer.h"
#include "esp_private/gdma_link.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hal/bitscrambler_ll.h"
#include "hal/bitscrambler_peri_select.h"
#include "hal/gdma_channel.h"

#define ROWS 512
#define VRAM_BYTES PCSX_VRAM_BYTES
#define BURST 128
#define WAIT_TICKS pdMS_TO_TICKS(20)
/* Self check: rows at the VRAM stride into rows with borders */
#define CHECK_W 368
#define CHECK_H 16
#define CHECK_PITCH 800
#define CHECK_X 16
/* Link lists kept per direction */
#define LISTS 4

/* cspace.h; the board component does not see its include path. */
void bgr555_to_rgb565(void *dst, const void *src, int pixels);

BITSCRAMBLER_PROGRAM(convert_program, "bgr555_rgb565");

static const char *TAG = "p4_nano_convert";
/* A mounted list: base (VRAM offset or output address), step (stride or
   pitch), w and h. age 0: not mounted. */
struct list_slot
{
    gdma_link_list_handle_t list;
    uintptr_t base;
    unsigned step, w, h, age;
};

static struct
{
    bitscrambler_handle_t tx, rx;
    gdma_channel_handle_t tx_chan, rx_chan;
    struct list_slot tx_lists[LISTS], rx_lists[LISTS];
    unsigned clock;
    SemaphoreHandle_t done;
    /* TX program enabled; loopback and RX select set */
    bool enabled, looped;
} dma;
/* 0 not set up, 1 on, -1 off */
static int state;
/* The run started by start() and not finished yet: its output rows, lists
   and deadline (one from the start). ended is set by the end of the RX
   transfer of an armed run (bad: an error EOF); start() clears it and arms
   the run before the channels start, finish() and dma_stop() disarm it.
   The GDMA does not tell which run an end belongs to, and a stop does not
   clear an end interrupt already raised: after a run that had to be
   stopped (timeout, error EOF, start failure), no run starts again
   (state -1), so a late end can only find no armed run. */
static struct
{
    bool running;
    uint8_t *dst;
    size_t out_bytes;
    int w, h;
    struct list_slot *tx, *rx;
    TickType_t deadline;
    int64_t start_us;
} job;
static volatile bool ended, ended_bad, armed;
static volatile int64_t ended_us;
static EXT_RAM_BSS_ATTR gdma_buffer_mount_config_t tx_rows[ROWS], rx_rows[ROWS];
static EXT_RAM_BSS_ATTR struct convert_buffer buffers[ROWS];

static bool rx_done(gdma_channel_handle_t chan, gdma_event_data_t *event, void *context)
{
    BaseType_t woken = pdFALSE;

    /* the first end of an armed run counts, once */
    if (!__atomic_load_n(&armed, __ATOMIC_ACQUIRE) || __atomic_load_n(&ended, __ATOMIC_RELAXED))
        return false;
    ended_us = esp_timer_get_time();
    ended_bad = event && event->flags.abnormal_eof;
    __atomic_store_n(&ended, true, __ATOMIC_RELEASE);
    xSemaphoreGiveFromISR(dma.done, &woken);
    return woken == pdTRUE;
}

static void dma_free(void)
{
    if (dma.rx_chan)
    {
        gdma_disconnect(dma.rx_chan);
        gdma_del_channel(dma.rx_chan);
    }
    if (dma.tx_chan)
    {
        gdma_disconnect(dma.tx_chan);
        gdma_del_channel(dma.tx_chan);
    }
    for (int i = 0; i < LISTS; i++)
    {
        if (dma.tx_lists[i].list)
            gdma_del_link_list(dma.tx_lists[i].list);
        if (dma.rx_lists[i].list)
            gdma_del_link_list(dma.rx_lists[i].list);
    }
    /* Only what this file set up: the RX side may belong to another user. */
    if (dma.looped)
    {
        bitscrambler_ll_enable_loopback(BITSCRAMBLER_LL_GET_HW(0), false);
        bitscrambler_ll_select_peripheral(BITSCRAMBLER_LL_GET_HW(0), BITSCRAMBLER_DIR_RX,
                SOC_BITSCRAMBLER_ATTACH_NONE);
    }
    if (dma.enabled)
        bitscrambler_disable(dma.tx);
    if (dma.tx)
        bitscrambler_free(dma.tx);
    if (dma.rx)
        bitscrambler_free(dma.rx);
    if (dma.done)
        vSemaphoreDelete(dma.done);
    memset(&dma, 0, sizeof(dma));
}

static esp_err_t dma_init(void)
{
    const bitscrambler_config_t tx_config = {
        .dir = BITSCRAMBLER_DIR_TX,
        .attach_to = SOC_BITSCRAMBLER_ATTACH_LCD_CAM,
    };
    const bitscrambler_config_t rx_config = {
        .dir = BITSCRAMBLER_DIR_RX,
        .attach_to = SOC_BITSCRAMBLER_ATTACH_LCD_CAM,
    };
    const gdma_channel_alloc_config_t alloc_config = {0};
    const gdma_strategy_config_t tx_strategy = {
        .auto_update_desc = false,
        .owner_check = false,
        .eof_till_data_popped = true,
    };
    const gdma_strategy_config_t rx_strategy = {
        .auto_update_desc = true,
        .owner_check = false,
        .eof_till_data_popped = true,
    };
    const gdma_transfer_config_t transfer = {
        .max_data_burst_size = BURST,
        .access_ext_mem = true,
    };
    gdma_rx_event_callbacks_t callbacks = {.on_recv_eof = rx_done};
    /* Items in PSRAM: internal RAM stays as it is without them. */
    const gdma_link_list_config_t list = {
        .item_alignment = 8,
        .num_items = ROWS,
        .flags = {.items_in_ext_mem = true},
    };

    dma.done = xSemaphoreCreateBinary();
    esp_err_t result = dma.done ? ESP_OK : ESP_ERR_NO_MEM;
    if (result == ESP_OK)
        result = bitscrambler_new(&tx_config, &dma.tx);
    if (result == ESP_OK)
        result = bitscrambler_new(&rx_config, &dma.rx);
    if (result == ESP_OK)
        result = bitscrambler_load_program(dma.tx, convert_program);
    if (result == ESP_OK)
        result = bitscrambler_enable(dma.tx);
    if (result == ESP_OK)
    {
        dma.enabled = true;
        bitscrambler_ll_enable_loopback(BITSCRAMBLER_LL_GET_HW(0), true);
        bitscrambler_ll_select_peripheral(BITSCRAMBLER_LL_GET_HW(0), BITSCRAMBLER_DIR_RX,
                SOC_BITSCRAMBLER_ATTACH_LCD_CAM);
        dma.looped = true;
        result = gdma_new_axi_channel(&alloc_config, &dma.tx_chan, &dma.rx_chan);
    }
    if (result == ESP_OK)
        result = gdma_connect(dma.tx_chan, GDMA_MAKE_TRIGGER(GDMA_TRIG_PERIPH_LCD, 0));
    if (result == ESP_OK)
        result = gdma_connect(dma.rx_chan, GDMA_MAKE_TRIGGER(GDMA_TRIG_PERIPH_LCD, 0));
    if (result == ESP_OK)
        result = gdma_apply_strategy(dma.tx_chan, &tx_strategy);
    if (result == ESP_OK)
        result = gdma_apply_strategy(dma.rx_chan, &rx_strategy);
    if (result == ESP_OK)
        result = gdma_config_transfer(dma.tx_chan, &transfer);
    if (result == ESP_OK)
        result = gdma_config_transfer(dma.rx_chan, &transfer);
    if (result == ESP_OK)
        result = gdma_register_rx_event_callbacks(dma.rx_chan, &callbacks, NULL);
    for (int i = 0; i < LISTS && result == ESP_OK; i++)
    {
        result = gdma_new_link_list(&list, &dma.tx_lists[i].list);
        if (result == ESP_OK)
            result = gdma_new_link_list(&list, &dma.rx_lists[i].list);
    }
    return result;
}

/* The list mounted for this geometry, else the oldest one, marked for
   mounting (*mount). */
static struct list_slot *list_for(struct list_slot *slots, uintptr_t base, unsigned step,
        unsigned w, unsigned h, bool *mount)
{
    struct list_slot *s = &slots[0];

    for (int i = 0; i < LISTS; i++)
    {
        struct list_slot *t = &slots[i];

        if (t->age && t->base == base && t->step == step && t->w == w && t->h == h)
        {
            t->age = ++dma.clock;
            *mount = false;
            return t;
        }
        if (t->age < s->age)
            s = t;
    }
    *s = (struct list_slot){s->list, base, step, w, h, ++dma.clock};
    *mount = true;
    return s;
}

static esp_err_t write_back(const void *start, size_t size, int flags)
{
    return esp_cache_msync((void *)start, size, ESP_CACHE_MSYNC_FLAG_DIR_C2M |
            ESP_CACHE_MSYNC_FLAG_UNALIGNED | flags);
}

/* The rows of VRAM from offset to offset + bytes, which may wrap at its end */
static esp_err_t write_back_vram(const uint8_t *vram, unsigned offset, unsigned bytes)
{
    unsigned first = bytes < VRAM_BYTES - offset ? bytes : VRAM_BYTES - offset;
    esp_err_t result = write_back(vram + offset, first, 0);

    if (result == ESP_OK && first < bytes)
        result = write_back(vram, bytes - first, 0);
    return result;
}

/* Drops the cache lines that hold size bytes from start. */
static esp_err_t drop_lines(uint8_t *start, size_t size)
{
    size_t line = esp_cache_get_line_size_by_addr(start);
    uintptr_t first = (uintptr_t)start & ~(line - 1);
    uintptr_t end = ((uintptr_t)start + size + line - 1) & ~(line - 1);

    return line ? p4_cache_settle((void *)first, end - first) : ESP_OK;
}

/* Stops both channels, then resets the BitScrambler, after a run that did
   not end; returns the BitScrambler result.
   - IDF v6.1 stops and resets a valid channel without error. Any error leaves
     it unknown whether the DMA still writes the rows, so neither the CPU
     convert nor a free may touch them: the firmware stops.
   - The BitScrambler reset can time out. The channels are stopped then, so
     the rows are the caller's; the error is returned. */
static esp_err_t dma_stop(void)
{
    /* In this order: both channels stop before either is reset */
    esp_err_t calls[4];
    calls[0] = gdma_stop(dma.tx_chan);
    calls[1] = gdma_stop(dma.rx_chan);
    calls[2] = gdma_reset(dma.tx_chan);
    calls[3] = gdma_reset(dma.rx_chan);
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++)
        if (calls[i] != ESP_OK)
        {
            ESP_LOGE(TAG, "DMA channel stop failed (%s): rows may still be written",
                    esp_err_to_name(calls[i]));
            abort();
        }
    esp_err_t result = bitscrambler_reset(dma.tx);
    __atomic_store_n(&armed, false, __ATOMIC_RELEASE);
    xSemaphoreTake(dma.done, 0);
    return result;
}

/* Mount configurations of buffers: the last one ends the list, and with eof
   the transfer. */
static void mount_configs(gdma_buffer_mount_config_t *configs, int n, bool eof)
{
    for (int i = 0; i < n; i++)
    {
        bool last = i == n - 1;

        configs[i] = (gdma_buffer_mount_config_t){
            .buffer = (void *)buffers[i].start,
            .buffer_alignment = 1,
            .length = buffers[i].length,
            .flags = {
                .mark_eof = eof && last,
                .mark_final = last ? GDMA_FINAL_LINK_TO_NULL : GDMA_FINAL_LINK_TO_DEFAULT,
                .bypass_buffer_align_check = 1,
            },
        };
    }
}

/* A run stopped before its end: its end interrupt may still come, during
   any later run, so none starts (see job). */
static void stopped(void)
{
    if (state > 0)
        ESP_LOGW(TAG, "BitScrambler convert off: a run was stopped before its end");
    state = -1;
}

/* The convert up to the start of the transfer (without the write-back of
   VRAM if vram_clean); false leaves the rows to the CPU (the channels are
   stopped then). */
static bool start(uint8_t *dst, size_t pitch, const uint8_t *vram, unsigned offset,
        unsigned stride, int w, int h, bool vram_clean)
{
    size_t row_bytes = (size_t)w * 2, out_bytes = (h - 1) * pitch + row_bytes;
    esp_err_t result = vram_clean ? ESP_OK
            : write_back_vram(vram, offset, (h - 1) * stride + row_bytes);

    if (result == ESP_OK)
        result = write_back(dst, out_bytes, ESP_CACHE_MSYNC_FLAG_INVALIDATE);
    /* Rows that touch go as one RX range. */
    bool range = pitch == row_bytes;
    bool tx_mount, rx_mount;
    struct list_slot *tx = list_for(dma.tx_lists, (uintptr_t)vram + offset, stride, w, h,
            &tx_mount);
    struct list_slot *rx = list_for(dma.rx_lists, (uintptr_t)dst, pitch, w, h, &rx_mount);
    int rx_n = 0;
    if (tx_mount)
        mount_configs(tx_rows, convert_tx_buffers(buffers, (uintptr_t)vram, VRAM_BYTES, offset,
                stride, row_bytes, h), true);
    if (rx_mount)
    {
        rx_n = convert_rx_buffers(buffers, (uintptr_t)dst, pitch, row_bytes, h, range);
        mount_configs(rx_rows, rx_n, false);
    }
    if (result == ESP_OK)
        result = gdma_reset(dma.rx_chan);
    if (result == ESP_OK)
        result = gdma_reset(dma.tx_chan);
    if (result == ESP_OK)
        result = bitscrambler_reset(dma.tx);
    if (result == ESP_OK && tx_mount)
        result = gdma_link_mount_buffers(tx->list, 0, tx_rows, h, NULL);
    if (result == ESP_OK && rx_mount)
        result = gdma_link_mount_buffers(rx->list, 0, rx_rows, rx_n, NULL);
    /* An end of an earlier run (given after its finish) is not this run's */
    __atomic_store_n(&ended, false, __ATOMIC_RELAXED);
    ended_bad = false;
    xSemaphoreTake(dma.done, 0);
    __atomic_store_n(&armed, true, __ATOMIC_RELEASE);
    /* Once a start call ran, a failure stops the channels before the
       caller's CPU convert writes the rows. */
    bool started = result == ESP_OK;
    esp_err_t stop = ESP_OK;
    job.start_us = esp_timer_get_time();
    if (result == ESP_OK)
        result = gdma_start(dma.rx_chan, gdma_link_get_head_addr(rx->list));
    if (result == ESP_OK)
        result = gdma_start(dma.tx_chan, gdma_link_get_head_addr(tx->list));
    if (result == ESP_OK)
        result = bitscrambler_start(dma.tx);
    if (started && result != ESP_OK)
    {
        stop = dma_stop();
        stopped();
    }
    __atomic_store_n(&armed, result == ESP_OK, __ATOMIC_RELEASE);
    /* BitScrambler in an unknown state: no more DMA conversions */
    if (stop != ESP_OK)
    {
        state = -1;
        ESP_LOGW(TAG, "BitScrambler convert off: reset failed (%s)", esp_err_to_name(stop));
    }
    if (result != ESP_OK)
    {
        /* Mounted again next time */
        tx->age = rx->age = 0;
        ESP_LOGW(TAG, "BitScrambler convert of %dx%d: %s", w, h, esp_err_to_name(result));
        return false;
    }
    job = (typeof(job)){true, dst, out_bytes, w, h, tx, rx,
            xTaskGetTickCount() + WAIT_TICKS, job.start_us};
    return true;
}

/* The end of the run of start(): waits until its deadline at most; false
   leaves the rows to the CPU. */
static bool finish(uint32_t *dma_us)
{
    esp_err_t result = ESP_OK, stop = ESP_OK;
    TickType_t now = xTaskGetTickCount();
    TickType_t left = (int32_t)(job.deadline - now) > 0 ? job.deadline - now : 0;

    if (dma_us)
        *dma_us = 0;
    if (!job.running)
        return false;
    job.running = false;
    /* Every started run takes its own give of the semaphore: the interrupt
       may run on the other core, between its store of ended and its give,
       and a give left behind would end the next run. ended set: the give is
       on its way. */
    if (__atomic_load_n(&ended, __ATOMIC_ACQUIRE) && left < 2)
        left = 2;
    if (xSemaphoreTake(dma.done, left) != pdTRUE || !__atomic_load_n(&ended, __ATOMIC_ACQUIRE))
    {
        stop = dma_stop();
        stopped();
        result = ESP_ERR_TIMEOUT;
    }
    else if (ended_bad)
    {
        /* an error EOF: the rows are not known to be written, and the
           channels were stopped while the transfer may still run */
        stop = dma_stop();
        stopped();
        result = ESP_FAIL;
    }
    else if (dma_us)
        *dma_us = ended_us - job.start_us;
    __atomic_store_n(&armed, false, __ATOMIC_RELEASE);
    /* BitScrambler in an unknown state: no more DMA conversions */
    if (stop != ESP_OK)
    {
        state = -1;
        ESP_LOGW(TAG, "BitScrambler convert off: reset failed (%s)", esp_err_to_name(stop));
    }
    /* Lines autoload loaded while the DMA wrote them */
    if (result == ESP_OK)
        result = drop_lines(job.dst, job.out_bytes);
    if (result != ESP_OK)
    {
        /* Mounted again next time */
        job.tx->age = job.rx->age = 0;
        ESP_LOGW(TAG, "BitScrambler convert of %dx%d: %s", job.w, job.h, esp_err_to_name(result));
    }
    return result == ESP_OK;
}

static bool run(uint8_t *dst, size_t pitch, const uint8_t *vram, unsigned offset,
        unsigned stride, int w, int h)
{
    return start(dst, pitch, vram, offset, stride, w, h, false) && finish(NULL);
}

/* Rows into rows with borders, against the CPU convert; the borders keep
   what the CPU wrote before. */
static bool self_check(void)
{
    uint8_t *vram = heap_caps_aligned_alloc(64, CHECK_H * 2048, MALLOC_CAP_SPIRAM);
    uint8_t *out = heap_caps_aligned_alloc(128, CHECK_H * CHECK_PITCH, MALLOC_CAP_SPIRAM);
    uint8_t *ref = heap_caps_malloc(CHECK_H * CHECK_PITCH, MALLOC_CAP_SPIRAM);
    bool passed = vram && out && ref;

    if (passed)
    {
        for (int i = 0; i < CHECK_H * 2048 / 2; i++)
            ((uint16_t *)vram)[i] = (uint16_t)(i * 0x9e37u ^ i >> 3);
        memset(out, 0xa5, CHECK_H * CHECK_PITCH);
        memset(ref, 0xa5, CHECK_H * CHECK_PITCH);
        for (int y = 0; y < CHECK_H; y++)
            bgr555_to_rgb565(ref + y * CHECK_PITCH + CHECK_X * 2, vram + y * 2048, CHECK_W);
        passed = run(out + CHECK_X * 2, CHECK_PITCH, vram, 0, 2048, CHECK_W, CHECK_H)
                && !memcmp(out, ref, CHECK_H * CHECK_PITCH);
    }
    heap_caps_free(ref);
    heap_caps_free(out);
    heap_caps_free(vram);
    return passed;
}

/* Sets up and checks the DMA on first use; false: off */
static bool ready(void)
{
    if (state == 0)
    {
        esp_err_t result = dma_init();
        bool passed = result == ESP_OK && self_check();
        if (!passed)
            dma_free();
        state = passed ? 1 : -1;
        if (passed)
            ESP_LOGI(TAG, "BitScrambler convert on: check passed");
        else
            ESP_LOGW(TAG, "BitScrambler convert off: %s",
                    result != ESP_OK ? esp_err_to_name(result) : "check failed");
    }
    return state > 0;
}

static bool fits(int w, int h)
{
    return w > 0 && !(w & 1) && h > 0 && h <= ROWS;
}

bool pcsx_board_convert_bgr555(uint8_t *dst, size_t pitch, const uint8_t *vram,
        unsigned offset, unsigned stride, int w, int h)
{
    if (job.running || !ready() || !fits(w, h))
        return false;
    return run(dst, pitch, vram, offset % VRAM_BYTES, stride, w, h);
}

bool pcsx_board_convert_start(uint8_t *dst, size_t pitch, const uint8_t *vram,
        unsigned offset, unsigned stride, int w, int h)
{
    if (job.running || !ready() || !fits(w, h))
        return false;
    return start(dst, pitch, vram, offset % VRAM_BYTES, stride, w, h, false);
}

bool pcsx_board_convert_write_back(const uint8_t *vram, unsigned offset, unsigned stride, int w,
        int h)
{
    if (job.running || !ready() || !fits(w, h))
        return false;
    return write_back_vram(vram, offset % VRAM_BYTES, (h - 1) * stride + (size_t)w * 2) == ESP_OK;
}

bool pcsx_board_convert_start_clean(uint8_t *dst, size_t pitch, const uint8_t *vram,
        unsigned offset, unsigned stride, int w, int h)
{
    if (job.running || !ready() || !fits(w, h))
        return false;
    return start(dst, pitch, vram, offset % VRAM_BYTES, stride, w, h, true);
}

bool pcsx_board_convert_done(void)
{
    return __atomic_load_n(&ended, __ATOMIC_ACQUIRE);
}

bool pcsx_board_convert_finish(uint32_t *dma_us)
{
    return finish(dma_us);
}

#else

bool pcsx_board_convert_bgr555(uint8_t *dst, size_t pitch, const uint8_t *vram,
        unsigned offset, unsigned stride, int w, int h)
{
    return false;
}

bool pcsx_board_convert_start(uint8_t *dst, size_t pitch, const uint8_t *vram,
        unsigned offset, unsigned stride, int w, int h)
{
    return false;
}

bool pcsx_board_convert_write_back(const uint8_t *vram, unsigned offset, unsigned stride, int w,
        int h)
{
    return false;
}

bool pcsx_board_convert_start_clean(uint8_t *dst, size_t pitch, const uint8_t *vram,
        unsigned offset, unsigned stride, int w, int h)
{
    return false;
}

bool pcsx_board_convert_done(void)
{
    return true;
}

bool pcsx_board_convert_finish(uint32_t *dma_us)
{
    if (dma_us)
        *dma_us = 0;
    return false;
}

#endif
