# P4 boards

- Details of the P4 board builds, devices, menu, console and host tools.

- Build with `PCSX_BOARD=p4_nano`. The default board is `espemu`.
  - Other boards keep their configuration in `<build dir>/sdkconfig`.
  - Defaults: `sdkconfig.defaults` and `sdkconfig.p4_nano.defaults`.

```sh
idf.py -B build-p4 -D PCSX_BOARD=p4_nano build
idf.py -B build-p4 -D PCSX_BOARD=p4_nano -p PORT flash
```

- For faster flashing, add `-b 2000000` after `-p PORT`.
- The P4 Nano uses a 4 MiB app partition in `partitions_p4_nano.csv`.

- SD card: FAT, SDMMC slot 0, powered by on-chip LDO channel 4.
  - Place each CUE and its BIN files in `/sdcard/roms/` or one folder below,
    such as `/sdcard/roms/Game Name/Game Name.cue`.
  - The first CUE by path name starts. Names starting with `.` are skipped.
  - `CONFIG_PCSX_P4_GAME_DIR` names a folder in `/sdcard/roms/`; the first
    CUE in that folder starts instead.
  - Up to 48 files can be open. The core keeps the CUE and all its BIN files
    open while it reads the CUE, so a CUE can list up to 47 files.
    A CUE with more files does not start.
- LCD: ST7789 320x240 on SPI2 (SCLK 20, MOSI 21, CS 5, DC 26, RST 25, BL 32).
  - SPI clock, color order, inversion, and rotation are under
    "PCSX P4 Nano" in menuconfig. The SPI clock defaults to 80 MHz.
  - The core outputs RGB565 and halves 512/640-pixel-wide and interlaced frames.
  - The PPA scales each frame to the panel:
    - Width is scaled to about 320 pixels, because PS1 frames are 4:3 at any
      width.
    - Heights up to 240 lines stay 1:1 and are centered.
      Taller frames shrink to fit.
    - Scale factors use 1/16 steps, rounded to the nearest. When a factor is
      not exact, edge pixels are cropped or thin side borders remain.
      Examples: 256 and 320 fill 320; 368 shows 365 source pixels in 319;
      384 shows all pixels in 312 with 4-pixel borders.
  - With `CONFIG_PCSX_GPU_THREAD_VOUT` off, the core uses one PSRAM frame
    buffer to retain partial display updates. It waits for PPA reads to
    finish before reusing the buffer.
  - Three panel buffers rotate. A task on CPU1 sends the newest frame,
    so emulation does not wait for the SPI.
- L1 data cache autoload: misses and hits in PSRAM outside VRAM load the next
  cache lines (`CONFIG_PCSX_P4_DCACHE_AUTOLOAD`, default PSRAM except VRAM).
  - Other choices: off, PS1 RAM, PS1 RAM with VRAM, and all PSRAM.
  - `CONFIG_PCSX_P4_DCACHE_AUTOLOAD_MISS_ONLY` loads them on misses only.
  - DMA writes into a covered area: PPA VRAM fills pause autoload; SD reads
    and screen captures drop the lines loaded during the DMA.
- `CONFIG_PCSX_GPU_THREAD` runs the GPU renderer on CPU1 (default off).
  - The emulator queues drawing commands. It waits where it needs results,
    such as VRAM reads and display updates.
  - `gpu_wait` measures frontend mutex/condition waits, including wakeup
    scheduling. It is part of `gpu`, not CPU1 execution time.
  - At the first queue unlock after 100 ms, the GPU thread delays one tick
    if the CPU1 idle counter has not advanced. This lets the idle task run.
  - Video output conversion stays on the emulator task, after the drawing
    it shows.
  - `CONFIG_PCSX_GPU_THREAD_VOUT` queues display updates with the drawing
    commands instead (default off). The GPU thread converts each frame after
    the drawing before it, into one of two PSRAM source buffers, and
    continues with the next commands.
    - Frames get the same size and halving as in the core.
    - Two source buffers are allocated only with this option.
    - The emulator waits while two queued frames are not yet converted.
    - The GPU thread starts the PPA scale of the frame when the PPA and a
      panel buffer are free; otherwise a task on CPU0 starts it later. A frame
      that waits for the PPA is replaced by a newer one.
    - `CONFIG_PCSX_P4_OUTPUT_NO_DROP` keeps every frame for checking output.
      Emulation then slows to the panel rate.
  - CPU1 use includes the renderer, frame conversion, LCD task and other tasks.
