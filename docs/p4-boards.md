# P4 boards

- Details of the P4 board builds, devices, menu, console and host tools.

- P4 Nano: build with `PCSX_BOARD=p4_nano`. The default board is `espemu`.
  - Other boards keep their configuration in `<build dir>/sdkconfig`.
  - Defaults: `sdkconfig.defaults`, `sdkconfig.p4.defaults` (all P4 boards)
    and `sdkconfig.p4_nano.defaults`.
  - An explicit `SDKCONFIG_DEFAULTS` list must hold `sdkconfig.p4.defaults`
    after `sdkconfig.defaults`; older lists without it lose the P4 settings
    (PSRAM, L2 cache, console, partitions, Wi-Fi, recompiler).
  - The board files keep the board values, such as the WT9234-TINY console
    on USB Serial/JTAG.
  - Defaults apply to a new `sdkconfig` only; an existing
    `<build dir>/sdkconfig` keeps its values.

```sh
idf.py -B build-p4 -D PCSX_BOARD=p4_nano build
idf.py -B build-p4 -D PCSX_BOARD=p4_nano -p PORT flash
# the same defaults as an explicit list
idf.py -B build-p4 -D PCSX_BOARD=p4_nano \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.p4.defaults;sdkconfig.p4_nano.defaults" \
  build
```

- WT9234-TINY: build with `PCSX_BOARD=wt9234` in a separate build directory.
  - Defaults: `sdkconfig.defaults`, `sdkconfig.p4.defaults`,
    `sdkconfig.p4_nano.defaults` and `sdkconfig.wt9234.defaults`.
  - Fixed by the board: LCD D/C on GPIO 23, software panel reset, no
    Wi-Fi. Without an I2C codec, the I2S output and audio player remain
    enabled.
  - The console must be USB Serial/JTAG. The build fails with a UART
    console or with other LCD pins.
  - The boot log shows `Board: WT9234-TINY`.

```sh
idf.py -B build-wt9234 -D PCSX_BOARD=wt9234 build
```

- Do not flash a P4 Nano build to the WT9234-TINY.
  - The P4 Nano LCD reset is GPIO 25, a USB Serial/JTAG pin. USB drops
    about 1 s after boot, and the host can no longer reset or flash it.
  - To recover, hold BOOT while resetting or plugging in the board, then
    flash a WT9234 build.

- For faster flashing, add `-b 2000000` after `-p PORT`.
- The L2 cache is 512 KB with 128-byte lines (`sdkconfig.p4.defaults`).
  - The bootloader sets the same size. After a change of the L2 size, flash
    the bootloader, the partition table and the app together. `idf.py flash`
    does. With built files only:

```sh
esptool --chip esp32p4 -p PORT write-flash \
  0x2000 build-p4/bootloader/bootloader.bin \
  0x8000 build-p4/partition_table/partition-table.bin \
  0x10000 build-p4/pcsx_esp32.bin
```

  - Internal RAM keeps static data, the hottest code and the heap. The
    emulator task's 64 KiB stack, cold emulator data and the LCD, output and
    MDEC task stacks are in PSRAM.
- The P4 boards use a 4 MiB app partition in `partitions_p4_nano.csv`.

- SD card: FAT, SDMMC slot 0. On the P4 Nano and WT9234-TINY it is powered
  by on-chip LDO channel 4 through a switch on GPIO45 (high: off); on the
  P4C5 by the carrier's 3.3 V rail.
  - A card init failure (timeout, bad response or CRC) holds the card pins
    low during the retry. There are three attempts in all. On the P4 Nano
    and WT9234-TINY the card is off for 500 ms before each retry.
  - Without a mounted card the LCD shows `SD card unavailable`. The console
    command `sd retry` tries again and then starts the game. Settings are
    read and saved only on a mounted card, so after a later mount the
    speaker keeps its defaults until the next boot.
  - `sd retry` works after a card init failure or a failed FAT mount. After
    other failures, such as no memory, the card may stay registered, so the
    LCD and the console ask for a restart instead.
  - A card read or write that times out resets the SDMMC controller and
    initializes the card again, then runs once more. A second failure is
    an SD error as before. When the card does not initialize again, or is
    another card, the SD card is unavailable until a restart.
  - Place each CUE and its BIN files in `/sdcard/roms/` or one folder below,
    such as `/sdcard/roms/Game Name/Game Name.cue`.
  - The first CUE by path name starts. Names starting with `.` are skipped.
  - `CONFIG_PCSX_P4_GAME_DIR` names a folder in `/sdcard/roms/`; the first
    CUE in that folder starts instead.
  - Up to 48 files can be open. The core keeps the CUE and all its BIN files
    open while it reads the CUE, so a CUE can list up to 47 files.
    A CUE with more files does not start.
  - Files opened for reading keep a map of their clusters (1 KiB each), so a
    far seek in a disc image reads no FAT sectors. A file in more than 127
    fragments seeks as before.
