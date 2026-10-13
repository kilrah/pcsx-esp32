# Profiling

- Measurement output and profiling tools.

- The viewer reports samples every two guest seconds, at frame boundaries.
  - Executed FPS and speed against the core's NTSC/PAL rate.
  - Guest time and host wall time are shown separately.
  - CPU0/CPU1 use, SRAM free/minimum/largest block, PSRAM free/minimum/total,
    and main task stack minimum free. Memory values are bytes in CSV.
  - Run, core remainder and its parts, scheduler wait, copy, scale, scale wait,
    video/input/disc RPC, and report
    overhead: counts, total time, and maximum time in guest microseconds.
    Scale and scale wait are P4 Nano PPA times; they stay zero in ESP-EMU.
  - Disc read bytes/calls, seek/tell calls, errors, frame dimensions, new/duplicate
    frames, and generated stereo audio sample frames.
- Counters start after game loading. Memory minima cover time since boot.
- Run includes copy, scale wait, and RPC time. Core remainder subtracts those
  measured times. Scale runs beside emulation and is not subtracted.
- Core is split into parts. Nested calls count for the inner part.
  Each part has one sample per frame, including frames with no work in it.
  Its `count` is the number of frames and `max_us` is the largest per-frame
  total. The viewer distinguishes frame samples from call samples.
  - `gte`: GTE commands.
  - `gpu`: GPU register, data, DMA, and vBlank calls, including rendering.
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
- For instruction traces, pass `--trace profiles/trace.json --elf
  build-espemu/pcsx_esp32.elf` to `tools/run-espemu.sh`.
