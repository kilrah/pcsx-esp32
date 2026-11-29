/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Order of drawing and 480-line field state through gpulib (gpu.c), with a
   renderer that records the field state each command is drawn with. In bob
   mode a command reaches the renderer before a later display start change
   (GP1(05h)) and 480-line change (GP1(08h)): CPU words (GPUwriteData, left in
   gpulib's buffer) and DMA words (GPUwriteDataMem), with an empty and a busy
   queue (with the thread: the worker held in the first command until after
   the change); built without and with the GPU thread (USE_ASYNC_GPU). A packet not
   complete at the change stays and is drawn after it. Discard keeps today's
   order (buffered words after the change). The flip carries the field of the
   last drawing before it. Exits 0 when all hold. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef USE_ASYNC_GPU
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <time.h>

#include "esp_pthread.h"
#include "freertos/task.h"
#include "pcsx_profile.h"

_Thread_local int mock_core;
static esp_pthread_cfg_t config;

esp_pthread_cfg_t esp_pthread_get_default_config(void)
{
    return (esp_pthread_cfg_t){.prio = 7, .stack_size = 4096, .pin_to_core = -1};
}

int esp_pthread_get_cfg(esp_pthread_cfg_t *cfg)
{
    *cfg = config;
    return ESP_OK;
}

int esp_pthread_set_cfg(const esp_pthread_cfg_t *cfg)
{
    config = *cfg;
    return ESP_OK;
}

int64_t esp_timer_get_time(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
}

void pcsx_profile_record(enum pcsx_profile_phase phase, uint32_t us) {}
void pcsx_profile_gpu_wait(const void *caller, bool cond, uint32_t us) {}
uint32_t pcsx_profile_frame_count(void) { return 123; }
bool pcsx_profile_quiet(void) { return false; }
void pcsx_profile_output(enum pcsx_profile_output event, uint32_t value) {}

static _Thread_local char mock_task;
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return &mock_task; }
unsigned ulTaskGetIdleRunTimeCounterForCore(int core) { return 0; }

void vTaskDelay(unsigned ticks)
{
    struct timespec delay = {0, 1000000};
    nanosleep(&delay, NULL);
}

struct launch { void *(*func)(void *); void *arg; };
static void *worker_entry(void *arg)
{
    struct launch launch = *(struct launch *)arg;
    free(arg);
    mock_core = 1;
    return launch.func(launch.arg);
}

static int create_thread(pthread_t *id, const pthread_attr_t *attr,
        void *(*func)(void *), void *arg)
{
    struct launch *launch = malloc(sizeof(*launch));
    *launch = (struct launch){func, arg};
    int ret = pthread_create(id, attr, worker_entry, launch);
    if (ret)
        free(launch);
    return ret;
}

#define pthread_create create_thread
#include "pcsx_threads.c"
#undef pthread_create
#include "gpu_async.c"
#endif

#include "gpu.c"

#include <stdio.h>
#include <stdlib.h>

static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("BAD " __VA_ARGS__); printf("\n"); bad++; } } while (0)

#ifdef USE_ASYNC_GPU
/* busy cases: the worker thread waits in tag 1 until released; worker_in is 1
   while it waits, 2 after it left, worker_timeout set when no release came */
static atomic_int hold_tag1, worker_in, worker_release, worker_timeout;

static void sleep_ms(int ms)
{
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&t, NULL);
}

static void hold_worker(uint32_t tag)
{
    if (tag != 1 || !atomic_load(&hold_tag1) || !mock_core)
        return;
    atomic_store(&worker_in, 1);
    int64_t end = esp_timer_get_time() + 2000000;
    while (!atomic_load(&worker_release) && esp_timer_get_time() < end)
        sleep_ms(1);
    if (!atomic_load(&worker_release))
        atomic_store(&worker_timeout, 1);
    atomic_store(&worker_in, 2);
}