- Status overlay: the PPA shows the game at half brightness in the top and
  bottom 15-row bars. Text has a one-pixel shadow.
  - Top: CPU0/CPU1 use, chip temperature, panel FPS, and speed (`SPD`).
  - Bottom: free internal RAM (`RAM`), its minimum (`MIN`), and used/total
    PSRAM (`PS`).
  - Bottom center, with the RV32 recompiler: used/total code cache (`JIT`)
    and flushes because the cache was full (`F`, up to 99).
  - Values update every second; warnings are yellow and critical values red.
    FPS is not colored, since games often draw at half the video rate.
    Text and shadows are redrawn only when the displayed values change.
  - Without new frames, changed status rows are sent over the last frame.
  - The bar blends and large GPU VRAM fills use the PPA blend engine one at a
    time, in request order.
  - Disable `CONFIG_PCSX_P4_OSD_BLEND` to use black bars instead.
  - Disable `CONFIG_PCSX_P4_OSD` to measure without the overlay.
- Serial commands: send one command per line at 2000000 baud by default.
  - ROM output stays at 115200. Second-stage output uses the flashed
    bootloader's rate; app-only flashing leaves that rate unchanged.
  - `stop`: finish the current frame and pending GPU work, then sleep
    until resumed.
  - `resume`: continue the same game state.
  - `status`: print the game state and total executed frames.
  - `screencrc`: report CRC32 for the captured RGB565 image (`lcd=`) and
    RGB8 game rows 15-224 (`game=`, without PNG filter bytes).
  - `measure WARMUP FRAMES`: measure one frame range; see [Profiling](profiling.md).
  - `game FOLDER`: restart with the game in `/sdcard/roms/FOLDER` for the
    next boot only (`/sdcard/game.txt`, removed when read). `game keep
    FOLDER` keeps it for every boot; `game -` removes it, so
    `CONFIG_PCSX_P4_GAME_DIR` applies again. `game` prints the saved folder
    and the folders. The boot log prints `Game source:`.
  - `info`: print the build version, the ELF SHA256 prefix, the app
    partition, and the `Game:` and `Game source:` lines of this boot.
  - `save [0-9]`, `load [0-9]`: save or load a state slot; the default is 0.
    Requests run between frames, including while stopped. Loading while
    stopped keeps the game stopped; the picture updates after `resume`.
  - The game still starts automatically at boot. Stopping does not turn off
    the board or LCD; the status overlay and console stay active.
  - On resume, the incomplete profiling interval is discarded. Frame totals
    are kept, and the next interval excludes the stopped time.
- Serial input: binary messages share the console with text commands.
  - Format: `components/pcsx_platform/include/pcsx_serial_protocol.h`.
    Each message replaces the held buttons (RetroPad bits) and may carry one
    command. Buttons are released 500 ms after the last message.
  - Commands: save and load with a slot, status, home, screenshot, stop,
    resume and reset. Each prints `SERIAL seq=N command=NAME slot=N
    result=R`; save, load and reset also report completion.
  - A reset runs in the next frame, after `resume` while stopped;
    `Game reset at frame N` follows that frame. Until then, save, load and
    reset requests are busy. `p4-input.py cmd reset` checks the state first
    and fails with exit status 3 on a stopped game, or resumes it with
    `--resume`.
  - From the host, close other serial monitors first:

```sh
python3 tools/p4-input.py PORT tap START
python3 tools/p4-input.py PORT hold RIGHT --ms 2000
python3 tools/p4-input.py PORT seq steps.txt
python3 tools/p4-input.py PORT cmd save 1
```

  - A sequence file has one `BUTTONS MS` or `cmd NAME [SLOT]` per line.
    Buttons are joined by `+`, such as `CROSS+RIGHT`; `none` releases all.
  - Input is not read while a screenshot is printed; the tool sends no input
    while it waits for a command, and held buttons are released.
  - A stopped game reads no buttons (after `measure`, or a load while
    stopped). `tap`, `hold` and `seq` check the state first, and a sequence
    again after each command; they fail with exit status 3, or resume the
    game with `--resume`. With the menu open, buttons go to the menu.
