# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from test_lcd_ppa import HEADERS as NANO_HEADERS


REPO = Path(__file__).resolve().parents[2]

HEADERS = dict(NANO_HEADERS)
HEADERS.update({
    "sdkconfig.h": "#define CONFIG_PCSX_P4_OSD 1\n#define CONFIG_PCSX_GPU_THREAD_VOUT 1\n"
        "",
    "driver/i2c_master.h": "typedef struct i2c_dev *i2c_master_dev_handle_t;\n",
    "esp_cache.h": "#include <stddef.h>\n#define ESP_CACHE_MSYNC_FLAG_DIR_C2M 1\n"
        "#define ESP_CACHE_MSYNC_FLAG_DIR_M2C 2\n#define ESP_CACHE_MSYNC_FLAG_INVALIDATE 4\n"
        "static inline int esp_cache_msync(void *p, size_t n, int f) { return 0; }\n",
    "esp_heap_caps.h": "#include <stdlib.h>\n#define MALLOC_CAP_SPIRAM 1\n"
        "#define MALLOC_CAP_INTERNAL 2\n#define MALLOC_CAP_DMA 4\n#define MALLOC_CAP_8BIT 8\n"
        "#include <stdint.h>\n"
        "extern size_t heap_fail_from; /* larger blocks fail (a fragmented PSRAM) */\n"
        "static inline void *heap_caps_malloc(size_t n, unsigned c) "
        "{ return n >= heap_fail_from ? NULL : malloc(n); }\n"
        "static inline void *heap_caps_calloc(size_t n, size_t s, unsigned c) "
        "{ return calloc(n, s); }\n"
        "static inline void *heap_caps_aligned_calloc(size_t a, size_t n, size_t s, "
        "unsigned c) { return calloc(n, s); }\n"
        "static inline size_t heap_caps_get_free_size(unsigned c) { return 0; }\n"
        "static inline size_t heap_caps_get_largest_free_block(unsigned c) { return 0; }\n",
    "esp_lcd_panel_io.h": "#include <stdbool.h>\n#include <stddef.h>\n"
        "typedef struct panel_io *esp_lcd_panel_io_handle_t;\n"
        "static inline int esp_lcd_panel_io_tx_param(esp_lcd_panel_io_handle_t io, int cmd, "
        "const void *p, size_t n) { return 0; }\n",
    "esp_lcd_panel_ops.h": "#include <stdbool.h>\n"
        "typedef struct panel *esp_lcd_panel_handle_t;\n"
        "int esp_lcd_panel_draw_bitmap(esp_lcd_panel_handle_t p, int x0, int y0, int x1, "
        "int y1, const void *data);\n"
        "static inline int esp_lcd_panel_init(esp_lcd_panel_handle_t p) { return 0; }\n",
    "esp_lcd_mipi_dsi.h": "#include <stdbool.h>\n#include <stdint.h>\n"
        "#include \"esp_lcd_panel_io.h\"\n#include \"esp_lcd_panel_ops.h\"\n"
        "typedef struct dsi_bus *esp_lcd_dsi_bus_handle_t;\n"
        "typedef struct { uint32_t h_size, v_size, hsync_back_porch, hsync_pulse_width, "
        "hsync_front_porch, vsync_back_porch, vsync_pulse_width, vsync_front_porch; } "
        "esp_lcd_video_timing_t;\n"
        "typedef struct { int bus_id; uint8_t num_data_lanes; int phy_clk_src; "
        "uint32_t lane_bit_rate_mbps; } esp_lcd_dsi_bus_config_t;\n"
        "typedef struct { uint8_t virtual_channel; int lcd_cmd_bits, lcd_param_bits; } "
        "esp_lcd_dbi_io_config_t;\n"
        "#define MIPI_DSI_DPI_CLK_SRC_DEFAULT 0\n#define LCD_COLOR_FMT_RGB565 1\n"
        "typedef struct { uint8_t virtual_channel; int dpi_clk_src; float dpi_clock_freq_mhz; "
        "int in_color_format, out_color_format; uint8_t num_fbs; "
        "esp_lcd_video_timing_t video_timing; } esp_lcd_dpi_panel_config_t;\n"
        "typedef struct { int unused; } esp_lcd_dpi_panel_event_data_t;\n"
        "typedef bool (*esp_lcd_dpi_panel_cb_t)(esp_lcd_panel_handle_t, "
        "esp_lcd_dpi_panel_event_data_t *, void *);\n"
        "typedef struct { esp_lcd_dpi_panel_cb_t on_frame_buf_complete; } "
        "esp_lcd_dpi_panel_event_callbacks_t;\n"
        "static inline int esp_lcd_new_dsi_bus(const esp_lcd_dsi_bus_config_t *c, "
        "esp_lcd_dsi_bus_handle_t *b) { return 0; }\n"
        "static inline int esp_lcd_new_panel_io_dbi(esp_lcd_dsi_bus_handle_t b, "
        "const esp_lcd_dbi_io_config_t *c, esp_lcd_panel_io_handle_t *io) { return 0; }\n"
        "static inline int esp_lcd_new_panel_dpi(esp_lcd_dsi_bus_handle_t b, "
        "const esp_lcd_dpi_panel_config_t *c, esp_lcd_panel_handle_t *p) { return 0; }\n"
        "int esp_lcd_dpi_panel_get_frame_buffer(esp_lcd_panel_handle_t p, uint32_t n, "
        "void **fb0, void **fb1, void **fb2);\n"
        "int esp_lcd_dpi_panel_register_event_callbacks(esp_lcd_panel_handle_t p, "
        "const esp_lcd_dpi_panel_event_callbacks_t *c, void *arg);\n",
    "esp_ldo_regulator.h": "typedef struct ldo *esp_ldo_channel_handle_t;\n"
        "typedef struct { int chan_id, voltage_mv; } esp_ldo_channel_config_t;\n"
        "static inline int esp_ldo_acquire_channel(const esp_ldo_channel_config_t *c, "
        "esp_ldo_channel_handle_t *h) { return 0; }\n",
})
HEADERS["freertos/task.h"] = ("typedef void *TaskHandle_t;\n"
    "static inline void vTaskDelay(unsigned ticks) {}\n"
    "static inline void vTaskDelete(TaskHandle_t t) {}\n"
    "static inline uint32_t ulTaskNotifyTake(BaseType_t clear, uint32_t wait) "
    "{ return 0; }\n"
    "void xTaskNotifyGive(TaskHandle_t t);\n"
    "static inline void vTaskNotifyGiveFromISR(TaskHandle_t t, BaseType_t *w) {}\n"
    "typedef struct { uint32_t ulRunTimeCounter; } TaskStatus_t;\n"
    "enum { eReady };\n"
    "static inline void vTaskGetInfo(TaskHandle_t t, TaskStatus_t *s, BaseType_t a, int b) "
    "{ s->ulRunTimeCounter = 0; }\n"
    "static inline TaskHandle_t xTaskGetCurrentTaskHandleForCore(BaseType_t c) { return 0; }\n"
    "int xPortGetCoreID(void);\n"
    "BaseType_t xTaskCreatePinnedToCore(void (*f)(void *), const char *n, uint32_t s, "
    "void *a, unsigned p, TaskHandle_t *h, int c);\n")
