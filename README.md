# PCSX ESP32

- PCSX ReARMed port for ESP32-P4, using ESP-IDF v6.1.
- Upstream: [notaz/pcsx_rearmed](https://github.com/notaz/pcsx_rearmed).
- Boards (ESP32-P4 with 32 MiB PSRAM):
  - ESP-EMU (default build target): disc images from a host mount, video in a
    browser viewer.
  - P4 Nano: 320x240 SPI LCD, speaker, SD card.
  - WT9234-TINY: P4 Nano board code without Wi-Fi.
  - OSPTEK P4C5: 800x480 MIPI DSI LCD, touch panel, USB port.
  - Waveshare ESP32-P4-WIFI6-Touch-LCD-7B: 1024x600 MIPI DSI LCD, touch
    panel. Experimental; the hardware is untested.
  - Guition JC1060P470: 1024x600 MIPI DSI LCD, touch
    panel, SD Card
- Features on the P4 boards:
  - RV32 dynamic recompiler on CPU0, GPU renderer (UNAI) on CPU1.
  - HLE BIOS; no BIOS file is needed.
  - Games, save states and memory cards on the SD card.
  - Speaker sound with frame pacing.
  - Full-screen menu with save state pictures, a game list and settings.
  - Status overlay: CPU use, FPS, speed, memory and JIT cache.
  - Wi-Fi and File Transfer from a web browser (P4 Nano, P4C5).
  - Touch Virtual Pad, USB and Bluetooth gamepads (P4C5).

| | |
| --- | --- |
| ![In-game menu on the OSPTEK P4C5](docs/images/menu.png) | ![Virtual Pad at 100% opacity](docs/images/virtual-pad.png) |
| Menu | Virtual Pad (100% opacity) |

## Performance

- OSPTEK P4C5, RV32 dynamic recompiler, GPU Approx Flat, Frame Rate Game.
- Speed is emulated time as a percentage of real time. Task times are per
  emulated frame.

| Game | Scene | Speed | Emulator (CPU0) | GPU thread (CPU1) |
| --- | --- | ---: | ---: | ---: |
| Tekken 3 | Fight | 98.1-98.9% | 12.1-12.6 ms | 16.7-16.9 ms |
| Gran Turismo 2 (Arcade) | Race, 30 fps game | 99.7-100% | 12.1-12.2 ms | 10.0-10.1 ms |
| Tony Hawk's Pro Skater 2 | Skating | 99.7-99.8% | 9.5-9.6 ms | 12.3-12.4 ms |
| Mr. Driller | Title, 2D | 99.9-100% | 3.2-3.9 ms | 6.2-6.3 ms |

- P4 Nano and WT9234-TINY ran the same scenes at 99.6-100% speed.

| | |
| --- | --- |
| ![Tekken 3](docs/images/tekken3.png) | ![Gran Turismo 2](docs/images/gran-turismo-2.png) |
| Tekken 3 | Gran Turismo 2 (Arcade) |
| ![Tony Hawk's Pro Skater 2](docs/images/thps2.png) | ![Mr. Driller](docs/images/mr-driller.png) |
| Tony Hawk's Pro Skater 2 | Mr. Driller |

- Game screenshots:
  - Tekken 3: © Bandai Namco Entertainment Inc.
  - Gran Turismo 2: © Sony Interactive Entertainment Inc.
  - Tony Hawk's Pro Skater 2: © Activision Publishing, Inc.
  - Mr. Driller: © Bandai Namco Entertainment Inc.

## Layout

- `components/pcsx/core/`: upstream PCSX ReARMed (subtree); `deps/` holds
  its submodules.
- `components/pcsx/rv32rec/`: RV32 dynamic recompiler.
- `components/pcsx/unai/`, `spu/`, `vram/`, `cspace/`, `mdec/`: P4 fast
  paths for polygons, sound mixing, VRAM writes, color conversion and MDEC.
- `components/pcsx/pie/`: checks of the vector (PIE) code.
- `main/`: application and libretro frontend.
- `components/pcsx_platform/`: board interface and profiling.
- `components/p4_shared/`: code shared by the P4 boards (menu, overlay,
  sound, SD card, console, frame output, File Transfer).
- `components/p4_wifi/`: Wi-Fi through an ESP-Hosted co-processor.
- `components/p4_dsi/`: MIPI DSI panel output, status bars and the Virtual
  Pad (P4C5, Waveshare 7B, JC1060P470).
- `components/p4_usb_pad/`: USB gamepads and Bluetooth adapters (P4C5).
- `boards/`: `espemu`, `p4_nano`, `wt9234`, `osptek_p4c5`, `waveshare_p4_7b`,
  `guition_jc1060p470`.
- `tools/`: host tools, run scripts and tests (`tools/tests/`).
- `docs/`: [architecture](docs/architecture.md),
  [P4 boards](docs/p4-boards.md), [RV32 dynamic recompiler](docs/rv32rec.md),
  [profiling](docs/profiling.md) and README images.

## Build

- Requires ESP-IDF v6.1 and Python 3.9 or later.
- Initialize the submodules once:

```sh
git submodule update --init -- \
  components/pcsx/core/deps/libretro-common \
  components/pcsx/core/deps/libchdr
```

- Choose the board with `PCSX_BOARD`.

| Board | `PCSX_BOARD` | Example |
| --- | --- | --- |
| ESP-EMU | `espemu` (default) | `idf.py -B build-espemu build merge-bin` |
| P4 Nano | `p4_nano` | `idf.py -B build-p4 -D PCSX_BOARD=p4_nano build` |
| WT9234-TINY | `wt9234` | `idf.py -B build-wt9234 -D PCSX_BOARD=wt9234 build` |
| OSPTEK P4C5 | `osptek_p4c5` | `idf.py -B build-p4c5 -D PCSX_BOARD=osptek_p4c5 build` |
| Waveshare 7B | `waveshare_p4_7b` | `idf.py -B build-7b -D PCSX_BOARD=waveshare_p4_7b build` |
| Guition JC1060P470 | `guition_jc1060p470` | `idf.py -B build-jc1060 -D PCSX_BOARD=guition_jc1060p470 build` |

- Flash with `idf.py -B BUILD_DIR -p PORT flash`.
- Board notes: [OSPTEK P4C5](boards/osptek_p4c5/README.md),
  [Waveshare 7B](boards/waveshare_p4_7b/README.md),
  [Guition JC1060P470](boards/guition_jc1060p470/README.md),
  [P4 boards](docs/p4-boards.md).

### ESP-EMU

- Place each CUE and its BIN files together under `roms/`.
- Start the host service, then the firmware, in two terminals:

```sh
python3 tools/espemu-host.py "roms/Game Name/Game Name.cue"
tools/run-espemu.sh
```

- Open `http://127.0.0.1:8765` for video and keyboard input.
  - Arrows: D-pad. Enter: Start. Backspace: Select.
  - Z/X: Cross/Circle. A/S: Square/Triangle. Q/W: L1/R1. 1/2: L2/R2.

### Tests

- Host tests: `python3 -m unittest discover -s tools/tests -v`.

## Build options

- Set in menuconfig (`idf.py -B BUILD_DIR menuconfig`).
- `-`: not in that build.

| Option (`CONFIG_PCSX_...`) | What it does | ESP-EMU | P4 Nano | WT9234-TINY | P4C5 | Waveshare 7B | JC1060P470 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `RV32REC` | RV32 dynamic recompiler | - | on | on | on | on | on |
| `RV32REC_CODE_KB` | Dynamic recompiler code cache (KiB) | - | 8192 | 8192 | 8192 | 8192 | 8192 |
| `GPU_APPROX` | GPU Approx in the menu and console | off | on | on | on | on | on |
| `GPU_APPROX_DEFAULT` | GPU Approx before a saved choice | - | Flat | Flat | Flat | Flat | Flat |
| `GPU_APPROX_FLAT` | Flat Max Diff before a saved choice (of 255) | - | 16 | 16 | 16 | 16 | 16 |
| `PACE_GPU` | Hold the emulator before a frame while the GPU limits the frame rate | - | off | off | on | off | off |
| `FRAME_PACING` | Pace frames to the game's rate | off | on | on | on | on | on |
| `STATE_LOAD_SLOT` | State slot to load at boot (-1: none) | -1 | -1 | -1 | -1 | -1 | -1 |
| `STATE_AUTO` | Auto state save and load | on | on | on | on | on | on |
| `P4_MENU` | Full-screen menu | - | on | on | on | on | on |
| `P4_OSD` | Status overlay | - | on | on | on | on | on |
| `P4_GAME_DIR` | Game folder in `/sdcard/roms` | - | empty | empty | empty | empty | empty |
| `P4_AUDIO` | Speaker sound | - | on | on | on | on | on |
| `P4_AUDIO_VOLUME_DB` | Volume at first boot (dB) | - | -18 | -18 | -18 | -18 | -18 |
| `P4_AUDIO_HIGH_PASS` | Speaker high-pass filter | - | off | off | 300 Hz | off | off |
| `P4_AUDIO_AMPLIFIER_GPIO` | Speaker amplifier enable GPIO | - | 53 | 53 | 53 | 53 | 11 |
| `P4_AUDIO_STRETCH` | Sound when the game cannot keep up | - | wsola | wsola | wsola | wsola | wsola |
| `SD_LDO_CHAN` | LDO channel for SD power (-1: none) | - | 4 | 4 | -1 | 4 | 4 |
| `P4_WIFI` | Wi-Fi in the menu | - | on | - | on | off | on |
| `P4_USB_PAD` | USB gamepads | - | - | - | on | - | - |
| `P4_USB_BT` | USB Bluetooth adapters | - | - | - | on | - | - |
| `LCD_SPI_MHZ` | LCD SPI clock (MHz) | - | 80 | 80 | - | - | - |
| `LCD_ROTATE_180` | Rotate the LCD by 180 degrees | - | on | on | off | off | off |


## Adding a board

- Start from the closest board:
  - SPI LCD (ST7789): reuse the P4 Nano code, as `boards/wt9234/` does.
  - MIPI DSI LCD: copy `boards/waveshare_p4_7b/` (uses `components/p4_dsi/`).
- Files:
  - `boards/BOARD/CMakeLists.txt`: the board component.
  - `boards/BOARD/Kconfig`: board symbol and panel values.
  - `sdkconfig.BOARD.defaults`: board settings, applied after
    `sdkconfig.p4.defaults`.
  - Add `BOARD` to `PCSX_BOARD` in the top `CMakeLists.txt`.
- Option names below drop `CONFIG_PCSX_` unless written in full.
- Board functions: `p4_board_sd_power()` and `p4_board_interlace_modes()`.
- SPI panel options: `LCD_SPI_MHZ`, `LCD_PIN_DC`, `LCD_PIN_RESET`,
  `LCD_BGR`, `LCD_INVERT_COLORS`, `LCD_ROTATE_180`.
- DSI panel:
  - `DSI_NATIVE_WIDTH`, `DSI_NATIVE_HEIGHT`: panel size in scan
    order.
  - `DSI_ROTATION`: 0 for a landscape panel, 90 for a portrait panel
    shown as landscape (P4C5). Add 180 with `LCD_ROTATE_180`.
  - `p4_dsi_panel`: lanes, clock, timing, init commands, power and
    backlight.
  - `p4_dsi_touch_chip`: touch I2C address, reset, probe and read. Select
    `P4_VIRTUAL_PAD` for the Virtual Pad.
- Recommended settings:
  - Keep `sdkconfig.p4.defaults`: dynamic recompiler, GPU thread, GPU
    Approx Flat.
  - `CONFIG_PCSX_PACE_GPU=y` (on for the P4C5).
  - `CONFIG_PCSX_SD_LDO_CHAN=-1` when the card has its own supply.
  - `CONFIG_PCSX_P4_WIFI` off without an ESP-Hosted 2.x co-processor.
  - `CONFIG_ESP32P4_REV_MIN_*` for the chip revision.

## Use on the P4 boards

- SD card (FAT):
  - Games: `/sdcard/roms/Game Name/Game Name.cue` with its BIN files. The
    first CUE starts; the Game List changes it.
  - Save states: `/sdcard/states/ps1/Game Name/`.
  - Memory card 1: `/sdcard/saves/ps1/Game Name/Game Name.mcd`.
  - Settings: `/sdcard/settings.txt`.
- Menu: Select and Start together, Menu on the Virtual Pad, Home on a
  gamepad, or `python3 tools/p4-input.py PORT cmd home`.
  - Main page: Resume, Slot, Save State, Load State, Reset Game, Game List,
    File Transfer, Settings.
  - Settings: Frame Rate, Auto Threshold, Volume, Mute, CPU Stalls,
    Interlace, GPU Approx, Flat Max Diff, Virtual Pad, Pad Opacity, Auto
    Save, Auto Load, Wi-Fi, Bluetooth.
- Frame Rate: Game (default), Auto, or a target of 60, 45, 30, 24 or 20 fps.
- GPU Approx:
  - Flat (default on the P4 boards): Gouraud polygons whose vertex colors
    differ by at most Flat Max Diff (16 of 255) use one shading color.
  - Auto, Auto+ and Full: one texel per pixel pair on supported textured
    polygons: magnified (Auto), 1:1 or larger (Auto+) or all (Full).
  - Auto+ Flat and Full Flat combine both.
- File Transfer: the menu shows a web address. The page lists, uploads,
  downloads, renames and deletes SD card files.
- Console: a serial port at 2000000 baud (USB Serial/JTAG on the
  WT9234-TINY). Common commands:
  - `status`, `info`, `stop`, `resume`.
  - `save [0-9|auto]`, `load [0-9|auto]`.
  - `game FOLDER`, `volume +|-`, `mute on|off`.
  - `framerate`, `approx`, `flatdiff`, `screenshot`, `measure WARMUP FRAMES`.
- Host tools in `tools/`: `p4-input.py` (buttons), `serial-pad` (keyboard
  and gamepad), `p4-state.py`, `p4-file.py`, `p4-screenshot.py` and
  `p4-measure.py`. See [P4 boards](docs/p4-boards.md).

## License

- The original port code is licensed under GPL-3.0-or-later. See
  [COPYING](COPYING).
- Upstream and bundled files retain their copyright and license notices.
- See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for the components
  and notices included in firmware builds.
