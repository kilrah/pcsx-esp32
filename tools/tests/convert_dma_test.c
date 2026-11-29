/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* p4_convert.c with mock GDMA and BitScrambler calls: the loopback
   converts the mounted TX rows into the mounted RX rows with the C convert
   when the BitScrambler starts. esp_cache_msync() keeps the IDF v6.1 rules
   (M2C on whole cache lines, no UNALIGNED with M2C) and records the order:
   VRAM written back, output rows written back and dropped, the run, the
   output lines dropped again. Link lists keep their rows until mounted
   again and take as many 4095-byte items as they were made with; each
   channel runs the list whose head it was given. */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "p4_convert.c"

#define LINE 64

static gdma_rx_event_callbacks_t rx_callbacks;
/* Mock link lists: rows as mounted and item capacity */
static struct mock_list
{
    gdma_buffer_mount_config_t rows[ROWS];
    size_t n, items;
} lists[2 * LISTS];
static unsigned lists_made, mounts;
/* The list each channel runs (TX, RX), or NULL; the lists of the last run */
static struct mock_list *started[2], *ran[2];
static int sem;
static char order[64];
static unsigned order_n, msync_rejects;
static bool dma_hangs, dma_bad_eof, rx_busy;
static unsigned ll_calls;
static int handles[8];

static void note(char c)
{
    if (order_n + 1 < sizeof(order))
        order[order_n++] = c;
}

esp_err_t esp_cache_msync(void *addr, size_t size, int flags)
{
    bool m2c = flags & ESP_CACHE_MSYNC_FLAG_DIR_M2C;

    if ((m2c && (flags & ESP_CACHE_MSYNC_FLAG_UNALIGNED)) ||
            (!(flags & ESP_CACHE_MSYNC_FLAG_UNALIGNED) &&
             ((uintptr_t)addr % LINE || size % LINE)))
    {
        msync_rejects++;
        return ESP_ERR_INVALID_ARG;
    }
    note(m2c ? 'm' : flags & ESP_CACHE_MSYNC_FLAG_INVALIDATE ? 'i' : 'w');
    return ESP_OK;
}

size_t esp_cache_get_line_size_by_addr(const void *addr)
{
    return LINE;
}