HEADERS["driver/ppa.h"] = HEADERS["driver/ppa.h"].replace(
    "#define PPA_SRM_ROTATION_ANGLE_0 0\n",
    "#define PPA_SRM_ROTATION_ANGLE_0 0\n#define PPA_SRM_ROTATION_ANGLE_90 1\n"
    "#define PPA_SRM_ROTATION_ANGLE_180 2\n"
    "#define PPA_SRM_ROTATION_ANGLE_270 3\n#define PPA_BLEND_COLOR_MODE_ARGB8888 1\n"
    "#define PPA_ALPHA_NO_CHANGE 0\n#define PPA_ALPHA_SCALE 2\n").replace(
    "uint32_t fg_alpha_fix_val;", "uint32_t fg_alpha_fix_val; float fg_alpha_scale_ratio;")
HEADERS["esp_heap_caps.h"] += ("static inline void *heap_caps_aligned_alloc(size_t a, size_t n, "
    "unsigned c) { return aligned_alloc(a, (n + a - 1) / a * a); }\n"
    "static inline void heap_caps_free(void *p) { free(p); }\n")


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class P4c5LcdTest(unittest.TestCase):
    def test_geometry_buffers_strips_and_captures(self):
        # Also without the status bars
        # The P4C5 (480x800 turned by 90, or 270 with LCD_ROTATE_180) and a
        # landscape 800x480 panel at 0 and 180 with the same shown picture
        # and the Waveshare 7B (1024x600 at 0 or 180), and a timing of
        # another size, refused at init
        cases = [(rotation, osd, wide, 0) for rotation in (90, 270, 0, 180)
                 for osd in (True, False) for wide in (False, True)
                 if not wide or rotation in (0, 180)]
        cases.append((90, True, False, 2))
        for rotation, osd, wide, short in cases:
            rotate = rotation == 270
            with self.subTest(rotation=rotation, osd=osd, wide=wide, timing_rows_short=short), \
                    tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                headers = dict(HEADERS)
                if not osd:
                    headers["sdkconfig.h"] = headers["sdkconfig.h"].replace(
                        "#define CONFIG_PCSX_P4_OSD 1\n", "")
                for name, text in headers.items():
                    (root / name).parent.mkdir(exist_ok=True)
                    (root / name).write_text("#pragma once\n" + text)
                binary = root / "p4c5_lcd_test"
                flags = ["-DCONFIG_PCSX_LCD_ROTATE_180=1"] if rotate else []
                turned = rotation in (90, 270)
                size = (480, 800) if turned else (1024, 600) if wide else (800, 480)
                flags += ["-DTIMING_ROWS_SHORT=%d" % short,
                          "-DCONFIG_PCSX_DSI_ROTATION=%d" % rotation,
                          "-DCONFIG_PCSX_DSI_NATIVE_WIDTH=%d" % size[0],
                          "-DCONFIG_PCSX_DSI_NATIVE_HEIGHT=%d" % size[1]]
                build = subprocess.run([
                    shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "-Wno-unused-function",
                    "-fsanitize=address,undefined", "-g", *flags, "-I" + str(root),
                    "-I" + str(REPO / "components/p4_dsi"),
                    "-I" + str(REPO / "components/p4_dsi/include"),
                    "-I" + str(REPO / "components/p4_shared"),
                    "-I" + str(REPO / "components/p4_shared/include"),
                    "-I" + str(REPO / "components/pcsx_platform/include"),
                    str(REPO / "tools/tests/p4c5_lcd_test.c"),
                    str(REPO / "components/p4_shared/p4_ppa.c"),
                    str(REPO / "components/p4_shared/p4_ui.c"),
                    str(REPO / "components/p4_shared/p4_font.c"),
                    str(REPO / "components/p4_shared/p4_virtual_pad.c"),
                    str(REPO / "components/p4_dsi/p4_dsi_pad.c"), "-o", str(binary),
                ], capture_output=True, text=True)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                result = subprocess.run([str(binary)], capture_output=True, text=True,
                                        timeout=120)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn("PASS", result.stdout)
                if wide and rotation == 0 and osd:
                    print(result.stdout.splitlines()[0])


if __name__ == "__main__":
    unittest.main()
