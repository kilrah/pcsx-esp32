# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

import importlib.util
import io
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]

spec = importlib.util.spec_from_file_location("pc_profile", REPO / "tools/pc-profile.py")
pc_profile = importlib.util.module_from_spec(spec)
spec.loader.exec_module(pc_profile)

HEADERS = {
    "sdkconfig.h": "#define CONFIG_PCSX_PROFILE_PC 1\n"
        "#define CONFIG_PCSX_PROFILE_PC_HZ 1000\n"
        "#define CONFIG_PCSX_PROFILE_PC_CPU1 1\n",
    "esp_err.h": "typedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_FAIL -1\n"
        "#define ESP_ERR_NO_MEM 0x101\n"
        "static inline const char *esp_err_to_name(esp_err_t e) { return \"error\"; }\n",
    "esp_log.h": "void mock_log(const char *format, ...);\n"
        "#define ESP_LOGI(tag, ...) mock_log(__VA_ARGS__)\n"
        "#define ESP_LOGW(tag, ...) mock_log(__VA_ARGS__)\n",
    "esp_heap_caps.h": "#include <stdlib.h>\n#define MALLOC_CAP_SPIRAM 0\n"
        "void *mock_calloc(size_t n, size_t size);\n"
        "#define heap_caps_calloc(n, size, caps) mock_calloc(n, size)\n"
        "#define heap_caps_malloc(size, caps) malloc(size)\n",
    "freertos/FreeRTOS.h": "#include <stdint.h>\n"
        "typedef int BaseType_t;\ntypedef unsigned UBaseType_t;\n"
        "#define pdPASS 1\n#define pdTRUE 1\n#define portMAX_DELAY 0xffffffffu\n"
        "typedef int portMUX_TYPE;\n"
        "#define portMUX_INITIALIZER_UNLOCKED 0\n"
        "#define portENTER_CRITICAL(m) "
        "while (__atomic_exchange_n(m, 1, __ATOMIC_ACQUIRE)) {}\n"
        "#define portEXIT_CRITICAL(m) __atomic_store_n(m, 0, __ATOMIC_RELEASE)\n"
        "#define portENTER_CRITICAL_ISR(m) portENTER_CRITICAL(m)\n"
        "#define portEXIT_CRITICAL_ISR(m) portEXIT_CRITICAL(m)\n",
    "freertos/semphr.h": "typedef int *SemaphoreHandle_t;\n"
        "SemaphoreHandle_t xSemaphoreCreateBinary(void);\n"
        "BaseType_t xSemaphoreGive(SemaphoreHandle_t s);\n"
        "BaseType_t xSemaphoreTake(SemaphoreHandle_t s, uint32_t wait);\n"
        "void vSemaphoreDelete(SemaphoreHandle_t s);\n",
    "freertos/task.h": "typedef void *TaskHandle_t;\n"
        "typedef void (*TaskFunction_t)(void *);\n"
        "BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, "
        "uint32_t stack, void *arg, UBaseType_t prio, TaskHandle_t *handle, BaseType_t core);\n"
        "static inline TaskHandle_t xTaskGetCurrentTaskHandle(void) { return (void *)1; }\n"
        "static inline UBaseType_t uxTaskPriorityGet(TaskHandle_t t) { return 5; }\n"
        "static inline void vTaskDelete(TaskHandle_t t) {}\n",
    "soc/soc.h": "#include <stdint.h>\nextern uint32_t mock_pc[2];\n"
        "#define REG_READ(reg) mock_pc[reg]\n"
        "#define SOC_EXTRAM_LOW 0x48000000u\n#define SOC_EXTRAM_HIGH 0x4c000000u\n",
    "soc/assist_debug_reg.h": "#define ASSIST_DEBUG_CORE_0_RCD_PDEBUGPC_REG 0\n"
        "#define ASSIST_DEBUG_CORE_1_RCD_PDEBUGPC_REG 1\n",
    "driver/gptimer.h": "#include <stdbool.h>\n#include <stdint.h>\n#include \"esp_err.h\"\n"
        "typedef struct gptimer *gptimer_handle_t;\n"
        "typedef struct { int clk_src, direction; uint32_t resolution_hz; } gptimer_config_t;\n"
        "#define GPTIMER_CLK_SRC_DEFAULT 0\n#define GPTIMER_COUNT_UP 0\n"
        "typedef struct { uint64_t alarm_count, reload_count; "
        "struct { uint32_t auto_reload_on_alarm : 1; } flags; } gptimer_alarm_config_t;\n"
        "typedef struct { uint64_t count_value, alarm_value; } gptimer_alarm_event_data_t;\n"
        "typedef bool (*gptimer_alarm_cb_t)(gptimer_handle_t, "
        "const gptimer_alarm_event_data_t *, void *);\n"
        "typedef struct { gptimer_alarm_cb_t on_alarm; } gptimer_event_callbacks_t;\n"
        "esp_err_t gptimer_new_timer(const gptimer_config_t *, gptimer_handle_t *);\n"
        "esp_err_t gptimer_del_timer(gptimer_handle_t);\n"
        "esp_err_t gptimer_set_alarm_action(gptimer_handle_t, const gptimer_alarm_config_t *);\n"
        "esp_err_t gptimer_register_event_callbacks(gptimer_handle_t, "
        "const gptimer_event_callbacks_t *, void *);\n"
        "esp_err_t gptimer_enable(gptimer_handle_t);\n"
        "esp_err_t gptimer_set_raw_count(gptimer_handle_t, uint64_t);\n"
        "esp_err_t gptimer_start(gptimer_handle_t);\n"
        "esp_err_t gptimer_stop(gptimer_handle_t);\n",
}

