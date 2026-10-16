# Profiling

- Measurement output and profiling tools.

- The viewer reports samples every two guest seconds, at frame boundaries.
  - Executed FPS and speed against the core's NTSC/PAL rate.
  - Guest time and host wall time are shown separately.
  - CPU0/CPU1 use, SRAM free/minimum/largest block, PSRAM free/minimum/total,
    and main task stack minimum free. Memory values are bytes in CSV.
  - Run, core remainder and its parts, scheduler wait, GPU wait, copy, scale,
    scale wait, scale submit, video/input/disc RPC, and report overhead: counts,
    total time, and maximum time in guest microseconds.
    Scale, scale wait and scale submit are P4 Nano PPA times; they stay zero in
    ESP-EMU. Scale submit includes the driver cache sync and job setup.
  - Disc read bytes/calls, seek/tell calls, errors, frame dimensions, new/duplicate
    frames, and generated stereo audio sample frames.
- Counters start after game loading. Memory minima cover time since boot.
- Run includes copy, scale wait, scale submit, and RPC time. Core remainder
  subtracts those measured times. Scale runs beside emulation and is not
  subtracted.
- Core is split into parts. Nested calls count for the inner part.
  Each part has one sample per frame, including frames with no work in it.
  Its `count` is the number of frames and `max_us` is the largest per-frame
  total. The viewer distinguishes frame samples from call samples.
  - `gte`: GTE commands.
  - `gpu`: frontend GPU register, data, DMA, and vBlank calls. Includes
    rendering in synchronous mode and queue work/waits in threaded mode.
  - `spu`: SPU calls, including sample generation.
  - `mdec`: MDEC DMA and interrupts.
  - `cd`: disc sector reads and XA decoding. SD reads are included; disc RPC
    time is not.
  - `vout`: video mode changes, frame conversion, and clearing, without board
    I/O. Rendering flushed at vBlank stays in `gpu`.
  - `hw`: hardware register access, without the parts it reaches.
  - `rcnt`: root counter updates.
  - `cpu`: the rest of `retro_run()`, including the interpreter, memory access,
    and frontend callbacks outside the parts, excluding measured board I/O.
    Microsecond rounding of the parts also goes to `cpu`. When the parts exceed
    `core`, `cpu` is zero and the sum is larger than `core`.
- The parts measure frontend elapsed time, including time descheduled.
  CPU1 rendering is not counted in them.
- The parts use the CPU cycle counter. Calls reached directly use linker
  wrapping; plugin calls are hooked after game loading.
- RPC time includes the host reply, not browser display delivery. Report overhead
  includes sampling, logging, and its RPC; it is charged to the next window.
- Wall FPS uses executed frame counts between profile arrivals. The first sample
  is a baseline. Reconnects reset the window and start a new CSV session.
- CPU use and guest timings do not predict physical board performance.
  Temperature and audio playback/underrun metrics are unavailable.
- FreeRTOS runtime statistics must use the ESP timer (the default).
- The viewer keeps 120 samples and offers a CSV download. To record the full run:

```sh
python3 tools/espemu-host.py "roms/Game Name/Game Name.cue" \
  --metrics profiles/run-01.csv
```

- The CSV path must be new. `profiles/` is ignored by Git.
- Disable `CONFIG_PCSX_VIDEO_OUTPUT` in menuconfig to compare without frame copy
  and video transport. Software rendering and audio generation still run.
- Fixed frame ranges: set `CONFIG_PCSX_PROFILE_FRAMES`, such as
  `1000-2000,3000-4200`.
  - Each range counts the frames after its start, up to its end.
  - Periodic reports stop. After the last range, each range is logged and
    the game stops:
    - `STAT` and `SPLIT`. `frame_ms` is the elapsed time per emulated frame.
    - `TASKS`: run time of the busiest tasks. Counters of running tasks lag
      at both range edges, so `all` can differ from 100% and each value has
      an edge error. A failed snapshot prints `TASKS unavailable`. Tasks
      created or deleted inside the range are noted.
    - `GPU_WAIT`: frontend GPU waits by caller address, `lock` or `cond`.
      Resolve the address with `riscv32-esp-elf-addr2line -f -i`.
    - `OUTPUT`, for frames converted on the GPU thread: conversions with
      mean/max time, frames since the request at conversion, source buffer
      wait, border clears and color conversion inside it, the color
      conversion without the idle and LCD tasks of CPU1 (`run`), dropped source
      frames, PPA submissions, dropped panel frames, and frames since the
      request when the panel transfer ends.
      Other tasks and interrupts remain in `run`.
      Ages count frontend frames finished after the one that made the
      request.
    - `GPU_YIELD`: GPU thread yields with mean/max time.
  - Console output is sent before each range starts. Output that other tasks
    start later is not held back. Writers spanning range entry also mark it
    as disturbed, including writes during the drain.
  - Inside a range, core messages below warnings, frontend messages and video
    size logs are skipped and counted.
  - These mark the range as disturbed: input, console commands, and printed
    core warnings or errors. On the P4 Nano, any log line or screenshot output
    inside the range also marks it. A task watchdog timeout marks current and
    later ranges until reboot, since its dump can cross a range boundary.
    The warning shows timeouts since boot at the end of that range.
    A stop inside a range marks it as interrupted.
  - Ranges longer than 4,294,967,295 microseconds (about 71.6 minutes) are invalid.
  - With `CONFIG_PCSX_RV32REC_STATS`, the counters run but print nothing,
    also after the ranges end.
- Disable `CONFIG_PCSX_PROFILE_SPLIT` to run without the part timers; `cpu`
  then holds all core time.
- PC samples: enable `CONFIG_PCSX_PROFILE_PC` with frame ranges.
  - Each core's PC is sampled at about `CONFIG_PCSX_PROFILE_PC_HZ` per second
    (default 997; the period is whole microseconds) inside the ranges, on
    whichever core the code runs.
  - A timer interrupt on the other core reads the assist_debug PC record
    (`CONFIG_ESP_SYSTEM_HW_PC_RECORD`), so the sampled core runs no profiling
    code. The interrupt that samples CPU1 runs on CPU0; disable
    `CONFIG_PCSX_PROFILE_PC_CPU1` to keep it off CPU0.
  - Each range logs `PC` per core: `samples`, `generated` (PCs in PSRAM
    outside the application code, i.e. generated code), `zero` (empty record),
    `lost` (no free slot within 32 probes of a 4096-slot table).
    `PCS` lines list `pc:count`.
  - Group them by core part and function with the map file of the same build:

```sh
python3 tools/pc-profile.py board.log build-p4/pcsx_esp32.map
```

  - Parts come from the object file of each function, such as `gte`, `gpu`,
    `spu`, `mdec`, `cd`, `hw`, `bios`, `rec`, `frontend`, `libc` and `idle`.
    Time in a called function counts for that function's part.
  - Samples come at a fixed period, so work that repeats at a related period
    can be over- or under-counted. `lost` PCs are not in any part, and PCs
    seen first keep their slots, so with many `lost` the function list is
    biased.
- By default, the P4 Nano console uses UART0 and a 4 KiB TX buffer. Messages
  shorter than 512 bytes use one driver call. Longer messages and configurations
  with a secondary console use VFS. A full buffer still blocks the writer.
- `STAT` shows `report=` as the mean and maximum microseconds per report.
- The frontend yields one tick at the first frame end after 100 ms, so the
  idle tasks run for the task watchdog. `wait` is that time; other frames record 0.
- For instruction traces, pass `--trace profiles/trace.json --elf
  build-espemu/pcsx_esp32.elf` to `tools/run-espemu.sh`.
