# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]

# For virtual_pad_console_test.c: the console, the menu and the DSI touch
# task with the P4C5 touch chip on the host.
HEADERS = {
    "sdkconfig.h": "#define CONFIG_PCSX_P4_MENU 1\n#define CONFIG_PCSX_P4_VIRTUAL_PAD 1\n"
        "#define CONFIG_PCSX_DSI_NATIVE_WIDTH 480\n#define CONFIG_PCSX_DSI_NATIVE_HEIGHT 800\n"
        "#ifndef CONFIG_PCSX_DSI_ROTATION\n#define CONFIG_PCSX_DSI_ROTATION 90\n#endif\n"
        "#define CONFIG_ESP_CONSOLE_UART 1\n"
        "#define CONFIG_ESP_CONSOLE_UART_NUM 0\n#define CONFIG_ESP_CONSOLE_SECONDARY_NONE 1\n",
    "esp_err.h": "typedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_FAIL -1\n"
        "#define ESP_ERR_NO_MEM 0x101\n#define ESP_ERR_INVALID_STATE 0x103\n"
        "#define ESP_ERR_NOT_FOUND 0x105\n#define ESP_ERR_INVALID_RESPONSE 0x108\n"
        "static inline const char *esp_err_to_name(esp_err_t e) { (void)e; return \"\"; }\n",
    "esp_log.h": "#include <stdarg.h>\n"
        "typedef int (*vprintf_like_t)(const char *, va_list);\n"
        "extern vprintf_like_t mock_vprintf;\n"
        "static inline vprintf_like_t esp_log_set_vprintf(vprintf_like_t f) "
        "{ mock_vprintf = f; return 0; }\n"
        "void mock_log(char level, const char *format, ...);\n"
        "#define ESP_LOGI(tag, ...) ((void)(tag), mock_log('I', __VA_ARGS__))\n"
        "#define ESP_LOGW(tag, ...) ((void)(tag), mock_log('W', __VA_ARGS__))\n",
    "esp_timer.h": "#include <stdint.h>\nint64_t esp_timer_get_time(void);\n",
    "esp_heap_caps.h": "#include <stddef.h>\n#define MALLOC_CAP_SPIRAM 1\n#define MALLOC_CAP_8BIT 2\n#define MALLOC_CAP_DMA 4\n"
        "void *heap_caps_malloc(size_t size, unsigned caps);\nvoid heap_caps_free(void *p);\n"
        "void *heap_caps_aligned_alloc(size_t alignment, size_t size, unsigned caps);\n",
    "freertos/FreeRTOS.h": "#define portMAX_DELAY 0xffffffffu\n#define pdPASS 1\n"
        "typedef unsigned TickType_t;\n#define pdMS_TO_TICKS(ms) (ms)\n"
        "#define tskIDLE_PRIORITY 0\n#define tskNO_AFFINITY 0x7fffffff\n"
        "typedef int portMUX_TYPE;\n#define portMUX_INITIALIZER_UNLOCKED 0\n"
        "#define portENTER_CRITICAL(m) "
        "while (__atomic_exchange_n(m, 1, __ATOMIC_ACQUIRE)) {}\n"
        "#define portEXIT_CRITICAL(m) __atomic_store_n(m, 0, __ATOMIC_RELEASE)\n",
    "freertos/semphr.h": "typedef int *SemaphoreHandle_t;\nextern int mock_mutex;\n"
        "void mock_before_take(void);\n"
        "static inline SemaphoreHandle_t xSemaphoreCreateMutex(void) "
        "{ return &mock_mutex; }\n"
        "static inline int xSemaphoreTake(SemaphoreHandle_t s, unsigned wait) "
        "{ mock_before_take(); return !(*s)++; }\n"
        "static inline int xSemaphoreGive(SemaphoreHandle_t s) { return !--(*s); }\n",
    "freertos/task.h": "void vTaskDelay(unsigned ticks);\n"
        "static inline int xTaskCreatePinnedToCore(void (*f)(void *), "
        "const char *name, unsigned stack, void *arg, unsigned prio, void *handle, "
        "int core) { return pdPASS; }\n"
        "static inline TickType_t xTaskGetTickCount(void) { return 0; }\n"
        "static inline int xPortGetCoreID(void) { return 1; }\n"
        "static inline unsigned uxTaskGetStackHighWaterMark(void *task) { return 0; }\n"
        "void xTaskDelayUntil(TickType_t *wake, TickType_t period);\n"
        "void vTaskDelete(void *task);\n"
        "typedef void *TaskHandle_t;\ntypedef int BaseType_t;\n#define pdFALSE 0\n#define pdTRUE 1\n"
        "static inline TaskHandle_t xTaskGetCurrentTaskHandle(void) { return (void *)1; }\n"
        "static inline unsigned ulTaskNotifyTake(int clear, unsigned wait) { return 0; }\n"
        "static inline void vTaskNotifyGiveFromISR(TaskHandle_t t, BaseType_t *w) {}\n"
        "#define portYIELD_FROM_ISR(w) ((void)(w))\n",
    # The INT pin is refused: the touch task polls (the timing the tests use).
    "driver/gpio.h": "#include <stdint.h>\n#define GPIO_NUM_21 21\n#define GPIO_MODE_INPUT 1\n"
        "#define GPIO_PULLUP_ENABLE 1\n#define GPIO_INTR_ANYEDGE 3\n"
        "typedef struct { uint64_t pin_bit_mask; int mode, pull_up_en, pull_down_en, intr_type; } "
        "gpio_config_t;\n"
        "static inline int gpio_config(const gpio_config_t *c) { return -1; }\n"
        "static inline int gpio_install_isr_service(int f) { return 0; }\n"
        "static inline int gpio_isr_handler_add(int pin, void (*h)(void *), void *a) { return 0; }\n"
        "static inline int gpio_isr_handler_remove(int pin) { return 0; }\n",
    "esp_attr.h": "#define EXT_RAM_BSS_ATTR\n",
    "driver/uart.h": "#include <stddef.h>\n"
        "typedef int uart_port_t;\n"
        "int uart_write_bytes(int port, const void *data, size_t size);\n"
        "static inline int uart_get_buffered_data_len(int port, size_t *size) "
        "{ *size = 0; return 0; }\n"
        "static inline int uart_read_bytes(int port, void *data, size_t size, int wait) "
        "{ return 0; }\n"
        "static inline int uart_driver_install(int port, int rx, int tx, int queue, "
        "void *handle, int flags) { return 0; }\n"
        "static inline int uart_is_driver_installed(int port) { return 1; }\n"
        "int uart_get_tx_buffer_free_size(int port, size_t *size);\n"
        "static inline int uart_wait_tx_done(int port, unsigned wait) { return 0; }\n",
    "driver/uart_vfs.h": "static inline void uart_vfs_dev_use_driver(int port) {}\n",
    "driver/i2c_master.h": "#include <stddef.h>\n#include <stdint.h>\n#include \"esp_err.h\"\n"
        "typedef struct i2c_bus *i2c_master_bus_handle_t;\n"
        "typedef struct i2c_dev *i2c_master_dev_handle_t;\n"
        "#define I2C_ADDR_BIT_LEN_7 0\n"
        "typedef struct { int dev_addr_length; uint16_t device_address; "
        "uint32_t scl_speed_hz; } i2c_device_config_t;\n"
        "esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t bus, "
        "const i2c_device_config_t *config, i2c_master_dev_handle_t *device);\n"
        "esp_err_t i2c_master_bus_rm_device(i2c_master_dev_handle_t device);\n"
        "esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t device, "
        "const uint8_t *write, size_t write_size, uint8_t *read, size_t read_size, "
        "int timeout);\n",
}

