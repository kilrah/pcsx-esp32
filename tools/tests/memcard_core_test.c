/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* A memory card sector write that a state save cuts in two, run through the
   core's SIO card code (sio_card.inc: sioWrite8, sioRead8, sioWriteCtrl16,
   SaveMcd and sioFreeze from libpcsxcore/sio.c), the frontend hook and
   writer (components/pcsx_platform/pcsx_memcard.c) and the card files
   (pcsx_memcard_file.c) in argv[1]. A state load does not change the card;
   the game then finishes the old write, which the hook follows into the
   file like any other write. */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "pcsx_memcard.h"

/* What sio.c uses from the rest of the core */
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int32_t s32;
#define SWAPu16(x) (x)
#define SWAPu32(x) (x)
#define MCD_SIZE (1024 * 8 * 16)
#define PSXINT_SIO 0
static u8 psx_hw[0x2000];
#define psxHu16ref(a) (*(u16 *)&psx_hw[(a) & 0x1fff])
#define psxHu32ref(a) (*(u32 *)&psx_hw[(a) & 0x1fff])
static struct
{
    u32 interrupt;
} psxRegs;
static unsigned events;
#define set_event(e, c) (events++)
static struct
{
    char Mcd1[256], Mcd2[256];
} Config;
static unsigned char PAD1_poll(unsigned char value, int *more) { (void)value; *more = 0; return 0xff; }
static unsigned char PAD2_poll(unsigned char value, int *more) { (void)value; *more = 0; return 0xff; }
static unsigned char PAD1_startPoll(void) { return 0xff; }
static unsigned char PAD2_startPoll(void) { return 0xff; }
static int64_t McdFileSize(const char *path) { (void)path; return 0; }
static void ConvertMcd(char *mcd, char *data) { (void)mcd; (void)data; assert(0); }
void SaveMcd(char *mcd, char *data, uint32_t adr, int size);

/* States in memory, as SaveFuncs for gzfreeze */
static struct
{
    uint8_t data[1024];
    size_t size, pos;
} state;
static struct
{
    int (*write)(void *f, const void *p, uint32_t n);
    int (*read)(void *f, void *p, uint32_t n);
} SaveFuncs;
static int state_write(void *f, const void *p, uint32_t n)
{
    (void)f;
    assert(state.size + n <= sizeof(state.data));
    memcpy(state.data + state.size, p, n);
    state.size += n;
    return n;
}
static int state_read(void *f, void *p, uint32_t n)
{
    (void)f;
    assert(state.pos + n <= state.size);
    memcpy(p, state.data + state.pos, n);
    state.pos += n;
    return n;
}
#define gzfreeze(ptr, size) { \
    if (Mode == 1) SaveFuncs.write(f, ptr, size); \
    if (Mode == 0) SaveFuncs.read(f, ptr, size); \
}

/* The hook calls counted between the state load and the old write's end */
static unsigned hook_calls;
static uint32_t hook_adr;
static int hook_size;
void counted_hook(const char *data, uint32_t adr, int size)
{
    hook_calls++;
    hook_adr = adr;
    hook_size = size;
    pcsx_memcard_written(data, adr, size);
}

#include "sio_card.inc"

/* The frontend side on the host: a fake clock and FreeRTOS; a forced
   commit runs the writer while the caller waits. */
static int64_t now_us = 1000000;
int64_t esp_timer_get_time(void)
{
    return now_us;
}

void *heap_caps_malloc(size_t size, unsigned caps)
{
    (void)caps;
    return malloc(size);
}

void heap_caps_free(void *p)
{
    free(p);
}

uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *data, uint32_t length)
{
    crc = ~crc;
    while (length--)
    {
        crc ^= *data++;
        for (int k = 0; k < 8; k++)
            crc = crc >> 1 ^ (0xedb88320u & -(crc & 1));
    }
    return ~crc;
}

struct fake_semaphore
{
    bool mutex, given, held;
};

SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    struct fake_semaphore *s = calloc(1, sizeof(*s));
    s->mutex = true;
    return s;
}

SemaphoreHandle_t xSemaphoreCreateBinary(void)
{
    return calloc(1, sizeof(struct fake_semaphore));
}

static void writer_step(void);

BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks)
{
    (void)ticks;
    if (s->mutex)
    {
        assert(!s->held);
        s->held = true;
        return pdTRUE;
    }
    if (!s->given)
        writer_step();
    bool given = s->given;
    s->given = false;
    return given ? pdTRUE : pdFALSE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t s)
{
    if (s->mutex)
        s->held = false;
    else
        s->given = true;
    return pdTRUE;
}

BaseType_t xTaskCreatePinnedToCoreWithCaps(void (*fn)(void *), const char *name,
        uint32_t stack, void *arg, unsigned priority, TaskHandle_t *task, int core,
        unsigned caps)
{
    (void)fn, (void)name, (void)stack, (void)arg, (void)priority, (void)core, (void)caps;
    *task = (TaskHandle_t)1;
    return pdPASS;
}

void xTaskNotifyGive(TaskHandle_t task)
{
    (void)task;
}

uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t ticks)
{
    (void)clear, (void)ticks;
    return 0;
}

void vTaskDelay(TickType_t ticks)
{
    now_us += ticks * 1000;
}

