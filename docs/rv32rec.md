# RV32 dynamic recompiler

- Details of the RV32 dynamic recompiler.

- On by default on the P4 boards: `sdkconfig.p4.defaults` sets
  `CONFIG_PCSX_RV32REC` and disables `CONFIG_ESP_SYSTEM_MEMPROT`, because
  generated code runs from PSRAM.
- For comparison, `CONFIG_PCSX_RV32REC=n` (menuconfig, in the same build)
  runs the interpreter. `CONFIG_ESP_SYSTEM_MEMPROT` is a separate setting:
  it can be turned on again only with the recompiler off.
- Defaults apply to a new `sdkconfig` only.
- The ESP-EMU backend runs the interpreter; `sdkconfig.rv32rec.defaults`
  holds the same two lines.

- Blocks of guest RAM code are translated, up to 128 instructions and
  not across a 4 KiB page. `v0`, `v1`, `a0`, `s0`, `at`, `ra`, and `sp`
  stay in host `s5`-`s11` while generated code runs, also across linked
  blocks; exits write them to `psxRegs`. Other guest
  registers stay in `psxRegs`.
  - ALU instructions become RV32 code. On `ADD`, `ADDI`, or `SUB`
    overflow, generated code exits without writing the result, and the
    dispatcher raises the exception, also in a branch delay slot.
  - `LB`, `LBU`, `LH`, `LHU`, `LW`, `SB`, `SH`, and `SW` access the first
    2 MiB of KSEG0 in generated code and the KUSEG scratchpad in the block
    tail. Other RAM goes through the core memory LUTs: in the block tail
    for loads, in a shared routine for stores. The other scratchpad
    windows use a shared routine. Constant addresses in RAM or the
    scratchpad need no address test. I/O and other addresses call the
    core memory functions.
  - RAM stores call the core memory functions for misaligned addresses,
    4 KiB pages with translated code, or cache isolation.
  - In non-precise mode, including branch delay slots, `SWL` and `SWR`
    merge their bytes into the aligned word in generated code: in the
    first 2 MiB of KSEG0 on pages without translated code, and in the
    KUSEG scratchpad in the block tail. Other addresses use C memory
    helpers, which keep the order of the partial writes.
  - Loads, `LWL`, `LWR`, `MFC2`, and `CFC2` become RV32 code. When the
    next instruction uses the loaded register, the load stays pending in
    generated code for it, as in the interpreter's load delay. At exits,
    pending loads go to the interpreter's load delay slots. An entry with
    pending loads runs one instruction (a branch with its slot) in a step
    block, which takes the loads from those slots, or in the interpreter
    for other instructions.
  - Branches, `J`, `JAL`, `JR`, and `JALR` become RV32 code when the delay
    slot is a supported ALU, load, store, `HI`/`LO`, or GTE command.
    `LWC2` and `SWC2` slots are also supported. Other slots run with their
    branch in the interpreter.
  - `MULT`, `MULTU`, `DIV`, `DIVU`, `MFHI`, `MFLO`,
    `MTHI`, and `MTLO` become RV32 code, including the multiply and divide
    stall and branch delay slots. An `MFHI` or `MFLO` stall adds its cycles
    in a shared routine.
  - In non-precise mode with CU2 enabled, GTE commands check the GTE
    stall in a shared routine, then call their C handler.
    In non-precise mode, `LWC2` and `SWC2` of most GTE data registers
    access the first 2 MiB of KSEG0 and the KUSEG scratchpad in generated
    code, with the store rules above. Other registers and other
    addresses use C memory and COP2 helpers. These helpers preserve GTE
    stalls and register side effects without opcode dispatch.
  - Generated code calls RV32-oriented handlers for `RTPS` and `RTPT`
    with `sf` = 1, and for `MVMVA` with matrix 0-2 and translation `TR`,
    `BK` or none. Registers and `FLAG` match the core's GTE. With every
    matrix entry in [-2^14, 2^14) and the translation in [-2^30, 2^30),
    a row of three products sums in 32 bits and no MAC overflow can
    occur; other values run the core's handler. The interpreter uses the
    core's GTE.
  - In non-precise mode with CU2 enabled, `MTC2` to `LZCS` and `MFC2`
    from `LZCR` run in generated code. Other COP2 register transfers use
    C helpers.
  - Generated COP2 transfers check the GTE stall in a shared routine.
    A stall adds its cycles to the cycle count there.
    A transfer skips the check where translation shows that it cannot
    stall: after another transfer, or at least the command's cycles in
    instructions after a GTE command on the same path. A skipped check
    leaves `gteBusyCycle` in the past instead of at the cycle; both give
    the same stalls while it is less than 2^32 - 44 cycles old. The core
    moves a busy cycle older than 2^30 cycles up to the cycle in its
    branch test and before large DMA, MDEC, CD-ROM and HLE cycle
    additions, for the interpreter and generated code alike.
  - In non-precise mode, HLE `EnterCritical` and `ExitCritical` can use a
    shared generated routine. It checks the live BIOS code, callback,
    saved-state memory, IRQs and event deadlines before applying the
    standard path's effects.
    Guest cycles and the callback's event deadline are preserved.
    Other cases use the dispatcher.
  - Other instructions end the block before they run. The dispatcher
    executes them after generated code returns. Generic requests run one
    instruction, including its branch slot, without draining later loads.
    Execution then continues at the resulting pc. Outside callbacks, a
    standalone HLE op in a non-precise block calls its BIOS function
    without opcode dispatch.
    If a block starts with a request, the dispatcher runs that request
    without entering generated code, except for the guarded critical
    calls above. Linked arrivals still enter it.
    Generated code calls C only for memory and COP2 helpers and GTE
    handlers.
  - With `PreciseExceptions`, loads, stores, COP2 instructions, `JR`, and
    `JALR` run in the interpreter. In this mode, enabled DCIC execution
    breakpoints also send all code to the interpreter; generated code
    has no breakpoint checks.
  - Branch checks handle due events, IRQ/Cause updates, and HLE vsync.
