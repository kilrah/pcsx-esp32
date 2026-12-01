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
        "#define ESP_ERR_NOT_FOUND 0x105\n#define ESP_ERR_INVALID_ARG 0x102\n"
        "static inline const char *esp_err_to_name(esp_err_t e) { (void)e; return \"\"; }\n",
    "esp_log.h": "void mock_log(const char *format, ...);\n"
        "#define ESP_LOGI(tag, ...) ((void)(tag), mock_log(__VA_ARGS__))\n"
        "#define ESP_LOGW(tag, ...) ((void)(tag), mock_log(__VA_ARGS__))\n",
    "esp_timer.h": "#include <stdint.h>\nint64_t esp_timer_get_time(void);\n",
    "esp_heap_caps.h": "#include <stddef.h>\n#define MALLOC_CAP_SPIRAM 1\n#define MALLOC_CAP_8BIT 2\n"
        "void *heap_caps_malloc(size_t size, unsigned caps);\nvoid heap_caps_free(void *p);\n",
    "sdkconfig.h": "#define CONFIG_PCSX_P4_MENU 1\n#define CONFIG_PCSX_STATE_AUTO 1\n",
}

# For menu_control_test.c: the real request queue and console parser.
CONTROL_HEADERS = {
    **HEADERS,
    "freertos/FreeRTOS.h": "typedef int portMUX_TYPE;\n"
        "#define portMUX_INITIALIZER_UNLOCKED 0\n"
        "#define portENTER_CRITICAL(m) "
        "while (__atomic_exchange_n(m, 1, __ATOMIC_ACQUIRE)) {}\n"
        "#define portEXIT_CRITICAL(m) __atomic_store_n(m, 0, __ATOMIC_RELEASE)\n"
        "#define pdFALSE 0\n#define pdTRUE 1\n#define portMAX_DELAY 0xffffffffu\n"
        "#define pdMS_TO_TICKS(ms) (ms)\n",
    "freertos/event_groups.h": "#include <stdint.h>\n"
        "typedef uint32_t EventBits_t;\n"
        "typedef EventBits_t *EventGroupHandle_t;\n"
        "EventGroupHandle_t xEventGroupCreate(void);\n"
        "EventBits_t xEventGroupGetBits(EventGroupHandle_t group);\n"
        "EventBits_t xEventGroupSetBits(EventGroupHandle_t group, EventBits_t set);\n"
        "EventBits_t xEventGroupClearBits(EventGroupHandle_t group, EventBits_t clear);\n"
        "EventBits_t xEventGroupWaitBits(EventGroupHandle_t group, EventBits_t wait, "
        "int clear, int all, unsigned ticks);\n",
}

# For osd_test.c: a sensor that is missing, fixed heap and run-time values.
OSD_HEADERS = {
    **HEADERS,
    "sdkconfig.h": "#define CONFIG_PCSX_P4_OSD_BLEND 1\n",
    "driver/temperature_sensor.h": "#include \"esp_err.h\"\n"
        "typedef void *temperature_sensor_handle_t;\n"
        "typedef struct { int min, max; } temperature_sensor_config_t;\n"
        "#define TEMPERATURE_SENSOR_CONFIG_DEFAULT(a, b) {(a), (b)}\n"
        "static inline esp_err_t temperature_sensor_install(const temperature_sensor_config_t *c, "
        "temperature_sensor_handle_t *s) { (void)c; (void)s; return ESP_FAIL; }\n"
        "static inline esp_err_t temperature_sensor_enable(temperature_sensor_handle_t s) "
        "{ (void)s; return ESP_FAIL; }\n"
        "static inline esp_err_t temperature_sensor_uninstall(temperature_sensor_handle_t s) "
        "{ (void)s; return ESP_OK; }\n"
        "static inline esp_err_t temperature_sensor_get_celsius(temperature_sensor_handle_t s, "
        "float *c) { (void)s; (void)c; return ESP_FAIL; }\n",
    "esp_heap_caps.h": "#include <stddef.h>\n#define MALLOC_CAP_SPIRAM 1\n"
        "#define MALLOC_CAP_INTERNAL 4\n"
        "static inline size_t heap_caps_get_free_size(unsigned caps) "
        "{ return caps == MALLOC_CAP_SPIRAM ? 20u << 20 : 196u << 10; }\n"
        "static inline size_t heap_caps_get_minimum_free_size(unsigned caps) "
        "{ (void)caps; return 177u << 10; }\n",
    "esp_psram.h": "#include <stddef.h>\n"
        "static inline size_t esp_psram_get_size(void) { return 32u << 20; }\n",
    "freertos/FreeRTOS.h": "#include <stdint.h>\n#define portNUM_PROCESSORS 2\n"
        "#define configRUN_TIME_COUNTER_TYPE uint32_t\n",
    "freertos/task.h": "static inline uint32_t ulTaskGetIdleRunTimeCounterForCore(int core) "
        "{ (void)core; return 0; }\n",
}