MAP = """\
Memory Configuration

 .text.gteRTPS  0x48001000      0x100 esp-idf/pcsx/libpcsx.a(gte.c.obj)
                0x48001000                gteRTPS
                0x48001080                gteNCLIP
 .text.spu_render
                0x48002000       0x80 esp-idf/pcsx/libpcsx.a(spu.c.obj)
                0x48002000                do_samples
 *libfreertos.a:tasks.*(.text .text.prvIdleTask)
 .text.esp_cpu_wait_for_intr
                0x4ff40000       0x10 esp-idf/esp_hw_support/libesp_hw_support.a(cpu.c.obj)
                0x4ff40000                esp_cpu_wait_for_intr
 .text.retro_run
                0x48003000       0x40 esp-idf/main/libmain.a(pcsx_vout.c.obj)
                0x48003000                vout_flip
 .text.memcpy   0x48004000       0x40 /x/libc.a(libc_a-memcpy.o)
                0x48004000                memcpy
 .data.x        0x00000000       0x10 esp-idf/pcsx/libpcsx.a(gte.c.obj)
 .text.do_samples_gauss.constprop.0
                0x48005000       0x40 esp-idf/pcsx/libpcsx.a(spu.c.obj)
 .text.write_chain.part.0
                0x48005040       0x40 esp-idf/pcsx/libpcsx.a(psxbios.c.obj)
 .iram1.3       0x4ff41000       0x20 esp-idf/esp_timer/libesp_timer.a(timer.c.obj)
 .text.console_write
                0x48006000       0x20 esp-idf/esp_stdio/libesp_stdio.a(stdio_vfs.c.obj)
                0x48006000                console_write
 .text.console_write
                0x48006020       0x20 esp-idf/p4_nano/libp4_nano.a(p4_nano_console.c.obj)
                0x48006020                console_write
 .text          0x48007000       0x40 esp-idf/pcsx/libpcsx.a(cspace_rgb565_esp_pie.S.obj)
                0x48007000                cspace_rgb565_pie
 .debug_aranges
                0x000000f0       0x20 esp-idf/efuse/libefuse.a(esp_efuse_api.c.obj)
 .rodata.table  0x48008000       0x40 esp-idf/pcsx/libpcsx.a(gte.c.obj)
 .exception_vectors.text
                0x4ff3f000      0x100 esp-idf/riscv/libriscv.a(vectors.S.obj)
 .text          0x48009000       0x1c esp-idf/pcsx/libpcsx.a(vram_copy48_esp_pie.S.obj)
                0x48009000                vram_copy48_esp_pie
"""

LOG = """\
I (100) pcsx_profile: 1000-2000 PC cpu0 period_us=1003 samples=20 generated=8 zero=1 lost=1 pcs=5
I (100) pcsx_profile: 1000-2000 PCS cpu0 48001010:4 48001090:2 48002004:1 4ff40004:2
\x1b[0;32mI (100) pcsx_profile: 1000-2000 PCS cpu0 4fc00010:1\x1b[0m
I (101) pcsx_profile: 1000-2000 PC cpu1 period_us=1003 samples=2 generated=0 zero=0 lost=0 pcs=2
I (101) pcsx_profile: 1000-2000 PCS cpu1 48003004:1 48004000:1
"""


class PcSampleTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_sampler(self):
        self.run_sampler("address,undefined")

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_sampler_threads(self):
        self.run_sampler("thread")

    def run_sampler(self, sanitizer):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in HEADERS.items():
                (root / name).parent.mkdir(exist_ok=True)
                (root / name).write_text("#pragma once\n" + text)
            binary = root / "profile_pc_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter", "-fsanitize=" + sanitizer, "-g", "-pthread",
                "-I" + str(root),
                "-I" + str(REPO / "components/pcsx_platform"),
                str(REPO / "tools/tests/profile_pc_test.c"),
                str(REPO / "components/pcsx_platform/pcsx_profile_pc.c"),
                "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True,
                                    timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_map(self):
        code = pc_profile.Map(MAP)
        self.assertEqual(code.lookup(0x48001010)[0], "gteRTPS")
        self.assertEqual(code.lookup(0x48001090)[::2], ("gteNCLIP", 0x48001080))
        self.assertEqual(code.lookup(0x48002004),
                         ("do_samples", "esp-idf/pcsx/libpcsx.a(spu.c.obj)", 0x48002000))
        self.assertEqual(code.lookup(0x48001100), (None, None, None))
        self.assertEqual(code.lookup(0x10), (None, None, None))
        # Sections without symbols keep their full names.
        self.assertEqual(code.lookup(0x48005004)[0], "do_samples_gauss.constprop.0")
        self.assertEqual(code.lookup(0x48005044)[0], "write_chain.part.0")
        self.assertEqual(code.lookup(0x4ff41004)[0], ".iram1.3@4ff41000")
        # Only code sections are ranges.
        self.assertEqual(code.lookup(0x100), (None, None, None))
        self.assertEqual(code.lookup(0x48008004), (None, None, None))
        self.assertEqual(code.lookup(0x4ff3f010)[0], ".exception_vectors.text@4ff3f000")

    def test_parts(self):
        code = pc_profile.Map(MAP)
        part = lambda pc: pc_profile.part_of(pc, *code.lookup(pc)[:2])
        self.assertEqual(part(0x48001010), "gte")
        self.assertEqual(part(0x48002004), "spu")
        self.assertEqual(part(0x4ff40004), "idle")
        self.assertEqual(part(0x48003004), "vout")
        self.assertEqual(part(0x48004000), "libc")
        self.assertEqual(part(0x48007004), "vout")
        self.assertEqual(part(0x48008004), "unknown")
        self.assertEqual(part(0x48009004), "gpu")
        self.assertEqual(part(0x4fc00010), "rom")
        self.assertEqual(part(0x50000000), "unknown")
        for member in ("mdec_rgb24.c", "mdec_rgb24_esp_pie.S", "mdec_run.c"):
            source = f"esp-idf/pcsx/libpcsx.a({member}.obj)"
            self.assertEqual(pc_profile.part_of(0x48009000, "convert", source), "mdec")

    def test_report(self):
        runs = pc_profile.parse_log(LOG.splitlines())
        self.assertEqual(sorted(runs), [("1000-2000", 0), ("1000-2000", 1)])
        run = runs[("1000-2000", 0)]
        self.assertEqual(run["header"]["samples"], 20)
        self.assertEqual(sum(run["pcs"].values()), 10)
        out = io.StringIO()
        pc_profile.report(runs, pc_profile.Map(MAP), 3, out)
        text = out.getvalue()
        self.assertIn("1000-2000 cpu0: 20 samples every 1003 us", text)
        self.assertIn("note: 1 without a PC record, 1 not stored", text)
        self.assertIn("  generated         8   40.0%", text)
        self.assertIn("  gte               6   30.0%", text)
        self.assertIn("  gteRTPS [gte.c.obj]", text)
        self.assertNotIn("incomplete", text)
        # Only three functions are listed.
        self.assertNotIn("do_samples", text.split("1000-2000 cpu1")[0])

    def test_functions(self):
        # Same names in different objects, and sections without symbols,
        # stay apart.
        log = ["I (1) pcsx_profile: PC cpu0 period_us=1000 samples=6 generated=0 "
               "zero=0 lost=0 pcs=6",
               "I (1) pcsx_profile: PCS cpu0 48006004:1 48006024:1 48005004:1 "
               "48005044:1 4ff41004:1 48005008:1"]
        runs = pc_profile.parse_log(log)
        parts, functions, labels = pc_profile.summarize(runs[("", 0)], pc_profile.Map(MAP))
        names = sorted(labels[key][0] for key in functions)
        self.assertEqual(names, [".iram1.3@4ff41000 [timer.c.obj]",
                                 "console_write [p4_nano_console.c.obj]",
                                 "console_write [stdio_vfs.c.obj]",
                                 "do_samples_gauss.constprop.0 [spu.c.obj]",
                                 "write_chain.part.0 [psxbios.c.obj]"])
        self.assertEqual(max(functions.values()), 2)
        self.assertEqual(parts["spu"], 2)
        self.assertEqual(parts["bios"], 1)

    def test_incomplete(self):
        runs = pc_profile.parse_log(LOG.splitlines()[:2])
        out = io.StringIO()
        pc_profile.report(runs, pc_profile.Map(MAP), 25, out)
        self.assertIn("the log is incomplete", out.getvalue())


if __name__ == "__main__":
    unittest.main()