- Cycles:
  - Generated code counts pending instructions in `s3`. An event is due
    when `s3` reaches `s4`, the instruction count to the next event.
  - The count goes to `cycle` and `subCycle` at block exits and before
    operand helper calls, so I/O sees exact cycles.
  - The next-event count is recomputed at generated-code entry, when a
    memory helper changes the cycle count or next event, and after a
    GTE or `HI`/`LO` stall in the shared routines.
  - The GTE stall routines compute the cycle in 32 bits up to a
    `subCycleStep` of 2^22, and in 64 bits above it.
- Generated code layout:
  - A shared entry and exit at the start of the code cache.
  - The shared critical-call routine follows them and survives block
    cache flushes.
  - Each block: guest pc, event check, then the body.
    Normal blocks have a preceding word for the dispatcher to identify
    requests at the start. Step blocks have no such word.
  - Branches enter other blocks at the event check. A block cut by size
    enters the next one at the body.
  - Exits with a constant target use 8-byte link slots: `jal` when near,
    `lui` and `jalr` when far. `JR` and `JALR` look up the block table.
  - Each code region starts with a copy of the shared stall and
    scratchpad routines. Blocks call the copy in their region with `jal`.
  - Each block and step block starts with its size, so a region can be
    walked when it is dropped.
- Code outside RAM runs in the interpreter.
- HLE callbacks use translated RAM blocks until the first guest branch or
  HLE op completes. Requests run one interpreter instruction, then JIT
  execution continues if that instruction did not complete the step.
  Pending loads use step blocks or one interpreter instruction.
  Precise mode, DCIC bit 23, and non-HLE callers use the interpreter.
- The code cache is 13 MiB of PSRAM by default (10 MiB on the P4C5),
  configurable with `CONFIG_PCSX_RV32REC_CODE_KB`. It is split into regions
  of up to 1 MiB.
  Blocks fill one region after another; when the cache is full, the
  next region is dropped whole (its blocks, step blocks, and the links
  into them) and filled again. A cache of one region is flushed instead.
- RAM writes drop the translated blocks of the written 4 KiB page and the
  links into them. Dependencies include load lookahead, requested
  instructions, and slots that determine a request.
- A block translated at a RAM mirror address replaces the old one; links
  into the old block are cleared.
- `CONFIG_PCSX_RV32REC_STATS` prints block, link, and exit counters every
  128 frames.
  - `guest words`: guest instructions in compiled blocks.
  - `covered words`: invalidation spans, including lookahead and requests.
  - `bare requests`: generated entries that run no guest instruction
    before requesting one.
  - `direct`: requests run without entering generated code, by reason.
    Add these to generated request exits for the total request count.
  - `callbacks`: steps completed in generated code or finished by the
    interpreter inside the JIT callback loop. Calls excluded by its entry
    checks are not counted.
  - Word counts sum block spans since the last flush; overlaps count again.
  - `GTE commands passed to gte.c`: commands whose RV32-oriented handler
    found values outside its range and ran the core's handler.
- At start, a self-test runs generated code and compares random ALU and
  branch programs with the interpreter. On failure, the interpreter is used.
- Instruction cache emulation is off, as the interpreter and generated
  code run together.
- The version string shows `rv32rec`.
