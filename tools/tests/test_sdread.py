# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]

HEADERS = {
    "esp_err.h": "typedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_FAIL -1\n"
        "#define ESP_ERR_NO_MEM 0x101\n#define ESP_ERR_INVALID_STATE 0x103\n"
        "#define ESP_ERR_INVALID_SIZE 0x104\n"
        "#define ESP_ERR_NOT_SUPPORTED 0x106\n#define ESP_ERR_TIMEOUT 0x107\n"
        "#define ESP_ERR_INVALID_RESPONSE 0x108\n#define ESP_ERR_INVALID_CRC 0x109\n"
        "static inline const char *esp_err_to_name(esp_err_t e) { (void)e; return \"\"; }\n",
    "sdmmc_cmd.h": "#include <stddef.h>\n#include \"esp_err.h\"\n"
        "typedef struct { struct { int capacity, sector_size; } csd; } sdmmc_card_t;\n"
        "esp_err_t sdmmc_get_status(sdmmc_card_t *card);\n"
        "esp_err_t sdmmc_read_sectors(sdmmc_card_t *card, void *dst, size_t start, size_t n);\n"
        "esp_err_t sdmmc_write_sectors(sdmmc_card_t *card, const void *src, size_t start,"
        " size_t n);\n",
    "diskio_impl.h": "#include <stdint.h>\ntypedef unsigned char BYTE;\ntypedef unsigned UINT;\n"
        "typedef uint32_t DWORD;\ntypedef uint16_t WORD;\ntypedef BYTE DSTATUS;\n"
        "typedef enum { RES_OK, RES_ERROR, RES_WRPRT, RES_NOTRDY, RES_PARERR } DRESULT;\n"
        "#define STA_NOINIT 1\n#define CTRL_SYNC 0\n#define GET_SECTOR_COUNT 1\n"
        "#define GET_SECTOR_SIZE 2\n#define GET_BLOCK_SIZE 3\n"
        "typedef struct { DSTATUS (*init)(BYTE); DSTATUS (*status)(BYTE);\n"
        " DRESULT (*read)(BYTE, BYTE *, uint32_t, UINT);\n"
        " DRESULT (*write)(BYTE, const BYTE *, uint32_t, UINT);\n"
        " DRESULT (*ioctl)(BYTE, BYTE, void *); } ff_diskio_impl_t;\n"
        "void ff_diskio_register(BYTE pdrv, const ff_diskio_impl_t *impl);\n",
    "diskio_sdmmc.h": "#include \"diskio_impl.h\"\n#include \"sdmmc_cmd.h\"\n"
        "BYTE ff_diskio_get_pdrv_card(const sdmmc_card_t *card);\n",
    "esp_heap_caps.h": "#include <stddef.h>\n"
        "#define MALLOC_CAP_SPIRAM 1\n#define MALLOC_CAP_8BIT 2\n"
        "void *heap_caps_aligned_alloc(size_t alignment, size_t size, unsigned caps);\n"
        "void heap_caps_free(void *p);\n",
    "esp_log.h": "#define ESP_LOGE(tag, ...) ((void)(tag))\n"
        "#define ESP_LOGW(tag, ...) ((void)(tag))\n"
        "#define ESP_LOGI(tag, ...) ((void)(tag))\n",
    "freertos/FreeRTOS.h": "#define portMAX_DELAY 0xffffffffu\n",
    "freertos/semphr.h": "typedef void *SemaphoreHandle_t;\n"
        "SemaphoreHandle_t xSemaphoreCreateMutex(void);\n"
        "int xSemaphoreTake(SemaphoreHandle_t mutex, unsigned ticks);\n"
        "int xSemaphoreGive(SemaphoreHandle_t mutex);\n"
        "void vSemaphoreDelete(SemaphoreHandle_t mutex);\n",
    "freertos/task.h": "#include <stdint.h>\ntypedef void *TaskHandle_t;\n"
        "#define pdTRUE 1\n#define pdPASS 1\n#define tskIDLE_PRIORITY 0\n"
        "int xTaskCreatePinnedToCoreWithCaps(void (*fn)(void *), const char *name, unsigned stack,"
        " void *arg, unsigned priority, TaskHandle_t *task, int core, unsigned caps);\n"
        "void xTaskNotifyGive(TaskHandle_t task);\n"
        "uint32_t ulTaskNotifyTake(int clear, unsigned ticks);\n",
}


