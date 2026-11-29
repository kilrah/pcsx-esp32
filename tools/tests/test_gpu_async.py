# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
FLIP_HEADER = REPO / "components/pcsx/core/frontend/plugin_lib.h"
FLIP_FLAGS = ["-DPCSX_PENDING_FLIP"] if "struct pl_vout_async {" in FLIP_HEADER.read_text() else []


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
    def build(cls, name, sanitize):
        binary = cls.root / name
        build = subprocess.run([
            shutil.which("cc"), "-std=gnu11", "-O2", "-g", "-pthread",
            "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
            # Known upstream warnings, as in components/pcsx/CMakeLists.txt
            "-Wno-error=empty-body", "-Wno-error=implicit-fallthrough",
            "-Wno-unused-variable", "-Wno-sign-compare",
            "-fsanitize=" + sanitize, "-DUSE_ASYNC_GPU", *FLIP_FLAGS,
            # GCC 16 warns that ThreadSanitizer does not model atomic_thread_fence
            *(["-Wno-error=tsan"] if sanitize == "thread" and TSAN_WARNING else []),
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
            *(["-DUSE_ASYNC_GPU"] if thread else []), *FLIP_FLAGS,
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
