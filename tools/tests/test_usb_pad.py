# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
PAD = REPO / "components/p4_usb_pad"
PARSER = PAD / "third_party/hid_report_parser"
LIBRETRO = REPO / "components/pcsx/core/deps/libretro-common/include"
SANITIZE = "-fsanitize=address,undefined"


class UsbPadTest(unittest.TestCase):
    def run_binary(self, binary, text):
        result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=120)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn(text, result.stdout)

    def build(self, command):
        build = subprocess.run(command, capture_output=True, text=True)
        self.assertEqual(build.returncode, 0, build.stdout + build.stderr)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    @unittest.skipUnless((LIBRETRO / "libretro.h").exists(), "libretro-common submodule required")
    def test_playstation(self):
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / "playstation_test"
            self.build([shutil.which("cc"), "-std=c11", "-O2", "-g", SANITIZE, "-Wall",
                        "-Wextra", "-Werror", "-I" + str(PAD), "-I" + str(LIBRETRO),
                        str(PAD / "p4_playstation_pad.c"),
                        str(REPO / "tools/tests/usb_pad_playstation_test.c"),
                        "-o", str(binary)])
            self.run_binary(binary, "USB_BT_PAD_PACKET PASS")

    @unittest.skipUnless(shutil.which("cc") and shutil.which("c++"),
                         "Host C and C++ compilers required")
    @unittest.skipUnless((LIBRETRO / "libretro.h").exists(), "libretro-common submodule required")
    def test_hid_gamepad(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            cxx = shutil.which("c++")
            # Unmodified upstream parser: warnings off, as in the firmware.
            self.build([cxx, "-std=c++17", "-O1", "-g", SANITIZE, "-w", "-c",
                        str(PARSER / "hid_report_parser.cpp"), "-o", str(root / "parser.o")])
            self.build([cxx, "-std=c++17", "-O1", "-g", SANITIZE, "-Wall", "-Wextra", "-Werror",
                        "-I" + str(PAD), "-isystem", str(PARSER), "-I" + str(LIBRETRO), "-c",
                        str(PAD / "p4_hid_gamepad.cc"), "-o", str(root / "hid.o")])
            self.build([shutil.which("cc"), "-std=c11", "-O1", "-g", SANITIZE, "-Wall",
                        "-Wextra", "-Werror", "-I" + str(PAD), "-I" + str(LIBRETRO), "-c",
                        str(REPO / "tools/tests/usb_pad_hid_test.c"),
                        "-o", str(root / "test.o")])
            binary = root / "hid_test"
            self.build([cxx, SANITIZE, str(root / "parser.o"), str(root / "hid.o"),
                        str(root / "test.o"), "-o", str(binary)])
            self.run_binary(binary, "HID_GAMEPAD PASS")

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_bt_stop_order(self):
        """usb_pad_bt_order_test.c on the functions of p4_bt_pad.c."""
        source = (PAD / "p4_bt_pad.c").read_text()

        def function(name):
            match = re.search(r"^[^\n]*\b" + name + r"\([^;]*?\)\n\{", source, re.M)
            self.assertTrue(match, name)
            pos, depth = match.end(), 1
            while depth:
                depth += (source[pos] == "{") - (source[pos] == "}")
                pos += 1
            return source[match.start():pos] + "\n"

        handle = source.index("static void bt_handle")
        branch = source[source.index("        case BT_SCAN_DONE:", handle):
                        source.index("        case BT_PIN:", handle)]
        functions = "".join(function(name) for name in (
            "bt_publish", "p4_bt_request", "p4_bt_stop_search", "bt_find_peer",
            "bt_paired_count", "bt_connect", "bt_discover", "bt_command"))
        functions += ("static void bt_handle(struct bt_pad *bt, const struct bt_event *event)\n"
                      "{\n    switch (event->type)\n    {\n" + branch
                      + "        default:\n            assert(0);\n    }\n    bt_publish(bt);\n}\n")
        functions += function("bt_profile_poll")
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "sdkconfig.h").write_text("#define CONFIG_PCSX_P4_USB_BT 1\n")
            (root / "bt_types.inc").write_text(
                source[source.index("#define BT_INQUIRY_UNITS"):source.index("static const char *TAG")])
            (root / "bt_functions.inc").write_text(functions)
            binary = root / "bt_order_test"
            self.build([shutil.which("cc"), "-std=c11", "-O1", "-g", SANITIZE, "-Wall",
                        "-Wextra", "-Werror", "-Wno-unused-function", "-I" + str(root),
                        "-I" + str(PAD / "include"), "-I" + str(PAD),
                        str(REPO / "tools/tests/usb_pad_bt_order_test.c"), "-o", str(binary)])
            self.run_binary(binary, "BT_STOP_ORDER PASS")


    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_bt_flash_prepare(self):
        """usb_bt_flash_test.c on the partition read and fault mark of p4_usb_bt.c."""
        source = (PAD / "p4_usb_bt.c").read_text()

        def function(name):
            match = re.search(r"^[^\n]*\b" + name + r"\([^;]*?\)\n\{", source, re.M)
            self.assertTrue(match, name)
            pos, depth = match.end(), 1
            while depth:
                depth += (source[pos] == "{") - (source[pos] == "}")
                pos += 1
            return source[match.start():pos] + "\n"

        mark = re.search(r"^#define BT_MARK_MAGIC .*$", source, re.M)
        self.assertTrue(mark)
        state = source[source.index("static RTC_NOINIT_ATTR uint32_t s_mark"):
                       source.index("static void bt_mark")]
        code = mark.group(0) + "\n" + state + "".join(function(name) for name in (
            "bt_mark", "bt_fault_reset", "bt_flash_task", "p4_usb_bt_prepare",
            "bt_reap", "p4_usb_bt_poll"))
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "bt_flash.inc").write_text(code)
            binary = root / "bt_flash_test"
            self.build([shutil.which("cc"), "-std=c11", "-O1", "-g", SANITIZE, "-Wall",
                        "-Wextra", "-Werror", "-Wno-unused-function", "-I" + str(root),
                        str(REPO / "tools/tests/usb_bt_flash_test.c"), "-o", str(binary)])
            self.run_binary(binary, "BT_FLASH PASS")

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_task_exit(self):
        """usb_task_exit_test.c on the task exits of p4_usb_bt.c and p4_usb_pad.c."""
        sources = {name: (PAD / name).read_text() for name in ("p4_usb_bt.c", "p4_usb_pad.c")}

        def function(source, name):
            match = re.search(r"^[^\n]*\b" + name + r"\([^;]*?\)\n\{", source, re.M)
            self.assertTrue(match, name)
            pos, depth = match.end(), 1
            while depth:
                depth += (source[pos] == "{") - (source[pos] == "}")
                pos += 1
            return source[match.start():pos] + "\n"

        bt, pad = sources["p4_usb_bt.c"], sources["p4_usb_pad.c"]
        # No task deletes itself WithCaps; the stand-ins end as the real tasks.
        for source in sources.values():
            self.assertNotIn("vTaskDeleteWithCaps(NULL)", source)
        self.assertTrue(function(bt, "bt_task").rstrip().endswith("bt_park(&s_task_done);\n}"))
        stack = function(bt, "bt_stack_task")
        self.assertIn("bt_park(&bt->stack_failed);", stack)
        self.assertTrue(stack.rstrip().endswith("bt_park(&bt->stack_done);\n}"))
        task = function(bt, "bt_task")
        self.assertLess(task.index("bt_stack_reap(bt);"), task.index("heap_caps_free(bt);"))
        self.assertLess(task.index("bool stuck"), task.index("bt_stack_reap(bt);"))
        self.assertEqual(bt.count("atomic_store(&s_active, false);"), 2)
        client = function(pad, "pad_client_task")
        self.assertTrue(client.rstrip().endswith("pad_park(&s_client_done);\n}"))
        self.assertLess(client.index("p4_usb_bt_shutdown();"), client.index("pad_park"))
        bt_code = "".join(function(bt, name) for name in (
            "bt_park", "bt_publish", "p4_usb_bt_get_info", "bt_stack_reap", "bt_reap",
            "p4_usb_bt_poll", "p4_usb_bt_shutdown"))
        pad_code = "".join(function(pad, name) for name in (
            "pad_park", "pad_reap", "pad_lib_task", "p4_usb_pad_init", "p4_usb_pad_shutdown"))
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "bt_exit.inc").write_text(bt_code)
            (root / "pad_exit.inc").write_text(pad_code)
            binary = root / "task_exit_test"
            self.build([shutil.which("cc"), "-std=gnu11", "-O1", "-g", "-pthread", SANITIZE,
                        "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-I" + str(root),
                        str(REPO / "tools/tests/usb_task_exit_test.c"), "-o", str(binary)])
            self.run_binary(binary, "TASK_EXIT PASS")

if __name__ == "__main__":
    unittest.main()
