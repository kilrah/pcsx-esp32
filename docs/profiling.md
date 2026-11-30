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
    Scale, scale wait and scale submit are P4 PPA times; they stay zero in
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
    - `AUDIO`, with the speaker: sound queued and not yet played
      after each frame (mean and minimum ms), shortages, I2S send queue overflows, the mean stretch
      ratio, and stretched blocks with their mean and longest time and the
      time per second (`wsola_ms_s`). Periodic reports print it too.
    - The speaker task (`pcsx_audio`, priority 6) runs on CPU0 with the GPU
      thread, where it preempts the emulator, and on CPU1 without it. On the
      GPU thread's core, `BLIT_RUN` subtracts its run time like the LCD
      task's. Other times taken on its core include it; compare such times
      without the speaker.
    - `OUTPUT`, for frames converted on the GPU thread: conversions with
      mean/max time, frames since the request at conversion, source buffer
      wait, border clears and color conversion inside it, the color
      conversion without the idle, LCD and speaker tasks of CPU1 (`run`),
      dropped source frames, PPA submissions, dropped panel frames, and
      frames since the request when the panel transfer ends.
      Other tasks and interrupts remain in `run`.
      Ages count frontend frames finished after the one that made the
      request.
    - `FRAMES`: frame times (frame end to frame end) against the budget of
      one frame period: the longest and its frame, p99 and p99.9 (0.25 ms
      steps), frames over the budget and the longest run of them, the
      slowest 30 frames in a row (mean and first frame), and the five
      longest frames (`frame:ms`). `worst_why` gives for each of them
      `run:io:gpu_wait:wait:compiles`: retro_run time, its I/O waits, GPU
      waits and the wait after the frame (ms), and code blocks translated.
    - `GPU_YIELD`: GPU thread yields with mean/max time.
    - `PACE`, with the frame-boundary hold: frames with the hold's gate open,
      the hold (mean/max), the wait in the flip requests (mean/max), frames
      under half the margin (`late`), without a flip wait (`zero`) and at
      the cap, the GPU thread's wait for commands over the hold and the
      frame (mean/max, and frames with one), all GPU waits in `retro_run`
      (`run_wait`), oversleep (mean/max and frames), frames cut by the
      ceiling, and the GPU thread's wait during the hold (mean/max and
      frames).
    - `JIT`, with the RV32 recompiler: code cache use at the end, and flushes
      because the cache was full, blocks and step blocks translated, and code
      regions dropped to make room (`drops`) inside the range.
    - `CRC`: CRC32 of the 1 MiB VRAM and the 2 MiB main RAM after the range,
      taken outside its time once the GPU thread is idle. Other state is not
      checked.
  - Console output is sent before each range starts. Output that other tasks
    start later is not held back. Writers spanning range entry also mark it
    as disturbed, including writes during the drain.
  - Inside a range, core messages below warnings, frontend messages and video
    size logs are skipped and counted.
  - These mark the range as disturbed: input, console commands, and printed
    core warnings or errors. On the P4 boards, any log line or screenshot output
    inside the range also marks it. A task watchdog timeout marks current and
    later ranges until reboot, since its dump can cross a range boundary.
    The warning shows timeouts since boot at the end of that range.
    A stop inside a range marks it as interrupted.
  - Ranges longer than 4,294,967,295 microseconds (about 71.6 minutes) are invalid.
  - With `CONFIG_PCSX_RV32REC_STATS`, the counters run but print nothing,
    also after the ranges end.
- Ranges at run time: the console command `measure WARMUP FRAMES` measures one
  range like a fixed one and stops the game, without a new build.
  - The warm-up starts with the next frame: the first one after a resume or
    a state load, else the one after the current frame. A stopped game
    resumes. After `stop` and `load N`, the range matches a boot load of
    slot N with the same range.
  - A request during the fixed ranges starts when they end; the game runs
    on. Another request during a measured one is refused ("Measure busy").
  - Scenes do not share generated code: the RV32 recompiler clears its code
    cache on each state load.
  - With `CONFIG_PCSX_MDEC_CHECKSUM`, the `CRC` line also holds the MDEC
    output checksum and bytes since the game start or the last state load.
