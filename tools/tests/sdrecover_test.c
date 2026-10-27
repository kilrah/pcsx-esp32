/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* sd_recover() of components/p4_shared/p4_board.c (cut out by test_sdread.py
   into sdrecover_board.c) on a fake IDF host: the controller reset under the
   host's lock, other slots' clocks at their set rate, the card again from 1
   bit at the probing clock (the width and clock IDF uses for the card
   init's first commands, such as the SCR read), and the card object replaced
   only by the same card. */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_TIMEOUT 0x107
#define ESP_ERR_INVALID_RESPONSE 0x108
#define SDMMC_HOST_SLOT_0 0
#define SDMMC_FREQ_PROBING 400
#define SOC_SDMMC_NUM_SLOTS 2
#define SDMMC_INTMASK_IO_SLOT0 (1u << 16)
#define SDMMC_INTMASK_IO_SLOT1 (1u << 17)
#define SD_HOST_SDMMC_RESET_TIMEOUT_US (5000 * 1000)
#define portMAX_DELAY 0xffffffffu
#define __containerof(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
#include <stddef.h>

typedef enum { SD_HOST_SLOT_STATE_INIT, SD_HOST_SLOT_STATE_READY } sd_host_sdmmc_slot_state_t;
typedef struct { uint32_t val; } sdmmc_reg_t;
typedef struct { sdmmc_reg_t cmd, status, rintsts, tcbcnt, tbbcnt; } sdmmc_dev_t;
#include <inttypes.h>
#define ESP_LOGW(tag, ...) ((void)(tag))
static const char *TAG = "sdrecover_test";
typedef struct { int unused; } sd_slot_driver_t;
typedef sd_slot_driver_t *sd_host_slot_handle_t;
typedef struct sd_host_sdmmc_ctlr_t sd_host_sdmmc_ctlr_t;
typedef struct
{
    sd_slot_driver_t drv;
    int slot_id;
    struct { int width; sd_host_sdmmc_slot_state_t width_state; } width;
    struct { int freq_hz; sd_host_sdmmc_slot_state_t freq_state; } freq;
    sd_host_sdmmc_ctlr_t *ctlr;
} sd_host_sdmmc_slot_t;
struct sd_host_sdmmc_ctlr_t
{
    sd_host_sdmmc_slot_t *slot[SOC_SDMMC_NUM_SLOTS];
    struct { sdmmc_dev_t *dev; } hal;
    void *mutex, *event_queue;
};
typedef struct { int max_freq_khz; } sdmmc_host_t;
typedef struct { int mfg_id; char name[8]; int serial; } sdmmc_cid_t;
typedef struct
{
    sdmmc_host_t host;
    sdmmc_cid_t cid;
    struct { int capacity, sector_size; } csd;
    int rca;
} sdmmc_card_t;

static sdmmc_dev_t dev;
static sd_host_sdmmc_ctlr_t ctlr;
static sd_host_sdmmc_slot_t slots[2];
static int mutex, queue, locked;
static char trace[512];
static int64_t now;
static int reset_never, init_result, init_capacity, init_serial;
static unsigned cleared;

static void step(const char *text)
{
    strcat(trace, text);
    strcat(trace, " ");
}

sd_host_slot_handle_t sdmmc_get_slot_handle(int slot_id)
{
    return slot_id == 0 ? &slots[0].drv : &slots[1].drv;
}

static int xSemaphoreTake(void *m, unsigned ticks)
{
    assert(m == &mutex && !locked && ticks == portMAX_DELAY);
    locked = 1;
    step("take");
    return 1;
}

static int xSemaphoreGive(void *m)
{
    assert(m == &mutex && locked);
    locked = 0;
    step("give");
    return 1;
}

static void sdmmc_ll_reset_controller(sdmmc_dev_t *hw) { assert(hw == &dev && locked); step("rc"); }
static void sdmmc_ll_reset_dma(sdmmc_dev_t *hw) { assert(hw == &dev && locked); step("rd"); }
static void sdmmc_ll_reset_fifo(sdmmc_dev_t *hw) { assert(hw == &dev && locked); step("rf"); }
static bool sdmmc_ll_is_controller_reset_done(sdmmc_dev_t *hw) { (void)hw; return !reset_never; }
static bool sdmmc_ll_is_dma_reset_done(sdmmc_dev_t *hw) { (void)hw; return true; }
static bool sdmmc_ll_is_fifo_reset_done(sdmmc_dev_t *hw) { (void)hw; return true; }

static void sdmmc_ll_clear_interrupt(sdmmc_dev_t *hw, uint32_t mask)
{
    assert(hw == &dev && locked);
    cleared = mask;
    step("clear");
}

static void sdmmc_ll_init_dma(sdmmc_dev_t *hw) { assert(hw == &dev && locked); step("dma"); }
static void xQueueReset(void *q) { assert(q == &queue && locked); step("queue"); }
static int64_t esp_timer_get_time(void) { return now; }
static void vTaskDelay(unsigned ticks) { (void)ticks; now += 10000; }

static esp_err_t sd_host_slot_set_card_clk(sd_host_sdmmc_slot_t *slot)
{
    assert(locked && slot == &slots[1] && slot->freq.freq_state == SD_HOST_SLOT_STATE_READY);
    step("clk1");
    return ESP_OK;
}

/* As IDF v6.1 sd_host_slot_set_bus_width() and sd_host_slot_set_card_clk():
   the width and clock a command uses */
static int used_width(const sd_host_sdmmc_slot_t *slot)
{
    return slot->width.width_state == SD_HOST_SLOT_STATE_READY ? slot->width.width : 1;
}

static int used_khz(const sd_host_sdmmc_slot_t *slot)
{
    return slot->freq.freq_state == SD_HOST_SLOT_STATE_READY ? slot->freq.freq_hz / 1000
            : SDMMC_FREQ_PROBING;
}

static sdmmc_card_t card, saved;
/* Slot 1 before a recovery: unchanged by it */
static sd_host_sdmmc_slot_t slot1_before;

static esp_err_t sdmmc_card_init(const sdmmc_host_t *config, sdmmc_card_t *out)
{
    assert(!locked && out != &card && config->max_freq_khz == card.host.max_freq_khz);
    /* CMD0 to the SCR read: 1 bit at the probing clock */
    assert(used_width(&slots[0]) == 1 && used_khz(&slots[0]) == SDMMC_FREQ_PROBING);
    assert(!memcmp(&slots[1], &slot1_before, sizeof(slot1_before)));
    memset(out, 0, sizeof(*out));
    if (init_result == ESP_OK)
    {
        /* Width and clock after the card's bus negotiation */
        slots[0].width.width_state = SD_HOST_SLOT_STATE_READY;
        slots[0].freq.freq_hz = 40000000;
        slots[0].freq.freq_state = SD_HOST_SLOT_STATE_READY;
    }
    out->host = *config;
    out->cid = card.cid;
    out->cid.serial = init_serial;
    out->csd.capacity = init_capacity;
    out->csd.sector_size = 512;
    out->rca = 7;
    step("init");
    return init_result;
}

#include "sdrecover_board.c"

static esp_err_t run(void)
{
    trace[0] = 0;
    now = 0;
    card = saved;
    slots[0].width.width_state = slots[0].freq.freq_state = SD_HOST_SLOT_STATE_READY;
    slot1_before = slots[1];
    esp_err_t result = sd_recover(&card);
    assert(!locked && !memcmp(&slots[1], &slot1_before, sizeof(slot1_before)));
    return result;
}

int main(void)
{
    for (int i = 0; i < 2; i++)
    {
        slots[i].slot_id = i;
        slots[i].ctlr = &ctlr;
        slots[i].width.width = 4;
        slots[i].width.width_state = SD_HOST_SLOT_STATE_READY;
        slots[i].freq.freq_hz = 40000000;
        slots[i].freq.freq_state = SD_HOST_SLOT_STATE_READY;
        ctlr.slot[i] = &slots[i];
    }
    ctlr.hal.dev = &dev;
    ctlr.mutex = &mutex;
    ctlr.event_queue = &queue;
    saved = (sdmmc_card_t){.host = {40000}, .cid = {3, "SD64G", 11}, .csd = {1000, 512}, .rca = 5};
    init_capacity = 1000;
    init_serial = 11;

    /* The same card: replaced; slot 1 keeps its state and gets its clock */
    assert(run() == ESP_OK);
    assert(!strcmp(trace, "take rc rd rf clear dma queue clk1 give init "));
    assert(cleared == ~(SDMMC_INTMASK_IO_SLOT0 | SDMMC_INTMASK_IO_SLOT1));
    assert(card.rca == 7 && used_width(&slots[1]) == 4 && used_khz(&slots[1]) == 40000);
    assert(used_width(&slots[0]) == 4 && used_khz(&slots[0]) == 40000);

    /* Without a ready slot 1, only the card's slot */
    slots[1].freq.freq_state = SD_HOST_SLOT_STATE_INIT;
    assert(run() == ESP_OK && !strcmp(trace, "take rc rd rf clear dma queue give init "));
    slots[1].freq.freq_state = SD_HOST_SLOT_STATE_READY;
    ctlr.slot[1] = NULL;
    assert(run() == ESP_OK && !strcmp(trace, "take rc rd rf clear dma queue give init "));
    ctlr.slot[1] = &slots[1];

    /* Failures keep the card object as it was */
    reset_never = 1;
    assert(run() == ESP_ERR_TIMEOUT && !strcmp(trace, "take rc rd rf give "));
    assert(now >= SD_HOST_SDMMC_RESET_TIMEOUT_US && !memcmp(&card, &saved, sizeof(card)));
    reset_never = 0;
    init_result = ESP_ERR_TIMEOUT;
    assert(run() == ESP_ERR_TIMEOUT && !memcmp(&card, &saved, sizeof(card)));
    init_result = ESP_OK;
    init_serial = 12;
    assert(run() == ESP_ERR_INVALID_RESPONSE && !memcmp(&card, &saved, sizeof(card)));
    init_serial = 11;
    init_capacity = 2000;
    assert(run() == ESP_ERR_INVALID_RESPONSE && !memcmp(&card, &saved, sizeof(card)));
    init_capacity = 1000;
    assert(run() == ESP_OK && card.rca == 7);
    puts("PASS");
    return 0;
}
