# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]

FREERTOS = {
    "freertos/FreeRTOS.h": "#include <stdint.h>\ntypedef int BaseType_t;\n"
        "typedef uint32_t TickType_t;\ntypedef void *TaskHandle_t;\n"
        "typedef void (*TaskFunction_t)(void *);\n"
        "#define pdMS_TO_TICKS(ms) (ms)\n#define pdPASS 1\n#define pdFAIL 0\n"
        "#define tskIDLE_PRIORITY 0\n#define tskNO_AFFINITY 0x7fffffff\n",
    "freertos/task.h": "void vTaskDelay(TickType_t ticks);\n"
        "BaseType_t xTaskCreatePinnedToCoreWithCaps(TaskFunction_t task, const char *name, "
        "uint32_t stack, void *arg, unsigned priority, TaskHandle_t *handle, int core, "
        "unsigned caps);\n"
        "void vTaskDeleteWithCaps(TaskHandle_t task);\n",
}

HEADERS = {
    **FREERTOS,
    "esp_err.h": "typedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_FAIL -1\n"
        "#define ESP_ERR_NO_MEM 0x101\n#define ESP_ERR_INVALID_ARG 0x102\n"
        "#define ESP_ERR_INVALID_STATE 0x103\n#define ESP_ERR_INVALID_SIZE 0x104\n"
        "#define ESP_ERR_NOT_FOUND 0x105\n"
        "#define ESP_ERR_TIMEOUT 0x107\n#define ESP_ERR_INVALID_RESPONSE 0x108\n"
        "static inline const char *esp_err_to_name(esp_err_t e) { (void)e; return \"\"; }\n",
    "esp_log.h": "void mock_log(const char *format, ...);\n"
        "#define ESP_LOGI(tag, ...) ((void)(tag), mock_log(__VA_ARGS__))\n"
        "#define ESP_LOGW(tag, ...) ((void)(tag), mock_log(__VA_ARGS__))\n"
        "#define ESP_LOGE(tag, ...) ((void)(tag), mock_log(__VA_ARGS__))\n",
    "esp_timer.h": "#include <stdint.h>\nint64_t esp_timer_get_time(void);\n",
    "esp_heap_caps.h": "#include <stddef.h>\n#define MALLOC_CAP_SPIRAM 1\n#define MALLOC_CAP_8BIT 2\n"
        "#define MALLOC_CAP_DMA 8\n"
        "void *heap_caps_malloc(size_t size, unsigned caps);\nvoid heap_caps_free(void *p);\n"
        "void *heap_caps_aligned_alloc(size_t alignment, size_t size, unsigned caps);\n",
    "esp_attr.h": "#define EXT_RAM_BSS_ATTR\n",
    "sdkconfig.h": "#define CONFIG_PCSX_P4_MENU 1\n#define CONFIG_PCSX_P4_WIFI 1\n"
        "#define CONFIG_HTTPD_MAX_URI_LEN 1024\n",
}

# For transfer_test.c: the HTTP server and FatFs on host files
TRANSFER_HEADERS = {
    **HEADERS,
    "freertos/FreeRTOS.h": HEADERS["freertos/FreeRTOS.h"]
        + "typedef int portMUX_TYPE;\n#define portMUX_INITIALIZER_UNLOCKED 0\n"
        "#define portENTER_CRITICAL(m) ((void)(m))\n#define portEXIT_CRITICAL(m) ((void)(m))\n"
        "#define portMAX_DELAY 0xffffffffu\n",
    "freertos/semphr.h": "typedef int *SemaphoreHandle_t;\n"
        "SemaphoreHandle_t xSemaphoreCreateMutex(void);\n"
        "int xSemaphoreTake(SemaphoreHandle_t s, unsigned ticks);\n"
        "int xSemaphoreGive(SemaphoreHandle_t s);\n",
    "esp_http_server.h": (REPO / "tools/tests/transfer_httpd.h").read_text(),
    "esp_rom_crc.h": "#include <stdint.h>\n"
        "uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *data, uint32_t length);\n",
    "ff.h": (REPO / "tools/tests/transfer_ff.h").read_text(),
}

