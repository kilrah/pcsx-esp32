# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]

HEADERS = {
    "sdkconfig.h": "",
    "esp_attr.h": "#define IRAM_ATTR\n",
    "esp_cpu.h": "extern int mock_stalled;\n"
        "static inline int esp_cpu_get_core_id(void) { return 0; }\n"
        "static inline void esp_cpu_stall(int core) { mock_stalled |= 1 << core; }\n",
    "esp32p4/rom/cache.h": "#include <stdint.h>\n#define CACHE_MAP_L1_DCACHE 4\n"
        "int Cache_WriteBack_All(uint32_t map);\n",
    "hal/wdt_hal.h": "#include <stdbool.h>\n#include <stdint.h>\n"
        "typedef enum { WDT_MWDT0, WDT_MWDT1, WDT_RWDT } wdt_inst_t;\n"
        "typedef enum { WDT_STAGE0 } wdt_stage_t;\n"
        "typedef enum { WDT_STAGE_ACTION_RESET_SYSTEM = 3, WDT_STAGE_ACTION_RESET_RTC = 4 }"
        " wdt_stage_action_t;\n"
        "typedef struct { wdt_inst_t inst; } wdt_hal_context_t;\n"
        "static inline void wdt_hal_init(wdt_hal_context_t *h, wdt_inst_t i, uint32_t p, "
        "bool e) { h->inst = i; }\n"
        "static inline void wdt_hal_write_protect_disable(wdt_hal_context_t *h) {}\n"
        "static inline void wdt_hal_write_protect_enable(wdt_hal_context_t *h) {}\n"
        "void wdt_hal_config_stage(wdt_hal_context_t *h, wdt_stage_t s, uint32_t t, "
        "wdt_stage_action_t a);\nvoid wdt_hal_enable(wdt_hal_context_t *h);\n",
    "riscv/rv_utils.h": "static inline void rv_utils_intr_global_disable(void) {}\n",
    "soc/cache_reg.h": "#include <stdint.h>\nextern uint32_t mock_regs[8];\n"
        "uint32_t mock_reg_read(uint32_t reg);\n"
        "#define REG_READ(r) mock_reg_read(r)\n#define REG_CLR_BIT(r, b) (mock_regs[r] &= ~(b))\n"
        "#define CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG 0\n#define CACHE_SYNC_CTRL_REG 1\n"
        "#define CACHE_L1_DCACHE_AUTOLOAD_ENA (1u << 0)\n"
        "#define CACHE_L1_DCACHE_AUTOLOAD_DONE (1u << 1)\n#define CACHE_SYNC_DONE (1u << 4)\n",
    "soc/rtc.h": "#include <stdint.h>\n#define MOCK_SLOW_HZ 136000\n"
        "static inline uint32_t rtc_clk_slow_freq_get_hz(void) { return MOCK_SLOW_HZ; }\n",
}


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class RestartTest(unittest.TestCase):
    def test_full_reset(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in HEADERS.items():
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_text("#pragma once\n" + text)
            binary = root / "restart_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter", "-fsanitize=address,undefined", "-g",
                "-I" + str(root), "-I" + str(REPO / "boards/p4_nano"), "-I" + str(REPO / "components/p4_shared"),
                str(REPO / "tools/tests/restart_test.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            for case in ("0", "1", "2"):
                with self.subTest(case=case):
                    result = subprocess.run([str(binary), case], capture_output=True,
                                            text=True, timeout=60)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