static void *release_later(void *arg)
{
    sleep_ms(200);
    atomic_store(&worker_release, 1);
    return arg;
}
#endif

/* renderer state as the renderer sees it, in drawing order */
static int r_mode = GPU_ILACE_AUTO, r_i480, r_d, r_src_y, r_last;
static uint32_t drawn_tag[64];
static int drawn_phase[64], drawn_i480[64], ndrawn;
static int flip_field = -1;

void SysPrintf(const char *fmt, ...) {}
int renderer_init(void) { return 0; }
void renderer_finish(void) {}
void renderer_flush_queues(void) {}
void renderer_update_caches(int x, int y, int w, int h, int changed) {}
void renderer_sync_ecmds(uint32_t *regs) {}
void renderer_set_interlace(int enable, int odd) {}
void renderer_set_config(const struct rearmed_cbs *cbs) {}

void renderer_notify_screen_change(const struct psx_gpu_screen *screen)
{
    r_src_y = screen->src_y & 1;
}

void renderer_set_field(int mode, int i480, int d, int reset)
{
    r_mode = mode, r_i480 = i480, r_d = d;
    if (reset)
        r_last = 0;
}

int renderer_get_field(void)
{
    return r_last;
}

#ifdef PCSX_PENDING_FLIP
int renderer_ilace_rows(void) { return -1; }
#endif

/* tiles 0x60 (3 words): the color is the tag */
int renderer_do_cmd_list(uint32_t *list, int count, uint32_t *regs,
        int *sum, int *last, int *last_cmd)
{
    int pos = 0;
    while (pos < count) {
        unsigned cmd = list[pos] >> 24;
        *last_cmd = cmd;
        if (cmd == 0x60) {
            if (pos + 3 > count) {
                *last_cmd = -1;     /* incomplete */
                break;
            }
#ifdef USE_ASYNC_GPU
            hold_worker(list[pos] & 0xffffff);
#endif
            int p = (r_src_y ^ r_d ^ 1) & 1;
            if (ndrawn < 64) {
                drawn_tag[ndrawn] = list[pos] & 0xffffff;
                drawn_i480[ndrawn] = r_i480;
                drawn_phase[ndrawn++] = p;
            }
            if (r_mode >= GPU_ILACE_BOB && r_i480)
                r_last = p;
            pos += 3;
        } else if ((cmd & 0xf8) == 0xe0) {
            regs[cmd & 7] = list[pos++];
        } else if (cmd == 0) {
            pos++;
        } else
            break;
    }
    return pos;
}

int vout_init(void) { return 0; }
int vout_finish(void) { return 0; }
void vout_set_config(const struct rearmed_cbs *cbs) {}
void vout_blank(struct psx_gpu *g) {}

#ifdef USE_ASYNC_GPU
static void record_flip(const struct pl_vout_frame *frame)
{
    flip_field = frame->ilace ? frame->field : -1;
}

#ifdef PCSX_PENDING_FLIP
static int record_flip_complete(const struct pl_vout_frame *frame)
{
    record_flip(frame);
    return 0;
}
static const struct pl_vout_async record_flip_ops = { record_flip_complete, NULL, NULL };
#define RECORD_FLIP_CALLBACK (&record_flip_ops)
#else
#define RECORD_FLIP_CALLBACK record_flip
#endif

int vout_update(struct psx_gpu *g, int x, int y)
{
    struct pl_vout_frame frame = {0};
    frame.ilace = gpu_ilace_i480(g);
    frame.ilace_mode = gpu_ilace_mode(g);
    gpu_async_flip(g, RECORD_FLIP_CALLBACK, &frame);
    return 1;
}

int vout_flip_is_async(struct psx_gpu *g)
{
    return 1;
}
#else
int vout_update(struct psx_gpu *g, int x, int y)
{
    flip_field = gpu_ilace_i480(g) ? renderer_get_field() : -1;
    return 1;
}