/* Both files name their log tag TAG. */
#define TAG file_tag
#include "../../components/pcsx_platform/pcsx_memcard_file.c"
#undef TAG
#include "../../components/pcsx_platform/pcsx_memcard.c"

/* Card 1 on port 1, as a game selects it */
#define CTRL_CARD1 (CTRL_SEL | CTRL_TXEN)

static u8 exchange(u8 value)
{
    sioWrite8(value);
    return sioRead8();
}

/* A sector write as the BIOS sends it; stops after `bytes` data bytes when
   `stop` is set, and goes on from data byte `from`. */
static void sector_write(unsigned sector, const u8 *data, unsigned from, unsigned stop)
{
    if (from == 0)
    {
        sioWriteCtrl16(CTRL_CARD1);
        exchange(0x81);
        exchange(0x57);
        exchange(0x00);
        exchange(0x00);
        exchange(sector >> 8);
        exchange(sector & 0xff);
    }
    u8 sum = (sector >> 8) ^ (sector & 0xff);
    for (unsigned i = from; i < 128 && i < stop; i++)
        exchange(data[i]);
    if (stop < 128)
        return;
    for (unsigned i = 0; i < 128; i++)
        sum ^= data[i];
    exchange(sum);
    exchange(0x00);
    exchange(0x00);
    exchange(0x00);
}

static bool file_sector(const char *path, unsigned sector, const u8 *expected)
{
    u8 bytes[128];
    FILE *file = fopen(path, "rb");

    assert(file);
    bool read = fseek(file, sector * 128, SEEK_SET) == 0 && fread(bytes, 1, 128, file) == 128;
    fclose(file);
    return read && !memcmp(bytes, expected, 128);
}

int main(int argc, char **argv)
{
    static char path[600];
    u8 p1[128], p2[128];

    assert(argc == 2);
    snprintf(path, sizeof(path), "%s/saves/ps1/G/G.mcd", argv[1]);
    for (unsigned i = 0; i < 128; i++)
    {
        p1[i] = (u8)(i * 3 + 1);
        p2[i] = (u8)(i * 5 + 2);
    }
    /* The core's formatted card; the libretro card has no file path. */
    memset(Mcd1Data, 0, sizeof(Mcd1Data));
    Mcd1Data[0] = 'M';
    Mcd1Data[1] = 'C';
    Config.Mcd1[0] = 0;
    sioReset();
    SaveFuncs.write = state_write;
    SaveFuncs.read = state_read;
    assert(pcsx_memcard_start(path, Mcd1Data, sizeof(Mcd1Data)) == ESP_OK);

    /* The game is 60 bytes into a write of sector 5 when the state is saved. */
    sector_write(5, p1, 0, 60);
    assert(!hook_calls);
    sioFreeze(NULL, 1);
    /* It finishes that write, stores, then writes the sector again. */
    sector_write(5, p1, 60, 128);
    assert(hook_calls == 1 && hook_adr == 5 * 128 && hook_size == 128);
    assert(!memcmp(Mcd1Data + 5 * 128, p1, 128));
    assert(pcsx_memcard_commit() == ESP_OK && file_sector(path, 5, p1));
    sector_write(5, p2, 0, 128);
    assert(hook_calls == 2 && pcsx_memcard_commit() == ESP_OK && file_sector(path, 5, p2));

    /* The state load: the card RAM keeps its bytes and no write happens. */
    char before[MCD_SIZE];
    memcpy(before, Mcd1Data, sizeof(before));
    assert(pcsx_memcard_commit() == ESP_OK);
    state.pos = 0;
    sioFreeze(NULL, 0);
    assert(state.pos == state.size && hook_calls == 2);
    assert(!memcmp(before, Mcd1Data, sizeof(before)));

    /* The game goes on with the rest of the old write: it lands in the card
       RAM, the hook follows it, and the next store puts it in the file. */
    sector_write(5, p1, 60, 128);
    assert(hook_calls == 3 && hook_adr == 5 * 128 && hook_size == 128);
    assert(!memcmp(Mcd1Data + 5 * 128, p1, 128));
    assert(!memcmp(shadow, Mcd1Data, MCD_SIZE));
    assert(pcsx_memcard_commit() == ESP_OK && file_sector(path, 5, p1));

    /* A game writes sector 0 without "MC": stored as a checked generation,
       which would not load as an import. A web change refuses to drop its
       markers, and the card still loads checked. */
    u8 d0[128];
    memcpy(d0, Mcd1Data, 128);
    d0[0] = 'D';
    d0[1] = 'X';
    sector_write(0, d0, 0, 128);
    assert(hook_calls == 4 && hook_adr == 0 && Mcd1Data[0] == 'D');
    assert(pcsx_memcard_commit() == ESP_OK && file_sector(path, 0, d0));
    assert(pcsx_memcard_forget(path) == ESP_ERR_INVALID_RESPONSE);
    static uint8_t loaded[MCD_SIZE], work[MCD_SIZE];
    struct pcsx_mcd_files f = {0};
    enum pcsx_mcd_loaded how;
    assert(pcsx_mcd_file_load(&f, path, loaded, work, &how) == ESP_OK);
    assert(how == PCSX_MCD_CHECKED && !memcmp(loaded, Mcd1Data, MCD_SIZE));
    printf("PASS\n");
    return 0;
}
