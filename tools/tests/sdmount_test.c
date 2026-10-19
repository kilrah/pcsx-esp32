/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* boards/p4_nano/p4_nano_sdmount.c with scripted mount results: which
   failures retry, how many attempts, and the power cycle between them. */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "p4_nano_sdmount.h"

static char trace[512];
static const esp_err_t *results;
static unsigned mounts;

static void note(const char *format, unsigned value)
{
    size_t used = strlen(trace);

    snprintf(trace + used, sizeof(trace) - used, format, value);
}

static esp_err_t mount(void)
{
    note("mount ", 0);
    return results[mounts++];
}

static void pins_low(bool low)
{
    note("pins%u ", low ? 0 : 1);
}

static void power(bool on)
{
    note("power%u ", on);
}

static void delay_ms(unsigned ms)
{
    note("wait%u ", ms);
}

static const struct p4_nano_sd_ops ops = {
    .mount = mount,
    .pins_low = pins_low,
    .power = power,
    .delay_ms = delay_ms,
};

/* Runs a mount with these attempt results; the trace holds the calls. */
static esp_err_t run(const esp_err_t *script)
{
    trace[0] = '\0';
    results = script;
    mounts = 0;
    return p4_nano_sd_mount(&ops);
}

#define CYCLE "pins0 power0 wait500 power1 wait20 pins1 "

int main(void)
{
    static const esp_err_t ok[] = {ESP_OK};
    static const esp_err_t once[] = {ESP_ERR_TIMEOUT, ESP_OK};
    static const esp_err_t twice[] = {ESP_ERR_INVALID_RESPONSE, ESP_ERR_INVALID_CRC, ESP_OK};
    static const esp_err_t never[] = {ESP_ERR_TIMEOUT, ESP_ERR_TIMEOUT, ESP_ERR_TIMEOUT};
    static const esp_err_t fat[] = {ESP_FAIL};
    static const esp_err_t late_fat[] = {ESP_ERR_TIMEOUT, ESP_FAIL};
    static const esp_err_t memory[] = {ESP_ERR_NO_MEM};

    /* A card that answers: one attempt, the pins and power untouched */
    assert(run(ok) == ESP_OK && !strcmp(trace, "mount "));
    /* Card init failures: the pins go low, the supply off for 500 ms, back
       on for 20 ms, the pins are released, then the next attempt. */
    assert(run(once) == ESP_OK && !strcmp(trace, "mount " CYCLE "mount "));
    assert(run(twice) == ESP_OK && !strcmp(trace, "mount " CYCLE "mount " CYCLE "mount "));
    assert(run(never) == ESP_ERR_TIMEOUT && mounts == P4_NANO_SD_ATTEMPTS);
    assert(!strcmp(trace, "mount " CYCLE "mount " CYCLE "mount "));
    /* FAT and memory failures are not card init failures. */
    assert(run(fat) == ESP_FAIL && !strcmp(trace, "mount "));
    assert(run(late_fat) == ESP_FAIL && !strcmp(trace, "mount " CYCLE "mount "));
    assert(run(memory) == ESP_ERR_NO_MEM && !strcmp(trace, "mount "));
    assert(p4_nano_sd_retryable(ESP_ERR_TIMEOUT) && !p4_nano_sd_retryable(ESP_OK)
            && !p4_nano_sd_retryable(ESP_ERR_INVALID_STATE));
    /* "sd retry" mounts again only after failures that leave nothing
       registered: card init and a failed FAT mount, not ESP_ERR_NO_MEM
       (IDF keeps the drive and path when saving the mount context fails). */
    assert(p4_nano_sd_can_remount(ESP_ERR_TIMEOUT) && p4_nano_sd_can_remount(ESP_ERR_INVALID_CRC)
            && p4_nano_sd_can_remount(ESP_ERR_INVALID_RESPONSE) && p4_nano_sd_can_remount(ESP_FAIL));
    assert(!p4_nano_sd_can_remount(ESP_ERR_NO_MEM) && !p4_nano_sd_can_remount(ESP_ERR_INVALID_STATE)
            && !p4_nano_sd_can_remount(ESP_ERR_NOT_SUPPORTED));
    printf("PASS\n");
    return 0;
}