- P4 Nano LCD: ST7789 320x240 on SPI2 (SCLK 20, MOSI 21, CS 5, DC 26, RST 25,
  BL 32).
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
  - Without the GPU thread, the core uses one PSRAM frame
    buffer to retain partial display updates. It waits for PPA reads to
    finish before reusing the buffer.
  - Three panel buffers rotate. A task on CPU1 sends the newest frame,
    so emulation does not wait for the SPI.
- Speaker (P4 Nano and P4C5, same pins): ES8311 DAC and NS4150B amplifier
  (`CONFIG_PCSX_P4_AUDIO`, default on). For the WT9234-TINY, see the WT9234-TINY notes above.
  - I2C0 SDA 7, SCL 8 (address 0x18); I2S0 MCLK 13, BCLK 12, WS 10, DOUT 9;
    amplifier enable GPIO 53 (`CONFIG_PCSX_P4_AUDIO_AMPLIFIER_GPIO`; GPIO 11
    on the JC1060P470).
  - 44100 Hz, the SPU's rate, with MCLK from the APLL. The boot log prints
    `Speaker: ES8311 44100 Hz, MCLK N Hz, volume N dB`.
  - The left and right channels are mixed for the one speaker.
  - The core mix is 6 dB lower to avoid clipping; the DAC volume makes up for
    it.
  - Sound goes to a 371 ms queue in PSRAM. A task on CPU0 (priority 6, above
    the emulator and the LCD tasks) plays it in 10 ms blocks; CPU1 runs the
    GPU thread, which limits the frame in the heaviest scenes. Without the
    GPU thread the task runs on CPU1. Play starts
    when 100 ms are queued.
  - Frame pacing (`CONFIG_PCSX_FRAME_PACING`, default on with the speaker):
    frames start at the game's frame rate, to the nearest 1 ms tick; the
    deadlines add whole periods, so the mean rate is exact. The rate moves
    by up to 0.5% to keep the queue near 100 ms. Late frames run back to
    back for up to 12 frames; a queue clearly above 100 ms, or at 200 ms,
    ends this at once.
  - When the game cannot keep up (`CONFIG_PCSX_P4_AUDIO_STRETCH` sets the
    boot choice):
    - `wsola` (default): sound plays up to 2.5 times longer with its pitch
      kept. Each 10 ms block starts where the sound best matches the last
      one, within 3.6 ms, with a 5.8 ms crossfade. The stretch is real time
      against the game's sound time (averaged over about 80 ms), corrected
      toward 60 ms queued; it moves by at most 0.1 per block. At full speed
      it stays 1 and samples play unchanged. A start fades in; a shortage
      fades out.
    - `rate`: below 90 ms queued, play is up to 6% slower, so pitch falls.
    - `off`: sound plays unchanged.
    - After a shortage, silence plays until 100 ms are queued again. Scenes
      slower than the stretch play in short bursts.
  - Stop, save, load, reset and resume drop queued sound. The DAC is muted
    until 100 ms are queued again.
  - Volume: 3 dB steps from -60 to 0 dB; -18 dB at first
    (`CONFIG_PCSX_P4_AUDIO_VOLUME_DB`). Changed with the console or serial
    commands.
  - Mute (console `mute on|off`, Mute in the Settings menu) mutes the DAC
    only. Sound, pacing and the volume go on; the speaker state of
    `audio off` is a separate setting.
  - `/sdcard/settings.txt` keeps `volume=<dB>`, `mute=on|off`, `audio=on|off`
    and `audio_stretch=wsola|rate|off`. They are read at boot and saved 2 s
    after the last change, between frames while the game runs and outside
    measured ranges.
  - With the speaker turned off (`audio off`), sound is dropped, nothing
    stays queued, the DAC is muted, the amplifier is off and frames run at
    the nominal rate.
  - The codec's I2C interrupt runs from PSRAM
    (`CONFIG_I2C_MASTER_ISR_HANDLER_IN_IRAM` off in the P4 defaults). It is
    not registered IRAM-safe, and the app writes no flash while it runs, so
    the cache stays on.
  - Without the speaker, sound is dropped and frames run as fast as they can.
