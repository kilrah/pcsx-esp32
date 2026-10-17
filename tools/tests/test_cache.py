# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
CHOICES = ("OFF", "RAM", "RAM_VRAM", "PSRAM", "PSRAM_NO_VRAM")

HEADERS = {
    "esp_err.h": "typedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_ERR_TIMEOUT 0x107\n",
    "esp_log.h": "#define ESP_LOGI(tag, ...) ((void)0)\n#define ESP_LOGW(tag, ...) ((void)0)\n",
    "esp_psram.h": "#include <stddef.h>\n"
        "static inline size_t esp_psram_get_size(void) { return 32u << 20; }\n",
    "esp_timer.h": "#include <stdint.h>\n"
        "static inline int64_t esp_timer_get_time(void) { static int64_t t; return t++; }\n",
    "esp_cache.h": "#include <stddef.h>\n#define ESP_CACHE_MSYNC_FLAG_DIR_M2C 2\n"
        "int esp_cache_msync(void *addr, size_t size, int flags);\n",
    "freertos/FreeRTOS.h": "typedef int portMUX_TYPE;\n#define portMUX_INITIALIZER_UNLOCKED 0\n"
        "#define portENTER_CRITICAL(l) ((void)(l))\n#define portEXIT_CRITICAL(l) ((void)(l))\n",
    "soc/soc.h": "#define BIT(n) (1u << (n))\n",
    "soc/ext_mem_defs.h": "#define SOC_DRAM_PSRAM_ADDRESS_LOW 0x48000000u\n",
    "soc/cache_reg.h": "#include <stdint.h>\n#include \"soc/soc.h\"\n"
        "extern uint32_t mock_regs[16];\nuint32_t mock_reg_read(uint32_t reg);\n"
        "#define REG_WRITE(r, v) (mock_regs[r] = (v))\n#define REG_READ(r) mock_reg_read(r)\n"
        "#define CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG 0\n"
        "#define CACHE_L1_DCACHE_AUTOLOAD_SCT0_ADDR_REG 1\n"
        "#define CACHE_L1_DCACHE_AUTOLOAD_SCT0_SIZE_REG 2\n"
        "#define CACHE_L1_DCACHE_AUTOLOAD_SCT1_ADDR_REG 3\n"
        "#define CACHE_L1_DCACHE_AUTOLOAD_SCT1_SIZE_REG 4\n"
        "#define CACHE_L1_DCACHE_AUTOLOAD_ENA BIT(0)\n"
        "#define CACHE_L1_DCACHE_AUTOLOAD_DONE BIT(1)\n"
        "#define CACHE_L1_DCACHE_AUTOLOAD_TRIGGER_MODE_S 3\n"
        "#define CACHE_L1_DCACHE_AUTOLOAD_SCT0_ENA BIT(8)\n"
        "#define CACHE_L1_DCACHE_AUTOLOAD_SCT1_ENA BIT(9)\n",
}


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class CacheTest(unittest.TestCase):
    def test_autoload_areas_and_pauses(self):
        cases = [(area, choice, 0) for area, choice in enumerate(CHOICES)] + [(3, "PSRAM", 1)]
        for area, choice, miss in cases:
            with self.subTest(choice=choice, miss=miss), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                headers = dict(HEADERS)
                headers["sdkconfig.h"] = f"#define CONFIG_PCSX_P4_DCACHE_AUTOLOAD_{choice} 1\n" + (
                    "#define CONFIG_PCSX_P4_DCACHE_AUTOLOAD_MISS_ONLY 1\n" if miss else "")
                for name, text in headers.items():
                    (root / name).parent.mkdir(exist_ok=True)
                    (root / name).write_text("#pragma once\n" + text)
                binary = root / "cache_test"
                build = subprocess.run([
                    shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "-fsanitize=address,undefined", "-g",
                    f"-DAREA={area}", f"-DMISS={miss}", "-I" + str(root),
                    "-I" + str(REPO / "boards/p4_nano"),
                    "-I" + str(REPO / "boards/p4_nano/include"),
                    "-I" + str(REPO / "components/pcsx_platform/include"),
                    str(REPO / "tools/tests/cache_test.c"), "-o", str(binary),
                ], capture_output=True, text=True)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                result = subprocess.run([str(binary)], capture_output=True, text=True,
                                        timeout=60)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
