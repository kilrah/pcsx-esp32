# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
PLATFORM = REPO / "components/pcsx_platform"
CORE = REPO / "components/pcsx/core/libpcsxcore"
HEADERS = {
    "esp_err.h": """
typedef int esp_err_t;
enum { ESP_OK, ESP_FAIL = -1, ESP_ERR_NO_MEM = 0x101, ESP_ERR_INVALID_ARG,
       ESP_ERR_INVALID_STATE, ESP_ERR_INVALID_SIZE, ESP_ERR_NOT_FOUND,
       ESP_ERR_TIMEOUT = 0x107, ESP_ERR_INVALID_RESPONSE = 0x108 };
static inline const char *esp_err_to_name(esp_err_t e) { (void)e; return ""; }
""",
    # The arguments are used and the format checked; nothing is printed.
    "esp_log.h": """
#include <stdio.h>
#define ESP_LOG_FAKE(tag, format, ...) ((void)(tag), (void)snprintf(NULL, 0, format, ##__VA_ARGS__))
#define ESP_LOGI(tag, ...) ESP_LOG_FAKE(tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) ESP_LOG_FAKE(tag, __VA_ARGS__)
#define ESP_LOGE(tag, ...) ESP_LOG_FAKE(tag, __VA_ARGS__)
""",
    "esp_rom_crc.h": """
#include <stdint.h>
uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *data, uint32_t length);
""",
    "esp_timer.h": "#include <stdint.h>\nint64_t esp_timer_get_time(void);\n",
    "esp_heap_caps.h": """
#include <stddef.h>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
void *heap_caps_malloc(size_t size, unsigned caps);
void heap_caps_free(void *p);
""",
    "freertos/FreeRTOS.h": """
#include <stdint.h>
typedef uint32_t TickType_t;
typedef int BaseType_t;
typedef struct fake_semaphore *SemaphoreHandle_t;
typedef void *TaskHandle_t;
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define pdFAIL 0
#define portMAX_DELAY 0xffffffffu
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define tskIDLE_PRIORITY 0
""",
    "freertos/semphr.h": """
#include "freertos/FreeRTOS.h"
SemaphoreHandle_t xSemaphoreCreateMutex(void);
SemaphoreHandle_t xSemaphoreCreateBinary(void);
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks);
BaseType_t xSemaphoreGive(SemaphoreHandle_t s);
""",
    "freertos/task.h": """
#include "freertos/FreeRTOS.h"
BaseType_t xTaskCreatePinnedToCoreWithCaps(void (*fn)(void *), const char *name,
        uint32_t stack, void *arg, unsigned priority, TaskHandle_t *task, int core,
        unsigned caps);
void xTaskNotifyGive(TaskHandle_t task);
uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t ticks);
void vTaskDelay(TickType_t ticks);
""",
}