- VRAM rows lie 1056 halfwords apart in memory, so that frame buffer and
  texture rows use all cache sets.
  - Reads and writes past column 1023 go on at the start of the next row, as
    with 1024-halfword rows. Primitives whose texels or CLUT entries lie
    there are drawn by slower spans that read VRAM by those addresses.
- L1 data cache autoload: misses and hits in PSRAM outside VRAM load the next
  cache lines.
  - When the GPU thread converts frames, it adds VRAM while the GPU limits
    the frame rate. It checks every 16 frames:
    - VRAM goes in when CPU0 waits for the GPU 1 ms per frame or more.
    - It goes out when CPU0 waits less than 0.25 ms and CPU1 idles 2 ms per
      frame or more.
    - A state stays at least 4 checks after a change, also after a change
      that cannot be made. A state load starts the checks again.
    - `CONFIG_PCSX_VRAM_PREFETCH_TRACE` (debug) logs each check after a quiet
      profile range.
  - DMA writes into a covered area: PPA VRAM fills pause autoload; SD reads
    and screen captures drop the lines loaded during the DMA.
- `CONFIG_PCSX_P4_PANIC_RECORDS` prints the memory, bus, cache and MSPI error
  records before a panic report (default off).
- On the P4 boards with two cores, the GPU renderer runs on CPU1
  (`CONFIG_PCSX_GPU_THREAD`; off on the ESP-EMU backend).
  - The emulator queues drawing commands. It waits where it needs results,
    such as VRAM reads and display updates.
  - `gpu_wait` measures frontend mutex/condition waits, including wakeup
    scheduling. It is part of `gpu`, not CPU1 execution time.
  - At the first queue unlock after 1 s, the GPU thread delays one tick
    if the CPU1 idle counter has not advanced. This lets the idle task run.
  - On the P4C5, an LCD task on CPU1 presents the frames. While CPU0 waits
    for the GPU more than 1 ms per frame (mean of 8 frames, less the second
    task's time), a scale that ends while the GPU thread runs wakes a second
    LCD task on CPU0 instead, until the wait falls under 0.5 ms.
  - Frame-boundary hold (`CONFIG_PCSX_PACE_GPU`; on for the P4C5): while
    the GPU thread limits the frame rate, the emulator waits before a frame
    instead of at the flip inside it, and then runs faster later in the GPU
    thread's frame.
    - A frame's slack is its hold plus CPU0's wait in the flip requests
      inside `retro_run`. The next hold is the median slack of the last 3
      frames less 0.7 ms, at most 4.5 ms, and none under 0.2 ms. A frame
      whose flip wait was under half the margin cuts it further by twice
      the shortfall.
    - A frame with a hold in which the GPU thread waited at least 0.15 ms
      for commands came late: its hold less that wait becomes a ceiling,
      which rises by 1/32 of the margin a frame and goes after 16 frames in
      a row without a hold.
    - No hold during a skipped image or with a numeric Frame Rate, without the GPU thread's
      video output, or for Weave of 480 lines; a state load, a reset or a
      restart starts over.
    - The hold is timed with a one-shot timer (no tick delay) and counts as
      GPU wait, so Frame Rate Auto, the LCD worker rule and the GPU-limit rule
      see the same slack as without it.
    - `CONFIG_PCSX_PACE_GPU_TUNE` (measurement) adds the console command
      `pace [margin_us [cap_us]]` (0 keeps a value).
  - Display updates are queued with the drawing commands
    (`CONFIG_PCSX_GPU_THREAD_VOUT`). The GPU thread converts each frame after
    the drawing before it, into one of two PSRAM source buffers, and
    continues with the next commands.
    - Frames get the same size and halving as in the core.
    - On panels narrower than 512, 512- and 640-wide frames become 320 wide
      and frames of more than 256 lines are halved, so frames are at most
      368x256; wider panels get up to 640x512.
    - `CONFIG_PCSX_P4_SOURCE_BUFFER` sizes the source buffers: the largest
      PS1 frame, 640x512 (default); the largest frame for the panel (368x256
      here, 912 KiB less PSRAM); or a set size. A buffer is never smaller
      than the panel. A larger frame is not shown and is logged with a count.
    - Two source buffers are allocated only with the GPU thread; without it,
      video output conversion stays on the emulator task, after the drawing
      it shows.
    - The emulator waits while two queued frames are not yet converted.
    - The GPU thread starts the PPA scale of the frame when the PPA and a
      panel buffer are free; otherwise a task on CPU0 starts it later. A frame
      that waits for the PPA is replaced by a newer one.
    - `CONFIG_PCSX_P4_OUTPUT_NO_DROP` keeps every frame for checking output.
      Emulation then slows to the panel rate.
    - With ESP-IDF v6.1, the rows of 15-bit frames go
      through the BitScrambler (a GDMA loopback) while the GPU thread waits.
      24-bit frames, the 640 and 512 to 320 picks, odd widths and rows that
      wrap at the right edge of VRAM stay on the CPU, and so does every frame
      when the check against the CPU convert at the first frame fails.
    - A Bob field converted that way does not stop the GPU thread: while the
      DMA reads the rows of the field just drawn, the thread goes on with the
      polygons of the next field (rows of the other parity only), drawing
      state commands and the next field change. Any other command, an empty
      queue or the end of the DMA ends the frame first; the emulator's waits
      and the queue position see the frame as not yet converted until then.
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
- Serial commands: send one command per line. A UART console (P4 Nano,
  P4C5) runs at 2000000 baud by default; the WT9234-TINY uses USB
  Serial/JTAG.
  - ROM output stays at 115200. Second-stage output uses the flashed
    bootloader's rate; app-only flashing leaves that rate unchanged.
  - `stop`: finish the current frame and pending GPU work, then sleep
    until resumed.
  - `resume`: continue the same game state.
  - `status`: print the game state and total executed frames.
  - `screencrc`: report CRC32 for the captured RGB565 image (`lcd=`) and
    RGB8 game rows 15-224 (`game=`, without PNG filter bytes).
  - `measure WARMUP FRAMES`: measure one frame range; see [Profiling](profiling.md).
  - `framerate [game|auto|60|45|30|24|20]` shows or changes Frame Rate.
    `framerate threshold [N]` shows or changes Auto Threshold in steps of 10 from 10 to 90.
  - `rule`: print the requested settings for adaptive rules.
  - `rule prefetch on|off|auto`: pin VRAM prefetch for a measurement or
    restore automatic decisions. The GPU thread applies it at the next
    frame. The setting lasts until changed or the next boot.
  - `game FOLDER`: restart with the game in `/sdcard/roms/FOLDER` for the
    next boot only (`/sdcard/game.txt`, removed when read). `game keep
    FOLDER` keeps it for every boot; `game -` removes it, so
    `CONFIG_PCSX_P4_GAME_DIR` applies again. Before the restart the card is
    stored, then the auto state slot with Auto Save on, then changed menu
    choices. `game` prints the
    saved folder and the folders. The boot log prints `Game source:`.
  - `info`: print the build version, the ELF SHA256 prefix, the app
    partition, and the `Game:` and `Game source:` lines of this boot.
  - `sd`: print the SD card state. `sd retry`: mount the card again while
    the board waits for one. Until a card is mounted, `file`, `game`,
    `save` and `load` print `SD card unavailable`.
  - `volume`, `volume +`, `volume -`: print the speaker volume, or change it
    by 3 dB, as `Volume: N dB`. `status` also prints it.
  - `mute`, `mute on`, `mute off`: print or change Mute, as `Mute: on`.
  - `approx`, `approx off|auto|auto+|full|flat|auto+flat|full+flat` (with
    `CONFIG_PCSX_GPU_APPROX`): print or change GPU Approx, as
    `GPU approx: auto`; saved as the menu choice.
  - `flatdiff`, `flatdiff N` (0-255, with `CONFIG_PCSX_GPU_APPROX`): print
    or change Flat Max Diff, as `Flat max diff: 16`; saved as the menu
    choice.
  - `audio`, `audio on`, `audio off`, `audio stretch wsola|rate|off`: print
    or change the speaker state and the stretch, as `Audio: on, stretch
    wsola`. A change drops queued sound.
  - `save [0-9|auto]`, `load [0-9|auto]`: save or load a state slot; the
    default is 0.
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
  - Commands: save and load with a slot (10: auto), status, home, screenshot, stop,
    resume, reset, and volume down and up. Each prints `SERIAL seq=N
    command=NAME slot=N result=R`; save, load and reset also report
    completion. Without a speaker, volume commands are `unsupported`.
    Without a mounted SD card, save, load and home are `busy`.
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
- Keyboard: `tools/serial-pad` sends keyboard and game controller input
  over the console port (CMake and SDL2; macOS and Linux). The LCD shows the
  game; the window takes the keys. Close other serial monitors first.

```sh
cmake -S tools/serial-pad -B build/serial-pad
cmake --build build/serial-pad
build/serial-pad/serial-pad PORT [--reset] [--slot 0-9] [--baud RATE]
```

  - Keys: arrows D-pad, Return Start, Backspace Select, Z Cross, X Circle,
    C Square, V Triangle, A/S L1/R1, D/F L2/R2. Controllers: buttons by
    position, triggers L2/R2, Guide home.
  - F5 save and F8 load the slot (F6/F7 change it), Q home, F2 status, F10
    stop or resume, Escape quits. `-` and `=` (also on the keypad) and the
    first two buttons change the volume.
  - The title shows the link (waiting, connected, stalled, closed), the
    input bits, the slot, the volume (or `no speaker`) and the last save or
    load result; the terminal shows the device log. `--reset` resets the
    board first.
  - Input starts after the board answers a status request. Buttons are sent
    again every 100 ms and are 0 while the window has no focus.
  - A full port does not block the window or quitting. The exit status is 1
    after a port error.
- Menu (`CONFIG_PCSX_P4_MENU`, on by default): serial `home`, or Select and
  Start pressed together while the game runs, stops the game and opens a
  full-screen menu over the dimmed picture; `home` again closes it. Result
  `busy` inside a measured range or without a mounted SD card.
  - UP and DOWN select (repeating after 300 ms, then every 80 ms); CIRCLE
    (A) runs an item or opens its page; CROSS (B) goes back a page, or
    closes the menu on the main page; LEFT and RIGHT change a value. The
    game gets no buttons while the menu is open.
  - Main page: Resume, Slot (Auto, 0-9; LEFT and RIGHT also on Save State
    and Load State), Save State, Load State, Reset Game, Game List, File
    Transfer (with Wi-Fi), Settings. A 120x90 box shows the state's picture
    at 3/4, or `Empty`, or `No picture` and the state size. The picture is
    read when the slot changes or a save ends.
  - Save keeps the menu open and shows the result in the bottom line. Load
    closes the menu and resumes after a successful load; an empty slot or a
    failure is shown. Reset closes the menu and resumes, so the reset runs.
  - Game List: the folders in `/sdcard/roms/` that hold a CUE; `*` marks
    this boot's game; long names scroll. CIRCLE saves the folder for every
    boot, as `game keep FOLDER`, and restarts. A failed auto save shows
    `Auto save failed` for 2 s; the change goes on. LEFT and RIGHT turn a
    page.
  - Frame Rate in Settings
    - Game is the default. It draws at the game's rate.
    - Targets are 60, 45, 30, 24 and 20 fps. A steady game frame rate
      at or below the target is preserved. Skips follow display starts and
      are limited to three in a row. The first image after a gap of more
      than five vblanks is drawn.
    - Auto skips while its level is below Auto Threshold (10-90% in 10%
      steps, 50% at first), up to three images in a row. Its level is the
      lowest of the following.
    - With the speaker on, the speaker queue against 100 ms, reduced by 5%
      of its value for each 1% of stretch, down to zero. A lower threshold
      allows more stretch before skipping.
    - With the speaker off and frame pacing, how late the frame starts:
      100 on time, 0 at one frame period late.
    - With the GPU thread's video output (not for Weave of 480 lines), a
      level that falls as the oldest frame not yet converted ages, and one
      that falls with the last frame's wait for the GPU (0 at one frame
      period). Then no two frames in a row are skipped.
    - Skipping saves drawing work. Emulation continues at the usual
      video rate.
    Volume in 3 dB steps and Mute On or Off (A or Left/Right; with a speaker).
    CPU Stalls On (default) or Off:
    Off skips CPU and GTE waits and can change game timing. Interlace, for
    480-line frames: Progressive (both fields each frame, 480 lines),
    Discard (the even field as 240 lines), Bob (the field just drawn as 240
    lines at its own position) or Weave (VRAM as it is, 480 lines); the P4
    Nano has Progressive (line pairs averaged into its 240 lines), Discard
    (default) and Bob, the OSPTEK P4C5 all four (Bob by default);
    `interlace=progressive|discard|bob|weave`. GPU Approx (with
    `CONFIG_PCSX_GPU_APPROX`, on for the P4 boards): Off, Auto, Auto+, Full,
    Flat, Auto+ Flat or Full Flat; before a saved choice the board's default
    (Kconfig choice "GPU Approx before a saved choice"): Flat on the P4
    boards. Full:
    4 bpp polygons and flat-lit 8 bpp ones take one texel per pixel pair
    (half horizontal texture detail, faster); Gouraud-lit 4 bpp ones also
    one color per pair. Auto: one
    texel per pair only where a texture is magnified two times or more
    along the screen x axis (`CONFIG_PCSX_GPU_APPROX_STEP` 512); textures
    drawn 1:1 or smaller there stay as they are. Auto+: as Full where a
    texture is drawn 1:1 or larger (`CONFIG_PCSX_GPU_APPROX_STEP_PLUS`
    1024). Flat (alone, or with Auto+ or Full): a Gouraud polygon, untextured
    or with a lit texture, whose vertex colors differ by at most Flat Max
    Diff in every channel takes the flat path with the mean color; the
    limit is on the input colors, and the pixels covered are those of the
    flat path;
    `gpu_approx=off|auto|auto+|full|flat|auto+flat|full+flat`. Flat Max
    Diff 8, 16, 24, 32, 48 or 64 (of 255; the console sets any value 0-255):
    a Gouraud polygon whose vertex colors differ by at most this in every
    channel is drawn flat in the Flat modes; shown dim with "(Flat only)" in
    the other modes; before a saved choice `CONFIG_PCSX_GPU_APPROX_FLAT`
    (16); `gpu_flat_diff=N`. Virtual Pad
    On or Off (default) and Pad Opacity 25% (default), 50% or 100%, with a
    touch panel (OSPTEK P4C5); `virtual_pad=off|on`,
    `virtual_pad_opacity=25|50|100`. Auto Save On (default) or Off and
    Auto Load Off (default) or On (with `CONFIG_PCSX_STATE_AUTO`);
    `state_auto_save=on|off`, `state_auto_load=on|off`. Wi-Fi opens its
    page (with Wi-Fi).
    Changes apply at once.
    `/sdcard/settings.txt` keeps `frame_rate=game|auto|60|45|30|24|20`,
    `frame_rate_threshold=N`, `stalls=on|off` and the menu slot
    `state_slot=auto|0-9`. It saves them between frames after the menu
    closes. If a rate or threshold key is missing, it reads the legacy
    `frameskip` or `frameskip_threshold` key and saves the new key next
    time. Legacy Off maps to Game, Auto stays Auto, 1 maps to 30 fps and
    2-9 map to 20 fps.
    Measured ranges use Game. Stalls and GPU Approx stay as chosen.
    `measure` reports when it uses Game, stalls are off or GPU Approx is on.
  - Wi-Fi (`CONFIG_PCSX_P4_WIFI`, on by default; off for WT9234): an
    ESP32-C5 by ESP-Hosted on SDMMC slot 1 (P4 Nano and P4C5). Wi-Fi is
    off at boot. It runs only while the Wi-Fi page or File Transfer is
    open.
    - Wi-Fi page: Network scans and lists networks with signal and lock;
      SQUARE (Y) scans again; "Other network..." types a hidden name.
      Password opens the keyboard. Connect joins (15 s, 3 tries) and shows
      the IPv4 address. Forget clears the saved network. Opening the page
      joins a saved network.
    - A network that joins is saved in `/sdcard/settings.txt` as
      `wifi_ssid`, `wifi_password` and `wifi_psk`. After a WPA2 join only
      the key (`wifi_psk`, 64 hex digits) stays.
    - Keyboard: CIRCLE types the key; CROSS deletes; L and R change the
      page (lower, upper, symbols); TRIANGLE (X) shows a password; START or
      OK ends; SELECT cancels. Shift, Sym, Space, Del and OK are on the
      bottom row. At most 64 characters.
    - File Transfer: joins the saved network, or opens an access point
      `PCSX-XXXX` (WPA2, a new 8-character password each time). The screen
      shows the address `http://ADDRESS/`, the transfer in progress and
      the counts. CROSS stops Wi-Fi.
    - The page lists folders and files of the card, and downloads,
      uploads (drop or choose files), renames and deletes files. Changes
      need the `X-PCSX` header, which the page sends.
    - An upload goes to `/sdcard/.pcsx-upload/part` first; the old file
      stays as a backup until the new one is in place. A cut upload is
      undone when File Transfer starts and after the next mount.
    - File Transfer holds the game (as the `file` command does): state
      requests, `file` and `game FOLDER` answer busy until it ends. Without
      a running game the hold is not answered and File Transfer shows
      `Busy`.
    - The running game's files are its disc folder and the files its CUE
      names elsewhere: they can be replaced but not renamed or deleted.
      When they cannot all be read (a CUE line over 255 bytes, more than
      8 files elsewhere, a path over 299 bytes), no file can be changed.
    - When files of the running game (disc or states) change, closing File
      Transfer restarts the same game: kept for every boot if it was, else
      for the next boot. No auto state is saved: changed files stay as
      they are. The game stays held until then; if the choice cannot be
      saved, the menu says so and the game stays held.
    - A replace whose old file cannot be put back (card error) stays
      pending: changes answer 500 and the server does not start again. The
      next mount undoes it.
    - When such a replace stays pending, or the server does not stop,
      closing File Transfer keeps the game held ("Card not settled: restart
      the board").
    - `home` during a keyboard, list or File Transfer leaves the menu;
      `resume` and `measure` end the screen first.
  - Closing with CROSS or `home` restores the state from before opening;
    `resume` and `measure` close the menu first. The status bars stay.
  - `status` adds `Menu open, page=NAME item=NAME slot=N` while it is open.
    Screenshots and `screencrc` show the menu.
- USB gamepads and Bluetooth (`CONFIG_PCSX_P4_USB_PAD`,
  `CONFIG_PCSX_P4_USB_BT`, P4C5 only): see the
  [P4C5 board notes](../boards/osptek_p4c5/README.md).
- Save states on SD:
  - `/sdcard/roms/Game/Game.cue` uses
    `/sdcard/states/ps1/Game/Game.state` for slot 0, `.state1` to `.state9`
    for the other slots and `.state.auto` for the auto slot. Folders are
    created on save.
  - Files contain a checked container and the core state. Loads require
    the same CUE path, container format and state size, and an intact
    checksum. A state of another build with the same format can load.
  - Writes use a temporary file. The previous slot remains in `.bak`
    during replacement and can be loaded if replacement was interrupted.
  - Saves stream the core state into the temporary file and write its
    checksum into the header last. Loads check the whole file and keep a
    checksum per 64 KiB chunk, then the core reads the state chunk by chunk,
    each one checked again before use. A load needs one 64 KiB PSRAM buffer
    and the chunk checksums, a save no state memory; both log PSRAM free and
    the largest free block first. Rejected states leave the running game
    unchanged.
  - Once the core restores, the board restarts instead of going back to it
    when a chunk cannot be read or checked after three tries (the file
    opened again), or when the core reads past the state size. The next boot
    then skips the `CONFIG_PCSX_STATE_LOAD_SLOT` load once and logs why.
  - `CONFIG_PCSX_STATE_LOAD_SLOT` selects a slot to load at boot; `-1`
    disables it. Missing or invalid files are logged and normal boot continues.
  - Pictures: each save also writes `<state file>.png`, 160x120 RGB, from
    the display area in video RAM as the GPU registers set it (crop, wrap,
    15/24-bit; 480-line frames: the rows the Interlace mode shows). It is
    written after the state file is in place, through `.png.tmp` and
    `.png.bak`. Its `pcsx-state` text holds the state's checksum; the menu
    shows it only for the state file a load reads (the slot file, else its
    `.bak`). A failed save keeps the old picture; a picture that fails
    removes it. Pictures over 64 KiB or in another form are not shown.
  - Auto slot (`CONFIG_PCSX_STATE_AUTO`, on; off in measurement images):
    with Auto Save on, a game change from the Game List or `game FOLDER`
    stores the card, then saves the auto slot, then restarts. With Auto
    Load on, the boot loads the auto slot when no
    `CONFIG_PCSX_STATE_LOAD_SLOT` is set, with the same restart guard.
    The boot log prints `State auto: save on|off, load on|off (Kconfig
    on|off)`.
  - Boot loads precede profiling. Range frame numbers then count frames
    executed after loading. Leave a warm-up interval for JIT compilation.
    Manual save/load interrupts the active profiling interval; executed
    frame totals are kept.
  - From the host: `python3 tools/p4-state.py PORT save 0` or
    `python3 tools/p4-state.py PORT load 0`. Close other serial monitors first.
  - Host tools select baud from `--baud` or `--build BUILD_DIR`, then
    `PCSX_P4_BAUD`, then 2000000. `--build` reads `config/sdkconfig.json`.
- Memory card on SD:
  - Card 1 of `/sdcard/roms/Game/Game.cue` is
    `/sdcard/saves/ps1/Game/Game.mcd` (raw 128 KiB). Card 2 is off.
    Each CUE has its own card.
  - The card loads after the game and before a boot state load. States do
    not hold the card; a state load or reset does not reload it.
  - Every card write of the core reaches a copy (one hook in `SaveMcd()`).
    A CPU1 task stores the card 500 ms after the last write, or 10 s after
    the first unsaved write while writes go on. These are targets: measured
    ranges, a slow SD card and retries delay them.
  - A save writes `.tmp`, reads it back, then creates an empty marker
    `Game.mcd.vGGGGGGGG-CCCCCCCC` (generation and CRC-32). The previous card
    moves to `.bak`. A boot loads the newest file with a marker and finishes
    or undoes an interrupted save. An unfinished save's `.tmp` is removed
    when a kept card holds the same data, else it replaces the one `.cut`
    file. Other files that do not match are kept as `.bad-N` or `.old-N`.
  - A card without markers is imported: raw, VGS (`.mem`, `.vgs`) or
    DexDrive (`.gme`) data that starts with `MC`. Header forms become raw;
    the original is kept as `.old-N`. To replace a card on a PC, also
    delete its `.mcd.v*` files.
  - A game change stores the card first and is refused if that fails, also
    after a failed card start.
  - No card write starts in a measured range. A write still running 2 s
    after the range start, or a forced store in a range, marks the range
    `disturbed by card write`.
  - A state load stores the card before the core restores anything. If
    that fails the state is not loaded and the game goes on as it was
    (`State not loaded: memory card save failed`; menu: `Not loaded: card
    save failed`). A restart during the restore loses no card change.
  - Log: `pcsx_mcd: Card saved: generation N, ...` with the write time and
    the longest core wait.
  - File Transfer stores the card first (`Memory card not saved` stops it)
    and stores nothing while the server runs. In `/sdcard/saves/ps1` a
    `.mcd` file is a card; its `.mcd.*` files (`.bak`, `.tmp`, `.cut`,
    `.bad-N`, `.old-N`, markers) cannot be changed on the web. Before a card file is
    replaced, deleted or renamed, its files are made normal as a load would
    (the card a load picks becomes the file; a card left only in `.bak`
    takes the name back, so a rename onto it is refused), then its markers
    are removed, the card's own last; if any step fails the change is
    refused. A card that would not load as an import (no `MC` at its start)
    keeps its markers and refuses the change. Its next load is then an
    import of the new file. The running game's card counts as a game file:
    the game restarts after a change.
  - An upload cut by a reset is undone or finished before a card is read;
    while it cannot be, the card is not used and a game change is refused.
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

  - A transfer of the P4 Nano's 320x240 picture takes about 0.4-0.6 s at
    2000000 baud (1.2 s as is, `--raw`) and can slow the game. The P4C5's
    800x480 picture is five times larger (about 5.4 s as is).
  - On the P4C5, without a free PSRAM block for a copy (for example with
    the virtual pad and the menu layers), the picture is sent as is from the
    shown buffer. The panel keeps that picture until the transfer ends.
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
