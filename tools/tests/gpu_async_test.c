/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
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

/* Pending flip tests (test_pending*): what the GPU thread runs, in order.
   Each entry is a kind in the top byte and a tag. */
enum { EV_DRAW = 1, EV_COPY, EV_SCREEN, EV_UPLOAD, EV_FIELD, EV_FLIP, EV_FINISH };
#define EVENTS 65536
static uint32_t events[EVENTS];
static atomic_uint nevents;
static bool log_events;
/* The pending flip, set by its flip and cleared by its finish (GPU thread) */
static int pending_on = -1;
/* renderer field state: rows drawn are of parity r_d in Bob 480i */
static int r_mode = GPU_ILACE_PROGRESSIVE, r_i480, r_d;
static unsigned bad_pending;

static void event(unsigned kind, uint32_t tag)
{
    unsigned n = atomic_fetch_add(&nevents, 1);
    assert(n < EVENTS);
    events[n] = kind << 24 | (tag & 0xffffff);
}

static void bad(const char *what)
{
    if (bad_pending++ < 10)
        printf("BAD %s\n", what);
}

void SysPrintf(const char *fmt, ...) {}
void renderer_flush_queues(void) {}
void renderer_update_caches(int x, int y, int w, int h, int changed)
{
    if (log_events)
    {
        if (pending_on >= 0)
            bad("upload while pending");
        event(EV_UPLOAD, x);
    }
}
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
        else if (cmd == 1)
            pos++;
        else if (cmd >= 0x20 && cmd < 0x80 && log_events)
        {
            int n = 1 + cmd_lengths[cmd];
            assert(pos + n <= count);
            if (pending_on >= 0 && (cmd >= 0x40 || renderer_ilace_rows() < 0
                    || renderer_ilace_rows() == pending_on))
                bad("drawing over the rows of a pending convert");
            event(EV_DRAW, list[pos]);
            pos += n;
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
    if (log_events)
    {
        if (pending_on >= 0)
            bad("screen change while pending");
        event(EV_SCREEN, screen->x);
        return;
    }
    assert(screen->hres == 368 && screen->src_x == 32);
    assert(rendered == expected);
    screen_count++;
}

void renderer_set_interlace(int enable, int odd)
{
    assert(enable == 1 && odd == 1 && rendered == expected);
    interlace_count++;
}

void renderer_set_field(int mode, int i480, int d, int reset)
{
    if (log_events)
    {
        if (pending_on >= 0 && (reset || mode != GPU_ILACE_BOB || !i480))
            bad("field command with a reset or another mode while pending");
        event(EV_FIELD, d);
    }
    r_mode = mode, r_i480 = i480, r_d = d;
}
int renderer_get_field(void) { return 0; }
int renderer_ilace_rows(void)
{
    return r_mode == GPU_ILACE_BOB && r_i480 ? r_d & 1 : -1;
}

int vout_update(struct psx_gpu *g, int x, int y)
{
    assert(mock_core == 0 && rendered == expected);
    flips++;
    return 0;
}

int do_vram_copy_pre(struct psx_gpu *g, const uint32_t *p, int *cycles) { abort(); }
int do_vram_copy(uint16_t *v, const uint32_t *regs, const uint32_t *p)
{
    assert(log_events);
    if (pending_on >= 0)
        bad("copy while pending");
    event(EV_COPY, p[0]);
    return 4;
}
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

static int record_flip(const struct pl_vout_frame *frame)
{
    /* Runs on the GPU thread after the drawing queued before it. */
    assert(mock_core == 1 && flip_count < 4);
    assert(frame->frame == flip_count + 10 && frame->vram_offset == 0x1234);
    flip_seen[flip_count++] = rendered;
    return 0;
}
static const struct pl_vout_async record_ops = {record_flip, NULL, NULL};

