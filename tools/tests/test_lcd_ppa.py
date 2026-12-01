# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]

HEADERS = {
    "sdkconfig.h": "#define CONFIG_PCSX_LCD_SPI_MHZ 80\n#define CONFIG_PCSX_LCD_PIN_DC 26\n#define CONFIG_PCSX_LCD_PIN_RESET 25\n#define CONFIG_PCSX_P4_OSD 1\n"
        "#define CONFIG_PCSX_P4_OSD_BLEND 1\n#define CONFIG_PCSX_GPU_THREAD_VOUT 1\n"
        "#define CONFIG_PCSX_LCD_INVERT_COLORS 1\n#define CONFIG_PCSX_LCD_ROTATE_180 1\n",
    "esp_err.h": "typedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_FAIL -1\n"
        "#define ESP_ERR_NO_MEM 0x101\n#define ESP_ERR_INVALID_ARG 0x102\n"
        "#define ESP_ERR_INVALID_STATE 0x103\n#define ESP_ERR_NOT_FOUND 0x105\n"
        "#define ESP_ERR_TIMEOUT 0x107\n#define ESP_ERR_NOT_ALLOWED 0x10c\n"
        "static inline const char *esp_err_to_name(esp_err_t e) { return \"\"; }\n"
        "void mock_check(esp_err_t result, const char *expression);\n"
        "#define ESP_ERROR_CHECK(x) mock_check((x), #x)\n",
    "esp_log.h": "#define ESP_LOGE(tag, ...) ((void)(tag))\n"
        "#define ESP_LOGW(tag, ...) ((void)(tag))\n#define ESP_LOGI(tag, ...) ((void)(tag))\n",
    "esp_timer.h": "#include <stdint.h>\nextern int64_t mock_now;\n"
        "static inline int64_t esp_timer_get_time(void) { return mock_now; }\n",
    "esp_rom_crc.h": "#include <stddef.h>\n#include <stdint.h>\n"
        "static inline uint32_t esp_rom_crc32_le(uint32_t c, const uint8_t *p, size_t n) "
        "{ c = ~c; while (n--) { c ^= *p++; for (int k = 0; k < 8; k++) "
        "c = c >> 1 ^ (0xedb88320u & -(c & 1)); } return ~c; }\n",
    "esp_cache.h": "#include <stddef.h>\n#define ESP_CACHE_MSYNC_FLAG_DIR_C2M 1\n"
        "#define ESP_CACHE_MSYNC_FLAG_DIR_M2C 2\n#define ESP_CACHE_MSYNC_FLAG_INVALIDATE 4\n"
        "static inline int esp_cache_msync(void *p, size_t n, int f) { return 0; }\n",
    "esp_heap_caps.h": "#include <stdlib.h>\n#define MALLOC_CAP_SPIRAM 1\n"
        "#define MALLOC_CAP_INTERNAL 2\n#define MALLOC_CAP_DMA 4\n#define MALLOC_CAP_8BIT 8\n"
        "static inline void *heap_caps_malloc(size_t n, unsigned c) { return malloc(n); }\n"
        "static inline void *heap_caps_aligned_calloc(size_t a, size_t n, size_t s, "
        "unsigned c) { return calloc(n, s); }\n",
    "driver/gpio.h": "#include <stdint.h>\n#define GPIO_NUM_5 5\n#define GPIO_NUM_20 20\n"
        "#define GPIO_NUM_21 21\n#define GPIO_NUM_25 25\n#define GPIO_NUM_26 26\n"
        "#define GPIO_NUM_32 32\n#define GPIO_MODE_OUTPUT 1\n"
        "typedef struct { uint64_t pin_bit_mask; int mode; } gpio_config_t;\n"
        "static inline int gpio_config(const gpio_config_t *c) { return 0; }\n"
        "static inline int gpio_set_level(int pin, int level) { return 0; }\n",
    "driver/spi_master.h": "#define SPI2_HOST 1\n#define SPI_DMA_CH_AUTO 3\n"
        "typedef struct { int sclk_io_num, mosi_io_num, miso_io_num, quadwp_io_num, "
        "quadhd_io_num, max_transfer_sz; } spi_bus_config_t;\n"
        "static inline int spi_bus_initialize(int host, const spi_bus_config_t *c, int dma) "
        "{ return 0; }\n",
    "esp_lcd_panel_io.h": "#include <stdbool.h>\n#include <stddef.h>\n"
        "typedef struct panel_io *esp_lcd_panel_io_handle_t;\n"
        "typedef struct { int unused; } esp_lcd_panel_io_event_data_t;\n"
        "typedef bool (*esp_lcd_panel_io_color_trans_done_cb_t)("
        "esp_lcd_panel_io_handle_t, esp_lcd_panel_io_event_data_t *, void *);\n"
        "typedef struct { int cs_gpio_num, dc_gpio_num, spi_mode; unsigned pclk_hz; "
        "int trans_queue_depth; esp_lcd_panel_io_color_trans_done_cb_t on_color_trans_done; "
        "int lcd_cmd_bits, lcd_param_bits; struct { unsigned psram_dma_direct : 1; } flags; "
        "} esp_lcd_panel_io_spi_config_t;\n"
        "static inline int esp_lcd_new_panel_io_spi(int host, "
        "const esp_lcd_panel_io_spi_config_t *c, esp_lcd_panel_io_handle_t *io) "
        "{ return 0; }\n"
        "static inline int esp_lcd_panel_io_tx_param(esp_lcd_panel_io_handle_t io, int cmd, "
        "const void *p, size_t n) { return 0; }\n",
    "esp_lcd_panel_ops.h": "#include <stdbool.h>\n"
        "typedef struct panel *esp_lcd_panel_handle_t;\n"
        "int esp_lcd_panel_draw_bitmap(esp_lcd_panel_handle_t p, int x0, int y0, int x1, "
        "int y1, const void *data);\n"
        "static inline int esp_lcd_panel_reset(esp_lcd_panel_handle_t p) { return 0; }\n"
        "static inline int esp_lcd_panel_init(esp_lcd_panel_handle_t p) { return 0; }\n"
        "static inline int esp_lcd_panel_swap_xy(esp_lcd_panel_handle_t p, bool s) "
        "{ return 0; }\n"
        "static inline int esp_lcd_panel_mirror(esp_lcd_panel_handle_t p, bool x, bool y) "
        "{ return 0; }\n"
        "static inline int esp_lcd_panel_invert_color(esp_lcd_panel_handle_t p, bool i) "
        "{ return 0; }\n"
        "static inline int esp_lcd_panel_disp_on_off(esp_lcd_panel_handle_t p, bool on) "
        "{ return 0; }\n",
    "esp_lcd_panel_vendor.h": "#define LCD_RGB_ELEMENT_ORDER_RGB 0\n"
        "#define LCD_RGB_ELEMENT_ORDER_BGR 1\n#define LCD_RGB_DATA_ENDIAN_LITTLE 1\n"
        "typedef struct { int reset_gpio_num, rgb_ele_order, data_endian, bits_per_pixel; } "
        "esp_lcd_panel_dev_config_t;\n"
        "static inline int esp_lcd_new_panel_st7789(esp_lcd_panel_io_handle_t io, "
        "const esp_lcd_panel_dev_config_t *c, esp_lcd_panel_handle_t *p) { return 0; }\n",
    "driver/ppa.h": "#include <stdbool.h>\n#include <stdint.h>\n"
        "typedef struct ppa_client *ppa_client_handle_t;\n"
        "typedef struct { int unused; } ppa_event_data_t;\n"
        "typedef bool (*ppa_event_callback_t)(ppa_client_handle_t, ppa_event_data_t *, "
        "void *);\n"
        "typedef struct { ppa_event_callback_t on_trans_done; } ppa_event_callbacks_t;\n"
        "typedef enum { PPA_OPERATION_SRM, PPA_OPERATION_BLEND, PPA_OPERATION_FILL } "
        "ppa_operation_t;\n"
        "typedef struct { ppa_operation_t oper_type; uint32_t max_pending_trans_num; } "
        "ppa_client_config_t;\n"
        "typedef enum { PPA_TRANS_MODE_BLOCKING, PPA_TRANS_MODE_NON_BLOCKING } "
        "ppa_trans_mode_t;\n"
        "#define PPA_SRM_COLOR_MODE_RGB565 0\n#define PPA_SRM_COLOR_MODE_ARGB8888 1\n#define PPA_BLEND_COLOR_MODE_RGB565 0\n"
        "#define PPA_SRM_ROTATION_ANGLE_0 0\n#define PPA_ALPHA_FIX_VALUE 1\n"
        "typedef struct { const void *buffer; uint32_t pic_w, pic_h, block_w, block_h, "
        "block_offset_x, block_offset_y; int srm_cm, blend_cm; } ppa_in_pic_blk_config_t;\n"
        "typedef struct { void *buffer; uint32_t buffer_size, pic_w, pic_h, block_offset_x, "
        "block_offset_y; int srm_cm, blend_cm, fill_cm; } ppa_out_pic_blk_config_t;\n"
        "typedef struct { ppa_in_pic_blk_config_t in; ppa_out_pic_blk_config_t out; "
        "int rotation_angle; float scale_x, scale_y; ppa_trans_mode_t mode; } "
        "ppa_srm_oper_config_t;\n"
        "typedef struct { uint8_t r, g, b; } ppa_color_range_t;\n"
        "typedef struct { ppa_in_pic_blk_config_t in_bg, in_fg; "
        "ppa_out_pic_blk_config_t out; int bg_alpha_update_mode; uint32_t bg_alpha_fix_val; "
        "int fg_alpha_update_mode; uint32_t fg_alpha_fix_val; bool bg_ck_en; "
        "ppa_color_range_t bg_ck_rgb_low_thres, bg_ck_rgb_high_thres; ppa_trans_mode_t mode; "
        "} ppa_blend_oper_config_t;\n"
        "int ppa_register_client(const ppa_client_config_t *c, ppa_client_handle_t *h);\n"
        "int ppa_client_register_event_callbacks(ppa_client_handle_t h, "
        "const ppa_event_callbacks_t *c);\n"
        "int ppa_do_scale_rotate_mirror(ppa_client_handle_t h, "
        "const ppa_srm_oper_config_t *c);\n"
        "int ppa_do_blend(ppa_client_handle_t h, const ppa_blend_oper_config_t *c);\n"
        "#define PPA_FILL_COLOR_MODE_RGB565 0\n"
        "typedef struct { ppa_out_pic_blk_config_t out; uint32_t fill_block_w, fill_block_h; "
        "struct { uint8_t b, g, r, a; } fill_argb_color; ppa_trans_mode_t mode; } "
        "ppa_fill_oper_config_t;\n"
        "int ppa_do_fill(ppa_client_handle_t h, const ppa_fill_oper_config_t *c);\n",
    "freertos/FreeRTOS.h": "#include <stdint.h>\ntypedef int BaseType_t;\n"
        "typedef uint32_t TickType_t;\n#define pdTRUE 1\n"
        "#define pdFALSE 0\n#define pdPASS 1\n#define portMAX_DELAY 0xffffffffu\n"
        "#define pdMS_TO_TICKS(ms) (ms)\n#define tskIDLE_PRIORITY 0\n"
        "#define tskNO_AFFINITY 0x7fffffff\ntypedef int portMUX_TYPE;\n"
        "#define portMUX_INITIALIZER_UNLOCKED 0\n#define portENTER_CRITICAL(l) ((void)(l))\n"
        "#define portEXIT_CRITICAL(l) ((void)(l))\n"
        "#define portENTER_CRITICAL_ISR(l) ((void)(l))\n"
        "#define portEXIT_CRITICAL_ISR(l) ((void)(l))\n",
    "freertos/semphr.h": "typedef struct mock_sem *SemaphoreHandle_t;\n"
        "SemaphoreHandle_t xSemaphoreCreateBinary(void);\n"
        "SemaphoreHandle_t xSemaphoreCreateCounting(unsigned max, unsigned initial);\n"
        "SemaphoreHandle_t xSemaphoreCreateMutex(void);\n"
        "BaseType_t xSemaphoreTake(SemaphoreHandle_t s, uint32_t wait);\n"
        "BaseType_t xSemaphoreGive(SemaphoreHandle_t s);\n"
        "BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t s, BaseType_t *woken);\n"
        "static inline void vSemaphoreDelete(SemaphoreHandle_t s) {}\n",
    "freertos/task.h": "typedef void *TaskHandle_t;\n"
        "static inline void vTaskDelay(unsigned ticks) {}\n"
        "static inline uint32_t ulTaskNotifyTake(BaseType_t clear, uint32_t wait) "
        "{ return 0; }\n"
        "void xTaskNotifyGive(TaskHandle_t t);\n"
        "static inline void vTaskNotifyGiveFromISR(TaskHandle_t t, BaseType_t *w) {}\n"
        "static inline BaseType_t xTaskCreatePinnedToCore(void (*f)(void *), const char *n, "
        "uint32_t s, void *a, unsigned p, TaskHandle_t *h, int c) { return pdPASS; }\n",
    "freertos/idf_additions.h": "static inline BaseType_t xTaskCreatePinnedToCoreWithCaps("
        "void (*f)(void *), const char *n, uint32_t s, void *a, unsigned p, TaskHandle_t *h, "
        "int c, unsigned caps) { return pdPASS; }\n",
}


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class LcdPpaTest(unittest.TestCase):
    def test_source_size(self):
        # The source buffers follow from the panel: the 320x240 panel gets
        # hires frames halved (368x256 at most), a panel 512 or more wide
        # whole frames (640x512).
        harness = """#include <assert.h>
#include <stdio.h>
#include "pcsx_board.h"
int main(void)
{
    unsigned w, h;
    pcsx_frame_max(320, &w, &h);
    assert(pcsx_frame_halved(320) && w == 368 && h == 256);
    pcsx_frame_max(800, &w, &h);
    assert(!pcsx_frame_halved(800) && w == 640 && h == 512);
    pcsx_frame_max(511, &w, &h);
    assert(w == 368);
    /* Menus at a logical size scaled by a whole number; games in a 4:3 area */
    struct pcsx_panel small = {.width = 320, .height = 240};
    struct pcsx_panel wide = {.width = 800, .height = 480};
    unsigned x, y;
    assert(pcsx_panel_ui_scale(&small) == 1 && pcsx_panel_ui_scale(&wide) == 2);
    pcsx_panel_game_area(&small, &x, &y, &w, &h);
    assert(x == 0 && y == 0 && w == 320 && h == 240);
    pcsx_panel_game_area(&wide, &x, &y, &w, &h);
    assert(x == 80 && y == 0 && w == 640 && h == 480);
    puts("PASS");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in HEADERS.items():
                (root / name).parent.mkdir(exist_ok=True)
                (root / name).write_text("#pragma once\n" + text)
            (root / "size_test.c").write_text(harness)
            binary = root / "size_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter", "-I" + str(root),
                "-I" + str(REPO / "components/pcsx_platform/include"),
                str(root / "size_test.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        # The core's halving is chosen by the same rule, and the board sizes
        # its buffers from it.
        frontend = (REPO / "main/pcsx_frontend.c").read_text()
        self.assertIn('pcsx_frame_halved(width) ? "enabled" : "disabled"', frontend)
        lcd = (REPO / "boards/p4_nano/p4_nano_lcd.c").read_text()
        self.assertIn("pcsx_frame_max(LCD_WIDTH, width, height);", lcd)
        # The default keeps the largest PS1 frame.
        kconfig = (REPO / "components/p4_shared/Kconfig").read_text()
        self.assertIn("    default PCSX_P4_SOURCE_BUFFER_PS1_MAX\n", kconfig)
        default = lcd[lcd.index("#else\n    *width = 640;"):]
        self.assertTrue(default.startswith("#else\n    *width = 640;\n    *height = 512;"))
        self.assertIn("source_alloc_bytes(),\n                MALLOC_CAP_SPIRAM", lcd)

    def test_blends_and_scales_finish(self):
        # Converted frames are dropped for a newer one, or wait with NO_DROP.
        # Set sizes that are not a whole number of 128-byte blocks
        custom = ["-DCONFIG_PCSX_P4_SOURCE_BUFFER_CUSTOM=1"]
        for flags in ([], ["-DCONFIG_PCSX_P4_OUTPUT_NO_DROP=1"], ["-DCONFIG_PCSX_P4_SOURCE_BUFFER_PANEL=1"],
                      custom + ["-DCONFIG_PCSX_P4_SOURCE_BUFFER_WIDTH=368",
                                "-DCONFIG_PCSX_P4_SOURCE_BUFFER_HEIGHT=241"],
                      custom + ["-DCONFIG_PCSX_P4_SOURCE_BUFFER_WIDTH=321",
                                "-DCONFIG_PCSX_P4_SOURCE_BUFFER_HEIGHT=241"]):
            with self.subTest(flags=flags), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                for name, text in HEADERS.items():
                    (root / name).parent.mkdir(exist_ok=True)
                    (root / name).write_text("#pragma once\n" + text)
                binary = root / "lcd_ppa_test"
                build = subprocess.run([
                    shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "-Wno-unused-function",
                    "-fsanitize=address,undefined", "-g", *flags, "-I" + str(root),
                    "-I" + str(REPO / "boards/p4_nano"), "-I" + str(REPO / "components/p4_shared"),
                    "-I" + str(REPO / "components/p4_shared/include"),
                    "-I" + str(REPO / "components/p4_shared/include"),
                    "-I" + str(REPO / "components/pcsx_platform/include"),
                    str(REPO / "tools/tests/lcd_ppa_test.c"),
                    str(REPO / "components/p4_shared/p4_fill.c"),
                    str(REPO / "components/p4_shared/p4_ppa.c"),
                    str(REPO / "components/p4_shared/p4_screen.c"),
                    str(REPO / "components/p4_shared/p4_ui.c"),
                    str(REPO / "components/p4_shared/p4_font.c"), "-o", str(binary),
                ], capture_output=True, text=True)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                result = subprocess.run([str(binary)], capture_output=True, text=True,
                        timeout=60)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
