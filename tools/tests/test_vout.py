# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
HEADERS = {
    "sdkconfig.h": "#define CONFIG_PCSX_GPU_THREAD 1\n#define CONFIG_PCSX_GPU_THREAD_VOUT 1\n#define CONFIG_PCSX_VIDEO_RGB565 1\n"
        "#define CONFIG_PCSX_VIDEO_OUTPUT 1\n",
    "esp_err.h": "typedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_ERR_INVALID_ARG 0x102\n",
    "esp_cpu.h": "",
    "esp_log.h": "#define ESP_LOGI(...) ((void)0)\n#define ESP_LOGW(...) ((void)0)\n",
    "esp_attr.h": "#define EXT_RAM_BSS_ATTR\n",
    # tasks, notifications and binary semaphores of vout_test.c (pthreads)
    "freertos/FreeRTOS.h": "#include <stdint.h>\ntypedef int BaseType_t;\ntypedef unsigned UBaseType_t;\n"
        "typedef uint32_t TickType_t;\n#define pdTRUE 1\n#define pdFALSE 0\n#define pdPASS 1\n"
        "#define portMAX_DELAY 0xffffffffu\n#define tskIDLE_PRIORITY 0\n",
    "freertos/task.h": "#include \"freertos/FreeRTOS.h\"\ntypedef void *TaskHandle_t;\n"
        "BaseType_t xTaskCreatePinnedToCore(void (*fn)(void *), const char *name, uint32_t stack,\n"
        "    void *arg, UBaseType_t prio, TaskHandle_t *out, BaseType_t core);\n"
        "void xTaskNotifyGive(TaskHandle_t t);\nuint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t ticks);\n",
    "freertos/semphr.h": "#include \"freertos/FreeRTOS.h\"\ntypedef void *SemaphoreHandle_t;\n"
        "SemaphoreHandle_t xSemaphoreCreateBinary(void);\n"
        "BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks);\n"
        "BaseType_t xSemaphoreGive(SemaphoreHandle_t s);\nvoid vSemaphoreDelete(SemaphoreHandle_t s);\n",
    "esp_timer.h": "#include <stdint.h>\nextern int64_t mock_time;\n"
        "static inline int64_t esp_timer_get_time(void) { return mock_time; }\n",
}


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class VoutTest(unittest.TestCase):
    def build_and_run(self, source, *sources, defines=(), files=None, fail=False):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            # sources that shadow the repository's (mutants)
            for name, text in (files or {}).items():
                (root / name).write_text(text)
            for name, text in HEADERS.items():
                (root / name).parent.mkdir(exist_ok=True)
                (root / name).write_text("#pragma once\n" + text)
            binary = root / "test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter", "-fsanitize=address,undefined", "-g", "-pthread",
                "-I" + str(root), "-I" + str(REPO / "main"),
                "-I" + str(REPO / "boards/p4_nano"), "-I" + str(REPO / "components/p4_shared"),
                "-I" + str(REPO / "components/p4_shared/include"),
                "-I" + str(REPO / "components/pcsx_platform/include"),
                "-I" + str(REPO / "components/pcsx/core/frontend"),
                "-I" + str(REPO / "components/pcsx/core/plugins/gpulib"),
                "-I" + str(REPO / "components/pcsx/core/include"),
                "-I" + str(REPO / "components/pcsx/pie"),
                "-DUSE_ASYNC_GPU", "-DHAVE_bgr555_to_rgb565", *defines,
                str(REPO / "tools/tests" / source),
                *(str(REPO / path) for path in sources), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True)
            if fail:
                self.assertNotEqual(result.returncode, 0, result.stdout)
            else:
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            return result.stdout

    def test_conversion_layout(self):
        # Plain 1024-halfword rows, as vout_test.c lays out VRAM; pending Bob
        # fields through the CPU0 flip helper (a second thread)
        out = self.build_and_run("vout_test.c", "components/pcsx/core/frontend/cspace.c",
            "components/pcsx/cspace/cspace_rgb565.c", "main/pcsx_gpu_limit.c",
            defines=("-DCONFIG_FREERTOS_GENERATE_RUN_TIME_STATS=1", "-DPCSX_VRAM_STRIDE=1024"))
        self.assertIn("flip helper on", out)

    def test_conversion_layout_without_helper(self):
        # The same when the helper task cannot be created: the GPU thread
        # starts and finishes the convert itself
        out = self.build_and_run("vout_test.c", "components/pcsx/core/frontend/cspace.c",
            "components/pcsx/cspace/cspace_rgb565.c", "main/pcsx_gpu_limit.c",
            defines=("-DCONFIG_FREERTOS_GENERATE_RUN_TIME_STATS=1", "-DPCSX_VRAM_STRIDE=1024",
                     "-DVOUT_TEST_NO_HELPER=1"))
        self.assertIn("flip helper off", out)

    def rows_hash(self, stride):
        defines = ["-DCONFIG_FREERTOS_GENERATE_RUN_TIME_STATS=1", "-DPCSX_VRAM_STRIDE=%d" % stride]
        return self.build_and_run("vout_rows_test.c", "components/pcsx/core/frontend/cspace.c",
            "components/pcsx/cspace/cspace_rgb565.c", "main/pcsx_gpu_limit.c",
            defines=defines)

    def test_conversion_past_row_end(self):
        # Lines past the end of a row read the next row in both layouts,
        # 24-bit pixels across the end included.
        unpadded, padded = self.rows_hash(1024), self.rows_hash(1056)
        self.assertIn("vout rows 4928 cases", unpadded)
        self.assertEqual(unpadded, padded)

    def flip_hash(self, stride):
        # vout_flip() and the line helper before it, from libretro.c
        text = (REPO / "components/pcsx/core/frontend/libretro.c").read_text()
        start = text.index("#ifdef PCSX_VRAM_STRIDE\n#if __has_include(\"esp_attr.h\")")
        end = text.index("   pl_rearmed_cbs.flip_cnt++;\n}\n", start) + len("   pl_rearmed_cbs.flip_cnt++;\n}\n")
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "vout_flip.inc").write_text(text[start:end])
            defines = ["-DPCSX_VRAM_STRIDE=%d" % stride] if stride != 1024 else []
            binary = root / "test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter", "-Wno-unused-function",
                "-fsanitize=address,undefined", "-g", *defines,
                "-I" + str(root), "-I" + str(REPO / "components/pcsx/core/frontend"),
                "-I" + str(REPO / "components/pcsx/core/include"),
                "-I" + str(REPO / "components/pcsx/pie"), "-DHAVE_bgr555_to_rgb565",
                str(REPO / "tools/tests/vout_flip_test.c"),
                str(REPO / "components/pcsx/core/frontend/cspace.c"),
                str(REPO / "components/pcsx/cspace/cspace_rgb565.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            return result.stdout

    def test_libretro_flip_past_row_end(self):
        unpadded, padded = self.flip_hash(1024), self.flip_hash(1056)
        self.assertIn("vout_flip 1008 cases", unpadded)
        self.assertEqual(unpadded, padded)

    def test_gpu_limit(self):
        self.build_and_run("gpu_limit_test.c")

    def test_pace(self):
        self.build_and_run("pace_test.c")

    def test_pace_mutants(self):
        # Each change of the hold rule fails a step or the closed loop of pace_test.c
        text = (REPO / "main/pcsx_pace.c").read_text()
        mutants = {
            "no margin": ("slack - params->margin_us : 0;", "slack : 0;"),
            "last frame only": ("median3(last, pace->slack[0], pace->slack[1]);", "median3(last, last, last);"),
            "slacks not shifted": ("    pace->slack[1] = pace->slack[0];\n", ""),
            "slacks kept by a reset": ("    pace->slack[0] = pace->slack[1] = 0;\n", ""),
            "no cut when nearly late": ("next = next > cut ? next - cut : 0;", "(void)cut;"),
            "no cap": ("        next = params->cap_us;", ""),
            "sleeps under the least": ("        next = 0;\n    pace->hold", "        next = next;\n    pace->hold"),
            "gate ignored": ("    if (!gate)\n", "    if (0)\n"),
            "oversleep counted": ("uint32_t asked = held < hold ? held : hold;", "uint32_t asked = held;"),
            "late frames ignored": ("    if (asked && idle >= PCSX_PACE_LATE_MIN_US)\n    {", "    if (0)\n    {"),
            "learns without a hold": ("    if (asked && idle >= PCSX_PACE_LATE_MIN_US)", "    if (idle >= PCSX_PACE_LATE_MIN_US)"),
            "no release": ("    if (pace->unheld >= PCSX_PACE_RELEASE)\n        pace->ceiling = UINT32_MAX;\n", ""),
            "no late threshold": ("    if (asked && idle >= PCSX_PACE_LATE_MIN_US)\n    {", "    if (asked && idle)\n    {"),
            "no ceiling": ("    if (pace->ceiled)\n        next = pace->ceiling;\n", ""),
            "ceiling never rises": ("        pace->ceiling += params->margin_us / 32 ? params->margin_us / 32 : 1;",
                                    "        pace->ceiling += 0;"),
            "no least rise": ("params->margin_us / 32 ? params->margin_us / 32 : 1;", "params->margin_us / 32;"),
            "ceiling kept by a reset": ("    pace->ceiling = UINT32_MAX;\n    pace->ceiled = false;\n", "    pace->ceiled = false;\n"),
        }
        for name, (old, new) in mutants.items():
            with self.subTest(mutant=name):
                self.assertIn(old, text)
                self.build_and_run("pace_test.c", files={"pcsx_pace.c": text.replace(old, new, 1)}, fail=True)

    def test_bgr555_to_rgb565(self):
        self.build_and_run("cspace_test.c", "components/pcsx/cspace/cspace_rgb565.c")

    def test_bgr555_to_rgb565_esp_pie_path(self):
        stdout = self.build_and_run("cspace_test.c", "components/pcsx/cspace/cspace_rgb565.c",
            defines=("-DPCSX_CSPACE_ESP_PIE",))
        self.assertIn("PIE check passed", stdout)

    def test_bgr555_to_rgb565_esp_pie_cfg(self):
        # Kernels that keep the caller's rounding mode or do not write CFG
        # back fail the check; C converts.
        for broken, log in ((1, "mode 1 pixel"), (2, "mode 1: CFG changed")):
            with self.subTest(broken=broken):
                stdout = self.build_and_run("cspace_test.c",
                    "components/pcsx/cspace/cspace_rgb565.c",
                    defines=("-DPCSX_CSPACE_ESP_PIE", "-DCFG_BROKEN=%d" % broken))
                self.assertIn(log, stdout)

    def test_source_buffer_states(self):
        self.build_and_run("frames_test.c")


if __name__ == "__main__":
    unittest.main()