static void test_flip(void)
{
    setup();
    for (unsigned i = 0; i < 4; i++)
    {
        assert(enqueue());
        assert(enqueue());
        struct pl_vout_frame frame = {vram, 0x1234, 0, 0, 0, 320, 240, 0, 320, 240, 320, 0, i + 10, 0, 0, 0};
        gpu_async_flip(&gpu, &record_ops, &frame);
    }
    check_idle();
    for (unsigned i = 0; i < 4; i++)
        assert(flip_seen[i] == 2 * (i + 1));

    /* A request that does not fit before the end of the queue wraps. */
    while (enqueue()) {}
    flip_count = 0;
    unsigned before = expected;
    struct pl_vout_frame frame = {vram, 0x1234, 0, 0, 0, 320, 240, 0, 320, 240, 320, 0, 10, 0, 0, 0};
    gpu_async_flip(&gpu, &record_ops, &frame);
    check_idle();
    assert(flip_count == 1 && flip_seen[0] == before);
    gpu_async_stop(&gpu);
}

static atomic_int flip_hold, flip_entered, third_done;

static int hold_flip(const struct pl_vout_frame *frame)
{
    atomic_fetch_add(&flip_entered, 1);
    while (atomic_load(&flip_hold)) {}
    return 0;
}
static const struct pl_vout_async hold_ops = {hold_flip, NULL, NULL};

