# Architecture notes

## Core integration

- `components/pcsx/CMakeLists.txt`: ESP-IDF core integration.
- `components/pcsx/UPSTREAM`: source URL and revision of the core.
- `components/pcsx/cspace/`: BGR555 to RGB565 conversion; ESP PIE on the P4
  boards after a check against C on the first conversion.
- `components/pcsx/mdec/`: P4 RGB24 conversion (ESP PIE) and the shared work
  for MDEC output DMA decoding. The RLE and IDCT code is the core's
  `libpcsxcore/mdec.c`.
- `components/p4_wifi/` uses `esp_hosted` 2.12.13 and `esp_wifi_remote`
  1.6.4 from the component manager.
- `components/p4_usb_pad/` uses `usb` 1.5.0 from the component manager and
  ESP-IDF Bluedroid. The HID descriptor parser in
  `third_party/hid_report_parser/` is MIT.
- Each P4 board implements `p4_board.h`. A board with a MIPI DSI panel uses
  `components/p4_dsi/`: it sets the panel's native size and its turn to the
  shown landscape picture (`PCSX_DSI_NATIVE_WIDTH`, `PCSX_DSI_NATIVE_HEIGHT`,
  `PCSX_DSI_ROTATION`: 0, 90, 180 or 270) and provides `p4_dsi_panel`
  (timing, initialization, power and backlight) and `p4_dsi_touch_chip`. `boards/wt9234/` builds the P4
  Nano sources with fixed pins and console.

## Tasks and MDEC decoding

- The emulator runs on the ESP-IDF main task (CPU0 by default). The MDEC
  worker and the GPU thread are pinned. ESP-IDF pins a task when it
  first uses the FPU or PIE.
- The emulator task decodes MDEC output DMAs. On the P4 boards with two
  cores (`CONFIG_PCSX_MDEC_RUN_SPLIT`), a worker on CPU1 splits the work.
  The worker is created once, with priority 5 (above the GPU thread, the
  same as the LCD task on CPU1).
- The DMA call waits until the decoding ends, so guest RAM, MDEC state,
  cycles and events stay as with the emulator task. Without a worker, the
  emulator task decodes.
- Split: the emulator task and the worker take the full macroblocks of one
  DMA from a shared index.
  - Used when the worker runs on another core than the emulator task, the
    DMA has at least 4 full macroblocks, the output is word aligned, and
    the run-level data stays in guest RAM and does not overlap the output.
    Else the emulator task decodes in order; with the emulator task on
    CPU1, every DMA does.
  - All checks run before the first full macroblock is written. The call
    returns after the worker has finished; no macroblock is decoded twice.
  - Each task writes only the bytes of its own macroblocks.
- The RGB24 check runs where decoding runs, before the game. With split,
  it runs on the emulator task, then on the worker if available on the
  other core. A failure in either keeps the vector code off.
- When the game stops, the log shows worker and direct jobs, the wait in
  cycles and the worker's free stack; `CONFIG_PCSX_MDEC_CHECKSUM` adds the
  output bytes and their checksum. Split adds the split DMAs, each
  fallback reason, and the macroblocks of each task.
  - Wait cycles use the cycle counter of the emulator task's core, so they
    assume the task stays on one core.

## PIE checks

- `components/pcsx/pie/`: CFG access for the PIE checks. Each check runs its
  kernel in every rounding mode and checks that CFG is written back.
