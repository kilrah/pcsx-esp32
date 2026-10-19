# PCSX ESP32

- PCSX ReARMed port for ESP32-P4, using ESP-IDF v6.1.
- Upstream: [notaz/pcsx_rearmed](https://github.com/notaz/pcsx_rearmed).
- Boards (ESP32-P4 with 32 MiB PSRAM):
  - ESP-EMU (default build target): disc images from a host mount, video in a
    browser viewer.
  - P4 Nano: 320x240 SPI LCD, SD card.
- Features on the P4 boards:
  - Optional RV32 dynamic recompiler.
  - Optional GPU thread on CPU1.
  - HLE BIOS; no BIOS file is needed.
  - Games and save states on the SD card.
  - Serial input and a menu in the status bar.
  - Status overlay: CPU use, FPS, speed and memory, with code cache use
    when the dynamic recompiler is on.

## Layout

- `components/pcsx/core/`: upstream PCSX ReARMed (subtree); `deps/` holds
  its submodules.
- `components/pcsx/rv32rec/`: RV32 dynamic recompiler.
- `components/pcsx/unai/`, `spu/`, `vram/`, `cspace/`, `mdec/`: P4 fast
  paths for polygons, sound mixing, VRAM writes, color conversion and MDEC output.
- `main/`: application and libretro frontend.
- `components/pcsx_platform/`: board interface and profiling.
- `boards/`: `espemu`, `p4_nano`.
- `tools/`: host tools, run scripts and tests (`tools/tests/`).
- `docs/`: [P4 boards](docs/p4-boards.md),
  [RV32 dynamic recompiler](docs/rv32rec.md),
  [profiling](docs/profiling.md).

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

- Flash with `idf.py -B BUILD_DIR -D PCSX_BOARD=BOARD -p PORT flash`.
- Board notes: [P4 boards](docs/p4-boards.md).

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

| Option (`CONFIG_PCSX_...`) | What it does | ESP-EMU | P4 Nano |
| --- | --- | --- | --- |
| `STATE_LOAD_SLOT` | State slot to load at boot (-1: none) | -1 | -1 |
| `P4_OSD` | Status overlay | - | on |
| `P4_GAME_DIR` | Game folder in `/sdcard/roms` | - | empty |
| `SD_LDO_CHAN` | LDO channel for SD power (-1: none) | - | 4 |
| `LCD_SPI_MHZ` | LCD SPI clock (MHz) | - | 80 |
| `LCD_ROTATE_180` | Rotate the LCD by 180 degrees | - | on |
| `GPU_THREAD` | Render GPU commands on CPU1 | off | off |

## Use on the P4 boards

- SD card (FAT):
  - Games: `/sdcard/roms/Game Name/Game Name.cue` with its BIN files.
    By default, the first CUE starts.
  - Save states: `/sdcard/states/ps1/Game Name/`.
- Menu: `python3 tools/p4-input.py PORT cmd home`.
- Console: a serial port at 2000000 baud. Common commands:
  - `status`, `stop`, `resume`, `screenshot`.
  - `save [0-9]`, `load [0-9]`, `game FOLDER`, `measure WARMUP FRAMES`.
- Host tools in `tools/`: `p4-input.py`, `p4-state.py`, `p4-file.py`,
  `p4-screenshot.py`, `p4-measure.py`.
  See [P4 boards](docs/p4-boards.md).

## License

- The original port code is licensed under GPL-3.0-or-later. See
  [COPYING](COPYING).
- Upstream and bundled files retain their copyright and license notices. See
  [core COPYING](components/pcsx/core/COPYING).
