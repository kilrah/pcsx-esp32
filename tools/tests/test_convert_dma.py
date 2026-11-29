# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
HEADERS = {
    "sdkconfig.h": "#define CONFIG_PCSX_GPU_THREAD_VOUT 1\n",
    "esp_idf_version.h": "#define ESP_IDF_VERSION_MAJOR 6\n#define ESP_IDF_VERSION_MINOR 1\n",
    "esp_err.h": "typedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_ERR_NO_MEM 0x101\n"
        "#define ESP_ERR_INVALID_ARG 0x102\n#define ESP_ERR_TIMEOUT 0x107\n#define ESP_FAIL -1\n"
        "static inline const char *esp_err_to_name(esp_err_t e) { return e ? \"error\" : \"ok\"; }\n",
    "esp_attr.h": "#define EXT_RAM_BSS_ATTR\n",
    "esp_cache.h": "#include <stddef.h>\n#include \"esp_err.h\"\n"
        "#define ESP_CACHE_MSYNC_FLAG_INVALIDATE (1 << 0)\n"
        "#define ESP_CACHE_MSYNC_FLAG_UNALIGNED (1 << 1)\n"
        "#define ESP_CACHE_MSYNC_FLAG_DIR_C2M (1 << 2)\n"
        "#define ESP_CACHE_MSYNC_FLAG_DIR_M2C (1 << 3)\n"
        "esp_err_t esp_cache_msync(void *addr, size_t size, int flags);\n"
        "size_t esp_cache_get_line_size_by_addr(const void *addr);\n",
    "esp_heap_caps.h": "#include <stdlib.h>\n#define MALLOC_CAP_SPIRAM 1\n"
        "static inline void *heap_caps_aligned_alloc(size_t a, size_t n, unsigned caps)\n"
        "{ return aligned_alloc(a, (n + a - 1) / a * a); }\n"
        "static inline void *heap_caps_malloc(size_t n, unsigned caps) { return malloc(n); }\n"
        "static inline void heap_caps_free(void *p) { free(p); }\n",
    "esp_log.h": "#include <stdio.h>\n"
        "#define ESP_LOGI(tag, ...) ((void)(tag), printf(__VA_ARGS__), putchar('\\n'))\n"
        "#define ESP_LOGW ESP_LOGI\n#define ESP_LOGE ESP_LOGI\n",
    "driver/bitscrambler.h": "#include \"esp_err.h\"\ntypedef int *bitscrambler_handle_t;\n"
        "enum { BITSCRAMBLER_DIR_TX, BITSCRAMBLER_DIR_RX };\n"
        "typedef struct { int dir, attach_to; } bitscrambler_config_t;\n"
        "#define BITSCRAMBLER_PROGRAM(name, file) static const char name[] = file\n"
        "esp_err_t bitscrambler_new(const bitscrambler_config_t *c, bitscrambler_handle_t *h);\n"
        "esp_err_t bitscrambler_load_program(bitscrambler_handle_t h, const void *program);\n"
        "esp_err_t bitscrambler_enable(bitscrambler_handle_t h);\n"
        "esp_err_t bitscrambler_disable(bitscrambler_handle_t h);\n"
        "void bitscrambler_free(bitscrambler_handle_t h);\n"
        "esp_err_t bitscrambler_reset(bitscrambler_handle_t h);\n"
        "esp_err_t bitscrambler_start(bitscrambler_handle_t h);\n",
    "hal/bitscrambler_ll.h": "#include <stdbool.h>\n#define BITSCRAMBLER_LL_GET_HW(n) ((void *)0)\n"
        "void bitscrambler_ll_enable_loopback(void *hw, bool on);\n"
        "void bitscrambler_ll_select_peripheral(void *hw, int dir, int peripheral);\n",
    "hal/bitscrambler_peri_select.h":
        "enum { SOC_BITSCRAMBLER_ATTACH_NONE, SOC_BITSCRAMBLER_ATTACH_LCD_CAM };\n",
    "hal/gdma_channel.h": "#define GDMA_TRIG_PERIPH_LCD 1\n",
    "esp_private/gdma.h": "#include <stdbool.h>\n#include <stdint.h>\n#include \"esp_err.h\"\n"
        "typedef int *gdma_channel_handle_t;\n"
        "typedef struct { int unused; } gdma_channel_alloc_config_t;\n"
        "typedef struct { bool owner_check, auto_update_desc, eof_till_data_popped; } "
        "gdma_strategy_config_t;\n"
        "typedef struct { uint32_t max_data_burst_size; bool access_ext_mem; } "
        "gdma_transfer_config_t;\n"
        "typedef struct { intptr_t rx_eof_desc_addr;\n"
        "    struct { uint32_t abnormal_eof: 1, normal_eof: 1; } flags; } gdma_event_data_t;\n"
        "typedef bool (*gdma_event_callback_t)(gdma_channel_handle_t, gdma_event_data_t *, void *);\n"
        "typedef struct { gdma_event_callback_t on_recv_eof; } gdma_rx_event_callbacks_t;\n"
        "#define GDMA_MAKE_TRIGGER(peri, id) (peri)\n"
        "esp_err_t gdma_new_axi_channel(const gdma_channel_alloc_config_t *c,\n"
        "    gdma_channel_handle_t *tx, gdma_channel_handle_t *rx);\n"
        "esp_err_t gdma_connect(gdma_channel_handle_t chan, int trigger);\n"
        "esp_err_t gdma_disconnect(gdma_channel_handle_t chan);\n"
        "esp_err_t gdma_del_channel(gdma_channel_handle_t chan);\n"
        "esp_err_t gdma_apply_strategy(gdma_channel_handle_t chan, const gdma_strategy_config_t *c);\n"
        "esp_err_t gdma_config_transfer(gdma_channel_handle_t chan, const gdma_transfer_config_t *c);\n"
        "esp_err_t gdma_register_rx_event_callbacks(gdma_channel_handle_t chan,\n"
        "    gdma_rx_event_callbacks_t *callbacks, void *context);\n"
        "esp_err_t gdma_start(gdma_channel_handle_t chan, intptr_t head);\n"
        "esp_err_t gdma_stop(gdma_channel_handle_t chan);\n"
        "esp_err_t gdma_reset(gdma_channel_handle_t chan);\n",
    "esp_private/gdma_link.h": "#include <stddef.h>\n#include <stdint.h>\n#include \"esp_err.h\"\n"
        "typedef int *gdma_link_list_handle_t;\n"
        "typedef struct { uint32_t num_items; size_t item_alignment;\n"
        "    struct { uint32_t items_in_ext_mem: 1; uint32_t check_owner: 1; } flags; } "
        "gdma_link_list_config_t;\n"
        "enum { GDMA_FINAL_LINK_TO_DEFAULT, GDMA_FINAL_LINK_TO_NULL };\n"
        "typedef struct { void *buffer; size_t buffer_alignment; size_t length;\n"
        "    struct gdma_buffer_mount_flags { uint32_t mark_eof: 1; uint32_t mark_final: 2;\n"
        "        uint32_t bypass_buffer_align_check: 1; } flags; } "
        "gdma_buffer_mount_config_t;\n"
        "esp_err_t gdma_new_link_list(const gdma_link_list_config_t *c, gdma_link_list_handle_t *l);\n"
        "esp_err_t gdma_del_link_list(gdma_link_list_handle_t l);\n"
        "esp_err_t gdma_link_mount_buffers(gdma_link_list_handle_t l, int start,\n"
        "    const gdma_buffer_mount_config_t *buffers, size_t n, int *end);\n"
        "intptr_t gdma_link_get_head_addr(gdma_link_list_handle_t l);\n",
    "freertos/FreeRTOS.h": "typedef int BaseType_t;\ntypedef unsigned TickType_t;\n"
        "#define pdTRUE 1\n#define pdFALSE 0\n#define pdMS_TO_TICKS(ms) (ms)\n",
    "freertos/task.h": "TickType_t xTaskGetTickCount(void);\n",
    "esp_timer.h": "#include <stdint.h>\nint64_t esp_timer_get_time(void);\n",
    "freertos/semphr.h": "typedef int *SemaphoreHandle_t;\n"
        "SemaphoreHandle_t xSemaphoreCreateBinary(void);\n"
        "void vSemaphoreDelete(SemaphoreHandle_t s);\n"
        "BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t s, BaseType_t *woken);\n"
        "BaseType_t xSemaphoreTake(SemaphoreHandle_t s, unsigned ticks);\n",
}


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class ConvertDmaTest(unittest.TestCase):
    def test_rows_through_the_loopback(self):
        # The board convert with mock GDMA and BitScrambler calls and the
        # IDF v6.1 cache sync rules: output equal to the CPU convert, the
        # write-back and drop order, refusals and a run that does not end.
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in HEADERS.items():
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_text("#pragma once\n" + text)
            binary = root / "convert_dma_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter", "-fsanitize=address,undefined",
                # Plain 1024-halfword rows, as convert_dma_test.c lays out VRAM
                "-fno-sanitize-recover=all", "-g", "-DPCSX_VRAM_STRIDE=1024", "-I" + str(root),
                "-I" + str(REPO / "boards/p4_nano"), "-I" + str(REPO / "components/p4_shared"),
                "-I" + str(REPO / "components/p4_shared/include"),
                "-I" + str(REPO / "components/pcsx_platform/include"),
                "-I" + str(REPO / "components/pcsx/core/frontend"),
                "-I" + str(REPO / "components/pcsx/pie"),
                str(REPO / "tools/tests/convert_dma_test.c"),
                str(REPO / "components/pcsx/cspace/cspace_rgb565.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("convert on: check passed", result.stdout)


if __name__ == "__main__":
    unittest.main()