# For wifi_test.c: every header of p4_wifi.c is the one fake (wifi_fake.h).
WIFI_HEADERS = {"wifi_fake.h": (REPO / "tools/tests/wifi_fake.h").read_text(),
                "sdkconfig.h": "#define CONFIG_PCSX_P4_WIFI 1\n#define CONFIG_CACHE_L2_CACHE_LINE_SIZE 128\n",
                **{name: '#include "wifi_fake.h"\n' for name in (
                    "esp_cache.h", "esp_err.h", "esp_event.h", "esp_heap_caps.h", "esp_hosted.h",
                    "esp_hosted_os_abstraction.h", "esp_log.h",
                    "esp_netif.h", "esp_wifi.h", "freertos/FreeRTOS.h",
                    "freertos/event_groups.h", "freertos/semphr.h", "freertos/task.h",
                    "psa/crypto.h")}}

UI_SOURCES = ["components/p4_shared/p4_ui.c", "components/p4_shared/p4_font.c"]
INCLUDES = ["boards/p4_nano", "components/p4_shared", "boards/p4_nano/include",
            "components/p4_shared/include", "components/p4_wifi/include",
            "components/pcsx_platform/include"]


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class WifiTest(unittest.TestCase):
    def run_test(self, headers, source, sources=UI_SOURCES, extra=(), args=()):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in headers.items():
                (root / name).parent.mkdir(exist_ok=True)
                (root / name).write_text("#pragma once\n" + text)
            binary = root / Path(source).stem
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter", "-fsanitize=address,undefined",
                "-fno-sanitize-recover=all", "-g", "-I" + str(root), *extra,
                *["-I" + str(REPO / path) for path in INCLUDES],
                str(REPO / "tools/tests" / source), *[str(REPO / path) for path in sources],
                "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary), *args], capture_output=True, text=True,
                                    timeout=60, cwd=directory)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS", result.stdout)

    def test_keyboard_and_list(self):
        self.run_test(HEADERS, "keyboard_test.c")

    def test_menu(self):
        """p4_menu.c with Wi-Fi on: the menu test's fakes, the real keyboard
        and network list in the screen task."""
        self.run_test(HEADERS, "menu_wifi_test.c",
                      UI_SOURCES + ["components/p4_shared/p4_keyboard.c",
                                    "components/p4_shared/p4_wifi_ui.c"],
                      ["-Wno-unused-function"])

    def test_transfer(self):
        self.run_test(TRANSFER_HEADERS, "transfer_test.c", [])

    def test_restart(self):
        """p4_game_restart() keeps the boot's mode; game_kept is set only for
        a game found from a kept game.txt."""
        source = (REPO / "components/p4_shared/p4_board.c").read_text()
        start = source.index("void p4_game_restart(void)")
        end = source.index("\n}\n", start) + 3
        headers = {"board_restart.inc": source[start:end]}
        self.run_test(headers, "game_restart_test.c", [])
        connect = source[source.index("esp_err_t pcsx_board_connect("):]
        connect = connect[:connect.index("\n}\n")]
        self.assertEqual(source.count("game_kept ="), 1)
        self.assertLess(connect.index("find_cue(path, true, game_path, capacity);"),
                        connect.index("game_kept = keep && game_path[0];"))

    def test_wifi_start_once(self):
        """ESP-Hosted starts once; failed starts keep it for the next open."""
        self.run_test(WIFI_HEADERS, "wifi_test.c", [])

    def test_transfer_screen(self):
        headers = {**HEADERS,
                   "esp_mac.h": "#include <stdint.h>\n#include \"esp_err.h\"\n"
                       "esp_err_t esp_efuse_mac_get_default(uint8_t *mac);\n",
                   "esp_random.h": "#include <stdint.h>\nuint32_t esp_random(void);\n"}
        self.run_test(headers, "transfer_ui_test.c", UI_SOURCES)

    def test_menu_pad_layers(self):
        """With the touch pad built in, the menu's screens draw the board's
        background and menu layer as the menu pages do."""
        headers = {**HEADERS, "sdkconfig.h": HEADERS["sdkconfig.h"]
                   + "#define CONFIG_PCSX_P4_VIRTUAL_PAD 1\n"}
        self.run_test(headers, "menu_wifi_test.c",
                      UI_SOURCES + ["components/p4_shared/p4_keyboard.c",
                                    "components/p4_shared/p4_wifi_ui.c",
                                    "tools/tests/p4_no_touch.c"],
                      ["-Wno-unused-function"])

    def test_page(self):
        """The page sends the header that changes need, and names this
        project only."""
        page = (REPO / "components/p4_shared/transfer.html").read_text()
        self.assertEqual(page.count('"X-PCSX": "1"'), 2)
        self.assertIn('setRequestHeader("X-PCSX", "1")', page)
        self.assertIn("<title>PCSX Files</title>", page)
        source = (REPO / "components/p4_shared/p4_transfer.c").read_text()
        self.assertEqual(source.count('"X-PCSX"'), 1)

    def test_build_wiring(self):
        """ESP-Hosted is kept from starting at boot, the dependencies are the
        approved versions, and the card recovers uploads after the mount."""
        wifi = REPO / "components/p4_wifi"
        self.assertIn('"-Wl,--wrap=esp_hosted_init"', (wifi / "CMakeLists.txt").read_text())
        self.assertEqual((wifi / "idf_component.yml").read_text(),
                         'dependencies:\n  espressif/esp_hosted: "==2.12.13"\n'
                         '  espressif/esp_wifi_remote: "==1.6.4"\n')
        source = (wifi / "p4_wifi.c").read_text()
        self.assertLess(source.index("int __wrap_esp_hosted_init(void)"),
                        source.index("#if CONFIG_PCSX_P4_WIFI"))
        self.assertLess(source.index("s_hosted_requested = true;"),
                        source.index("result = s_hosted_started ? ESP_OK : esp_hosted_init();"))
        # ESP-Hosted is never deinitialized: its deinit cannot free PSRAM task stacks.
        self.assertNotIn("esp_hosted_deinit", source)
        self.assertNotIn("p4_wifi_shutdown", (wifi / "include/p4_wifi.h").read_text())
        board = (REPO / "components/p4_shared/p4_board.c").read_text()
        start = board[board.index("static esp_err_t sd_start(void)"):]
        start = start[:start.index("\n}\n")]
        self.assertLess(start.index("atomic_store_explicit(&sd_ready, true"),
                        start.index("p4_transfer_recover()"))
        shared = (REPO / "components/p4_shared/CMakeLists.txt").read_text()
        self.assertIn('EMBED_TXTFILES "transfer.html"', shared)
        self.assertIn("# CONFIG_PCSX_P4_WIFI is not set",
                      (REPO / "sdkconfig.wt9234.defaults").read_text())
        # Internal RAM: the kept stacks and event loop in PSRAM, received packets copied
        # into PSRAM pbufs, and no NVS on the host.
        for name in ("sdkconfig.p4_nano.defaults", "sdkconfig.osptek_p4c5.defaults"):
            defaults = (REPO / name).read_text()
            for key in ("CONFIG_ESP_HOSTED_DFLT_TASK_FROM_SPIRAM=y",
                        "CONFIG_ESP_EVENT_LOOP_IN_EXT_RAM=y", "CONFIG_LWIP_L2_TO_L3_COPY=y",
                        "CONFIG_ESP_HOSTED_MEMPOOL_PREFER_SPIRAM=y",
                        "CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y"):
                self.assertIn(key, defaults, name)
        self.assertNotIn("nvs_flash", source)
        self.assertNotIn("nvs_flash", (wifi / "CMakeLists.txt").read_text())
        # Wi-Fi task stacks in PSRAM: no plain xTaskCreate in the Wi-Fi code.
        for name in ("p4_menu.c", "p4_transfer_ui.c"):
            text = (REPO / "components/p4_shared" / name).read_text()
            self.assertNotIn("xTaskCreate(", text)
            self.assertNotIn("vTaskDelete(NULL)", text)


if __name__ == "__main__":
    unittest.main()
