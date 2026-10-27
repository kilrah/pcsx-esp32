# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import importlib.util
import re
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import patch


REPO = Path(__file__).resolve().parents[2]
CORE = REPO / "components/pcsx/core"
MINIZ = CORE / "deps/libchdr/deps/miniz-3.1.2"
# As in the ROM build; the rest leaves out what the test does not use.
MINIZ_DEFINES = ["-DTDEFL_LESS_MEMORY=1", "-DMINIZ_NO_STDIO", "-DMINIZ_NO_ARCHIVE_APIS",
                 "-DMINIZ_NO_TIME"]
HEADERS = {
    "esp_err.h": """
#include <assert.h>
typedef int esp_err_t;
enum { ESP_OK, ESP_FAIL, ESP_ERR_NO_MEM, ESP_ERR_INVALID_ARG,
       ESP_ERR_INVALID_SIZE, ESP_ERR_NOT_SUPPORTED, ESP_ERR_NOT_FOUND,
       ESP_ERR_INVALID_RESPONSE, ESP_ERR_INVALID_STATE };
#define ESP_ERROR_CHECK(x) assert((x) == ESP_OK)
static inline const char *esp_err_to_name(esp_err_t e) { (void)e; return "error"; }
""",
    "esp_log.h": "#define ESP_LOGI(...) ((void)0)\n#define ESP_LOGW(...) ((void)0)\n"
        "void mock_log(const char *format, ...);\n#define ESP_LOGE(tag, ...) mock_log(__VA_ARGS__)\n",
    "esp_system.h": "void esp_restart(void) __attribute__((noreturn));\n",
    "esp_attr.h": "#define RTC_NOINIT_ATTR\n",
    "esp_heap_caps.h": """
#include <stddef.h>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
void *heap_caps_malloc(size_t n, unsigned caps);
void heap_caps_free(void *p);
""",
    "esp_rom_crc.h": """
#include <stdint.h>
uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *p, uint32_t n);
""",
    "freertos/FreeRTOS.h": "",
    "freertos/task.h": "void vTaskDelay(unsigned ticks);\n",
    "libretro.h": """
#include <stdbool.h>
#include <stddef.h>
size_t retro_serialize_size(void);
bool retro_serialize(void *data, size_t size);
bool retro_unserialize(const void *data, size_t size);
void retro_reset(void);
""",
}


def save_funcs(text):
    """The struct PcsxSaveFuncs declaration, without spaces and with u32 as uint32_t."""
    found = re.search(r"struct PcsxSaveFuncs\s*\{[^}]*\};", text)
    return found and re.sub(r"\s+", "", found.group(0).replace("u32", "uint32_t"))


class StateTest(unittest.TestCase):
    def test_save_funcs_as_the_core(self):
        core = save_funcs((CORE / "libpcsxcore/psxcommon.h").read_text())
        self.assertTrue(core)
        self.assertEqual(save_funcs((REPO / "main/pcsx_state.c").read_text()), core)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_boot_load_after_a_state_restart(self):
        """The frontend's boot load with pcsx_state_restarted() (state_boot_test.c)."""
        frontend = (REPO / "main/pcsx_frontend.c").read_text()
        start = frontend.index("            /* The configured slot, else the auto slot")
        end = frontend.index("            retro_get_system_av_info(&av);", start)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in HEADERS.items():
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_text("#pragma once\n" + text)
            (root / "boot_block.inc").write_text(frontend[start:end])
            binary = root / "state_boot_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-function", "-fsanitize=address,undefined", "-g",
                "-I" + str(root), "-I" + str(REPO / "main"),
                "-I" + str(REPO / "components/pcsx_platform/include"),
                str(REPO / "tools/tests/state_boot_test.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_serial_command(self):
        spec = importlib.util.spec_from_file_location("p4_state", REPO / "tools/p4-state.py")
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)

        class Device:
            written = b""

            def __init__(self, lines):
                self.lines = iter(lines)

            def reset_input_buffer(self):
                pass

            def write(self, data):
                self.written += data
                return len(data)

            def flush(self):
                pass

            def read(self, size):
                return next(self.lines, b"")

        device = Device([b"unrelated\nI (1) pcsx_state: State sa",
                         b"ved: /sdcard/states/ps1/MR.state3\r\n"])
        self.assertIn("MR.state3", module.request(device, "save", 3, 1))
        self.assertEqual(device.written, b"\nsave 3\n")
        for message in (b"State load slot 0 failed: ESP_FAIL\n",
                        b"State request busy\n", b"Guru Meditation Error\n"):
            with self.assertRaises(RuntimeError):
                module.request(Device([message]), "load", 0, 1)
        device = Device([])
        with patch.object(module.time, "monotonic", side_effect=(0, 0, 2)):
            with self.assertRaises(TimeoutError):
                module.request(device, "load", 0, 1)
        self.assertEqual(device.written, b"\nload 0\n")

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    @unittest.skipUnless((MINIZ / "miniz.c").exists(), "libchdr submodule required")
    def test_state_files_and_failures(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in HEADERS.items():
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_text("#pragma once\n" + text)
            source = (REPO / "components/p4_shared/p4_board.c").read_text()
            start = source.index("static esp_err_t game_file_path(")
            end = source.index("\n}\n", source.index("esp_err_t pcsx_board_card_path(")) + 3
            defines = "\n".join(line for line in source.splitlines()
                                if line.startswith(("#define SD_MOUNT_PATH", "#define SD_GAME_DIR",
                                                    "#define SD_STATE_DIR", "#define SD_SAVE_DIR")))
            board = defines + "\n" + source[start:end]
            # The slot files and pictures as the menu reads them
            start = source.index("/* The slot file: slots 1 to 9")
            end = source.index("\n}\n", source.index("const uint8_t *p4_state_picture(")) + 3
            (root / "board_path.h").write_text(board + "\n" + source[start:end])
            source = (CORE / "frontend/libretro.c").read_text()
            start = source.index("size_t retro_serialize_size(void)")
            end = source.index("bool retro_serialize(void *", start)
            (root / "core_save.inc").write_text(source[start:end])
            for flags in (("-fsanitize=address,undefined", "-g"), ("-O2",)):
                binary = root / "state_test"
                miniz = root / "miniz.o"
                build = subprocess.run([
                    shutil.which("cc"), "-std=gnu11", *flags, *MINIZ_DEFINES, "-I" + str(MINIZ),
                    "-c", str(MINIZ / "miniz.c"), "-o", str(miniz),
                ], capture_output=True, text=True)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                build = subprocess.run([
                    shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-variable", *flags, *MINIZ_DEFINES, "-I" + str(root),
                    "-I" + str(REPO / "main"), "-I" + str(MINIZ),
                    "-I" + str(REPO / "components/pcsx_platform/include"),
                    str(REPO / "tools/tests/state_test.c"),
                    str(REPO / "components/pcsx_platform/pcsx_png.c"), str(miniz),
                    "-o", str(binary),
                ], capture_output=True, text=True)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                files = root / ("asan" if "-g" in flags else "optimized")
                files.mkdir()
                result = subprocess.run([str(binary), str(files)], capture_output=True,
                                        text=True, timeout=120)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