- Several scenes with one flash: `tools/p4-measure.py` reads a JSON list of
  scenes (`name`, `game` folder, `slot`, `warmup`, `frames`, optional
  `expect`: the stop-picture game CRC), or picks cataloged states with
  `--catalog FILE --pick GAME:SLOT`. It changes the game only when needed
  (one boot per game), then sends `stop`, `load`, `measure` and `screencrc`
  per scene. Results start with the build version, ELF prefix and app
  partition, and keep the build and identity lines of each boot (`--reset`
  resets the board first). Each scene adds its CUE, the load line, the start
  and stop frames, the range report and raw lines, `E`/`W` lines, and both
  CRCs, and the `FRAMES` values when the line is there. At the end a
  leftover game choice is removed and recorded.
  - A scene fails (`errors`, exit status 2) unless its report is the
    requested range (the stop frame plus `warmup`, then `frames`), ends at
    the stop, and has one complete `STAT`, `SPLIT`, `TASKS`, `JIT` and `CRC`
    line and no interruption. It also fails when its stop picture differs
    from `expect`. Its raw lines are kept.
  - `--pictures` requests each picture up to three times; a scene without
    one keeps `picture_error` and the run goes on. `--output` is also
    written when a run stops early, with its `error`.

```sh
python3 tools/p4-measure.py PORT scenes.json --output results.json --log console.txt
```

- Screenshot timeline: with `--tag NAME`, `p4-screenshot.py` (and
  `p4-measure.py --pictures DIR`) also copy each picture to the folder in
  `--archive` or `PCSX_SHOT_ARCHIVE` as `YYYYMMDD-HHMMSS-NAME.png` and add
  `name`, SHA256 prefix and source path to its `index.tsv`. Pictures already
  listed by hash are skipped.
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
- Call counts: also enable `CONFIG_PCSX_PROFILE_CALLS` (default off).
  - The linker wraps memset, memcpy, esp_cache_msync, the slock and scond
    functions, pthread mutexes, xQueueSemaphoreTake, xQueueGenericSend,
    __udivdi3 and vTaskDelay. Each call in a PC sample range is counted by
    core and return address.
  - To add a function, add a line to `WRAPPED` in
    `components/pcsx_platform/pcsx_profile_calls.c` and its name to the wrap
    list in `components/pcsx_platform/CMakeLists.txt`.
  - Only the last range keeps its counts. It logs `CALLS cpuN mhz=M
    entries=E lost=L moved=V` per core, then `CALL cpuN FUNCTION RA n=CALLS
    cyc=CYCLES bytes=BYTES` per call site.
  - `cyc` is elapsed cycles from call to return, including waits,
    preemption and nested wrapped calls, so nested entries overlap. It wraps
    for a call longer than 2^32 cycles (10.7 s at 400 MHz).
  - `bytes` is the size for memset, memcpy and esp_cache_msync.
  - A call counts only if it starts and returns in the same range and on
    the same core (the cores at entry and return are compared). `moved`
    calls returned on the other core; `lost` calls found no free entry
    within 32 probes.
  - `RA - 2` is inside the call instruction;
    `riscv32-esp-elf-addr2line -f -e build-p4/pcsx_esp32.elf` names it.
  - The wrappers add time to every call, so use counts and relative times,
    not frame times.
- The P4 console on UART0 (P4 Nano, P4C5) uses a 4 KiB TX buffer. Messages
  shorter than 512 bytes use one driver call; the writer sleeps until the
  message fits. Longer messages, USB Serial/JTAG and configurations with a
  secondary console use VFS.
- `STAT` shows `report=` as the mean and maximum microseconds per report.
- The frontend yields one tick at the first frame end after 1 s, so the
  idle tasks run for the task watchdog. `wait` is that time; other frames record 0.
- For instruction traces, pass `--trace profiles/trace.json --elf
  build-espemu/pcsx_esp32.elf` to `tools/run-espemu.sh`.
