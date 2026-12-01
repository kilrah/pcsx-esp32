# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
FLAGS = ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-g", "-fno-sanitize-recover=all"]


def body(source, signature):
    """The text of one C function, from its signature to its closing brace."""
    start = source.index(signature)
    return source[start:source.index("\n}\n", start)]


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class AudioTest(unittest.TestCase):
    def build_and_run(self, sources, includes, extra=(), args=(), defines=()):
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / "test"
            build = subprocess.run([
                shutil.which("cc"), *FLAGS, *extra, *defines,
                *["-I" + str(REPO / path) for path in includes],
                *[str(REPO / path) for path in sources], "-lm", "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary), *args], capture_output=True, text=True,
                                    timeout=120)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS", result.stdout)

    def test_player(self):
        self.build_and_run(["tools/tests/audio_play_test.c"],
                           ["boards/p4_nano", "components/p4_shared", "components/p4_shared/include"],
                           ["-fsanitize=address,undefined"])

    def test_player_threads(self):
        """The writer and the player on two threads, with TSan."""
        self.build_and_run(["tools/tests/audio_play_test.c"],
                           ["boards/p4_nano", "components/p4_shared", "components/p4_shared/include"],
                           ["-O1", "-pthread", "-fsanitize=thread"], ["threads"])

    def test_pacing(self):
        self.build_and_run(["tools/tests/pacing_test.c", "main/pcsx_pacing.c"], ["main"],
                           ["-fsanitize=address,undefined"])

    def test_settings(self):
        with tempfile.TemporaryDirectory() as directory:
            headers = Path(directory) / "headers"
            headers.mkdir()
            (headers / "esp_log.h").write_text(
                "#pragma once\n#include <stdio.h>\n"
                "#define ESP_LOGE(tag, ...) ((void)(tag), fprintf(stderr, __VA_ARGS__), fputc('\\n', stderr))\n"
                "#define ESP_LOGI ESP_LOGE\n")
            (headers / "esp_err.h").write_text("#pragma once\ntypedef int esp_err_t;\n")
            path = Path(directory) / "settings.txt"
            self.build_and_run(["tools/tests/settings_test.c"],
                               [headers, "components/p4_shared", "components/p4_shared/include"],
                               ["-fsanitize=address,undefined"],
                               defines=[f'-DSETTINGS_PATH="{path}"'])

    def test_frontend_flushes(self):
        """Sound queued before a stop, a save or load, a reset or a resume
        is dropped; the speaker restarts muted at its target (test_player)."""
        frontend = (REPO / "main/pcsx_frontend.c").read_text()
        for signature in ("static void quiesce(void)",
                          "static esp_err_t state_action(bool load, unsigned slot)",
                          "static void reset_action(void)"):
            text = body(frontend, signature)
            self.assertIn("pcsx_board_audio_flush();", text, signature)
            self.assertLess(text.index("pcsx_board_audio_flush();"), text.index("drain_work();"))
        wait = re.search(r"if \(pcsx_control_wait\(quiesce, state_action, reset_action\)\)\s*"
                         r"\{(.*?)\n                \}", frontend, re.S)
        self.assertIsNotNone(wait)
        self.assertIn("pcsx_board_audio_flush();", wait.group(1))
        self.assertIn("pcsx_pacing_restart(", wait.group(1))
        # The mix is lowered only with a speaker, so builds without one keep the core's level.
        self.assertIn("if (pcsx_board_audio())\n        spu_config.iVolume = 512;", frontend)


    def test_mute_setting(self):
        """Mute is read from settings.txt at start, saved by upkeep like the volume, and
        reaches only the DAC update: the queue writer and the pacing balance never see it."""
        speaker = (REPO / "components/p4_shared/p4_audio.c").read_text()
        self.assertIn('mute_saved = p4_setting_get("mute", text, sizeof(text)) && !strcmp(text, "on");',
                      speaker)
        self.assertIn('save("mute", mute ? "on" : "off");', speaker)
        self.assertEqual(speaker.count("atomic_load(&muted), atomic_load(&volume_db));"), 2)
        for name in ("size_t pcsx_board_audio_write(", "float pcsx_board_audio_balance("):
            body = speaker[speaker.index(name):]
            body = body[:body.index("\n}\n")]
            self.assertNotIn("muted", body)
        player = speaker[speaker.index("static void player_task("):]
        player = player[:player.index("\n}\n")]
        self.assertEqual(player.count("muted"), 2)

    def test_speaker_restart(self):
        """The speaker task's write_block and player_task with an I2S model
        that keeps the DMA buffers over a disable: sound comes back with
        silence first (audio_restart_test.c)."""
        speaker = (REPO / "components/p4_shared/p4_audio.c").read_text()
        task = (body(speaker, "static void write_block(") + "\n}\n\n"
                + body(speaker, "static void player_task(") + "\n}\n")
        with tempfile.TemporaryDirectory() as directory:
            (Path(directory) / "audio_task.inc").write_text(task)
            self.build_and_run(["tools/tests/audio_restart_test.c", "components/p4_shared/p4_audio_play.c"],
                               ["boards/p4_nano", "components/p4_shared", "components/p4_shared/include"],
                               ["-I" + directory, "-Wno-unused-function", "-Wno-unused-parameter",
                                "-fsanitize=address,undefined"])

    def test_speaker_off(self):
        """While off, the speaker task keeps the queue empty (test_player) and
        reports no stretch."""
        speaker = (REPO / "components/p4_shared/p4_audio.c").read_text()
        off = speaker[speaker.index("        if (!player->on)\n"):]
        off = off[:off.index("continue;")]
        self.assertIn("audio_player_idle(player, &queue);", off)
        self.assertIn("atomic_store(&ratio, 65536);", off)


if __name__ == "__main__":
    unittest.main()