class MemcardTest(unittest.TestCase):
    def build_and_run(self, source, *args, include=None, defines=()):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in HEADERS.items():
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_text("#pragma once\n" + text)
            for name, text in (include or {}).items():
                (root / name).write_text(text)
            binary = root / "test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-g", *defines, "-I" + str(root),
                "-I" + str(PLATFORM), "-I" + str(PLATFORM / "include"),
                str(REPO / "tools/tests" / source), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            files = root / "files"
            files.mkdir()
            result = subprocess.run([str(binary), *[str(files) if a == "FILES" else a
                                                    for a in args]],
                                    capture_output=True, text=True, timeout=300)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS", result.stdout)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_pending_sector_across_state_load(self):
        """A sector write cut by a state save, finished after its load, through
        the core's SIO card code, the hook and the card files
        (memcard_core_test.c)."""
        sio = (CORE / "sio.c").read_text()
        start = sio.index("#define TX_RDY")
        end = sio.index("#if 0\nunsigned short sioReadStat16")
        save = sio.index("#ifdef SIO_MCD_SAVE_HOOK")
        save_end = sio.index("\n}\n", sio.index("void SaveMcd(")) + 3
        freeze = sio.index("void sioReset() {")
        freeze_end = sio.index("\n}\n", sio.index("int sioFreeze(")) + 3
        self.build_and_run("memcard_core_test.c", "FILES",
                           include={"sio_card.inc": sio[start:end] + sio[save:save_end]
                                    + sio[freeze:freeze_end]},
                           defines=["-DSIO_MCD_SAVE_HOOK=counted_hook"])

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_files(self):
        """Generations, cuts, recovery, imports and markers (memcard_file_test.c)."""
        self.build_and_run("memcard_file_test.c", "FILES")

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_writer(self):
        """Hook, captures, deadlines and forced commits (memcard_test.c)."""
        self.build_and_run("memcard_test.c")

    def test_hook_in_save(self):
        """SaveMcd() calls the hook first; the build names the frontend's."""
        sio = (CORE / "sio.c").read_text()
        body = sio[sio.index("void SaveMcd(char *mcd, char *data, uint32_t adr, int size) {"):]
        body = body[:body.index("\n}\n")]
        self.assertLess(body.index("SIO_MCD_SAVE_HOOK(data, adr, size);"),
                        body.index("if (mcd == NULL"))
        cmake = (REPO / "components/pcsx/CMakeLists.txt").read_text()
        self.assertIn("SIO_MCD_SAVE_HOOK=pcsx_memcard_written", cmake)
        self.assertIn("pcsx_memcard_written(const char *data, uint32_t adr, int size)",
                      (PLATFORM / "pcsx_memcard.c").read_text())

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_hook_only_when_defined(self):
        """Without SIO_MCD_SAVE_HOOK sio.c has no hook code; with it, one
        declaration and one call, which a firmware without the frontend's
        function cannot link."""
        def preprocess(*defines):
            result = subprocess.run([
                shutil.which("cc"), "-E", "-P", *defines,
                "-I" + str(CORE.parent / "include"), "-I" + str(CORE),
                "-I" + str(CORE.parent / "deps/libretro-common/include"), str(CORE / "sio.c"),
            ], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            return result.stdout
        self.assertNotIn("pcsx_memcard_written", preprocess())
        hooked = preprocess("-DSIO_MCD_SAVE_HOOK=pcsx_memcard_written")
        self.assertEqual(hooked.count("pcsx_memcard_written"), 2)
        self.assertIn("void pcsx_memcard_written(const char *data, uint32_t adr, int size);",
                      hooked)

    def test_card_writes_reach_save(self):
        """The card RAM writes of the core and their spans, as the hook expects.
        A change here needs the hook coverage checked again."""
        calls = []
        for name in ("sio.c", "psxbios.c"):
            text = (CORE / name).read_text()
            calls += [re.sub(r"\s+", " ", m) for m in re.findall(r"SaveMcd\(([^;]*)\);", text)]
        self.assertEqual(sorted(calls), sorted([
            "Config.Mcd1, Mcd1Data, (adrL | (adrH << 8)) * 128, 128",
            "Config.Mcd2, Mcd2Data, (adrL | (adrH << 8)) * 128, 128",
            "Config.Mcd1, Mcd1Data, offset, size",
            "Config.Mcd2, Mcd2Data, offset, size",
            "cfg, ptr, 128, 128 * 15",
            "Config.Mcd##mcd, Mcd##mcd##Data, 128 * i + 0xa, 0x76",
            "Config.Mcd##mcd, Mcd##mcd##Data, 128 * i, 1",
            "Config.Mcd1, Mcd1Data, a1 * 128, 128",
            "Config.Mcd2, Mcd2Data, a1 * 128, 128",
        ]))

    def test_restore_does_not_touch_the_card(self):
        """A state load stores the card before the core restores; from that
        store to the end of the restore (or its restart) no card write can
        happen: no guest code runs, and the restore code neither calls
        SaveMcd() nor writes card RAM."""
        state = (REPO / "main/pcsx_state.c").read_text()
        load = state[state.index("esp_err_t pcsx_state_load(unsigned slot)"):]
        self.assertLess(load.index("pcsx_memcard_commit() != ESP_OK"),
                        load.index("result = core_state(&s, false);"))
        misc = (CORE / "misc.c").read_text()
        sio = (CORE / "sio.c").read_text()
        libretro = (CORE.parent / "frontend/libretro.c").read_text()
        freeze = sio[sio.index("int sioFreeze(void *f, int Mode) {"):]
        bodies = [
            misc[misc.index("int LoadState(const char *file) {"):misc.index("int CheckState(")],
            freeze[:freeze.index("\n}\n")],
            libretro[libretro.index("bool retro_unserialize(const void *"):
                     libretro.index("/* cheats */")],
        ]
        for body in bodies:
            for name in ("SaveMcd", "Mcd1Data", "Mcd2Data", "LoadMcd"):
                self.assertNotIn(name, body)

    def test_card_files_settled_first(self):
        """An upload cut by a reset is settled before a card is read; while it
        cannot be, the card is refused (no load, no store, no game change)."""
        board = (REPO / "components/p4_shared/p4_board.c").read_text()
        path = board[board.index("esp_err_t pcsx_board_card_path("):]
        path = path[:path.index("\n}\n")]
        self.assertLess(path.index("p4_transfer_recover() != ESP_OK"),
                        path.index("return game_file_path("))
        self.assertIn("return ESP_ERR_INVALID_STATE;", path)
        frontend = (REPO / "main/pcsx_frontend.c").read_text()
        self.assertIn("else if (card_result == ESP_ERR_INVALID_STATE)\n"
                      "                pcsx_memcard_refuse();", frontend)

    def test_frontend_order(self):
        """The card loads after the game and before a boot state load; it is
        stored before the game unloads and before a game change."""
        frontend = (REPO / "main/pcsx_frontend.c").read_text()
        load = frontend.index("if (!retro_load_game(&game))")
        start = frontend.index("pcsx_memcard_start(card_path")
        state = frontend.index("state_result = pcsx_state_load(load_slot);")
        self.assertLess(load, start)
        self.assertLess(start, state)
        stop = frontend.index("pcsx_memcard_stop();")
        self.assertLess(stop, frontend.index("retro_unload_game();", stop))
        board = (REPO / "components/p4_shared/p4_board.c").read_text()
        game = board[board.index("static void game_change(const char *folder"):]
        game = game[:game.index("\n}\n")]
        # Card, then the auto slot, then the game choice and the restart
        self.assertLess(game.index("pcsx_memcard_commit() != ESP_OK"),
                        game.index("pcsx_control_held_state(false,"))
        self.assertLess(game.index("pcsx_control_held_state(false,"),
                        game.index("p4_menu_settings_save()"))
        self.assertLess(game.index("p4_menu_settings_save()"),
                        game.index("fopen(SD_GAME_FILE"))
        self.assertLess(game.index("pcsx_memcard_commit() != ESP_OK"),
                        game.index("fopen(SD_GAME_FILE"))
        self.assertLess(game.index("pcsx_memcard_commit() != ESP_OK"),
                        game.index("esp_restart();"))