class SdReadTest(unittest.TestCase):
    def test_card_ready_after_the_cache(self):
        # The cache replaces the disk functions without a lock; console
        # commands use the card only once it is marked ready (console_test).
        board = (REPO / "components/p4_shared/p4_board.c").read_text()

        def body(signature):
            text = board[board.index(signature):]
            return text[:text.index("\n}\n")]

        self.assertIn("p4_sdread_init(card, sd_recover)", body("static esp_err_t sd_mount(void)"))
        start = body("static esp_err_t sd_start(void)")
        self.assertGreater(start.index("atomic_store_explicit(&sd_ready, true, memory_order_release);"),
                           start.index("p4_sd_mount(&ops);"))
        self.assertEqual(board.count("&sd_ready, true"), 1)
        # The speaker starts once, after the boot mount and before the
        # console, so a later "sd retry" never runs its setup beside console
        # commands; settings_test checks that settings need a mounted card.
        init = body("esp_err_t pcsx_board_init(void)")
        self.assertEqual(board.count("p4_audio_init();"), 1)
        self.assertLess(init.index("sd_start();"), init.index("p4_audio_init();"))
        self.assertLess(init.index("p4_audio_init();"), init.index("p4_console_start();"))
        self.assertEqual(board.count("p4_console_start();"), 1)
        self.assertIn("wait_for_card();", body("esp_err_t pcsx_board_connect("))
        # "sd retry" mounts again only when nothing stayed registered
        # (sdmount_test has the error set); otherwise it asks for a restart.
        command = body("void p4_sd_command(const char *args)")
        self.assertLess(command.index("!p4_sd_can_remount(error)"),
                        command.index("xSemaphoreGive(sd_retry);"))
        wait = body("static void wait_for_card(void)")
        self.assertIn('remount ? "Console: sd retry" : "Restart the board"', wait)
        # The mount owner checks again: a request queued during an attempt
        # that ended in such a failure does not mount.
        self.assertIn("if (remount)\n            sd_start();", wait)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_mount_retry(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in HEADERS.items():
                (root / name).parent.mkdir(exist_ok=True)
                (root / name).write_text("#pragma once\n" + text)
            binary = root / "sdmount_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
                "-I" + str(root), "-I" + str(REPO / "components/p4_shared/include"),
                str(REPO / "tools/tests/sdmount_test.c"),
                str(REPO / "components/p4_shared/p4_sdmount.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS", result.stdout)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_waiting_screen(self):
        # The board's own functions, cut out by name, in sdwait_test.c
        board = (REPO / "components/p4_shared/p4_board.c").read_text()

        def function(signature):
            text = board[board.index(signature):]
            return text[:text.index("\n}\n") + 3]

        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in HEADERS.items():
                (root / name).parent.mkdir(exist_ok=True)
                (root / name).write_text("#pragma once\n" + text)
            (root / "sdwait_board.c").write_text("\n".join(function(signature) for signature in (
                "bool p4_sd_ready(void)", "void p4_sd_command(const char *args)",
                "static void wait_for_card(void)")))
            binary = root / "sdwait_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
                "-I" + str(root), "-I" + str(REPO / "components/p4_shared/include"),
                str(REPO / "tools/tests/sdwait_test.c"),
                str(REPO / "components/p4_shared/p4_sdmount.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS", result.stdout)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_recover(self):
        # The board's sd_recover(), cut out by name, on a fake IDF host
        board = (REPO / "components/p4_shared/p4_board.c").read_text()
        text = board[board.index("static esp_err_t sd_recover(sdmmc_card_t *sd_card)"):]
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "sdrecover_board.c").write_text(text[:text.index("\n}\n") + 3])
            binary = root / "sdrecover_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-function", "-fsanitize=address,undefined",
                "-fno-sanitize-recover=all", "-g", "-I" + str(root),
                str(REPO / "tools/tests/sdrecover_test.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS", result.stdout)

    def test_fast_seek(self):
        # Disc images are opened read-only (fopen "rb"), which IDF gives a
        # cluster map; without it a far seek walks the FAT chain on CPU0.
        defaults = (REPO / "sdkconfig.p4_nano.defaults").read_text().splitlines()
        self.assertIn("CONFIG_FATFS_USE_FASTSEEK=y", defaults)
        self.assertIn("CONFIG_FATFS_FAST_SEEK_BUFFER_SIZE=256", defaults)
        file = (REPO / "components/p4_shared/p4_file.c").read_text()
        self.assertIn('fopen(path, "rb")', file)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_power_gate_configured_once(self):
        # Each gpio_config() of an output reserves the pin again, and IDF
        # warns of a conflict; the gate is configured on its first use only.
        board = (REPO / "boards/p4_nano/p4_nano_board.c").read_text()
        text = board[board.index("void p4_board_sd_power(bool on)"):]
        power = text[:text.index("\n}\n") + 3]
        harness = """#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
typedef int esp_err_t;
#define ESP_OK 0
#define GPIO_NUM_45 45
#define GPIO_MODE_OUTPUT 2
#define SD_POWER_GATE GPIO_NUM_45
typedef struct { uint64_t pin_bit_mask; int mode; } gpio_config_t;
static int configs, fail_first, level = -1, configured_level = -1;
static esp_err_t gpio_config(const gpio_config_t *config)
{
    if (config->pin_bit_mask != 1ULL << 45 || config->mode != GPIO_MODE_OUTPUT)
        return -1;
    if (!configs++)
        configured_level = level;
    return fail_first && configs == 1 ? -1 : ESP_OK;
}
static esp_err_t gpio_set_level(int pin, uint32_t value)
{
    if (pin != 45)
        return -1;
    level = value;
    return ESP_OK;
}
""" + power + """
int main(int argc, char **argv)
{
    fail_first = argc > 1;
    (void)argv;
    for (int i = 0; i < 3; i++)
    {
        p4_board_sd_power(false);
        if (level != 1)
            return 1;
        p4_board_sd_power(true);
        if (level != 0)
            return 2;
    }
    /* The level is set before the pin first becomes an output. */
    if (configured_level != 1)
        return 3;
    if (configs != (fail_first ? 2 : 1))
        return 4;
    puts("PASS");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "sdpower_test.c").write_text(harness)
            binary = root / "sdpower_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
                str(root / "sdpower_test.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            # A failed configuration is tried again on the next call.
            for args in ([], ["fail-first"]):
                result = subprocess.run([str(binary)] + args, capture_output=True, text=True,
                                        timeout=60)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn("PASS", result.stdout)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_read_cache(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in HEADERS.items():
                (root / name).parent.mkdir(exist_ok=True)
                (root / name).write_text("#pragma once\n" + text)
            binary = root / "sdread_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
                "-I" + str(root), "-I" + str(REPO / "boards/p4_nano"), "-I" + str(REPO / "components/p4_shared"),
                "-I" + str(REPO / "components/p4_shared/include"),
                str(REPO / "tools/tests/sdread_test.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            for mode in ([], ["notask"]):
                result = subprocess.run([str(binary)] + mode, capture_output=True, text=True,
                                        timeout=60)
                self.assertEqual(result.returncode, 0, f"{mode}\n{result.stdout}{result.stderr}")

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_read_ahead_thread(self):
        """The read-ahead task on a thread beside foreground reads and writes,
        with ASan/UBSan and with TSan."""
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in HEADERS.items():
                (root / name).parent.mkdir(exist_ok=True)
                (root / name).write_text("#pragma once\n" + text)
            for sanitizer in ("address,undefined", "thread"):
                binary = root / ("sdread_thread_test-" + sanitizer.replace(",", "-"))
                build = subprocess.run([
                    shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                    "-pthread", "-fsanitize=" + sanitizer, "-fno-sanitize-recover=all",
                    "-I" + str(root), "-I" + str(REPO / "boards/p4_nano"), "-I" + str(REPO / "components/p4_shared"),
                    "-I" + str(REPO / "components/p4_shared/include"),
                    str(REPO / "tools/tests/sdread_thread_test.c"), "-o", str(binary),
                ], capture_output=True, text=True)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                result = subprocess.run([str(binary)], capture_output=True, text=True,
                                        timeout=120)
                self.assertEqual(result.returncode, 0,
                                 f"{sanitizer}\n{result.stdout}{result.stderr}")
                self.assertIn("PASS", result.stdout)


if __name__ == "__main__":
    unittest.main()
