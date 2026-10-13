# RV32 dynamic recompiler

- Details of the RV32 dynamic recompiler.

- Off by default. `sdkconfig.rv32rec.defaults` enables it and disables
  `CONFIG_ESP_SYSTEM_MEMPROT`, because generated code runs from PSRAM.

```sh
idf.py -B build-p4-rec -D PCSX_BOARD=p4_nano \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.p4_nano.defaults;sdkconfig.rv32rec.defaults" \
  build
```

- Blocks of guest RAM code are translated, up to 128 instructions and
  not across a 4 KiB page. Guest registers stay in `psxRegs`.
  - ALU instructions become RV32 code. On `ADD`, `ADDI`, or `SUB`
    overflow, the interpreter runs the instruction and raises the
    exception.
  - Loads and stores use the core memory LUTs directly. Unmapped
    addresses, such as I/O and the scratchpad, call the core memory
    functions. Misaligned stores and stores to 4 KiB pages with translated
    code also call them.
  - A load is translated when its delay slot does not use the loaded
    register.
  - Branches, `J`, `JAL`, `JR`, and `JALR` become RV32 code when the delay
    slot is an ALU, load, store, or `HI`/`LO` instruction. A branch that
    reads its own link register runs in the interpreter when the delay
    slot is `ADD`, `ADDI`, or `SUB`.
  - Other instructions run in the interpreter.
  - With `PreciseExceptions`, loads, stores, `JR`, and `JALR` run in the
    interpreter.
  - Branch checks handle due events, IRQ/Cause updates, and HLE vsync.
- Cycles:
  - Generated code counts pending instructions in `s3`. An event is due
    when `s3` reaches `s4`, the instruction count to the next event.
  - The count goes to `cycle` and `subCycle` at block exits and before
    interpreter and memory function calls, so I/O sees exact cycles.
  - The next-event count is recomputed after interpreter calls, or when
    a memory helper changes the cycle count or next event.
- Generated code layout:
  - A shared entry and exit at the start of the code cache.
  - Each block: guest pc, event check, then the body.
  - Branches enter other blocks at the event check. A block cut by size
    enters the next one at the body.
  - Exits with a constant target use 8-byte link slots: `jal` when near,
    `lui` and `jalr` when far. `JR` and `JALR` look up the block table.
- Code outside RAM runs in the interpreter.
- The code cache is 2 MiB of PSRAM. When it is full, all blocks are dropped.
- RAM writes drop the translated blocks of the written 4 KiB page and the
  links into them. A block also depends on the instructions it reads
  past its end to place a load result.
- A block translated at a RAM mirror address replaces the old one; links
  into the old block are cleared.
- `CONFIG_PCSX_RV32REC_STATS` prints block, link, and exit counters every
  128 frames.
  - `guest words`: guest instructions in compiled blocks.
  - `covered words`: invalidation spans, including load lookahead.
  - Word counts sum block spans since the last flush; overlaps count again.
- At start, a self-test runs generated code and compares random ALU and
  branch programs with the interpreter. On failure, the interpreter is used.
- Instruction cache emulation is off, as the interpreter and generated
  code run together.
- The version string shows `rv32rec`.
