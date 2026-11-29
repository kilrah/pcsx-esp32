# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import importlib.util
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]

HEADERS = {
    "esp_log.h": "#define ESP_EARLY_LOGI(tag, ...) ((void)(tag))\n",
    "esp_private/startup_internal.h": "typedef int esp_err_t;\n#define ESP_OK 0\n"
        "#define BIT(n) (1u << (n))\n"
        "#define ESP_SYSTEM_INIT_FN(f, stage, mask, prio) esp_err_t f(void); esp_err_t f(void)\n",
}

GOOD = {
    "CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG": "1",
    "CONFIG_PCSX_LCD_PIN_DC": "23",
    "CONFIG_PCSX_LCD_PIN_RESET": "-1",
    "CONFIG_PCSX_P4_AUDIO": "1",
    "CONFIG_PCSX_P4_AUDIO_CODEC_OPTIONAL": "1",
}

# P4 Nano values that must not reach a WT9234-TINY build.
NANO_CONFIG = """CONFIG_PCSX_P4_MENU=y
CONFIG_PCSX_P4_AUDIO=y
# CONFIG_PCSX_P4_AUDIO_CODEC_OPTIONAL is not set
CONFIG_PCSX_P4_WIFI=y
CONFIG_PCSX_LCD_PIN_DC=26
CONFIG_PCSX_LCD_PIN_RESET=25
"""


class Wt9234Test(unittest.TestCase):
    def compile_checks(self, config):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in HEADERS.items():
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_text(text)
            (root / "sdkconfig.h").write_text(
                "".join(f"#define {key} {value}\n" for key, value in config.items()))
            return subprocess.run(
                ["cc", "-std=gnu11", "-fsyntax-only", "-Werror", "-I", str(root),
                 str(REPO / "boards/wt9234/wt9234_board.c")],
                capture_output=True, text=True)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_build_checks(self):
        """The WT9234-TINY build fails on a UART console, other LCD pins, Wi-Fi
        or a required codec."""
        result = self.compile_checks(GOOD)
        self.assertEqual(result.returncode, 0, result.stderr)
        bad = {
            "uart console": {"CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG": None},
            "nano dc": {"CONFIG_PCSX_LCD_PIN_DC": "26"},
            "nano reset": {"CONFIG_PCSX_LCD_PIN_RESET": "25"},
            "usj dc": {"CONFIG_PCSX_LCD_PIN_DC": "24"},
            "wifi": {"CONFIG_PCSX_P4_WIFI": "1"},
            "codec required": {"CONFIG_PCSX_P4_AUDIO_CODEC_OPTIONAL": None},
        }
        for name, change in bad.items():
            config = dict(GOOD)
            for key, value in change.items():
                if value is None:
                    config.pop(key)
                else:
                    config[key] = value
            with self.subTest(name):
                self.assertNotEqual(self.compile_checks(config).returncode, 0)
        config = dict(GOOD)
        config.pop("CONFIG_PCSX_P4_AUDIO")
        config.pop("CONFIG_PCSX_P4_AUDIO_CODEC_OPTIONAL")
        self.assertEqual(self.compile_checks(config).returncode, 0)

    def test_board_files(self):
        """The board builds the P4 Nano sources and Kconfig, and its defaults
        follow the P4 Nano ones."""
        board = REPO / "boards/wt9234"
        cmake = (board / "CMakeLists.txt").read_text()
        self.assertIn('SRCS "../p4_nano/p4_nano_board.c" "../p4_nano/p4_nano_lcd.c" '
                      '"wt9234_board.c"', cmake)
        self.assertIn('"-u wt9234_board_keep"', cmake)
        self.assertIn('rsource "../p4_nano/Kconfig"', (board / "Kconfig").read_text())
        self.assertIn('"sdkconfig.defaults;sdkconfig.p4.defaults;sdkconfig.p4_nano.defaults;'
                      'sdkconfig.wt9234.defaults"',
                      (REPO / "CMakeLists.txt").read_text())
        self.assertIn("CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y",
                      (REPO / "sdkconfig.wt9234.defaults").read_text())
        self.assertIn('"Board: WT9234-TINY"', (board / "wt9234_board.c").read_text())

    def load_kconfig(self, board, fragment=False):
        from esp_kconfiglib import Kconfig
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "Kconfig").write_text(
                f'source "{REPO}/components/p4_shared/Kconfig"\n'
                f'source "{REPO}/components/p4_wifi/Kconfig"\n'
                f'source "{REPO}/boards/{board}/Kconfig"\n')
            (root / "sdkconfig").write_text(NANO_CONFIG)
            kconfig = Kconfig(str(root / "Kconfig"), warn=False, info=False)
            kconfig.load_config(str(root / "sdkconfig"), print_report=False)
            if fragment:
                kconfig.load_config(str(REPO / "sdkconfig.wt9234.defaults"), replace=False,
                                    print_report=False)
        return {name: kconfig.syms[name].str_value for name in (
            "PCSX_LCD_PIN_DC", "PCSX_LCD_PIN_RESET", "PCSX_P4_WIFI",
            "PCSX_P4_AUDIO_CODEC_OPTIONAL", "PCSX_WT9234")}

    @unittest.skipUnless(importlib.util.find_spec("esp_kconfiglib"), "ESP-IDF Python required")
    def test_kconfig_fixes_wt9234(self):
        """P4 Nano values in the sdkconfig do not reach the WT9234-TINY."""
        self.assertEqual(self.load_kconfig("wt9234"), {
            "PCSX_LCD_PIN_DC": "23", "PCSX_LCD_PIN_RESET": "-1", "PCSX_P4_WIFI": "n",
            "PCSX_P4_AUDIO_CODEC_OPTIONAL": "y", "PCSX_WT9234": "y"})
        self.assertEqual(self.load_kconfig("p4_nano"), {
            "PCSX_LCD_PIN_DC": "26", "PCSX_LCD_PIN_RESET": "25", "PCSX_P4_WIFI": "y",
            "PCSX_P4_AUDIO_CODEC_OPTIONAL": "n", "PCSX_WT9234": "n"})
        wt = {"PCSX_LCD_PIN_DC": "23", "PCSX_LCD_PIN_RESET": "-1", "PCSX_P4_WIFI": "n",
              "PCSX_P4_AUDIO_CODEC_OPTIONAL": "y"}
        self.assertEqual(self.load_kconfig("wt9234", True), dict(wt, PCSX_WT9234="y"))
        # A PCSX_BOARD=p4_nano build with the WT9234 defaults file stays off the USB pins.
        self.assertEqual(self.load_kconfig("p4_nano", True), dict(wt, PCSX_WT9234="n"))


if __name__ == "__main__":
    unittest.main()