/* As if autoload covers the output: the drop with autoload paused */
static bool settle_fails;
esp_err_t p4_cache_settle(void *addr, size_t size)
{
    if (settle_fails)
        return ESP_ERR_NO_MEM;
    return esp_cache_msync(addr, size, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
}

/* Ticks and microseconds; the wait of the first xSemaphoreTake() since
   first_wait was set to -1 */
static unsigned mock_ticks;
static int first_wait = -1;
static int64_t mock_us;
TickType_t xTaskGetTickCount(void) { return mock_ticks; }
int64_t esp_timer_get_time(void) { return mock_us += 100; }

esp_err_t bitscrambler_new(const bitscrambler_config_t *config, bitscrambler_handle_t *h)
{
    if (rx_busy && config->dir == BITSCRAMBLER_DIR_RX)
        return ESP_ERR_NO_MEM;
    *h = &handles[config->dir];
    return ESP_OK;
}

esp_err_t bitscrambler_load_program(bitscrambler_handle_t h, const void *program) { return ESP_OK; }
esp_err_t bitscrambler_enable(bitscrambler_handle_t h) { return ESP_OK; }
esp_err_t bitscrambler_disable(bitscrambler_handle_t h) { return ESP_OK; }
void bitscrambler_free(bitscrambler_handle_t h) {}
esp_err_t bitscrambler_reset(bitscrambler_handle_t h) { return ESP_OK; }

/* The loopback: TX rows converted into RX rows, then the RX end. */
esp_err_t bitscrambler_start(bitscrambler_handle_t h)
{
    size_t rx = 0, rx_at = 0;
    const struct mock_list *t = started[0], *r = started[1];

    assert(t && r && t->n && r->n);
    ran[0] = started[0];
    ran[1] = started[1];
    note('d');
    if (dma_hangs)
        return ESP_OK;
    for (size_t i = 0; i < t->n; i++)
        for (size_t at = 0; at < t->rows[i].length; at += 2)
        {
            while (rx_at >= r->rows[rx].length)
            {
                rx++;
                rx_at = 0;
                assert(rx < r->n);
            }
            bgr555_to_rgb565((uint8_t *)r->rows[rx].buffer + rx_at,
                    (const uint8_t *)t->rows[i].buffer + at, 1);
            rx_at += 2;
        }
    assert(rx == r->n - 1 && rx_at == r->rows[rx].length);
    assert(t->rows[t->n - 1].flags.mark_eof);
    gdma_event_data_t event = {.flags = {.abnormal_eof = dma_bad_eof, .normal_eof = !dma_bad_eof}};
    rx_callbacks.on_recv_eof(NULL, &event, NULL);
    return ESP_OK;
}

void bitscrambler_ll_enable_loopback(void *hw, bool on) { ll_calls++; }
void bitscrambler_ll_select_peripheral(void *hw, int dir, int peripheral) { ll_calls++; }

esp_err_t gdma_new_axi_channel(const gdma_channel_alloc_config_t *config,
        gdma_channel_handle_t *tx, gdma_channel_handle_t *rx)
{
    *tx = &handles[4];
    *rx = &handles[5];
    return ESP_OK;
}

esp_err_t gdma_connect(gdma_channel_handle_t chan, int trigger) { return ESP_OK; }
esp_err_t gdma_disconnect(gdma_channel_handle_t chan) { return ESP_OK; }
esp_err_t gdma_del_channel(gdma_channel_handle_t chan) { return ESP_OK; }
/* TX items are not written back; RX items are. */
esp_err_t gdma_apply_strategy(gdma_channel_handle_t chan, const gdma_strategy_config_t *config)
{
    assert(config->auto_update_desc == (chan == &handles[5]) && !config->owner_check);
    return ESP_OK;
}

esp_err_t gdma_config_transfer(gdma_channel_handle_t chan, const gdma_transfer_config_t *config)
{
    assert(config->max_data_burst_size == 128 && config->access_ext_mem);
    return ESP_OK;
}

esp_err_t gdma_register_rx_event_callbacks(gdma_channel_handle_t chan,
        gdma_rx_event_callbacks_t *callbacks, void *context)
{
    rx_callbacks = *callbacks;
    return ESP_OK;
}

esp_err_t gdma_start(gdma_channel_handle_t chan, intptr_t head)
{
    started[chan == &handles[5]] = (struct mock_list *)head;
    return ESP_OK;
}

esp_err_t gdma_stop(gdma_channel_handle_t chan) { return ESP_OK; }
esp_err_t gdma_reset(gdma_channel_handle_t chan)
{
    started[chan == &handles[5]] = NULL;
    return ESP_OK;
}

esp_err_t gdma_new_link_list(const gdma_link_list_config_t *config,
        gdma_link_list_handle_t *list)
{
    assert(config->num_items == ROWS && config->flags.items_in_ext_mem);
    assert(lists_made < sizeof(lists) / sizeof(lists[0]));
    lists[lists_made] = (struct mock_list){.items = config->num_items};
    *list = (gdma_link_list_handle_t)&lists[lists_made++];
    return ESP_OK;
}

esp_err_t gdma_del_link_list(gdma_link_list_handle_t list) { return ESP_OK; }

esp_err_t gdma_link_mount_buffers(gdma_link_list_handle_t list, int start,
        const gdma_buffer_mount_config_t *buffers, size_t n, int *end)
{
    struct mock_list *l = (struct mock_list *)list;
    size_t items = 0;

    assert(n <= ROWS && start == 0);
    for (size_t i = 0; i < n; i++)
    {
        assert(buffers[i].buffer_alignment == 1 && buffers[i].flags.bypass_buffer_align_check);
        items += (buffers[i].length + 4094) / 4095;
    }
    if (items > l->items)
        return ESP_ERR_INVALID_ARG;
    memcpy(l->rows, buffers, n * sizeof(*buffers));
    l->n = n;
    mounts++;
    return ESP_OK;
}

intptr_t gdma_link_get_head_addr(gdma_link_list_handle_t list) { return (intptr_t)list; }

SemaphoreHandle_t xSemaphoreCreateBinary(void) { return &sem; }
void vSemaphoreDelete(SemaphoreHandle_t s) {}
/* defer_give: the interrupt stores ended and gives later, as an interrupt
   on the other core may (the give lands at the next wait that blocks) */
static bool defer_give, give_owed;
BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t s, BaseType_t *woken)
{
    if (defer_give)
        give_owed = true;
    else
        sem = 1;
    return pdTRUE;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t s, unsigned ticks)
{
    if (first_wait < 0)
        first_wait = ticks;
    if (!sem && ticks && give_owed)
    {
        give_owed = false;
        sem = 1;
    }
    if (!sem)
        return pdFALSE;
    sem = 0;
    return pdTRUE;
}

