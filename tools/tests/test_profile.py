# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]

HEADERS = {
    "esp_err.h": "typedef int esp_err_t;\n#define ESP_OK 0\n"
        "#define ESP_ERR_INVALID_SIZE 0x104\n",
    "sdkconfig.h": "#define CONFIG_FREERTOS_RUN_TIME_STATS_USING_ESP_TIMER 1\n"
        "#define CONFIG_PCSX_PROFILE_NO_JSON 1\n"
        "#define CONFIG_PCSX_PROFILE_NO_DISC 1\n"
        "extern const char *mock_frames;\n"
        "#define CONFIG_PCSX_PROFILE_FRAMES mock_frames\n",
    "esp_log.h": "void mock_log(const char *format, ...);\n"
        "#define ESP_LOGI(tag, ...) mock_log(__VA_ARGS__)\n"
        "#define ESP_LOGW(tag, ...) mock_log(__VA_ARGS__)\n",
    "esp_timer.h": "#include <stdint.h>\nextern int64_t mock_time;\n"
        "static inline int64_t esp_timer_get_time(void) { return mock_time; }\n",
    "freertos/FreeRTOS.h": "#include <stdint.h>\n"
        "#define configRUN_TIME_COUNTER_TYPE uint32_t\n"
        "#define configMAX_TASK_NAME_LEN 16\n"
        "typedef unsigned UBaseType_t;\n"
        "typedef int portMUX_TYPE;\n"
        "#define portMUX_INITIALIZER_UNLOCKED 0\n"
        "#define portENTER_CRITICAL(m) "
        "while (__atomic_exchange_n(m, 1, __ATOMIC_ACQUIRE)) {}\n"
        "#define portEXIT_CRITICAL(m) __atomic_store_n(m, 0, __ATOMIC_RELEASE)\n"
        "#define portENTER_CRITICAL_SAFE(m) portENTER_CRITICAL(m)\n"
        "#define portEXIT_CRITICAL_SAFE(m) portEXIT_CRITICAL(m)\n",
    "freertos/task.h": "extern uint32_t mock_idle[];\n"
        "static inline uint32_t ulTaskGetIdleRunTimeCounterForCore(unsigned core) "
        "{ return mock_idle[core]; }\n"
        "typedef void *TaskHandle_t;\n"
        "typedef struct { TaskHandle_t xHandle; const char *pcTaskName; "
        "UBaseType_t xTaskNumber; uint32_t ulRunTimeCounter; } TaskStatus_t;\n"
        "UBaseType_t uxTaskGetSystemState(TaskStatus_t *tasks, UBaseType_t size, "
        "uint32_t *total);\n",
    "esp_heap_caps.h": "",
    "esp_psram.h": "",
}


# The progress record's writer and reader, cut out by name. Each store of
# the writer may be followed by a reader on the same core that runs when
# interrupts are not masked.
PREEMPT = """#include <assert.h>
#include <stdint.h>
#include <stdio.h>
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
static int masked, pending, reads, points;
static void dispatch(void);
static void preempt(void) { points++; pending = 1; dispatch(); }
#define portENTER_CRITICAL(m) do { assert(!masked && !*(m)); masked = *(m) = 1; } while (0)
#define portEXIT_CRITICAL(m) do { assert(masked && *(m)); masked = *(m) = 0; dispatch(); } while (0)
@PROFILE@
static void dispatch(void)
{
    if (!pending || masked)
        return;
    pending = 0;
    int64_t us;
    uint32_t count;
    assert(pcsx_profile_progress(&us, &count) == 7 && us == INT64_C(0x100000005)
            && count == 13);
    reads++;
}

int main(void)
{
    progress_write(7, INT64_C(0x100000005), 13);
    assert(points >= 3 && reads == 1 && !masked && !pending);
    puts("PASS");
    return 0;
}
"""


class ProfileTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_frame_ranges(self):
        for cores in (1, 2):
            with self.subTest(cores=cores):
                self.run_profile(cores, "address,undefined")

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_frame_range_threads(self):
        self.run_profile(2, "thread")

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_frame_range_pc_samples(self):
        self.run_profile(2, "address,undefined", ["-DCONFIG_PCSX_PROFILE_PC=1"])

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_progress_same_core_reader(self):
        source = (REPO / "components/pcsx_platform/pcsx_profile.c").read_text()
        start = source.index("/* Written by the frontend task only")
        decl = source[start:source.index("static uint32_t skipped_frames;", start)]
        start = source.index("static void progress_write(")
        code = source[start:source.index("void pcsx_profile_interrupted(", start)]
        code = re.sub(r"(\n\s*progress_\w+ = [^;]*;)", r"\1\n    preempt();", code)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "preempt_test.c").write_text(PREEMPT.replace("@PROFILE@", decl + code))
            binary = root / "preempt_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=c11", "-Wall", "-Wextra", "-Werror", "-g",
                str(root / "preempt_test.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS", result.stdout)

    def run_profile(self, cores, sanitizer, defines=()):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in HEADERS.items():
                (root / name).parent.mkdir(exist_ok=True)
                (root / name).write_text("#pragma once\n" + text)
            binary = root / "profile_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter", "-fsanitize=" + sanitizer, "-g",
                "-DportNUM_PROCESSORS=%d" % cores, "-pthread", *defines,
                "-I" + str(root),
                "-I" + str(REPO / "components/pcsx_platform"),
                "-I" + str(REPO / "components/pcsx_platform/include"),
                str(REPO / "tools/tests/profile_test.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True,
                                    timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