- Menu: serial `home` opens a line in the bottom status bar and stops the
  game; `home` again closes it. Result `busy` inside a measured range.
  - `MENU [Resume]  Slot 3   Save   Load   Reset`: LEFT and RIGHT select,
    UP and DOWN change the slot (0-9), CROSS or START run the item, CIRCLE
    closes. The game gets no buttons while the menu is open.
  - Resume resumes the game. Save keeps the menu open and shows the result.
    Load closes the menu and resumes after a successful load; a failure
    stays shown. Reset closes the menu and resumes, so the reset runs.
  - Closing with CIRCLE or `home` restores the state from before opening;
    `resume` and `measure` close the menu first.
  - `status` adds `Menu open, item=NAME slot=N` while it is open. The game
    rows of the picture stay as they were.
- Save states on SD:
  - `/sdcard/roms/Game/Game.cue` uses
    `/sdcard/states/ps1/Game/Game.state` for slot 0, `.state1` to `.state9`
    for the other slots. Folders are created on save.
  - Files contain a checked container and the core state. Loads require
    the same CUE path, matching state size and an intact checksum.
  - Writes use a temporary file. The previous slot remains in `.bak`
    during replacement and can be loaded if replacement was interrupted.
  - Saving needs a temporary 4.25 MiB PSRAM buffer; loading needs two.
    Failed loads restore the preceding core state.
  - `CONFIG_PCSX_STATE_LOAD_SLOT` selects a slot to load at boot; `-1`
    disables it. Missing or invalid files are logged and normal boot continues.
  - Boot loads precede profiling. Range frame numbers then count frames
    executed after loading. Leave a warm-up interval for JIT compilation.
    Manual save/load interrupts the active profiling interval; executed
    frame totals are kept.
  - From the host: `python3 tools/p4-state.py PORT save 0` or
    `python3 tools/p4-state.py PORT load 0`. Close other serial monitors first.
  - Host tools select baud from `--baud` or `--build BUILD_DIR`, then
    `PCSX_P4_BAUD`, then 2000000. `--build` reads `config/sdkconfig.json`.
- SD files over the console (read only):
  - `file ls [DIR]` lists a folder; `file get PATH` sends a file in 64 KiB
    base64 chunks with chunk and file CRC32 checks.
    `file part FIRST COUNT PATH` resends chunks.
  - Chunks that get smaller go as raw deflate data (`deflate=SIZE` on the
    `FILE_CHUNK` line). `file raw get` and `file raw part` send them as is.
  - Paths are absolute or relative to `/sdcard`; `..` is rejected.
  - Transfers hold the game between frames and preserve its running or
    stopped state. Save/load/reset requests are busy during a transfer;
    pending requests and measured ranges reject transfers with `FILE_ERROR busy`.
    Other console input waits until the transfer ends.
  - At 2000000 baud a 4.25 MiB state takes 12-16 s (37-49% sent), or 32 s
    as is.

```sh
python3 tools/p4-file.py PORT ls "/sdcard/states/ps1/Mr. Driller (USA)"
python3 tools/p4-file.py PORT get "states/ps1/Mr. Driller (USA)/Mr. Driller (USA).state1" md1.state
python3 tools/p4-state.py PORT pull 1 --game "Mr. Driller (USA)" --output md1.state
```

  - Tools show transfer progress and retry damaged or missing chunks up to
    three times. They write the local file only when complete and print its
    CRC32. `pull` copies the slot file from `/sdcard/states/ps1/GAME`.
    `--raw` asks for chunks as is.
- Screenshot: the console command `screenshot` requests a panel capture,
  status included, as base64 RGB565, deflated when that is smaller
  (`deflate=SIZE` at the end of `SCREENSHOT_BEGIN`); `screenshot raw` sends
  it as is. The LCD task copies the frame and the
  status bars after sending them. Requests also work
  without new game frames. Save it as a PNG without resetting the board:

```sh
python3 tools/p4-screenshot.py PORT screenshots/name.png
```

  - A transfer takes about 0.4-0.6 s at 2000000 baud (1.2 s as is, `--raw`) and
    can slow the game.
  - The tool tries each picture up to three times if it is incomplete
    or fails the CRC check.
  - The tool also prints both CRCs. Use `--crc` without a filename to print
    them without transferring the image.
  - `screenshots/` is ignored by Git.
- The log prints `STAT` lines every two guest seconds, with mean/max times in
  microseconds:
  - `copy`: border clearing after a size change.
  - `scale`: PPA time, from submission to completion.
  - `scale_wait`: emulation waiting for the previous scale to finish.
- SD card reads are not counted. `STAT` shows `cd=N/A`; profile reports
  still carry zero disc counters. The `cd` part of `SPLIT` includes SD reads.
- `SPLIT` lines follow each `STAT` line with the core parts, in milliseconds
  per frame. See [Profiling](profiling.md) for the parts.