FLAGS = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
         "-Wno-unused-function", "-fsanitize=address,undefined", "-g"]


class VirtualPadTest(unittest.TestCase):
    def run_binary(self, binary):
        result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("PASS", result.stdout)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_pad(self):
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / "virtual_pad_test"
            build = subprocess.run([
                shutil.which("cc"), *FLAGS, "-O1",
                "-I" + str(REPO / "components/p4_shared/include"),
                "-I" + str(REPO / "components/pcsx_platform/include"),
                str(REPO / "components/p4_shared/p4_virtual_pad.c"),
                str(REPO / "tools/tests/virtual_pad_test.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            self.run_binary(binary)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_console(self):
        self.console(False)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_console_usb_pad(self):
        """The same with a fake USB pad and p4_board.c's USB pad buttons."""
        self.console(True)

    def console(self, usb):
        headers = dict(HEADERS)
        extra = []
        if usb:
            board = (REPO / "components/p4_shared/p4_board.c").read_text()
            start = board.index("static atomic_uint usb_pad_cancelled;")
            end = board.index("\n}\n", board.index("static int usb_pad_buttons", start)) + 3
            headers["board_usb_pad.inc"] = board[start:end]
            headers["sdkconfig.h"] += "#define CONFIG_PCSX_P4_USB_PAD 1\n"
            extra = ["-I" + str(REPO / "components/p4_usb_pad/include")]
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in headers.items():
                (root / name).parent.mkdir(exist_ok=True)
                (root / name).write_text("#pragma once\n" + text)
            binary = root / "virtual_pad_console_test"
            build = subprocess.run([
                shutil.which("cc"), *FLAGS, "-I" + str(root), *extra,
                "-I" + str(REPO / "components/p4_dsi"),
                "-I" + str(REPO / "components/p4_dsi/include"),
                "-I" + str(REPO / "components/p4_shared"),
                "-I" + str(REPO / "components/p4_shared/include"),
                "-I" + str(REPO / "components/pcsx_platform/include"),
                str(REPO / "tools/tests/virtual_pad_console_test.c"),
                str(REPO / "tools/tests/p4c5_touch_poll.c"),
                *[str(REPO / path) for path in (
                    "boards/osptek_p4c5/p4c5_board.c",
                    "boards/osptek_p4c5/p4c5_touch.c",
                    "components/p4_dsi/p4_dsi_board.c",
                    "components/p4_dsi/p4_dsi_pad.c",
                    "components/p4_shared/p4_menu.c",
                    "components/p4_shared/p4_ui.c",
                    "components/p4_shared/p4_font.c",
                    "components/p4_shared/p4_virtual_pad.c",
                    "components/pcsx_platform/pcsx_serial.c")],
                "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            self.run_binary(binary)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_pad_pictures(self):
        for rotate in ("0", "1"):
            with self.subTest(rotate=rotate), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                for name, text in HEADERS.items():
                    (root / name).parent.mkdir(exist_ok=True)
                    (root / name).write_text("#pragma once\n" + text)
                binary = root / "p4c5_pad_test"
                build = subprocess.run([
                    shutil.which("cc"), *FLAGS, "-I" + str(root),
                    "-DCONFIG_PCSX_LCD_ROTATE_180=" + rotate,
                    "-DCONFIG_PCSX_DSI_ROTATION=" + ("270" if rotate == "1" else "90"),
                    "-I" + str(REPO / "components/p4_dsi"),
                    "-I" + str(REPO / "components/p4_dsi/include"),
                    "-I" + str(REPO / "components/p4_shared/include"),
                    "-I" + str(REPO / "components/pcsx_platform/include"),
                    str(REPO / "tools/tests/p4c5_pad_test.c"),
                    str(REPO / "components/p4_shared/p4_font.c"),
                    str(REPO / "components/p4_shared/p4_virtual_pad.c"),
                    "-o", str(binary),
                ], capture_output=True, text=True)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                self.run_binary(binary)

    def test_game_input(self):
        """The test's game_input() reads the buttons as pcsx_board_input()."""
        board = (REPO / "components/p4_shared/p4_board.c").read_text()
        test = (REPO / "tools/tests/virtual_pad_console_test.c").read_text()
        for source in (board, test):
            self.assertIn("    int buttons = pcsx_serial_buttons();\n\n"
                          "    if (!p4_menu_touch_blocked())\n"
                          "        buttons |= p4_board_virtual_input() & 0xffff;\n"
                          "    return buttons | usb_pad_buttons();\n", source)


if __name__ == "__main__":
    unittest.main()