static uint16_t vram[1024 * 512] __attribute__((aligned(LINE)));

/* Converts a frame at VRAM offset into out (pitch 640) and compares it
   with the CPU convert; returns the mounts it took. */
static unsigned frame(uint8_t *out, uint8_t *ref, size_t bytes, unsigned offset, int w, int h)
{
    enum { PITCH = 640 };
    unsigned before = mounts;

    memset(out, 0x5a, bytes);
    memcpy(ref, out, bytes);
    for (int y = 0; y < h; y++)
        bgr555_to_rgb565(ref + y * PITCH, (const uint8_t *)vram + ((offset + y * 2048) & 0xfffff),
                w);
    assert(pcsx_board_convert_bgr555(out, PITCH, (const uint8_t *)vram, offset, 2048, w, h));
    assert(!memcmp(out, ref, bytes));
    return mounts - before;
}

/* The last run had rx_buffers RX buffers */
static bool last_run(size_t rx_buffers)
{
    return ran[1]->n == rx_buffers;
}

int main(void)
{
    enum { PITCH = 640, W = 304, H = 224, X = 8, Y = 4, BYTES = PITCH * 240, FB = PITCH * 300 };
    uint8_t *out = aligned_alloc(128, BYTES), *ref = malloc(FB);

    for (unsigned i = 0; i < sizeof(vram) / 2; i++)
        vram[i] = (uint16_t)(i * 0x9e37u ^ i >> 5);

    /* The RX side held by another user: CPU convert, and its loopback and
       RX select left as they are. */
    rx_busy = true;
    assert(!pcsx_board_convert_bgr555(out, PITCH, (const uint8_t *)vram, 0, 2048, 2, 1));
    assert(state == -1 && !ll_calls && !order_n);
    rx_busy = false;
    state = 0;

    /* The first frame sets up and checks; then the frame, with borders
       around unaligned rows that wrap at the end of VRAM, as the CPU
       convert writes it. */
    memset(out, 0x5a, BYTES);
    memcpy(ref, out, BYTES);
    unsigned offset = 64 + 400 * 2048, stride = 4096;
    uint8_t *dst = out + Y * PITCH + X * 2;
    for (int y = 0; y < H; y++)
        bgr555_to_rgb565(ref + (Y + y) * PITCH + X * 2,
                (const uint8_t *)vram + ((offset + y * stride) & 0xfffff), W);
    assert(pcsx_board_convert_bgr555(dst, PITCH, (const uint8_t *)vram, offset, stride, W, H));
    assert(state == 1 && !msync_rejects && !memcmp(out, ref, BYTES));
    /* check, then the frame: VRAM written back (in two parts for the
       frame), output written back and dropped, the run, the output dropped
       again */
    assert(!strcmp(order, "widmwwidm"));

    assert(last_run(H));

    /* Rows with gaps (one RX buffer per row): two VRAM areas into three
       output buffers: each new pair mounts its new lists, a repeated one
       none; a fifth geometry replaces the oldest. */
    uint8_t *fb[3] = {aligned_alloc(128, FB), aligned_alloc(128, FB), aligned_alloc(128, FB)};
    unsigned area[2] = {0, 256 * 2048};
    {
        unsigned first = 0, again = 0;

        for (int k = 0; k < 6; k++)
            first += frame(fb[k % 3], ref, FB, area[k % 2], 304, 240);
        assert(last_run(240));
        /* TX: 2 areas; RX: 3 buffers; one list each way already holds the
           frame above */
        assert(first == 2 + 3);
        for (int k = 0; k < 12; k++)
            again += frame(fb[k % 3], ref, FB, area[k % 2], 304, 240);
        assert(again == 0);
        /* Five widths in turn, more than the lists: each frame replaces the
           oldest list both ways. */
        for (int k = 0; k < 10; k++)
            assert(frame(fb[0], ref, FB, area[0], 256 + 8 * (k % 5), 240) == 2);
    }

    /* Rows that touch: one RX range (38 items) in the same lists. Two VRAM
       areas into three output buffers keep their lists as above. */
    {
        unsigned first = 0, again = 0;

        for (int k = 0; k < 6; k++)
            first += frame(fb[k % 3], ref, FB, area[k % 2], 320, 240);
        assert(last_run(1));
        /* TX: 2 areas; RX: 3 buffers */
        assert(first == 2 + 3);
        for (int k = 0; k < 12; k++)
            again += frame(fb[k % 3], ref, FB, area[k % 2], 320, 240);
        assert(again == 0);
        /* 300 rows: one range in 47 items */
        assert(frame(fb[2], ref, FB, area[0], 320, 300) == 2 && last_run(1));
    }

    /* Odd widths and too many rows are left to the CPU. */
    assert(!pcsx_board_convert_bgr555(dst, PITCH, (const uint8_t *)vram, 0, 2048, W + 1, H));
    assert(!pcsx_board_convert_bgr555(dst, PITCH, (const uint8_t *)vram, 0, 2048, W, ROWS + 1));

    /* An error EOF: the channels are stopped, the rows left to the CPU, and
       the DMA is off from then on (a late end could come in a later run). */
    dma_bad_eof = true;
    assert(!pcsx_board_convert_bgr555(dst, PITCH, (const uint8_t *)vram, 0, 2048, W, H));
    assert(!started[0] && !started[1] && state == -1);
    dma_bad_eof = false;
    assert(!pcsx_board_convert_start(dst, PITCH, (const uint8_t *)vram, 0, 2048, W, H));
    state = 1;
    /* A run that does not end is stopped and left to the CPU; its end could
       still come in a later run, so the DMA is off from then on. */
    dma_hangs = true;
    assert(!pcsx_board_convert_bgr555(dst, PITCH, (const uint8_t *)vram, 0, 2048, W, H));
    assert(!started[0] && !started[1] && state == -1);
    dma_hangs = false;
    assert(!pcsx_board_convert_bgr555(dst, PITCH, (const uint8_t *)vram, 0, 2048, W, H));
    assert(!pcsx_board_convert_start(dst, PITCH, (const uint8_t *)vram, 0, 2048, W, H));
    /* the rest with the DMA on again */
    state = 1;
    /* The lists of a run that did not end are mounted again. */
    unsigned before = mounts;
    assert(pcsx_board_convert_bgr555(dst, PITCH, (const uint8_t *)vram, 0, 2048, W, H));
    assert(mounts == before + 2);
    assert(pcsx_board_convert_bgr555(dst, PITCH, (const uint8_t *)vram, offset, stride, W, H));

    /* In two steps: the start, a test without waiting, the finish; the
       same rows. */
    {
        uint32_t us = 1;
        memset(fb[0], 0x5a, FB);
        memcpy(ref, fb[0], FB);
        for (int y = 0; y < 240; y++)
            bgr555_to_rgb565(ref + y * PITCH, (const uint8_t *)vram + ((area[1] + y * 2048) & 0xfffff),
                    304);
        assert(!pcsx_board_convert_finish(&us) && us == 0);
        assert(pcsx_board_convert_start(fb[0], PITCH, (const uint8_t *)vram, area[1], 2048, 304, 240));
        assert(pcsx_board_convert_done() && pcsx_board_convert_done());
        assert(pcsx_board_convert_finish(&us) && us > 0 && !memcmp(fb[0], ref, FB));
        /* finished once */
        assert(!pcsx_board_convert_finish(&us) && us == 0);
    }
    /* One run at a time; one deadline from the start; the end of a run
       that timed out finds no armed run: it does not count, and no run
       starts after it. */
    {
        uint32_t us = 1;
        dma_hangs = true;
        assert(pcsx_board_convert_start(dst, PITCH, (const uint8_t *)vram, 0, 2048, W, H));
        assert(!pcsx_board_convert_done());
        assert(!pcsx_board_convert_bgr555(dst, PITCH, (const uint8_t *)vram, 0, 2048, W, H));
        assert(!pcsx_board_convert_start(dst, PITCH, (const uint8_t *)vram, 0, 2048, W, H));
        mock_ticks += 15;
        first_wait = -1;
        assert(!pcsx_board_convert_finish(&us) && us == 0 && first_wait == 5);
        assert(!started[0] && !started[1] && state == -1);
        gdma_event_data_t late = {.flags = {.normal_eof = 1}};
        rx_callbacks.on_recv_eof(NULL, &late, NULL);
        assert(!pcsx_board_convert_done() && !sem);
        assert(!pcsx_board_convert_start(dst, PITCH, (const uint8_t *)vram, 0, 2048, W, H));
        dma_hangs = false;
        state = 1;
        /* a deadline already past: no wait */
        dma_hangs = true;
        assert(pcsx_board_convert_start(dst, PITCH, (const uint8_t *)vram, 0, 2048, W, H));
        mock_ticks += 30;
        first_wait = -1;
        assert(!pcsx_board_convert_finish(&us) && first_wait == 0);
        dma_hangs = false;
        state = 1;
    }
    /* An error EOF and then a normal one before the finish: the first end
       counts */
    {
        uint32_t us;
        dma_bad_eof = true;
        assert(pcsx_board_convert_start(dst, PITCH, (const uint8_t *)vram, 0, 2048, W, H));
        gdma_event_data_t normal = {.flags = {.normal_eof = 1}};
        rx_callbacks.on_recv_eof(NULL, &normal, NULL);
        assert(pcsx_board_convert_done());
        assert(!pcsx_board_convert_finish(&us) && state == -1);
        dma_bad_eof = false;
        state = 1;
    }
    /* An error EOF in two steps: done, then a finish that stops the channels
       and leaves the rows to the CPU */
    {
        uint32_t us;
        dma_bad_eof = true;
        assert(pcsx_board_convert_start(dst, PITCH, (const uint8_t *)vram, 0, 2048, W, H));
        assert(pcsx_board_convert_done());
        assert(!pcsx_board_convert_finish(&us) && !started[0] && !started[1] && state == -1);
        /* a late end finds no armed run, and no run starts */
        gdma_event_data_t late = {.flags = {.normal_eof = 1}};
        rx_callbacks.on_recv_eof(NULL, &late, NULL);
        assert(!sem && !pcsx_board_convert_start(dst, PITCH, (const uint8_t *)vram, 0, 2048, W, H));
        dma_bad_eof = false;
    }
    /* The end of run A stored before its give (interrupt on the other
       core): A's finish takes A's give, so run B, which never ends, is not
       finished by it. */
    state = 1;
    {
        uint32_t us;
        defer_give = true;
        assert(pcsx_board_convert_start(dst, PITCH, (const uint8_t *)vram, 0, 2048, W, H));
        assert(pcsx_board_convert_done() && give_owed && !sem);
        assert(pcsx_board_convert_finish(&us) && !give_owed);
        defer_give = false;
        dma_hangs = true;
        assert(pcsx_board_convert_start(dst, PITCH, (const uint8_t *)vram, 0, 2048, W, H));
        assert(!pcsx_board_convert_done() && !sem && !give_owed);
        assert(!pcsx_board_convert_finish(&us) && state == -1 && !started[0] && !started[1]);
        dma_hangs = false;
    }
    /* A drop that fails leaves the rows to the CPU and mounts the lists
       again (the DMA on again, as after a boot). */
    state = 1;
    {
        uint32_t us;
        settle_fails = true;
        assert(pcsx_board_convert_start(dst, PITCH, (const uint8_t *)vram, 0, 2048, W, H));
        assert(!pcsx_board_convert_finish(&us));
        settle_fails = false;
        unsigned before = mounts;
        assert(frame(fb[1], ref, FB, 0, 304, 240) == 2 || mounts > before);
    }

    free(fb[0]);
    free(fb[1]);
    free(fb[2]);
    free(ref);
    free(out);
    printf("PASS BitScrambler convert\n");
    return 0;
}