# The menu draws with these.
UI_SOURCES = ["components/p4_shared/p4_ui.c", "components/p4_shared/p4_font.c"]


class MenuTest(unittest.TestCase):
    def build(self, root, headers, source, extra=(), sources=UI_SOURCES):
        for name, text in headers.items():
            (root / name).parent.mkdir(exist_ok=True)
            (root / name).write_text("#pragma once\n" + text)
        binary = root / Path(source).stem
        build = subprocess.run([
            shutil.which("cc"), "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
            "-Wno-unused-parameter", "-fsanitize=address,undefined", "-g",
            "-I" + str(root), *extra,
            "-I" + str(REPO / "boards/p4_nano"), "-I" + str(REPO / "components/p4_shared"),
            "-I" + str(REPO / "components/p4_shared"),
            "-I" + str(REPO / "components/p4_shared/include"),
            "-I" + str(REPO / "components/p4_shared/include"),
            "-I" + str(REPO / "components/pcsx_platform/include"),
            str(REPO / "tools/tests" / source), *[str(REPO / path) for path in sources],
            "-o", str(binary),
        ], capture_output=True, text=True)
        self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
        return binary

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_ui(self):
        with tempfile.TemporaryDirectory() as directory:
            binary = self.build(Path(directory), {"sdkconfig.h": ""}, "ui_test.c")
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS", result.stdout)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_osd(self):
        with tempfile.TemporaryDirectory() as directory:
            binary = self.build(Path(directory), OSD_HEADERS, "osd_test.c",
                                sources=["components/p4_shared/p4_font.c"])
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS", result.stdout)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_frameskip_options(self):
        with tempfile.TemporaryDirectory() as directory:
            binary = self.build(Path(directory), {}, "frameskip_test.c",
                                ["-I" + str(REPO / "main")], ["main/pcsx_frameskip.c"])
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS", result.stdout)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_frameskip_core_order(self):
        """Auto with the core's own decision code: gpulib's decide_frameskip
        and retro_run's blocks before and after Execute, linked with the
        frontend's helpers (frameskip_order_test.c)."""
        gpu = (REPO / "components/pcsx/core/plugins/gpulib/gpu.c").read_text()
        core = (REPO / "components/pcsx/core/frontend/libretro.c").read_text()
        decide = gpu[gpu.index("static noinline void decide_frameskip("):]
        decide = decide[:decide.index("\nstatic int check_screen_intersect")]
        before = core[core.index("   /* Check whether current frame should be skipped */"):]
        before = before[:before.index("\n   /* If frameskip/timing settings have changed,")]
        after = core[core.index("   if (pl_rearmed_cbs.fskip_dirty) {"):]
        after = after[:after.index("\n\n   video_cb(")]
        inc = (decide + "\nstatic void before_execute(void)\n{\n" + before + "\n}\n"
               "\nstatic void after_execute(void)\n{\n" + after + "\n}\n")
        with tempfile.TemporaryDirectory() as directory:
            frontend = (REPO / "main/pcsx_frontend.c").read_text()
            wrap = frontend[frontend.index("void __wrap_GPUwriteStatus(uint32_t data)"):]
            wrap = wrap[:wrap.index("\n}\n") + 3]
            binary = self.build(Path(directory), {"frameskip_core.inc": inc, "frameskip_wrap.inc": wrap},
                                "frameskip_order_test.c",
                                ["-I" + str(REPO / "main")], ["main/pcsx_frameskip.c"])
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS", result.stdout)

    def test_frontend_frameskip(self):
        """The frontend answers the frameskip options from the board, reports
        changes, and gives the core a queue level before each frame: the
        speaker queue while sound plays, else frame lateness (frameskip_test
        checks the answers)."""
        frontend = (REPO / "main/pcsx_frontend.c").read_text()
        get = frontend[frontend.index("case RETRO_ENVIRONMENT_GET_VARIABLE:"):]
        self.assertLess(get.index("pcsx_frameskip_option(&frameskip, variable->key"),
                        get.index('"pcsx_rearmed_bios"'))
        update = frontend[frontend.index("case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:"):]
        update = update[:update.index("return true;")]
        self.assertIn("pcsx_frameskip_update(&frameskip, rate, changes, pcsx_profile_quiet())",
                      update)
        # The stall choice: read as pcsx_rearmed_nostalls, and a change is an update.
        self.assertIn("|| pcsx_board_stalls() != stalls || pcsx_board_interlace() != interlace;",
                      update)
        # The 480-line mode: answered from the board, a change is an update.
        ilace = get[get.index('"pcsx_rearmed_ilace_mode"'):]
        ilace = ilace[:ilace.index("return true;")]
        self.assertIn("interlace = pcsx_board_interlace();", ilace)
        self.assertIn("variable->value = modes[interlace];", ilace)
        nostalls = get[get.index('"pcsx_rearmed_nostalls"'):]
        nostalls = nostalls[:nostalls.index("return true;")]
        self.assertIn("stalls = pcsx_board_stalls();", nostalls)
        self.assertIn('variable->value = stalls ? "disabled" : "enabled";', nostalls)
        self.assertLess(get.index('"pcsx_rearmed_nostalls"'), get.index("option->default_value"))
        # Skipped frames: counted only at the core's display start decision
        # (GPU status writes, linked with --wrap), not from pictures shown.
        wrap = frontend[frontend.index("void __wrap_GPUwriteStatus(uint32_t data)"):]
        wrap = wrap[:wrap.index("\n}\n")]
        self.assertLess(wrap.index("bool active = gpu.frameskip.active;"),
                        wrap.index("__real_GPUwriteStatus(data);"))
        self.assertLess(wrap.index("pl_rearmed_cbs.fskip_force = pcsx_frameskip_target("),
                        wrap.index("__real_GPUwriteStatus(data);"))
        # gpulib's active before the write ends a skip, after it begins one.
        call = "pcsx_frameskip_gpu_display(&fskip_gpu, gpu.frameskip.set, active, gpu.frameskip.active,"
        self.assertLess(wrap.index("__real_GPUwriteStatus(data);"), wrap.index(call))
        # GPU signals for Auto only with the GPU thread and not for Weave of 480
        # lines; without them the level is the frontend's (frameskip_test).
        self.assertIn("bool signals = pcsx_vout_async() && !((gpu.status & PSX_GPU_STATUS_INTERLACE)\n"
                      "                            && interlace == PCSX_INTERLACE_WEAVE);", frontend)
        self.assertIn("occupancy = pcsx_frameskip_gpu_level(&fskip_gpu, occupancy, signals,", frontend)
        self.assertEqual(frontend.count("pcsx_profile_skipped_add("), 1)
        self.assertIn('"-Wl,--wrap=GPUwriteStatus"', (REPO / "main/CMakeLists.txt").read_text())
        status = frontend[frontend.index("case RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK:"):]
        # Auto runs with or without sound: the callback is always taken.
        self.assertIn("audio_status = callback ? callback->callback : NULL;\n        return true;",
                      status[:status.index("}")])
        loop = frontend[frontend.index("while (output_result == ESP_OK)"):]
        self.assertLess(loop.index("audio_status(true, occupancy, occupancy < threshold);"),
                        loop.index("retro_run();"))
        # Only Auto reports queue and lateness pressure.
        self.assertEqual(frontend.count("pcsx_board_audio_stretch()"), 1)
        report = loop[loop.index("if (audio_status && frameskip.rate == PCSX_FRAME_RATE_AUTO)"):]
        report = report[:report.index("audio_status(true, occupancy")]
        # The speaker queue while sound plays, else frame lateness
        self.assertIn("if (pcsx_board_audio_on())\n"
                      "                        occupancy = pcsx_frameskip_occupancy(pcsx_board_audio_fill(),\n"
                      "                                pcsx_board_audio_stretch());", report)
        self.assertIn("occupancy = pcsx_frameskip_late_occupancy(\n"
                      "                                pcsx_pacing_late(&pacing, esp_timer_get_time()),\n"
                      "                                pacing.period_us);", report)
        core = (REPO / "components/pcsx/core/frontend/libretro.c").read_text()
        register = core[core.index("static void retro_set_audio_buff_status_cb(void)"):]
        register = register[:register.index("buf_status_cb.callback")]
        self.assertEqual(register.count(
            "environ_cb(RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK, NULL);"), 2)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_menu(self):
        with tempfile.TemporaryDirectory() as directory:
            binary = self.build(Path(directory), HEADERS, "menu_test.c")
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_menu_gpu_approx(self):
        """The same checks with the GPU Approx item built in."""
        headers = {**HEADERS, "esp_attr.h": "#define EXT_RAM_BSS_ATTR\n",
                   "sdkconfig.h": HEADERS["sdkconfig.h"] + "#define CONFIG_PCSX_GPU_APPROX 1\n"
                   "#define CONFIG_PCSX_GPU_APPROX_STEP 512\n"
                   "#define CONFIG_PCSX_GPU_APPROX_STEP_PLUS 1024\n"}
        with tempfile.TemporaryDirectory() as directory:
            binary = self.build(Path(directory), headers, "menu_test.c")
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_menu_gpu_approx_board_default(self):
        """GPU Approx with a board default of Flat (the OSPTEK P4C5)."""
        headers = {**HEADERS, "esp_attr.h": "#define EXT_RAM_BSS_ATTR\n",
                   "sdkconfig.h": HEADERS["sdkconfig.h"] + "#define CONFIG_PCSX_GPU_APPROX 1\n"
                   "#define CONFIG_PCSX_GPU_APPROX_STEP 512\n"
                   "#define CONFIG_PCSX_GPU_APPROX_STEP_PLUS 1024\n"
                   "#define CONFIG_PCSX_GPU_APPROX_DEFAULT_FLAT 1\n"}
        with tempfile.TemporaryDirectory() as directory:
            binary = self.build(Path(directory), headers, "menu_test.c")
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_no_menu_settings(self):
        """Load GPU Approx and load, change and save Frame Rate without the menu."""
        headers = {**HEADERS, "esp_attr.h": "#define EXT_RAM_BSS_ATTR\n",
                   "sdkconfig.h": "#define CONFIG_PCSX_STATE_AUTO 1\n#define CONFIG_PCSX_GPU_APPROX 1\n"
                   "#define CONFIG_PCSX_GPU_APPROX_DEFAULT_FLAT 1\n"}
        with tempfile.TemporaryDirectory() as directory:
            binary = self.build(Path(directory), headers, "menu_approx_test.c", sources=())
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("no menu settings OK", result.stdout)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_menu_virtual_pad(self):
        """The same checks with the virtual pad built in, on a board without a
        working panel, and the menu layers."""
        # Also without CONFIG_PCSX_STATE_AUTO
        headers = {**HEADERS, "sdkconfig.h": HEADERS["sdkconfig.h"].replace(
                   "#define CONFIG_PCSX_STATE_AUTO 1\n", "")
                   + "#define CONFIG_PCSX_P4_VIRTUAL_PAD 1\n"}
        with tempfile.TemporaryDirectory() as directory:
            binary = self.build(Path(directory), headers, "menu_test.c",
                                sources=UI_SOURCES + ["tools/tests/p4_no_touch.c"])
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("layers", result.stdout)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_menu_bluetooth(self):
        """The Bluetooth page on a fake p4_bt."""
        headers = {**HEADERS, "sdkconfig.h": HEADERS["sdkconfig.h"]
                   + "#define CONFIG_PCSX_P4_USB_BT 1\n",
                   "esp_attr.h": "#define EXT_RAM_BSS_ATTR\n"}
        with tempfile.TemporaryDirectory() as directory:
            binary = self.build(Path(directory), headers, "menu_bt_test.c",
                                ["-Wno-unused-function",
                                 "-I" + str(REPO / "components/p4_usb_pad/include")])
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS bluetooth", result.stdout)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_menu_with_control(self):
        with tempfile.TemporaryDirectory() as directory:
            binary = self.build(Path(directory), CONTROL_HEADERS, "menu_control_test.c",
                                ["-I" + str(REPO / "components/pcsx_platform")])
            for order in ("1", "2", "3"):
                with self.subTest(order=order):
                    result = subprocess.run([str(binary), order], capture_output=True,
                                            text=True, timeout=30)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