static void *third_flip(void *arg)
{
    struct pl_vout_frame frame = {0};
    gpu_async_flip(&gpu, &hold_ops, &frame);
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
    gpu_async_flip(&gpu, &hold_ops, &frame);
    gpu_async_flip(&gpu, &hold_ops, &frame);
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

/* Flips whose convert goes on after the flip (pl_vout_async.flip returns
   1 + the parity it reads). Frame fields: frame = flip number, x = the
   return value, y = microseconds until done() (-1: done_flag decides). */
#define FLIP_WORDS (sizeof(struct cmd_flip) / 4)
#define FLIPS_MAX 65536
static uint32_t flip_pos[FLIPS_MAX];
static unsigned flips_queued, pendings_queued, finishes;
static atomic_int done_flag, finish_hold, finish_entered;
/* done() true from its call number done_after on (0: done_flag decides) */
static atomic_int done_after;
/* flips_queued when the queue was set up */
static unsigned flip_base;
static int64_t done_at;
static int pending_tag;
static struct { int end; unsigned cmds, words; } last_finish;
static uint32_t expect[EVENTS];
static unsigned nexpect, tags;

static int pend_flip(const struct pl_vout_frame *frame)
{
    if (pending_on >= 0)
        bad("flip while a flip is pending");
    event(EV_FLIP, frame->frame);
    if (!frame->x)
        return 0;
    pending_on = (frame->x - 1) & 1;
    pending_tag = frame->frame;
    done_at = frame->y >= 0 ? esp_timer_get_time() + frame->y : -1;
    return frame->x;
}

static int pend_done(void)
{
    if (pending_on < 0)
        bad("done() without a pending flip");
    if (done_at >= 0)
        return esp_timer_get_time() >= done_at;
    if (atomic_load(&done_after) > 0)
        return atomic_fetch_sub(&done_after, 1) == 1;
    return atomic_load(&done_flag);
}

static void pend_finish(enum pl_vout_end end, unsigned cmds, unsigned words)
{
    struct psx_gpu_async *agpu = gpu.async;

    assert(mock_core == 1);
    if (pending_on < 0)
        bad("finish without a pending flip");
    /* the flip is not published yet */
    if ((int32_t)(RDPOS(agpu->pos_used) - __atomic_load_n(&flip_pos[pending_tag],
            __ATOMIC_ACQUIRE)) > 0)
        bad("pos_used past a pending flip");
    if (__atomic_load_n(&agpu->flips_done, __ATOMIC_ACQUIRE) != pending_tag - flip_base)
        bad("flips_done counts a pending flip");
    if (RDPOS(agpu->idle))
        bad("idle while a flip is pending");
    last_finish.end = end;
    last_finish.cmds = cmds;
    last_finish.words = words;
    finishes++;
    event(EV_FINISH, end);
    atomic_store(&finish_entered, 1);
    while (atomic_load(&finish_hold))
        sched_yield();
    pending_on = -1;
}

static const struct pl_vout_async pend_ops = {pend_flip, pend_done, pend_finish};

static void want(unsigned kind, uint32_t tag)
{
    assert(nexpect < EVENTS);
    expect[nexpect++] = kind << 24 | (tag & 0xffffff);
}

static void put(const void *words, int n)
{
    do_add_with_wait(gpu.async, words, n);
}

static void q_draw(unsigned cmd)
{
    uint32_t c[12] = {cmd << 24 | ++tags};
    put(c, 1 + cmd_lengths[cmd]);
    want(EV_DRAW, tags);
}

static void q_copy(void)
{
    uint32_t c[4] = {0x80000000u | ++tags};
    put(c, 4);
    want(EV_COPY, 0x80000000u | tags);
}

static void q_state(void)
{
    uint32_t c[3] = {0xe1000000u | (tags & 0x1ff), 0x01000000u, 0};
    put(c, 3);
}

static void q_field(int mode, int d, int reset)
{
    union cmd_set_field c = {{0}};
    c.cmd = FAKECMD_SET_FIELD << 24;
    c.mode = mode;
    c.i480 = 1;
    c.d = d;
    c.reset = reset;
    put(c.u32s, 5);
    want(EV_FIELD, d);
}

static void q_screen(void)
{
    union cmd_screen_change c = {{0}};
    c.cmd = FAKECMD_SCREEN_CHANGE << 24;
    c.x = ++tags & 0x3ff;
    put(c.u32s, 4);
    want(EV_SCREEN, c.x);
}

static void q_upload(void)
{
    uint32_t c[4] = {0};
    union cmd_dma_write *w = (void *)c;
    w->cmd = FAKECMD_DMA_WRITE << 24;
    w->x = ++tags & 0x3ff;
    w->w = 2;
    w->h = 1;
    put(c, 4);
    want(EV_UPLOAD, w->x);
}

/* ret: 0 done at once, else 1 + parity read; done_us as frame y. Without
   kick the flip is queued as gpu_async_flip() does, without waking the
   thread or waiting for the flip limit. */
static void q_flip_kick(int ret, int done_us, bool kick)
{
    struct psx_gpu_async *agpu = gpu.async;
    struct pl_vout_frame frame = {0};
    uint32_t pos = agpu->pos_added;

    assert(flips_queued < FLIPS_MAX);
    if ((pos & AGPU_BUF_MASK) + FLIP_WORDS > AGPU_BUF_LEN)
        pos += AGPU_BUF_LEN - (pos & AGPU_BUF_MASK);
    __atomic_store_n(&flip_pos[flips_queued], pos, __ATOMIC_RELEASE);
    frame.frame = flips_queued++;
    frame.x = ret;
    frame.y = done_us;
    frame.ilace = 1;
    frame.ilace_mode = GPU_ILACE_BOB;
    want(EV_FLIP, frame.frame);
    pendings_queued += ret != 0;
    if (kick)
    {
        gpu_async_flip(&gpu, &pend_ops, &frame);
        return;
    }
    struct cmd_flip cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.cmd = FAKECMD_FLIP << 24;
    cmd.ops = &pend_ops;
    cmd.frame = frame;
    put(&cmd, FLIP_WORDS);
    agpu->flips_added++;
}

static void q_flip(int ret, int done_us)
{
    q_flip_kick(ret, done_us, true);
}

static void pend_reset(void)
{
    atomic_store(&nevents, 0);
    nexpect = 0;
}

/* The thread ran what was queued, each once and in queue order; one finish
   per pending flip */
static void pend_check(const char *name)
{
    unsigned n = atomic_load(&nevents), j = 0;

    gpu_async_sync(&gpu);
    n = atomic_load(&nevents);
    for (unsigned i = 0; i < n; i++)
    {
        if (events[i] >> 24 == EV_FINISH)
            continue;
        if (j >= nexpect || events[i] != expect[j])
        {
            printf("BAD %s: event %u is %08x, want %08x\n", name, j, events[i],
                    j < nexpect ? expect[j] : 0);
            bad_pending++;
            break;
        }
        j++;
    }
    if (j != nexpect)
    {
        printf("BAD %s: %u of %u events\n", name, j, nexpect);
        bad_pending++;
    }
    if (finishes != pendings_queued)
    {
        printf("BAD %s: %u finishes for %u pending flips\n", name, finishes, pendings_queued);
        bad_pending++;
    }
    if (pending_on >= 0)
        bad("a flip still pending after the sync");
}

static void wait_finish_entered(const char *name)
{
    int64_t until = esp_timer_get_time() + 2000000;
    while (!atomic_load(&finish_entered))
        if (esp_timer_get_time() > until)
        {
            printf("BAD %s: no finish\n", name);
            abort();
        }
}

enum after_kind
{
    AFTER_OTHER, AFTER_SAME, AFTER_NOFILTER, AFTER_RESET, AFTER_RECT, AFTER_LINE,
    AFTER_FILL_LIKE, AFTER_COPY, AFTER_SCREEN, AFTER_UPLOAD, AFTER_FLIP, AFTER_EMPTY,
    AFTER_DONE, AFTER_DONE_LATER,
};

/* Bob drawing parity 1 (field d 1); a flip whose convert reads parity 0;
   then the field command of the next field and what 'after' says. The
   finish is held to look at the state while the flip is pending. */
static void pend_case(const char *name, enum after_kind after, int want_end, unsigned want_cmds)
{
    struct psx_gpu_async *agpu = gpu.async;

    pend_reset();
    q_field(GPU_ILACE_BOB, 0, 0);
    q_draw(0x20);
    gpu_async_sync(&gpu);
    atomic_store(&finish_hold, 1);
    atomic_store(&finish_entered, 0);
    atomic_store(&done_flag, after == AFTER_DONE);
    atomic_store(&done_after, after == AFTER_DONE_LATER ? 3 : 0);
    unsigned flip = flips_queued;
    q_flip_kick(1, -1, false);
    q_field(GPU_ILACE_BOB, after == AFTER_SAME ? 0 : 1, 0);
    switch (after)
    {
    case AFTER_OTHER:
        q_draw(0x20); q_state(); q_draw(0x2c); q_draw(0x3c); q_draw(0x60); q_draw(0x24);
        break;
    case AFTER_SAME:
        q_draw(0x24); q_draw(0x60);
        break;
    case AFTER_NOFILTER:
        q_field(GPU_ILACE_PROGRESSIVE, 1, 0); q_draw(0x20);
        break;
    case AFTER_RESET:
        q_draw(0x20); q_field(GPU_ILACE_BOB, 1, 1); q_draw(0x20);
        break;
    case AFTER_RECT:
        q_draw(0x30); q_draw(0x64); q_draw(0x30);
        break;
    case AFTER_LINE:
        q_draw(0x30); q_draw(0x40); q_draw(0x30);
        break;
    case AFTER_FILL_LIKE:
        q_draw(0x30); q_draw(0x78); q_draw(0x30);
        break;
    case AFTER_COPY:
        q_draw(0x30); q_copy(); q_draw(0x30);
        break;
    case AFTER_SCREEN:
        q_draw(0x30); q_screen(); q_draw(0x30);
        break;
    case AFTER_UPLOAD:
        q_draw(0x30); q_upload(); q_draw(0x30);
        break;
    case AFTER_FLIP:
        q_draw(0x30); q_flip_kick(0, -1, false); q_draw(0x30);
        break;
    case AFTER_EMPTY:
        q_draw(0x30); q_draw(0x38);
        break;
    case AFTER_DONE:
        q_draw(0x30);
        break;
    case AFTER_DONE_LATER:
        q_draw(0x30); q_draw(0x30); q_draw(0x30);
        break;
    }
    run_thread(agpu);
    wait_finish_entered(name);
    /* the flip stays unpublished while its finish runs */
    if ((int32_t)(RDPOS(agpu->pos_used) - flip_pos[flip]) > 0 ||
            agpu->flips_done != flip - flip_base ||
            RDPOS(agpu->idle))
        bad("published while pending");
    if (last_finish.end != want_end || last_finish.cmds != want_cmds)
    {
        printf("BAD %s: end %d cmds %u, want %d %u\n", name, last_finish.end,
                last_finish.cmds, want_end, want_cmds);
        bad_pending++;
    }
    atomic_store(&finish_hold, 0);
    pend_check(name);
}

static void *release_later(void *arg)
{
    struct timespec pause = {0, 30 * 1000 * 1000};
    nanosleep(&pause, NULL);
    atomic_store((atomic_int *)arg, 0);
    return NULL;
}

static atomic_int helper_done;

static void *fill_queue(void *arg)
{
    /* more than the queue holds while the thread is in a finish */
    for (unsigned i = 0; i < AGPU_BUF_LEN / 4 + 100; i++)
        q_draw(0x20);
    atomic_store(&helper_done, 1);
    return NULL;
}

static void *third_pending_flip(void *arg)
{
    q_flip(0, -1);
    atomic_store(&helper_done, 1);
    return NULL;
}

/* A wait of CPU0 issued while a flip is pending ends after its finish. */
static void pend_wait(const char *name, int kind)
{
    struct psx_gpu_async *agpu = gpu.async;
    struct timespec pause = {0, 30 * 1000 * 1000};
    pthread_t thread;

    pend_reset();
    q_field(GPU_ILACE_BOB, 0, 0);
    gpu_async_sync(&gpu);
    atomic_store(&finish_hold, 1);
    atomic_store(&finish_entered, 0);
    atomic_store(&done_flag, 0);
    unsigned flip = flips_queued;
    q_flip_kick(1, -1, false);
    q_field(GPU_ILACE_BOB, 1, 0);
    q_draw(0x20);
    q_draw(0x60);
    run_thread(agpu);
    wait_finish_entered(name);
    atomic_store(&helper_done, 0);
    switch (kind)
    {
    case 0: /* full sync */
        assert(!pthread_create(&thread, NULL, release_later, &finish_hold));
        gpu_async_sync(&gpu);
        if (atomic_load(&finish_hold))
            bad("sync returned while pending");
        pthread_join(thread, NULL);
        break;
    case 1: /* scanout target past the flip */
        assert(!pthread_create(&thread, NULL, release_later, &finish_hold));
        do_scanout_wait(&gpu, 1, flip_pos[flip] + FLIP_WORDS);
        if (atomic_load(&finish_hold))
            bad("target wait returned while pending");
        pthread_join(thread, NULL);
        break;
    case 2: /* queue full */
        assert(!pthread_create(&thread, NULL, fill_queue, NULL));
        nanosleep(&pause, NULL);
        if (atomic_load(&helper_done))
            bad("queue full wait returned while pending");
        atomic_store(&finish_hold, 0);
        pthread_join(thread, NULL);
        break;
    case 3: /* flip limit: the pending flip and one more */
        q_flip(0, -1);
        assert(!pthread_create(&thread, NULL, third_pending_flip, NULL));
        nanosleep(&pause, NULL);
        if (atomic_load(&helper_done))
            bad("flip limit wait returned while pending");
        atomic_store(&finish_hold, 0);
        pthread_join(thread, NULL);
        break;
    case 4: /* stop */
        assert(!pthread_create(&thread, NULL, release_later, &finish_hold));
        gpu_async_stop(&gpu);
        pthread_join(thread, NULL);
        assert(!gpu.async);
        break;
    }
    if (kind == 4)
    {
        if (finishes != pendings_queued)
            bad("stop without the finish");
        setup();
        flip_base = flips_queued;
        return;
    }
    pend_check(name);
}

static void pend_setup(void)
{
    setup();
    log_events = true;
    r_mode = GPU_ILACE_PROGRESSIVE;
}

static void test_pending(void)
{
    pend_setup();
    pend_case("other field", AFTER_OTHER, PL_VOUT_END_DRAW, 3);
    pend_case("same field", AFTER_SAME, PL_VOUT_END_DRAW, 0);
    pend_case("filter off", AFTER_NOFILTER, PL_VOUT_END_QUEUE, 0);
    pend_case("field reset", AFTER_RESET, PL_VOUT_END_QUEUE, 1);
    pend_case("rectangle", AFTER_RECT, PL_VOUT_END_DRAW, 1);
    pend_case("line", AFTER_LINE, PL_VOUT_END_DRAW, 1);
    pend_case("sprite", AFTER_FILL_LIKE, PL_VOUT_END_DRAW, 1);
    pend_case("copy", AFTER_COPY, PL_VOUT_END_QUEUE, 1);
    pend_case("screen", AFTER_SCREEN, PL_VOUT_END_QUEUE, 1);
    pend_case("upload", AFTER_UPLOAD, PL_VOUT_END_QUEUE, 1);
    pend_case("second flip", AFTER_FLIP, PL_VOUT_END_QUEUE, 1);
    pend_case("empty", AFTER_EMPTY, PL_VOUT_END_EMPTY, 2);
    pend_case("done first", AFTER_DONE, PL_VOUT_END_DONE, 0);
    pend_case("done later", AFTER_DONE_LATER, PL_VOUT_END_DONE, 1);
    for (int kind = 0; kind < 5; kind++)
    {
        static const char *names[] = {"sync", "target", "queue full", "flip limit", "stop"};
        pend_wait(names[kind], kind);
        log_events = true;
    }
    /* a pending flip right before the end of the queue: padding, the field
       command and polygons after it */
    for (int left = 1; left <= 24; left++)
    {
        struct psx_gpu_async *agpu = gpu.async;
        pend_reset();
        q_field(GPU_ILACE_BOB, 0, 0);
        while (AGPU_BUF_LEN - (agpu->pos_added & AGPU_BUF_MASK) != FLIP_WORDS + left)
        {
            uint32_t nop = 0;
            put(&nop, 1);
        }
        q_flip(1, 50);
        q_field(GPU_ILACE_BOB, 1, 0);
        for (int i = 0; i < 8; i++)
            q_draw(0x2c);
        run_thread(agpu);
        pend_check("queue end");
    }
    printf("pending %u flips, %u finishes\n", pendings_queued, finishes);
    if (bad_pending)
        abort();
    log_events = false;
    gpu_async_stop(&gpu);
}

/* Random command sequences with pending flips that end after random times,
   random waits of CPU0 */
static void test_pending_stress(unsigned rounds)
{
    unsigned seed = 7;

    pend_setup();
    for (unsigned i = 0; i < rounds; i++)
    {
        if (atomic_load(&nevents) > EVENTS / 2)
        {
            pend_check("stress");
            pend_reset();
        }
        seed = seed * 1103515245 + 12345;
        for (unsigned n = 1 + (seed >> 28); n; n--)
        {
            seed = seed * 1103515245 + 12345;
            unsigned r = (seed >> 16) % 32;
            if (r < 10)
                q_draw(0x20 + (seed >> 8) % 32);
            else if (r < 12)
                q_draw(0x60 + (seed >> 8) % 32);
            else if (r < 13)
                q_draw(0x40);
            else if (r < 14)
                q_copy();
            else if (r < 16)
                q_state();
            else if (r < 21)
                q_field(GPU_ILACE_BOB, (seed >> 4) & 1, 0);
            else if (r < 22)
                q_field((seed >> 4) & 1 ? GPU_ILACE_BOB : GPU_ILACE_WEAVE, (seed >> 4) & 1, 1);
            else if (r < 23)
                q_screen();
            else if (r < 24)
                q_upload();
            else
                q_flip((seed >> 6) % 3, (seed >> 9) % 300);
        }
        seed = seed * 1103515245 + 12345;
        switch ((seed >> 16) % 8)
        {
        case 0:
            gpu_async_sync(&gpu);
            break;
        case 1:
            do_scanout_wait(&gpu, 1, gpu.async->pos_added);
            break;
        default:
            run_thread(gpu.async);
            break;
        }
        for (unsigned spin = (seed >> 4) & 1023; spin; spin--)
            __asm__ volatile("" ::: "memory");
    }
    pend_check("stress");
    printf("stress %u rounds, %u flips, %u pending\n", rounds, flips_queued, pendings_queued);
    if (bad_pending)
        abort();
    log_events = false;
    gpu_async_stop(&gpu);
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    assert(argc == 2 || argc == 3);
    if (!strcmp(argv[1], "queue")) test_queue();
    else if (!strcmp(argv[1], "screen")) test_screen();
    else if (!strcmp(argv[1], "idle")) test_idle();
    else if (!strcmp(argv[1], "wakeups")) test_wakeups(argc == 3 ? atoi(argv[2]) : 200000);
    else if (!strcmp(argv[1], "dma_chain")) test_dma_chain();
    else if (!strcmp(argv[1], "flip")) test_flip();
    else if (!strcmp(argv[1], "pending")) test_pending();
    else if (!strcmp(argv[1], "pending_stress"))
        test_pending_stress(argc == 3 ? atoi(argv[2]) : 20000);
    else if (!strcmp(argv[1], "flip_limit")) test_flip_limit();
    else if (!strcmp(argv[1], "failure")) test_failure();
    else if (!strcmp(argv[1], "stop")) test_stop();
    else if (!strcmp(argv[1], "wait")) test_wait();
    else if (!strcmp(argv[1], "yield")) test_yield();
    else abort();
    return 0;
}