int vout_flip_is_async(struct psx_gpu *g)
{
    return 0;
}
#endif

static uint16_t vram[1024 * 512];
static unsigned frame_count, hcnt;

static void test_start(int mode)
{
    struct rearmed_cbs cbs;

    memset(&cbs, 0, sizeof(cbs));
    cbs.gpu_frame_count = &frame_count;
    cbs.gpu_hcnt = &hcnt;
    cbs.ilace_mode = mode;
    gpu.vram = vram;
    GPUinit();
    GPUrearmedCallbacks(&cbs);
#ifdef USE_ASYNC_GPU
    config = esp_pthread_get_default_config();
    gpu_async_enable(&gpu, 1);
#endif
    GPUwriteStatus(0x03000000);     /* display on */
    GPUwriteStatus(0x08000024);     /* 480 lines, interlace */
    GPUvBlank(0, 0);                /* field 0: d = 0 */
    ndrawn = 0;
}

static void test_finish(void)
{
#ifdef USE_ASYNC_GPU
    gpu_async_sync(&gpu);
#endif
}

static void test_stop(void)
{
#ifdef USE_ASYNC_GPU
    gpu_async_stop(&gpu);
#endif
    GPUshutdown();
}

static void tile_words(uint32_t tag, uint32_t *w)
{
    w[0] = 0x60000000 | tag;
    w[1] = 10 << 16 | 10;
    w[2] = 4 << 16 | 4;
}

/* how: 0 CPU words, 1 DMA words; busy: queue a command first (thread build) */
static void order_case(int mode, int how, int busy, uint32_t gp1, const char *name)
{
    uint32_t w[3];

    test_start(mode);
#ifdef USE_ASYNC_GPU
    pthread_t releaser;
    int held = 0;
    atomic_store(&hold_tag1, busy);
    atomic_store(&worker_in, 0);
    atomic_store(&worker_release, 0);
    atomic_store(&worker_timeout, 0);
#endif
    if (busy) {
        tile_words(1, w);
        GPUwriteDataMem(w, 3);
#ifdef USE_ASYNC_GPU
        for (int i = 0; i < 2000 && !atomic_load(&worker_in); i++)
            sleep_ms(1);
        CHECK(atomic_load(&worker_in), "%s: the worker did not take tag 1", name);
        pthread_create(&releaser, NULL, release_later, NULL);
        held = 1;
#endif
    }
    tile_words(2, w);
    if (how == 0)
        for (int i = 0; i < 3; i++)
            GPUwriteData(w[i]);
    else
        GPUwriteDataMem(w, 3);
#ifdef USE_ASYNC_GPU
    if (held)
        CHECK(atomic_load(&worker_in) == 1 && !atomic_load(&worker_release),
              "%s: the worker was not busy at the change", name);
#endif
    GPUwriteStatus(gp1);
    tile_words(3, w);
    GPUwriteDataMem(w, 3);
    (void)GPUreadStatus();
    test_finish();
#ifdef USE_ASYNC_GPU
    if (held) {
        pthread_join(releaser, NULL);
        CHECK(atomic_load(&worker_in) == 2 && !atomic_load(&worker_timeout),
              "%s: the worker left without the release", name);
    }
    atomic_store(&hold_tag1, 0);
#endif
    int i2 = -1, i3 = -1;
    for (int i = 0; i < ndrawn; i++) {
        if (drawn_tag[i] == 2) i2 = i;
        if (drawn_tag[i] == 3) i3 = i;
    }
    CHECK(i2 >= 0 && i3 > i2, "%s: drawing order (tag 2 at %d, tag 3 at %d)", name, i2, i3);
    if (gp1 >> 24 == 0x05 && mode >= GPU_ILACE_BOB) {
        /* d = 0: phase 1 before src_y 1, phase 0 after */
        CHECK(i2 >= 0 && drawn_phase[i2] == 1, "%s: tag 2 phase %d, want 1", name, i2 >= 0 ? drawn_phase[i2] : -1);
        CHECK(i3 >= 0 && drawn_phase[i3] == 0, "%s: tag 3 phase %d, want 0", name, i3 >= 0 ? drawn_phase[i3] : -1);
    }
    if (gp1 >> 24 == 0x05 && mode == GPU_ILACE_DISCARD && how == 0)
        /* today's order: buffered words drawn after the change */
        CHECK(i2 >= 0 && drawn_phase[i2] == 0, "%s: tag 2 phase %d, want 0 (buffered)", name, i2 >= 0 ? drawn_phase[i2] : -1);
    if (gp1 >> 24 == 0x08 && mode >= GPU_ILACE_BOB)
        /* the command before GP1(08h) drew in 480i, the one after in 240 lines */
        CHECK(i2 >= 0 && i3 >= 0 && drawn_i480[i2] == 1 && drawn_i480[i3] == 0, "%s: 480i of tags 2 and 3", name);
    test_stop();
}

