# P4 boards

- Details of the P4 board builds, devices, menu, console and host tools.

- Build with `PCSX_BOARD=p4_nano`. The default board is `espemu`.
  - Other boards keep their configuration in `<build dir>/sdkconfig`.
  - Defaults: `sdkconfig.defaults` and `sdkconfig.p4_nano.defaults`.

```sh
idf.py -B build-p4 -D PCSX_BOARD=p4_nano build
idf.py -B build-p4 -D PCSX_BOARD=p4_nano -p PORT flash
```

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
    - A task on CPU0 starts the PPA scale when the PPA and a panel buffer
      are free. A frame that waits for the PPA is replaced by a newer one.
    - `CONFIG_PCSX_P4_OUTPUT_NO_DROP` keeps every frame for checking output.
      Emulation then slows to the panel rate.
  - CPU1 use includes the renderer, frame conversion, LCD task and other tasks.
- Status overlay: boxes in the corners and bottom center darken the game
  picture by half, and text has a one-pixel shadow.
  - Top: CPU0/CPU1 use, chip temperature, panel FPS, and speed (`SPD`).
  - Bottom: free internal RAM (`RAM`), its minimum (`MIN`), and used/total
    PSRAM (`PS`).
  - Bottom center, with the RV32 recompiler: used/total code cache (`JIT`)
    and flushes because the cache was full (`F`, up to 99).
  - Values update every second; warnings are yellow and critical values red.
    FPS is not colored, since games often draw at half the video rate.
  - Without new frames, only the status rows are sent again.
  - Disable `CONFIG_PCSX_P4_OSD` to measure without the overlay.
- Serial commands: send one command per line at 115200 baud.
  - `stop`: finish the current frame and pending GPU work, then sleep
    until resumed.
  - `resume`: continue the same game state.
  - `status`: print the game state and total executed frames.
  - The game still starts automatically at boot. Stopping does not turn off
    the board or LCD; the status overlay and console stay active.
  - On resume, the incomplete profiling interval is discarded. Frame totals
    are kept, and the next interval excludes the stopped time.
- Screenshot: the console command `screenshot` requests a panel capture,
  status included, as base64 RGB565. The LCD task copies the frame after
  sending it and before removing the status overlay. Requests also work
  without new game frames. Save it as a PNG without resetting the board:

```sh
python3 tools/p4-screenshot.py PORT screenshots/name.png
```

  - The transfer takes about 20 seconds at 115200 baud, and the game slows
    down meanwhile.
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
