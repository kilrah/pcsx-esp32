# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]


def accepts(*flags):
    """True when the host cc compiles an empty file with these flags and -Werror."""
    cc = shutil.which("cc")
    if not cc:
        return False
    with tempfile.TemporaryDirectory() as directory:
        source = Path(directory) / "probe.c"
        source.write_text("int probe;\n")
        return subprocess.run([cc, "-Werror", *flags, "-c", str(source), "-o",
                               str(Path(directory) / "probe.o")],
                              capture_output=True).returncode == 0


# GCC's -Wtsan; other compilers reject the unknown option.
TSAN_WARNING = accepts("-fsanitize=thread", "-Wno-error=tsan")


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class GpuAsyncTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.directory.cleanup)
        root = cls.root = Path(cls.directory.name)
        # ESP configuration and control APIs are stubbed; pthreads and the
        # queue/adapter code run on the host. This does not test RVWMO fences.
        headers = {
            "sdkconfig.h": "#define CONFIG_PCSX_GPU_THREAD 1\n"
                "#define CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS 1\n",
            "esp_err.h": "#pragma once\ntypedef int esp_err_t;\n"
                "#define ESP_OK 0\n#define ESP_ERR_NO_MEM 1\n#define ESP_ERR_INVALID_ARG 2\n",
            "esp_cpu.h": "extern _Thread_local int mock_core;\n"
                "static inline int esp_cpu_get_core_id(void) { return mock_core; }\n",
            "esp_log.h": "#define ESP_LOGI(...) ((void)0)\n"
                "#define ESP_LOGE(...) ((void)0)\n",
            "esp_timer.h": "#include <stdint.h>\nint64_t esp_timer_get_time(void);\n",
            "esp_pthread.h": """
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_8BIT 2
typedef struct {
    size_t stack_size, prio;
    bool inherit_cfg;
    const char *thread_name;
    int pin_to_core;
    uint32_t stack_alloc_caps;
} esp_pthread_cfg_t;
esp_pthread_cfg_t esp_pthread_get_default_config(void);
int esp_pthread_get_cfg(esp_pthread_cfg_t *cfg);
int esp_pthread_set_cfg(const esp_pthread_cfg_t *cfg);
""",
            "freertos/FreeRTOS.h": "#pragma once\n#define portNUM_PROCESSORS 2\n"
                "#define pdFALSE 0\n#define pdTRUE 1\n#define portMAX_DELAY 0xffffffffu\n"
                "#define pdMS_TO_TICKS(ms) (ms)\n",
            "freertos/task.h": "#pragma once\ntypedef void *TaskHandle_t;\n"
                "TaskHandle_t xTaskGetCurrentTaskHandle(void);\n"
                "unsigned ulTaskGetIdleRunTimeCounterForCore(int core);\n"
                "void vTaskDelay(unsigned ticks);\n",
            "freertos/event_groups.h": """
#pragma once
#include <stdint.h>
typedef uint32_t EventBits_t;
typedef EventBits_t *EventGroupHandle_t;
EventGroupHandle_t xEventGroupCreate(void);
EventBits_t xEventGroupGetBits(EventGroupHandle_t g);
EventBits_t xEventGroupSetBits(EventGroupHandle_t g, EventBits_t bits);
EventBits_t xEventGroupClearBits(EventGroupHandle_t g, EventBits_t bits);
EventBits_t xEventGroupWaitBits(EventGroupHandle_t g, EventBits_t bits,
        int clear, int all, unsigned ticks);
""",
        }
        for name, text in headers.items():
            path = root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)
        cls.binary = cls.build("gpu_async_test", "address,undefined")

    @classmethod
    def build(cls, name, sanitize, first=None):
        # first: a directory searched before the others (a mutant gpu_async.c)
        binary = (first or cls.root) / name
        build = subprocess.run([
            shutil.which("cc"), "-std=gnu11", "-O2", "-g", "-pthread",
            "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
            # Known upstream warnings, as in components/pcsx/CMakeLists.txt
            "-Wno-error=empty-body", "-Wno-error=implicit-fallthrough",
            "-Wno-unused-variable", "-Wno-sign-compare",
            "-fsanitize=" + sanitize, "-DUSE_ASYNC_GPU",
            # GCC 16 warns that ThreadSanitizer does not model atomic_thread_fence
            *(["-Wno-error=tsan"] if sanitize == "thread" and TSAN_WARNING else []),
            *(["-I" + str(first)] if first else []),
            "-I" + str(cls.root), "-I" + str(REPO / "main"),
            "-I" + str(REPO / "components/pcsx_platform"),
            "-I" + str(REPO / "components/pcsx_platform/include"),
            "-I" + str(REPO / "components/pcsx/core/frontend"),
            "-I" + str(REPO / "components/pcsx/core/plugins/gpulib"),
            str(REPO / "tools/tests/gpu_async_test.c"), "-o", str(binary),
        ], capture_output=True, text=True)
        if build.returncode:
            raise AssertionError(build.stdout + build.stderr)
        return binary

    def test_gpu_idle_snapshot(self):
        # pcsx_threads.c with the frame-boundary hold: the GPU thread's idle
        # total counts an open wait up to the read; the hold sleeps with the
        # timer only. Under ThreadSanitizer too.
        for sanitize in ("address,undefined", "thread"):
            with self.subTest(sanitize=sanitize):
                binary = self.root / ("threads_idle_test_" + sanitize.split(",")[0])
                build = subprocess.run([
                    shutil.which("cc"), "-std=gnu11", "-O1", "-g", "-pthread",
                    "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                    "-fsanitize=" + sanitize, "-DCONFIG_PCSX_PACE_GPU=1",
                    *(["-Wno-error=tsan"] if sanitize == "thread" and TSAN_WARNING else []),
                    "-I" + str(self.root), "-I" + str(REPO / "main"),
                    "-I" + str(REPO / "components/pcsx_platform/include"),
                    "-I" + str(REPO / "components/pcsx/core/frontend"),
                    str(REPO / "tools/tests/threads_idle_test.c"), "-o", str(binary),
                ], capture_output=True, text=True)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=120,
                                        env={"TSAN_OPTIONS": "halt_on_error=1"})
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn("PASS threads idle", result.stdout)

    def build_order(self, thread, first=None):
        # gpulib (gpu.c) with a recording renderer, without and with the GPU thread;
        # first: a directory searched before the others (a mutant gpu.c)
        binary = (first or self.root) / ("gpu_ilace_order_test" + ("_thread" if thread else ""))
        build = subprocess.run([
            shutil.which("cc"), "-std=gnu11", "-O2", "-g", "-pthread",
            "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
            # Known upstream warnings, as in components/pcsx/CMakeLists.txt
            "-Wno-error=empty-body", "-Wno-error=implicit-fallthrough",
            "-Wno-unused-variable", "-Wno-sign-compare", "-Wno-unused-function",
            "-Wno-missing-field-initializers", "-fsanitize=address,undefined",
            *(["-DUSE_ASYNC_GPU"] if thread else []),
            *(["-I" + str(first)] if first else []),
            "-I" + str(self.root), "-I" + str(REPO / "main"),
            "-I" + str(REPO / "components/pcsx_platform"),
            "-I" + str(REPO / "components/pcsx_platform/include"),
            "-I" + str(REPO / "components/pcsx/core/frontend"),
            "-I" + str(REPO / "components/pcsx/core/plugins/gpulib"),
            "-I" + str(REPO / "components/pcsx/core/include"),
            str(REPO / "tools/tests/gpu_ilace_order_test.c"), "-o", str(binary),
        ], capture_output=True, text=True)
        self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
        return binary

    def test_ilace_field_order(self):
        # Bob: drawing reaches the renderer before later GP1(05h) / GP1(08h)
        # changes (CPU and DMA words, empty and busy queue); flips carry the
        # field drawn last
        for thread in (False, True):
            with self.subTest(thread=thread):
                run = subprocess.run([str(self.build_order(thread))], capture_output=True, text=True, timeout=60)
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                self.assertIn("ILACE ORDER OK", run.stdout)

    def test_ilace_field_order_without_flush(self):
        # Without the flush before GP1(05h) / GP1(08h), buffered CPU words are
        # drawn with the new field, also while the worker is held busy
        text = (REPO / "components/pcsx/core/plugins/gpulib/gpu.c").read_text()
        old = "    flush_cmd_buffer(&gpu);\n    sync_ecmds_status_bits(&gpu);\n  }\n\n  switch (cmd) {"
        self.assertEqual(text.count(old), 1)
        with tempfile.TemporaryDirectory() as directory:
            first = Path(directory)
            (first / "gpu.c").write_text(text.replace(old, "  }\n\n  switch (cmd) {"))
            for thread in (False, True):
                with self.subTest(thread=thread):
                    run = subprocess.run([str(self.build_order(thread, first))],
                                         capture_output=True, text=True, timeout=60)
                    self.assertNotEqual(run.returncode, 0, run.stdout)
                    self.assertIn("BAD bob gp1(05) cpu busy: tag 2 phase 0", run.stdout)
                    self.assertNotIn("not busy", run.stdout)

    # Keep the flip's conversion pending until a helper releases it.
    PENDING_CONVERT = """
static atomic_int converting, release_convert;

static void convert_begin(const struct pl_vout_frame *frame)
{
    flip_field = frame->field;
    atomic_store(&converting, 1);
}

static void convert_finish(void)
{
    for (int n = 0; n < 2000 && !atomic_load(&release_convert); n++)
        sleep_ms(1);
    atomic_store(&converting, 0);
}

static void *release_after_wait(void *un)
{
    sleep_ms(40);
    atomic_store(&release_convert, 1);
    return NULL;
}

static int record_flip(const struct pl_vout_frame *frame)
{
    convert_begin(frame);
    return 1 + (frame->field & 1);
}
static int record_done(void) { return false; }
static void record_finish(enum pl_vout_end end, unsigned cmds, unsigned words)
{
    convert_finish();
}
static const struct pl_vout_async record_ops = {record_flip, record_done, record_finish};
"""
    UPLOAD_REST_MAIN = """
int main(void)
{
    uint32_t tile[3];
    uint32_t header_and_data[] = {0xa0000000u, 1u << 16 | 10u, 1u << 16 | 4u, 0x22221111u};
    uint32_t rest = 0x44443333u;
    test_start(GPU_ILACE_BOB);
    tile_words(9, tile);
    GPUwriteDataMem(tile, 3);        // display dirty before partial upload
    GPUwriteDataMem(header_and_data, 4);
    CHECK(gpu.dma.h == 1 && gpu.dma.offset == 2, "partial upload");
    CHECK(vram[1024 + 12] == 0, "second fragment not written yet");
    GPUwriteStatus(0x05000000);
    GPUvBlank(1, 0);
    for (int n = 0; n < 2000 && !atomic_load(&converting); n++)
        sleep_ms(1);
    CHECK(atomic_load(&converting) && flip_field == 1, "odd convert has begun");
    pthread_t release;
    pthread_create(&release, NULL, release_after_wait, NULL);
    GPUwriteDataMem(&rest, 1);
    int overlap = atomic_load(&converting);
    printf("same parity upload continuation: VRAM=%04x, converter still active=%d\\n",
            vram[1024 + 12], overlap);
    CHECK(vram[1024 + 12] == 0x3333 && !overlap, "CPU writes during convert");
    pthread_join(release, NULL);
    test_finish();
    test_stop();
    return bad != 0;
}
"""

    def test_upload_rest_waits_for_a_pending_convert(self):
        # The rest of an upload row (dma.offset != 0) written after a vblank
        # queued a flip: the flip's convert ends before the CPU writes VRAM.
        text = (REPO / "tools/tests/gpu_ilace_order_test.c").read_text()
        a = text.index("static int record_flip(")
        b = text.index("\nint vout_update", a)
        text = text[:a] + self.PENDING_CONVERT + text[b:]
        text = text[:text.index("int main(void)")] + self.UPLOAD_REST_MAIN
        with tempfile.TemporaryDirectory() as directory:
            first = Path(directory)
            source = first / "upload_rest_test.c"
            source.write_text(text)
            orig = subprocess.run
            def build(cmd, *args, **kwargs):
                cmd = [str(source) if str(c).endswith("/gpu_ilace_order_test.c") else c for c in cmd]
                return orig(cmd, *args, **kwargs)
            subprocess.run = build
            try:
                binary = self.build_order(True, first)
            finally:
                subprocess.run = orig
            run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=20)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("converter still active=0", run.stdout)

    # Queue two polygons, hold the GPU thread at the second one, then
    # issue C0 and cancel it with GP1(01h) before reading the latch.
    LATCH_RENDER = """static uint16_t vram[1024 * 512];

/* tiles 0x60"""
    LATCH_CMD = """        if (cmd == 0x20) {
            uint32_t tag = list[pos] & 0xffffff;
            if (tag == 1)
                hold_worker(tag);
            vram[1024 + 10] = tag == 2 ? 0x1111 : 0x2222;
            pos += 4;
        } else if (cmd == 0x60) {"""
    LATCH_MAIN = """
static void *release_held(void *arg)
{
    sleep_ms(50);
    atomic_store(&worker_release, 1);
    return NULL;
}

int main(void)
{
    uint32_t first[] = {0x20000002, 0, 0, 0};
    uint32_t cover[] = {0x20000001, 0, 0, 0};
    uint32_t read[] = {0xc0000000, 1u << 16 | 10u, 1u << 16 | 2u};
    struct pl_vout_frame frame = {0};
    pthread_t release;

    test_start(GPU_ILACE_PROGRESSIVE);
    vram[1024 + 10] = 0;
    atomic_store(&hold_tag1, 1);
    atomic_store(&worker_in, 0);
    atomic_store(&worker_release, 0);
    gpu_async_flip(&gpu, &record_ops, &frame);
    GPUwriteDataMem(first, 4);
    GPUwriteDataMem(cover, 4);
    gpu_async_flip(&gpu, &record_ops, &frame);
    for (int i = 0; i < 1000 && !atomic_load(&worker_in); i++)
        sleep_ms(1);
    assert(atomic_load(&worker_in) == 1);
    /* the read's latch waits for the held polygon */
    pthread_create(&release, NULL, release_held, NULL);
    GPUwriteDataMem(read, 3);
    GPUwriteStatus(0x01000000);
    assert(!gpu.dma.h && !(gpu.status & PSX_GPU_STATUS_IMG));
    uint32_t got = GPUreadData();
    pthread_join(release, NULL);
    test_finish();
    printf("GP0=%08x final=%04x\\n", got, vram[1024 + 10]);
    test_stop();
    return got != 0x2222;
}
"""

    def test_read_latch_after_queued_drawing(self):
        # A C0 read latches VRAM after the commands queued before it, also
        # when GP1(01h) cancels the transfer before any read
        text = (REPO / "tools/tests/gpu_ilace_order_test.c").read_text()
        for old, new in (("/* tiles 0x60", self.LATCH_RENDER), ("        if (cmd == 0x60) {", self.LATCH_CMD)):
            self.assertEqual(text.count(old), 1)
            text = text.replace(old, new, 1)
        text = text[:text.index("int main(void)")] + self.LATCH_MAIN
        with tempfile.TemporaryDirectory() as directory:
            first = Path(directory)
            source = first / "read_latch_test.c"
            source.write_text(text)
            orig = subprocess.run
            def build(cmd, *args, **kwargs):
                cmd = [str(source) if str(c).endswith("/gpu_ilace_order_test.c") else c for c in cmd]
                return orig(cmd, *args, **kwargs)
            subprocess.run = build
            try:
                binary = self.build_order(True, first)
            finally:
                subprocess.run = orig
            run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=20)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("GP0=00002222", run.stdout)

    def run_case(self, case, *args, binary=None):
        result = subprocess.run([str(binary or self.binary), case, *args],
                                capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_queue_full_wrap_and_reuse(self):
        self.run_case("queue")

    def test_screen_scanout_and_dma_order(self):
        self.run_case("screen")

    def test_idle_state_commands(self):
        self.run_case("idle")

    def test_wakeups_without_sync(self):
        self.run_case("wakeups")

    def test_wakeups_under_thread_sanitizer(self):
        self.run_case("wakeups", "20000",
                      binary=self.build("gpu_async_tsan", "thread"))

    def test_dma_chain_matches_command_lists(self):
        self.run_case("dma_chain")

    def test_flip_runs_in_drawing_order(self):
        self.run_case("flip")

    def test_flip_waits_for_two_pending(self):
        self.run_case("flip_limit")

    def test_pending_flip(self):
        # a flip whose convert goes on: what runs meanwhile, every barrier,
        # the waits of CPU0, stop, the end of the queue
        self.run_case("pending")

    def test_pending_flip_stress(self):
        self.run_case("pending_stress", "20000")

    def test_pending_flip_under_thread_sanitizer(self):
        self.run_case("pending_stress", "20000",
                      binary=self.build("gpu_async_pending_tsan", "thread"))

    # mutants of gpu_async.c that the pending tests must catch
    MUTANTS = {
        "parity inverted": ("    return rows >= 0 && rows != parity;",
                            "    return rows >= 0 && rows == parity;"),
        "field reset passed": ("      if (field->mode != f->mode || !field->i480 || field->reset) {",
                               "      if (field->mode != f->mode || !field->i480) {"),
        "published at the flip": (
            "            uint32_t end = draw_pending(agpu, agpu->pos_used + n, &pending,\n"
            "                &renderer_dirty);\n"
            "            slock_lock(agpu->lock);\n"
            "            publish(agpu, end - agpu->pos_used, 1);",
            "            slock_lock(agpu->lock);\n"
            "            publish(agpu, n, 1);\n"
            "            slock_unlock(agpu->lock);\n"
            "            uint32_t end = draw_pending(agpu, agpu->pos_used, &pending,\n"
            "                &renderer_dirty);\n"
            "            slock_lock(agpu->lock);\n"
            "            publish(agpu, end - agpu->pos_used, 0);"),
        "idle while pending": ("    if (added == pos) {\n      end = PL_VOUT_END_EMPTY;",
                               "    if (added == pos) {\n      WRPOS(agpu->idle, 1);\n"
                               "      end = PL_VOUT_END_EMPTY;"),
        "finish skipped at a stop": ("  f->ops->finish(end, cmds, words);",
                                     "  if (end == PL_VOUT_END_DONE || end == PL_VOUT_END_EMPTY)\n"
                                     "    f->ops->finish(end, cmds, words);"),
    }

    def test_pending_flip_mutants(self):
        text = (REPO / "components/pcsx/core/plugins/gpulib/gpu_async.c").read_text()
        for name, (old, new) in self.MUTANTS.items():
            with self.subTest(mutant=name):
                self.assertEqual(text.count(old), 1, name)
                with tempfile.TemporaryDirectory() as directory:
                    first = Path(directory)
                    (first / "gpu_async.c").write_text(text.replace(old, new))
                    binary = self.build("gpu_async_mutant", "address,undefined", first)
                    caught = False
                    for case in ("pending", "pending_stress"):
                        try:
                            run = subprocess.run([str(binary), case, *(["3000"] if case != "pending" else [])],
                                                 capture_output=True, text=True, timeout=20)
                            caught |= run.returncode != 0
                        except subprocess.TimeoutExpired:
                            caught = True
                    self.assertTrue(caught, name)

    def test_thread_creation_failure_and_config_restore(self):
        self.run_case("failure")

    def test_stop_drains_before_acknowledgment(self):
        self.run_case("stop")

    def test_gpu_thread_yields_after_unlock(self):
        self.run_case("yield")

    def test_frontend_wait_accounting(self):
        self.run_case("wait")


if __name__ == "__main__":
    unittest.main()