/* a packet not complete at GP1(05h) stays in the buffer: drawn with the new field */
static void partial_case(const char *name)
{
    uint32_t w[3];

    test_start(GPU_ILACE_BOB);
    tile_words(7, w);
    GPUwriteData(w[0]);
    GPUwriteData(w[1]);
    GPUwriteStatus(0x05000000 | 1 << 10);
    GPUwriteData(w[2]);
    (void)GPUreadStatus();
    test_finish();
    CHECK(ndrawn == 1 && drawn_tag[0] == 7 && drawn_phase[0] == 0,
          "%s: tag %u phase %d (want 7, 0)", name, ndrawn ? drawn_tag[0] : 0, ndrawn ? drawn_phase[0] : -1);
    test_stop();
}

/* flip after a frame: the field of the last drawing before the present */
static void flip_case(int mode, const char *name)
{
    uint32_t w[3];

    test_start(mode);
    tile_words(5, w);
    GPUwriteDataMem(w, 3);          /* d 0, src_y 0: phase 1 */
    GPUwriteStatus(0x05000000);     /* the game's display start each frame */
    GPUvBlank(1, 0);                /* present, then d = 1 */
    test_finish();
    CHECK(flip_field == 1, "%s: first flip field %d, want 1", name, flip_field);
    tile_words(6, w);
    GPUwriteDataMem(w, 3);          /* d 1: phase 0 */
    GPUvBlank(0, 1);
    GPUwriteStatus(0x05000000);
    GPUvBlank(1, 0);
    test_finish();
    CHECK(flip_field == 0, "%s: second flip field %d, want 0", name, flip_field);
    GPUvBlank(0, 0);
    GPUwriteStatus(0x05000000);
    GPUvBlank(1, 0);                /* no drawing: the field stays */
    test_finish();
    CHECK(flip_field == 0, "%s: flip without drawing field %d, want 0", name, flip_field);
    test_stop();
}

int main(void)
{
    for (int how = 0; how < 2; how++)
        for (int busy = 0; busy < 2; busy++) {
            char name[64];
            snprintf(name, sizeof(name), "bob gp1(05) %s %s", how ? "dma" : "cpu", busy ? "busy" : "idle");
            order_case(GPU_ILACE_BOB, how, busy, 0x05000000 | 1 << 10, name);
            snprintf(name, sizeof(name), "bob gp1(08) %s %s", how ? "dma" : "cpu", busy ? "busy" : "idle");
            order_case(GPU_ILACE_BOB, how, busy, 0x08000000, name);
        }
    order_case(GPU_ILACE_DISCARD, 0, 0, 0x05000000 | 1 << 10, "discard gp1(05) cpu idle");
    partial_case("bob gp1(05) partial packet");
    flip_case(GPU_ILACE_BOB, "bob flip");
    printf(bad ? "ILACE ORDER FAIL %d\n" : "ILACE ORDER OK\n", bad);
    return bad != 0;
}
