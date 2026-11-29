/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_pthread.h"
#include "freertos/task.h"
#include "pcsx_profile.h"

_Thread_local int mock_core;
static esp_pthread_cfg_t config;
static int have_config, fail_create;
static unsigned wait_samples;
static atomic_int lock_held, unlock_requested;
static int watch_contention;
static bool fake_clock;
static _Thread_local int64_t fake_us;

esp_pthread_cfg_t esp_pthread_get_default_config(void)
{
    return (esp_pthread_cfg_t){.prio = 1, .stack_size = 4096, .pin_to_core = -1};
}

int esp_pthread_get_cfg(esp_pthread_cfg_t *cfg)
{
    *cfg = config;
    return have_config ? ESP_OK : ESP_ERR_NO_MEM;
}

int esp_pthread_set_cfg(const esp_pthread_cfg_t *cfg)
{
    config = *cfg;
    have_config = 1;
    return ESP_OK;
}

int64_t esp_timer_get_time(void)
{
    if (fake_clock)
        return fake_us;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
}

void pcsx_profile_record(enum pcsx_profile_phase phase, uint32_t us)
{
    assert(mock_core == 0 && phase == PCSX_PROFILE_GPU_WAIT);
    wait_samples++;
}

static unsigned site_samples;
void pcsx_profile_gpu_wait(const void *caller, bool cond, uint32_t us)
{
    assert(mock_core == 0 && caller);
    site_samples++;
}

uint32_t pcsx_profile_frame_count(void) { return 123; }
void pcsx_profile_interrupted(void) {}
bool pcsx_profile_quiet(void) { return false; }

static _Thread_local char mock_task;
static atomic_int yields, yields_locked, yield_samples;
static pthread_mutex_t *yield_lock;

static atomic_uint mock_idle1;

TaskHandle_t xTaskGetCurrentTaskHandle(void) { return &mock_task; }

unsigned ulTaskGetIdleRunTimeCounterForCore(int core)
{
    assert(core == 1);
    return atomic_load(&mock_idle1);
}

void vTaskDelay(unsigned ticks)
{
    assert(mock_core == 1 && ticks == 1);
    if (yield_lock && pthread_mutex_trylock(yield_lock) == EBUSY)
        atomic_fetch_add(&yields_locked, 1);
    else if (yield_lock)
        pthread_mutex_unlock(yield_lock);
    atomic_fetch_add(&yields, 1);
    if (fake_clock)
    {
        fake_us += 1000;
        atomic_fetch_add(&mock_idle1, 1);
        return;
    }
    struct timespec delay = {0, 1000000};
    nanosleep(&delay, NULL);
}

