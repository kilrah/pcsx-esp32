/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* boards/p4_nano/p4_nano_boot.c: CPU1's start-up wait. Delays on CPU0 and
   on CPU1 before its last init are one delay. CPU1's first delay after that
   init stays, reading the scheduler flag every 10 us, until CPU0 runs the
   scheduler, whichever core arrives first; then CPU1's delays are one delay
   again. CPU0's last init waits for CPU1 to be held and fails after 100 ms.
   An exception on CPU1, before or during the hold, is never held. */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "p4_nano_boot.c"

int mock_core, mock_errors;
void *g_exc_frames[2];
volatile UBaseType_t port_xSchedulerRunning[portNUM_PROCESSORS];
static uint32_t delays[64];
static unsigned count, start_at, held_at, fault_at, nested;
static int frame;

/* Records each delay (the first 64). At delay start_at CPU0 starts its
   scheduler, at held_at CPU1 is held, and at fault_at CPU1 takes an
   exception: panic_handler records the frame and calls a 1 us delay. */
void __real_esp_rom_delay_us(uint32_t us)
{
    if (count < 64)
        delays[count] = us;
    count++;
    if (count == start_at)
        port_xSchedulerRunning[0] = 1;
    if (count == held_at)
        atomic_store(&cpu1_held, true);
    if (count == fault_at)
    {
        unsigned before = count;

        g_exc_frames[1] = &frame;
        __wrap_esp_rom_delay_us(1);
        nested = count - before;
    }
}

static void reset(unsigned start, unsigned held, unsigned fault)
{
    count = nested = 0;
    start_at = start;
    held_at = held;
    fault_at = fault;
    mock_errors = 0;
}

/* One delay of `us` on `core`: the delays it took, as expected */
static void delay_on(int core, uint32_t us, unsigned start, const uint32_t *expect,
        unsigned expected)
{
    mock_core = core;
    reset(start, 0, 0);
    __wrap_esp_rom_delay_us(us);
    assert(count == expected && !memcmp(delays, expect, expected * sizeof(*expect)));
}

/* CPU0's last init: its 10 us delays until CPU1 is held */
static void cpu0_init(unsigned held, unsigned expected, esp_err_t result)
{
    mock_core = 0;
    reset(0, held, 0);
    assert(mock_init_p4_nano_cpu1_held.fn() == result);
    assert(count == expected && mock_errors == (result != ESP_OK));
    for (unsigned i = 0; i < expected && i < 64; i++)
        assert(delays[i] == 10);
}

/* A new start-up: CPU1's last init done, nothing held, no scheduler */
static void start_up(void)
{
    atomic_store(&cpu1_held, false);
    port_xSchedulerRunning[0] = 0;
    g_exc_frames[1] = NULL;
    assert(mock_init_p4_nano_cpu1_waits.fn() == ESP_OK);
}

int main(void)
{
    static const uint32_t one[] = {100}, cpu0[] = {7}, held[] = {100, 10, 10, 10, 10};

    assert(!strcmp(mock_init_p4_nano_cpu1_waits.stage, "SECONDARY")
            && mock_init_p4_nano_cpu1_waits.cores == BIT(1)
            && mock_init_p4_nano_cpu1_waits.priority == 999);
    assert(!strcmp(mock_init_p4_nano_cpu1_held.stage, "SECONDARY")
            && mock_init_p4_nano_cpu1_held.cores == BIT(0)
            && mock_init_p4_nano_cpu1_held.priority == 999);

    /* CPU1 during its own init: one delay, not held */
    delay_on(1, 100, 0, one, 1);
    assert(!atomic_load(&cpu1_held));

    /* CPU1 first: held until the scheduler runs (at the 5th delay); CPU0's
       init then goes on at once. CPU0's delays stay one delay. */
    start_up();
    delay_on(0, 7, 0, cpu0, 1);
    delay_on(1, 100, 5, held, 5);
    assert(atomic_load(&cpu1_held));
    cpu0_init(0, 0, ESP_OK);
    /* Then CPU1's delays are one delay again; the hold is taken once. */
    port_xSchedulerRunning[0] = 0;
    delay_on(1, 100, 0, one, 1);

    /* CPU0 first: its init waits until CPU1 is held (at its 3rd delay). */
    start_up();
    cpu0_init(3, 3, ESP_OK);

    /* CPU1 never held: CPU0's init fails after 100 ms with an error line. */
    start_up();
    cpu0_init(0, 10000, ESP_ERR_TIMEOUT);

    /* With the scheduler already running, CPU1's first delay is one delay. */
    start_up();
    port_xSchedulerRunning[0] = 1;
    delay_on(1, 100, 0, one, 1);

    /* An exception on CPU1 after its last init: panic_handler's 1 us delay
       is one delay and CPU1 is not held. */
    start_up();
    g_exc_frames[1] = &frame;
    delay_on(1, 1, 0, (const uint32_t[]){1}, 1);
    assert(!atomic_load(&cpu1_held));

    /* An exception while CPU1 is held (at its 3rd delay): that delay is one
       delay. */
    start_up();
    mock_core = 1;
    reset(6, 0, 3);
    __wrap_esp_rom_delay_us(100);
    assert(nested == 1 && count == 6);
    printf("PASS\n");
    return 0;
}
