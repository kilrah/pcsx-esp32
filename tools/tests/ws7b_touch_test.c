/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* boards/waveshare_p4_7b/ws7b_touch.c with the GT911 registers modeled */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ws7b_touch.c"

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); exit(1); } while (0)

static uint8_t regs[0x10000];
static int reset_level = -1, resets;
static esp_err_t bus_error;

esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t device, const uint8_t *write,
        size_t write_size, uint8_t *read, size_t read_size, int timeout)
{
    if (bus_error)
        return bus_error;
    unsigned reg = write[0] << 8 | write[1];
    memcpy(read, regs + reg, read_size);
    return ESP_OK;
}

esp_err_t i2c_master_transmit(i2c_master_dev_handle_t device, const uint8_t *write,
        size_t write_size, int timeout)
{
    if (bus_error)
        return bus_error;
    unsigned reg = write[0] << 8 | write[1];
    memcpy(regs + reg, write + 2, write_size - 2);
    return ESP_OK;
}

int gpio_config(const gpio_config_t *config) { return 0; }
int gpio_set_level(int pin, int level)
{
    if (pin != 23)
        FAIL("reset pin %d", pin);
    if (reset_level == 0 && level == 1)
        resets++;
    reset_level = level;
    return 0;
}
void vTaskDelay(unsigned ticks) {}

static void point(unsigned i, unsigned id, unsigned x, unsigned y)
{
    uint8_t *p = regs + 0x814F + i * 8;
    p[0] = id;
    p[1] = x;
    p[2] = x >> 8;
    p[3] = y;
    p[4] = y >> 8;
}

int main(void)
{
    struct p4_touch_contact c[P4_TOUCH_CONTACTS];
    i2c_master_dev_handle_t device = (i2c_master_dev_handle_t)regs;
    esp_err_t result;

    if (p4_dsi_touch_chip.reset() != ESP_OK || resets != 1 || reset_level != 1)
        FAIL("reset");
    memcpy(regs + 0x8140, "911", 4);
    /* The configured resolution: 2048x1200, twice the panel */
    regs[0x8048] = 2048 & 255; regs[0x8049] = 2048 >> 8;
    regs[0x804A] = 1200 & 255; regs[0x804B] = 1200 >> 8;
    if (p4_dsi_touch_chip.probe(device) != ESP_OK)
        FAIL("probe");
    /* Two points, one out of range */
    regs[0x814E] = 0x83;
    point(0, 0, 200, 100);
    point(1, 3, 2046, 1198);
    point(2, 1, 4000, 100);
    if (!p4_dsi_touch_chip.read(device, c, &result) || result != ESP_OK)
        FAIL("read");
    if (regs[0x814E] != 0)
        FAIL("status not cleared");
#if CONFIG_PCSX_LCD_ROTATE_180
    unsigned x0 = 1023 - 100, y0 = 599 - 50, x3 = 1023 - 1023, y3 = 599 - 599;
#else
    unsigned x0 = 100, y0 = 50, x3 = 1023, y3 = 599;
#endif
    if (!c[0].down || c[0].x != x0 || c[0].y != y0 || !c[3].down || c[3].x != x3 || c[3].y != y3
            || c[1].down || c[2].down)
        FAIL("contacts %d %u,%u %d %u,%u %d", c[0].down, c[0].x, c[0].y, c[3].down, c[3].x,
                c[3].y, c[1].down);
    /* No new report: the contacts stay */
    memset(c, 0, sizeof(c));
    if (!p4_dsi_touch_chip.read(device, c, &result) || !c[0].down || !c[3].down)
        FAIL("contacts kept");
    /* A report without points: all released */
    regs[0x814E] = 0x80;
    if (!p4_dsi_touch_chip.read(device, c, &result) || c[0].down || c[3].down)
        FAIL("released");
    /* A bus error */
    bus_error = ESP_FAIL;
    if (p4_dsi_touch_chip.read(device, c, &result) || result != ESP_FAIL)
        FAIL("bus error");
    bus_error = ESP_OK;
    /* A zero resolution is refused */
    regs[0x8048] = regs[0x8049] = 0;
    if (p4_dsi_touch_chip.probe(device) == ESP_OK)
        FAIL("zero size");
    if (p4_dsi_touch_chip.address != 0x5D || p4_dsi_touch_chip.alt_address != 0x14
            || p4_dsi_touch_chip.int_pin != -1)
        FAIL("addresses");
    puts("PASS");
    return 0;
}