void pcsx_profile_output(enum pcsx_profile_output event, uint32_t value)
{
    if (event == PCSX_PROFILE_OUT_GPU_YIELD)
    {
        if (fake_clock)
            assert(value == 1000);
        atomic_fetch_add(&yield_samples, 1);
    }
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
    assert(config.pin_to_core == 1 && config.prio == 4);
    assert(config.stack_size == 6 * 1024);
    assert(config.stack_alloc_caps == (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (fail_create)
        return EAGAIN;
    struct launch *launch = malloc(sizeof(*launch));
    *launch = (struct launch){func, arg};
    int ret = pthread_create(id, attr, worker_entry, launch);
    if (ret)
        free(launch);
    return ret;
}

static int try_lock(pthread_mutex_t *mutex)
{
    int ret = pthread_mutex_trylock(mutex);
    if (ret == EBUSY && watch_contention)
        atomic_store(&unlock_requested, 1);
    return ret;
}

#define pthread_create create_thread
#define pthread_mutex_trylock try_lock
#include "pcsx_threads.c"
#undef pthread_mutex_trylock
#undef pthread_create

/* TSan does not take volatile accesses as synchronization. */
#if defined(__SANITIZE_THREAD__)
#define TSAN_BUILD 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define TSAN_BUILD 1
#endif
#endif
#ifdef TSAN_BUILD
#define RDPOS(pos_) __atomic_load_n(&(pos_), __ATOMIC_ACQUIRE)
#define WRPOS(pos_, d_) __atomic_store_n(&(pos_), (d_), __ATOMIC_RELEASE)
#endif

/* Real queue and adapter, with a small ordered-command renderer. */
#include "gpu_async.c"
#include "pcsx_control.c"

struct psx_gpu gpu;
/* gpulib lengths of fills, polygons, lines and rectangles */
const unsigned char cmd_lengths[256] = {
    [0x02] = 2,
    [0x20 ... 0x23] = 3, [0x24 ... 0x27] = 6, [0x28 ... 0x2b] = 4, [0x2c ... 0x2f] = 8,
    [0x30 ... 0x33] = 5, [0x34 ... 0x37] = 8, [0x38 ... 0x3b] = 7, [0x3c ... 0x3f] = 11,
    [0x40 ... 0x47] = 2, [0x48 ... 0x4f] = 3, [0x50 ... 0x57] = 3, [0x58 ... 0x5f] = 4,
    [0x60 ... 0x63] = 2, [0x64 ... 0x67] = 3, [0x68 ... 0x6b] = 1,
    [0x70 ... 0x73] = 1, [0x74 ... 0x77] = 2, [0x78 ... 0x7b] = 1, [0x7c ... 0x7f] = 2,
    [0x80 ... 0x9f] = 3,
};
static uint16_t vram[1024 * 512];
static unsigned rendered, expected, screen_count, interlace_count, flips;
/* words of polygons, lines and rectangles in drawing order (test_dma_chain) */
static uint32_t drawn[16384];
static unsigned drawn_len;
static uint32_t renderer_regs[8];

void SysPrintf(const char *fmt, ...) {}
void renderer_flush_queues(void) {}
void renderer_update_caches(int x, int y, int w, int h, int changed) {}
void renderer_sync_ecmds(uint32_t *regs) { memcpy(renderer_regs, regs, sizeof(renderer_regs)); }

int renderer_do_cmd_list(uint32_t *list, int count, uint32_t *regs,
        int *sum, int *last, int *last_cmd)
{
    int pos = 0;
    while (pos < count)
    {
        unsigned cmd = list[pos] >> 24;
        *last_cmd = cmd;
        if (cmd == 0)
            pos++;
        else if (cmd == 2)
        {
            unsigned n = rendered + 1;
            assert(pos + 3 <= count);
            assert((list[pos] & 0xffffff) == n);
            vram[0] = n;
            /* read without the lock by test_wakeups() */
            __atomic_store_n(&rendered, n, __ATOMIC_RELEASE);
            pos += 3;
        }
        else if ((cmd & 0xf8) == 0xe0)
        {
            renderer_regs[cmd & 7] = regs[cmd & 7] = list[pos++];
        }
        else if (cmd >= 0x20 && cmd < 0x80)
        {
            int n = 1 + cmd_lengths[cmd];
            assert(pos + n <= count && drawn_len + n <= 16384);
            memcpy(drawn + drawn_len, list + pos, n * 4);
            drawn_len += n;
            pos += n;
        }
        else
            break;
    }
    return pos;
}

void renderer_notify_screen_change(const struct psx_gpu_screen *screen)
{
    assert(screen->hres == 368 && screen->src_x == 32);
    assert(rendered == expected);
    screen_count++;
}

void renderer_set_interlace(int enable, int odd)
{
    assert(enable == 1 && odd == 1 && rendered == expected);
    interlace_count++;
}

void renderer_set_field(int mode, int i480, int d, int reset) {}
int renderer_get_field(void) { return 0; }

#ifdef PCSX_PENDING_FLIP
int renderer_ilace_rows(void) { return -1; }
#endif

int vout_update(struct psx_gpu *g, int x, int y)
{
    assert(mock_core == 0 && rendered == expected);
    flips++;
    return 0;
}

int do_vram_copy_pre(struct psx_gpu *g, const uint32_t *p, int *cycles) { abort(); }
int do_vram_copy(uint16_t *v, const uint32_t *regs, const uint32_t *p) { abort(); }
void cpy_mask(uint16_t *dst, const uint16_t *src, int len, uint32_t r6) { abort(); }

static void setup(void)
{
    config = esp_pthread_get_default_config();
    config.prio = 7;
    have_config = 1;
    gpu.vram = vram;
    gpu.screen.hres = 320;
    gpu.screen.vres = 240;
    for (int i = 1; i <= 6; i++)
        gpu.ex_regs[i] = (0xe0u + i) << 24;
    gpu.ex_regs[4] |= 1023 | (511 << 10);
    gpu_async_enable(&gpu, 1);
    assert(gpu.async && config.prio == 7);
    gpu_async_sync(&gpu);
}

static int enqueue(void)
{
    uint32_t cmd[] = {0x02000000 | (expected + 1), 0, 0x00010010};
    int ret = do_add(gpu.async, cmd, 3);
    if (ret)
        expected++;
    return ret;
}

static void check_idle(void)
{
    gpu_async_sync(&gpu);
    assert(gpu.async->idle && gpu.async->pos_used == gpu.async->pos_added);
    assert(rendered == expected && vram[0] == (uint16_t)expected);
}

static void test_queue(void)
{
    setup();
    for (int round = 0; round < 3; round++)
    {
        /* Fill without waking the worker, then force progress and reuse. */
        unsigned start = expected;
        while (enqueue()) {}
        assert(expected - start > AGPU_BUF_LEN / 4);
        uint32_t cmd[] = {0x02000000 | ++expected, 0, 0x00010010};
        do_add_with_wait(gpu.async, cmd, 3);
        check_idle();
    }
    gpu_async_stop(&gpu);
    assert(!gpu.async);
}

static void test_screen(void)
{
    setup();
    assert(enqueue());
    gpu.screen.hres = 368;
    gpu.screen.src_x = 32;
    gpu_async_notify_screen_change(&gpu);
    gpu_async_set_interlace(&gpu, 1, 1);
    assert(gpu_async_sync_scanout(&gpu) == 0);
    check_idle();
    assert(screen_count == 1 && interlace_count == 1);

    assert(enqueue());
    gpu.dma.x = 8; gpu.dma.y = 1; gpu.dma.w = 2; gpu.dma.h = 1;
    uint32_t pixels = 0x56781234;
    assert(gpu_async_try_dma(&gpu, &pixels, 1) == 1);
    check_idle();
    assert(vram[1032] == 0x1234 && vram[1033] == 0x5678);

    assert(enqueue());
    gpu.frameskip.set = 1;
    assert(gpu_async_sync_scanout(&gpu) == 1);
    gpu_async_sync(&gpu);
    assert(flips == 1);
    gpu_async_stop(&gpu);
}

static unsigned flip_seen[4], flip_count;

static void record_flip(const struct pl_vout_frame *frame)
{
    /* Runs on the GPU thread after the drawing queued before it. */
    assert(mock_core == 1 && flip_count < 4);
    assert(frame->frame == flip_count + 10 && frame->vram_offset == 0x1234);
    flip_seen[flip_count++] = rendered;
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

static void test_flip(void)
{
    setup();
    for (unsigned i = 0; i < 4; i++)
    {
        assert(enqueue());
        assert(enqueue());
        struct pl_vout_frame frame = {vram, 0x1234, 0, 0, 0, 320, 240, 0, 320, 240, 320, 0, i + 10, 0, 0, 0};
        gpu_async_flip(&gpu, RECORD_FLIP_CALLBACK, &frame);
    }
    check_idle();
    for (unsigned i = 0; i < 4; i++)
        assert(flip_seen[i] == 2 * (i + 1));

    /* A request that does not fit before the end of the queue wraps. */
    while (enqueue()) {}
    flip_count = 0;
    unsigned before = expected;
    struct pl_vout_frame frame = {vram, 0x1234, 0, 0, 0, 320, 240, 0, 320, 240, 320, 0, 10, 0, 0, 0};
    gpu_async_flip(&gpu, RECORD_FLIP_CALLBACK, &frame);
    check_idle();
    assert(flip_count == 1 && flip_seen[0] == before);
    gpu_async_stop(&gpu);
}

static atomic_int flip_hold, flip_entered, third_done;

static void hold_flip(const struct pl_vout_frame *frame)
{
    atomic_fetch_add(&flip_entered, 1);
    while (atomic_load(&flip_hold)) {}
}

#ifdef PCSX_PENDING_FLIP
static int hold_flip_complete(const struct pl_vout_frame *frame)
{
    hold_flip(frame);
    return 0;
}
static const struct pl_vout_async hold_flip_ops = { hold_flip_complete, NULL, NULL };
#define HOLD_FLIP_CALLBACK (&hold_flip_ops)
#else
#define HOLD_FLIP_CALLBACK hold_flip
#endif

static void *third_flip(void *arg)
{
    struct pl_vout_frame frame = {0};
    gpu_async_flip(&gpu, HOLD_FLIP_CALLBACK, &frame);
    atomic_store(&third_done, 1);
    return NULL;
}

/* A third flip waits while two are not converted. */
static void test_flip_limit(void)
{
    struct pl_vout_frame frame = {0};
    struct timespec pause = {0, 50 * 1000 * 1000};
    pthread_t thread;

    setup();
    atomic_store(&flip_hold, 1);
    gpu_async_flip(&gpu, HOLD_FLIP_CALLBACK, &frame);
    gpu_async_flip(&gpu, HOLD_FLIP_CALLBACK, &frame);
    while (!atomic_load(&flip_entered)) {}
    assert(!pthread_create(&thread, NULL, third_flip, NULL));
    nanosleep(&pause, NULL);
    assert(!atomic_load(&third_done));
    atomic_store(&flip_hold, 0);
    pthread_join(thread, NULL);
    check_idle();
    assert(atomic_load(&flip_entered) == 3);
    gpu_async_stop(&gpu);
}

static void test_idle(void)
{
    setup();
    assert(enqueue());
    check_idle();
    uint32_t cmd = 0xe1000123;
    int sum = 0, last = 0, last_cmd = 0, dirty = 0;
    unsigned pos = gpu.async->pos_added;
    assert(gpu_async_do_cmd_list(&gpu, &cmd, 1, &sum, &last, &last_cmd, &dirty) == 1);
    assert(renderer_regs[1] == cmd && gpu.async->pos_added == pos);
    assert(enqueue());
    check_idle();
    gpu_async_stop(&gpu);
}

/* Queue commands around worker sleep without a sync that could mask a lost wakeup. */
static void test_wakeups(unsigned rounds)
{
    unsigned seed = 1;

    setup();
    for (unsigned i = 0; i < rounds; i++)
    {
        seed = seed * 1103515245 + 12345;
        for (unsigned n = 1 + (seed >> 30) % 3; n; n--)
        {
            uint32_t cmd[] = {0x02000000 | (expected + 1), 0, 0x00010010};
            int sum = 0, last = 0, last_cmd = 0, dirty = 0;

            assert(gpu_async_do_cmd_list(&gpu, cmd, 3, &sum, &last, &last_cmd, &dirty) == 3);
            expected++;
        }
        if (seed & 0x30000)
        {
            int64_t until = esp_timer_get_time() + 1000000;
            while (__atomic_load_n(&rendered, __ATOMIC_ACQUIRE) != expected)
                if (esp_timer_get_time() > until)
                {
                    printf("FAIL lost wakeup in round %u: %u of %u rendered\n",
                           i, __atomic_load_n(&rendered, __ATOMIC_ACQUIRE), expected);
                    abort();
                }
        }
        for (unsigned spin = (seed >> 8) & 2047; spin; spin--)
            __asm__ volatile("" ::: "memory");
    }
    check_idle();
    gpu_async_stop(&gpu);
}

static uint32_t ram[0x200000 / 4];

/* Drawing and state commands that start with a polygon; returns the length */
static int make_cmds(uint32_t *l, unsigned *seed)
{
    static const uint8_t cmds[] = {0x20, 0x24, 0x28, 0x2c, 0x30, 0x34, 0x38, 0x3c,
        0x40, 0x50, 0x60, 0x64, 0x68, 0x70, 0x74, 0x78, 0x7c, 0xe1, 0xe2, 0xe5, 0xe6};
    int len = 0, count;

    *seed = *seed * 1103515245 + 12345;
    count = 1 + (*seed >> 16) % 4;
    for (int i = 0; i < count; i++)
    {
        unsigned cmd;
        *seed = *seed * 1103515245 + 12345;
        cmd = i ? cmds[(*seed >> 16) % sizeof(cmds)] : cmds[(*seed >> 16) % 8];
        cmd |= (*seed >> 8) & ((cmd & 0xe0) == 0xe0 ? 0 : 3);
        for (int w = 0; w <= cmd_lengths[cmd]; w++)
        {
            *seed = *seed * 1103515245 + 12345;
            l[len + w] = *seed;
        }
        l[len] = cmd << 24 | (l[len] & 0xffffff);
        len += 1 + cmd_lengths[cmd];
    }
    return len;
}

/* An ordering table: nodes at descending addresses, every third empty;
   node 'stop' holds a fill, node 'back' links to node 1 */
static uint32_t make_chain(int nodes, int stop, int back, unsigned *seed)
{
    uint32_t addr[512];
    for (int i = 0; i < nodes; i++)
        addr[i] = 0x100000 - i * 0x100;
    for (int i = 0; i < nodes; i++)
    {
        uint32_t *node = ram + addr[i] / 4;
        uint32_t next = i + 1 < nodes ? addr[i + 1] : 0xffffff;
        int len = 0;
        if (i == back)
            next = addr[1];
        if (i == stop)
        {
            node[1] = 0x02000001; node[2] = 0; node[3] = 0x00010010;
            len = 3;
        }
        else if (i % 3)
            len = make_cmds(node + 1, seed);
        node[0] = len << 24 | next;
    }
    return addr[0];
}

/* Up to 'nodes' nodes as GPUdmaChain() takes them with gpu_async_do_cmd_list() */
static int chain_ref(uint32_t *addr_p, int *count_p, uint32_t *ld_addr_p, int *ld_count_p,
        int *sum, int *last, int nodes)
{
    uint32_t addr = *addr_p, ld_addr = *ld_addr_p;
    int count = *count_p, ld_count = *ld_count_p, ret = 0;
    for (; (addr & 0x800000) == 0 && nodes-- > 0; count++)
    {
        uint32_t *list = ram + (addr & 0x1fffff) / 4;
        int len = list[0] >> 24, cmd = 0, dirty = 0;
        if (len && (list[1] >> 24) == 0x02)
            break;
        addr = list[0] & 0xffffff;
        *sum += 10;
        if (len)
        {
            *sum += 5 + len;
            assert(gpu_async_do_cmd_list(&gpu, list + 1, len, sum, last, &cmd, &dirty) == len);
        }
        if (addr == ld_addr)
        {
            ret = 1;
            break;
        }
        if (count == ld_count)
        {
            ld_addr = addr;
            ld_count *= 2;
        }
    }
    *addr_p = addr; *count_p = count; *ld_addr_p = ld_addr; *ld_count_p = ld_count;
    return ret;
}

/* gpu_async_dma_chain() walks, queues, times and updates registers as
   GPUdmaChain() with gpu_async_do_cmd_list(), and stops before other nodes. */
static void test_dma_chain(void)
{
    static uint32_t words_ref[16384];
    uint32_t regs0[8], regs_ref[8];
    unsigned seed = 11, wraps = 0;

    setup();
    for (int round = 0; round < 300; round++)
    {
        int nodes = 2 + round % 200, stop = -1, back = -1;
        if (round % 5 == 1)
            stop = round % nodes;
        if (round % 7 == 2)
            back = nodes - 1;
        uint32_t start = make_chain(nodes, stop, back, &seed);
        uint32_t a_ref = start, ld_ref = start, a = start, ld = start;
        int c_ref = 0, ldc_ref = 32, c = 0, ldc = 32;
        int sum_ref = 3, last_ref = 5, sum = 3, last = 5, ret_ref, ret, wrapped = 0;
        unsigned len_ref;

        memcpy(regs0, gpu.ex_regs, sizeof(regs0));
        gpu_async_sync(&gpu);
        drawn_len = 0;
        ret_ref = chain_ref(&a_ref, &c_ref, &ld_ref, &ldc_ref, &sum_ref, &last_ref, 1 << 30);
        gpu_async_sync(&gpu);
        len_ref = drawn_len;
        memcpy(words_ref, drawn, len_ref * 4);
        memcpy(regs_ref, gpu.ex_regs, sizeof(regs_ref));

        memcpy(gpu.ex_regs, regs0, sizeof(regs0));
        drawn_len = 0;
        gpu.state.fb_dirty = 0;
        gpu.state.fb_dirty_display_area = 0;
        gpu.state.draw_display_intersect = round & 1;
        for (;;)
        {
            ret = gpu_async_dma_chain(&gpu, ram, &a, &c, &ld, &ldc, &sum, &last);
            uint32_t *list = ram + (a & 0x1fffff) / 4;
            if (ret || (a & 0x800000) || (list[0] >> 24 && (list[1] >> 24) == 0x02))
                break;
            /* otherwise it stops only before a node that would wrap the queue */
            assert((gpu.async->pos_added & AGPU_BUF_MASK) + (list[0] >> 24) > AGPU_BUF_LEN);
            wraps++;
            wrapped = 1;
            ret = chain_ref(&a, &c, &ld, &ldc, &sum, &last, 1);
            if (ret)
                break;
        }
        gpu_async_sync(&gpu);
        assert(ret == ret_ref && a == a_ref && c == c_ref && ld == ld_ref && ldc == ldc_ref);
        assert(sum == sum_ref && last == last_ref);
        assert(drawn_len == len_ref && !memcmp(drawn, words_ref, len_ref * 4));
        assert(!memcmp(gpu.ex_regs, regs_ref, sizeof(regs_ref)));
        /* do_cmd_buffer(), not gpu_async_do_cmd_list(), marks the frame */
        assert(wrapped || gpu.state.fb_dirty == (len_ref != 0));
        assert(wrapped || gpu.state.fb_dirty_display_area == (len_ref && (round & 1)));
    }
    assert(wraps > 0);

    /* Nothing changes while a delayed flip is pending. */
    {
        uint32_t start = make_chain(10, -1, -1, &seed), a = start, ld = start;
        int c = 0, ldc = 32, sum = 1, last = 2;
        uint32_t pos = gpu.async->pos_added;
        gpu.async->delayed_flip.src_x = 0;
        assert(gpu_async_dma_chain(&gpu, ram, &a, &c, &ld, &ldc, &sum, &last) == 0);
        assert(a == start && c == 0 && sum == 1 && last == 2 && gpu.async->pos_added == pos);
        gpu.async->delayed_flip.src_x = -1;
    }
    check_idle();
    gpu_async_stop(&gpu);
}

static void test_failure(void)
{
    config = esp_pthread_get_default_config();
    config.prio = 7;
    have_config = 1;
    fail_create = 1;
    gpu_async_enable(&gpu, 1);
    assert(!gpu.async && config.prio == 7);
    have_config = 0;
    gpu_async_enable(&gpu, 1);
    assert(!gpu.async && config.prio == 1 && config.pin_to_core == -1);
    fail_create = 0;
    setup();
    gpu_async_stop(&gpu);
}

static EventBits_t control_bits;
static unsigned state_wait_requests, state_calls, state_slot;
static bool state_load;
/* Requests made while stopped are busy (a reset waits for its frame). */
static bool busy_while_stopped;
EventGroupHandle_t xEventGroupCreate(void) { return &control_bits; }
EventBits_t xEventGroupGetBits(EventGroupHandle_t g) { return *g; }
EventBits_t xEventGroupSetBits(EventGroupHandle_t g, EventBits_t bits)
{
    if (bits & STOPPED)
    {
        assert(gpu.async->idle && gpu.async->pos_used == gpu.async->pos_added);
        assert(rendered == expected);
    }
    return *g |= bits;
}
EventBits_t xEventGroupClearBits(EventGroupHandle_t g, EventBits_t bits) { return *g &= ~bits; }
EventBits_t xEventGroupWaitBits(EventGroupHandle_t g, EventBits_t bits,
        int clear, int all, unsigned ticks)
{
    assert(*g & STOPPED);
    if (busy_while_stopped)
    {
        assert(!pcsx_control_request_state(true, 0, false) && !pcsx_control_request_reset());
        busy_while_stopped = false;
        pcsx_control_set_running(true);
    }
    else if (state_wait_requests)
    {
        assert(pcsx_control_request_state(true, --state_wait_requests, false));
        assert(*g & STOPPED);
    }
    else
        pcsx_control_set_running(true);
    return *g;
}

static void drain(void) { gpu_async_sync(&gpu); }
static esp_err_t state_action(bool load, unsigned slot)
{
    drain();
    assert(gpu.async->idle && rendered == expected);
    assert(!pcsx_control_request_state(false, 0, false));
    state_calls++;
    state_load = load;
    state_slot = slot;
    /* Slot 9 fails. */
    return slot == 9 ? -1 : 0;
}
static unsigned reset_calls;
static void reset_action(void)
{
    assert(!pcsx_control_request_reset() && !pcsx_control_request_state(true, 0, false));
    reset_calls++;
}
static void test_stop(void)
{
    setup();
    assert(pcsx_control_init() == ESP_OK);
    assert(pcsx_control_running());
    assert(!pcsx_control_wait(drain, NULL, NULL));
    /* Each accepted request has its own ticket and result. */
    assert(!pcsx_control_request_state(false, 11, false));
    uint32_t save = pcsx_control_request_state(false, 9, false);
    assert(save && !pcsx_control_request_state(true, 1, false));
    esp_err_t result = 0;
    assert(!pcsx_control_result(save, &result) && !pcsx_control_result(0, &result));
    assert(pcsx_control_wait(drain, state_action, NULL));
    assert(state_calls == 1 && !state_load && state_slot == 9);
    assert(pcsx_control_result(save, &result) && result == -1);
    assert(!pcsx_control_wait(drain, state_action, NULL));
    /* Reset shares the pending request with state requests. */
    uint32_t reset = pcsx_control_request_reset();
    assert(reset && reset != save);
    assert(!pcsx_control_request_state(false, 0, false) && !pcsx_control_request_reset());
    assert(pcsx_control_wait(drain, state_action, reset_action));
    assert(reset_calls == 1 && state_calls == 1);
    /* Busy until the frame that resets has run; then it is finished. */
    assert(!pcsx_control_request_state(true, 0, false) && !pcsx_control_request_reset());
    assert(!pcsx_control_result(reset, &result));
    assert(!pcsx_control_wait(drain, state_action, reset_action));
    assert(pcsx_control_result(reset, &result) && result == 0);
    /* The save's result stays while later requests finish, up to four. */
    assert(pcsx_control_result(save, &result) && result == -1);
    for (int i = 0; i < 3; i++)
    {
        assert(pcsx_control_request_state(false, i, false));
        assert(pcsx_control_wait(drain, state_action, NULL));
    }
    assert(!pcsx_control_result(save, &result) && pcsx_control_result(reset, &result));
    /* A kept result stays while any number of other requests finish. */
    uint32_t kept = pcsx_control_request_state(true, 4, true);
    assert(kept && pcsx_control_wait(drain, state_action, NULL));
    for (int i = 0; i < 6; i++)
    {
        assert(pcsx_control_request_state(false, i, false));
        assert(pcsx_control_wait(drain, state_action, NULL));
    }
    assert(pcsx_control_result(kept, &result) && result == 0);
    /* While stopped, a reset waits for resume and its frame: a load after it
       would be undone by the core's pending reset. */
    assert(pcsx_control_request_reset());
    pcsx_control_set_running(false);
    assert(!pcsx_control_running());
    busy_while_stopped = true;
    assert(pcsx_control_wait(drain, state_action, reset_action));
    assert(reset_calls == 2 && !busy_while_stopped);
    assert(!pcsx_control_wait(drain, state_action, reset_action));
    assert(pcsx_control_request_state(true, 0, false));
    assert(pcsx_control_wait(drain, state_action, reset_action));
    assert(state_calls == 12 && state_load && state_slot == 0);
    for (int i = 0; i < 20; i++)
        assert(enqueue());
    pcsx_control_set_running(false);
    state_wait_requests = 2;
    assert(pcsx_control_wait(drain, state_action, NULL));
    assert(state_calls == 14 && state_load && state_slot == 0);
    assert(!(control_bits & STOPPED));
    assert(enqueue());
    check_idle();
    gpu_async_stop(&gpu);
}

static struct slock *test_lock;
static struct scond *test_cond;
static void hold_mutex(void *unused)
{
    slock_lock(test_lock);
    atomic_store(&lock_held, 1);
    while (!atomic_load(&unlock_requested)) {}
    slock_unlock(test_lock);
}

static void signal_condition(void *unused)
{
    slock_lock(test_lock);
    scond_signal(test_cond);
    slock_unlock(test_lock);
}

static void test_wait(void)
{
    test_lock = slock_new();
    test_cond = scond_new();
    slock_lock(test_lock);
    slock_unlock(test_lock);
    assert(wait_samples == 0 && site_samples == 0);
    sthread_t *thread = pcsxr_sthread_create(hold_mutex, PCSXRT_GPU);
    assert(thread);
    while (!atomic_load(&lock_held)) {}
    watch_contention = 1;
    slock_lock(test_lock);
    slock_unlock(test_lock);
    sthread_join(thread);
    assert(wait_samples == 1 && site_samples == 1);
    watch_contention = 0;
    slock_lock(test_lock);
    thread = pcsxr_sthread_create(signal_condition, PCSXRT_GPU);
    assert(thread);
    scond_wait(test_cond, test_lock);
    slock_unlock(test_lock);
    sthread_join(thread);
    assert(wait_samples == 2 && site_samples == 2);
    scond_free(test_cond);
    slock_free(test_lock);
}

static void unlock_at(int64_t time, int expected_yields)
{
    fake_us = time;
    slock_lock(test_lock);
    slock_unlock(test_lock);
    assert(atomic_load(&yields) == expected_yields);
    assert(atomic_load(&yield_samples) == expected_yields);
    assert(atomic_load(&yields_locked) == 0);
}

static void run_yield_checks(void *arg)
{
    unlock_at(0, 0);
    unlock_at(999999, 0);
    unlock_at(1000000, 1);
    /* The next interval starts after the one-tick delay. */
    unlock_at(2000999, 1);
    unlock_at(2001000, 2);
    atomic_fetch_add(&mock_idle1, 1);
    unlock_at(3002000, 2);
    unlock_at(4002000, 3);
    /* A wrapped idle counter still shows that the idle task ran. */
    atomic_store(&mock_idle1, UINT32_MAX);
    unlock_at(5003000, 3);
    atomic_store(&mock_idle1, 0);
    unlock_at(6003000, 3);
}

/* The GPU thread yields every second after an unlock unless the idle task
   ran; other tasks do not yield. */
static void test_yield(void)
{
    test_lock = slock_new();
    yield_lock = &test_lock->mutex;
    fake_clock = true;
    unlock_at(1000000, 0);
    sthread_t *thread = pcsxr_sthread_create(run_yield_checks, PCSXRT_GPU);
    assert(thread);
    sthread_join(thread);
    assert(__atomic_load_n(&gpu_task, __ATOMIC_RELAXED) == NULL);
    unlock_at(2000000, 3);
    fake_clock = false;
    yield_lock = NULL;
    slock_free(test_lock);
}

int main(int argc, char **argv)
{
    assert(argc == 2 || argc == 3);
    if (!strcmp(argv[1], "queue")) test_queue();
    else if (!strcmp(argv[1], "screen")) test_screen();
    else if (!strcmp(argv[1], "idle")) test_idle();
    else if (!strcmp(argv[1], "wakeups")) test_wakeups(argc == 3 ? atoi(argv[2]) : 200000);
    else if (!strcmp(argv[1], "dma_chain")) test_dma_chain();
    else if (!strcmp(argv[1], "flip")) test_flip();
    else if (!strcmp(argv[1], "flip_limit")) test_flip_limit();
    else if (!strcmp(argv[1], "failure")) test_failure();
    else if (!strcmp(argv[1], "stop")) test_stop();
    else if (!strcmp(argv[1], "wait")) test_wait();
    else if (!strcmp(argv[1], "yield")) test_yield();
    else abort();
    return 0;
}
