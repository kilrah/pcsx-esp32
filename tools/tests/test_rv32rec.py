# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
CORE = REPO / "components/pcsx/core"
REC = REPO / "components/pcsx/rv32rec"
# Sanitizer reports fail the test.
ENV = dict(os.environ, UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
# The GTE core shifts negative values left.
GTE_ENV = dict(ENV, UBSAN_OPTIONS=ENV["UBSAN_OPTIONS"] + ":suppressions="
               + str(REPO / "tools/tests/rv32rec_gte.supp"))


def build_core(binary, test_source, defines, extra_sources=(), extra_flags=()):
    sources = [
        REPO / "tools/tests" / test_source,
        REPO / "tools/tests/rv32rec_stubs.c",
        CORE / "libpcsxcore/psxinterpreter.c",
        CORE / "libpcsxcore/database.c",
        *extra_sources,
    ]
    build = subprocess.run([
        shutil.which("cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-parameter", "-Wno-sign-compare",
        "-Wno-unknown-pragmas", "-Wno-unknown-warning-option",
        "-fsanitize=address,undefined", "-g",
        "-isystem", str(CORE / "libpcsxcore"),
        "-isystem", str(CORE / "include"),
        *["-D" + define for define in defines],
        *map(str, sources), *extra_flags, "-o", str(binary),
    ], capture_output=True, text=True, timeout=60)
    if build.returncode:
        raise AssertionError(build.stdout + build.stderr)


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class Rv32RecTest(unittest.TestCase):
    def run_core(self, defines):
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / "rv32rec_test"
            sources = []
            if "DRC_DISABLE" not in defines:
                sources = [REC / "rv32rec.c", REC / "rv32rec_gen.c",
                           REC / "rv32rec_decode.c", REC / "rv32rec_rvc.c"]
            build_core(binary, "rv32rec_test.c", defines, sources)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=10,
                                    env=ENV)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_interpreter_baseline(self):
        self.run_core(["DRC_DISABLE"])

    def test_interpreter_skeleton(self):
        self.run_core(["RV32REC", "RV32REC_INTERPRETER"])

    def test_cache_exception_requires_interpreter_only(self):
        self.run_core(["RV32REC"])


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class Rv32DecodeTest(unittest.TestCase):
    def test_decode_table(self):
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / "rv32rec_decode_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-g", "-I", str(REC),
                str(REPO / "tools/tests/rv32rec_decode_test.c"), str(REC / "rv32rec_decode.c"),
                "-o", str(binary),
            ], capture_output=True, text=True, timeout=60)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True,
                                    timeout=60, env=ENV)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class Rv32SiteTest(unittest.TestCase):
    def test_site_metadata(self):
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / "rv32rec_site_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter", "-Wno-sign-compare",
                "-fsanitize=address,undefined", "-g", "-DRV32REC_TEST",
                "-isystem", str(CORE / "libpcsxcore"), "-isystem", str(CORE / "include"),
                "-I", str(REC), str(REPO / "tools/tests/rv32rec_site_test.c"),
                str(REC / "rv32rec_gen.c"), str(REC / "rv32rec_decode.c"),
                str(REC / "rv32rec_rvc.c"), "-o", str(binary),
            ], capture_output=True, text=True, timeout=60)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True,
                                    timeout=60, env=ENV)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


# psxbios.c functions of the SYSCALL a0 = 1/2 path, with the macros and
# types they use, for the resident routine tests
BIOS_FUNCTIONS = [
    "loadRam32", "storeRam32", "castRam32ptr", "loadRam32ptr", "mips_return",
    "use_cycles", "mips_return_c", "returned_from_exception",
    "psxBiosSoftcallEnded", "softCallInException", "psxBios_ReturnFromException",
    "hleExc0_2_2_syscall", "psxBiosException",
]
BIOS_HEAD = """
#define v0 (psxRegs.GPR.n.v0)
#define ra (psxRegs.GPR.n.ra)
#define k0 (psxRegs.GPR.n.k0)
#define sp (psxRegs.GPR.n.sp)
#define fp (psxRegs.GPR.n.fp)
#define gp (psxRegs.GPR.n.gp)
#define pc0 (psxRegs.pc)
#define A_TT_PCB 0x108
#define A_TT_ExCB 0x100
#define A_EXC_SP 0x6cf0
#define A_EXC_GP 0xf450
#define A_EEXIT_PTR 0x75d0
#define A_EEXIT_DEF 0x6cf4
#define PSXBIOS_LOG(...) ((void)0)
#define PTR_1 ((void *)1)
struct jmp_buf_;
static void longjmp_load(const struct jmp_buf_ *p) { (void)p; abort(); }
static u32 DeliverEvent(u32 cl, u32 spec) { (void)cl; (void)spec; abort(); }
"""


def write_real_bios(path):
    bios = (CORE / "libpcsxcore/psxbios.c").read_text()

    def function(name):
        m = re.search(r"^(?:static )?(?:inline )?[A-Za-z_][\w *]*\b" + name + r"\([^\n]*\)[^\n]*",
                      bios, re.M)
        assert m, name
        at = bios.index("{", m.start())
        end, depth = at + 1, 1
        while depth:
            depth += {"{": 1, "}": -1}.get(bios[end], 0)
            end += 1
        return bios[m.start():end] + "\n"

    tcb = re.search(r"typedef struct \{[^{}]*\} TCB;", bios)
    assert tcb
    text = BIOS_HEAD + tcb.group() + "\n"
    functions = BIOS_FUNCTIONS.copy()
    if "softCallRun(" in function("softCallInException"):
        functions.insert(functions.index("softCallInException"), "softCallRun")
    text += "".join(function(name) for name in functions)
    text += "".join("#undef " + name + "\n" for name in ["v0", "ra", "k0", "sp", "fp", "gp", "pc0"])
    path.write_text(text)


def write_real_dma6(path):
    dma = (CORE / "libpcsxcore/psxdma.c").read_text()
    at = dma.index("void psxDma6(")
    end, depth = dma.index("{", at) + 1, 1
    while depth:
        depth += {"{": 1, "}": -1}.get(dma[end], 0)
        end += 1
    path.write_text("#ifndef PSXDMA_LOG\n#define PSXDMA_LOG(...) ((void)0)\n#endif\n"
                    + dma[at:end] + "\n")


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class Rv32JitTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(directory.cleanup)
        cls.binary = Path(directory.name) / "rv32rec_jit_test"
        write_real_bios(Path(directory.name) / "resident-real-bios.inc")
        write_real_dma6(Path(directory.name) / "real-dma6.inc")
        # Discard unused core entry points and their dependencies.
        gc_sections = "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections"
        build_core(cls.binary, "rv32rec_jit_test.c",
                   ["RV32REC", "RV32REC_STATS", "RV32REC_TEST_GTE", "RV32REC_TEST_BIOS"], [
            REPO / "tools/tests/rv32rec_core_test.c",
            REC / "rv32rec_gen.c",
            REC / "rv32rec_decode.c",
            REC / "rv32rec_rvc.c",
            CORE / "libpcsxcore/psxevents.c",
            CORE / "libpcsxcore/psxhw.c",
            CORE / "libpcsxcore/gte.c",
            CORE / "libpcsxcore/gte_nf.c",
            CORE / "libpcsxcore/gte_divider.c",
        ], ["-std=gnu11", "-ffunction-sections", "-fdata-sections", gc_sections,
            "-I", directory.name])

    def run_case(self, case, env=ENV):
        result = subprocess.run([str(self.binary), case], capture_output=True, env=env,
                                text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_clear_byte_offsets_and_ram_mirrors(self):
        self.run_case("clear")

    def test_init_keeps_code_buffer_and_tables(self):
        self.run_case("reinit")

    def test_loop_fast_forward_matches_interpreter(self):
        self.run_case("ff")

    def test_resident_syscall_matches_bios_path(self):
        self.run_case("resident")

    def test_resident_routine_layout(self):
        self.run_case("resident_layout")

    def test_scratchpad_without_helper_matches_interpreter(self):
        self.run_case("scratchpad")

    def test_branch_loop_in_block(self):
        self.run_case("branch_loop")

    def test_forward_branches_and_link(self):
        self.run_case("branch_forward")

    def test_branch_with_fallback_delay_slot(self):
        self.run_case("branch_slot_fallback")

    def test_addi_in_delay_slot(self):
        self.run_case("slot_addi")

    def test_overflow_restarts_in_interpreter(self):
        self.run_case("overflow")

    def test_slow_path_far_from_access(self):
        self.run_case("far_slow")

    def test_unaligned_stores_keep_address(self):
        self.run_case("unaligned_store")

    def test_unaligned_ram_loads(self):
        self.run_case("unaligned_load")

    def test_unaligned_ram_loads_in_delay_slots(self):
        self.run_case("unaligned_load_slot")

    def test_unaligned_io_loads(self):
        self.run_case("unaligned_io_load")

    def test_unaligned_io_loads_in_delay_slots(self):
        self.run_case("unaligned_io_load_slot")

    def test_biu_store_requires_exact_address(self):
        self.run_case("biu_store")

    def test_bios_read_and_write_luts_differ(self):
        self.run_case("bios_lut")

    def test_cached_block_observes_cache_isolation(self):
        self.run_case("cache_isolation")

    def test_ram_base_fold(self):
        self.run_case("ram_fold")

    def test_register_cache_matches_interpreter(self):
        self.run_case("regcache")

    def test_lwl_lwr_match_interpreter(self):
        self.run_case("partial")

    def test_lwl_lwr_in_delay_slots(self):
        self.run_case("partial_slot")

    def test_fixed_registers_across_blocks(self):
        self.run_case("fixed_regs")

    def test_hle_ops_skip_the_decode(self):
        self.run_case("hle_direct")

    def test_syscall_vector(self):
        self.run_case("syscall_vector")

    def test_kseg0_loads_skip_the_lut(self):
        self.run_case("ram_direct")

    def test_constant_address_loads(self):
        self.run_case("const_loads")

    def test_stores_by_region(self):
        self.run_case("stores")

    def test_store_page_tags(self):
        self.run_case("store_tags")

    def test_register_cache_keeps_operands(self):
        self.run_case("regcache_victim")

    def test_register_cache_reuses_values(self):
        self.run_case("regcache_loads")

    def test_cop2_transfers_match_interpreter(self):
        self.run_case("cop2_regs")

    def test_cop2_load_delay_matches_interpreter(self):
        self.run_case("cop2_delay")

    def test_cop2_unusable_raises_and_flushes(self):
        self.run_case("cop2_unusable")

    def test_cop2_stall_events_encodings_and_precise(self):
        self.run_case("cop2_edges")

    def test_cop2_lzcs_lzcr_in_generated_code(self):
        self.run_case("cop2_lz")

    def test_cop2_transfers_in_generated_code(self):
        self.run_case("cop2_inline")

    def test_cop2_transfers_in_delay_slots(self):
        self.run_case("cop2_slot")

    def test_gte_commands_match_interpreter(self):
        self.run_case("gte", GTE_ENV)

    def test_old_gte_busy_cycle_is_refreshed(self):
        self.run_case("gte_refresh", GTE_ENV)

    def test_gte_commands_call_handlers(self):
        self.run_case("gte_direct", GTE_ENV)

    def test_gte_stall_routines_at_budget_cap(self):
        self.run_case("gte_timing", GTE_ENV)

    def test_cop2_transfers_skip_known_stall_checks(self):
        self.run_case("gte_static", GTE_ENV)

    def test_gte_busy_cycle_does_not_wrap_into_stalls(self):
        self.run_case("gte_wrap", GTE_ENV)

    def test_gte_handlers_match_dispatch(self):
        self.run_case("gte_handlers", GTE_ENV)

    def test_compressed_code_on_and_off(self):
        self.run_case("rvc", GTE_ENV)

    def test_lwc2_swc2_match_interpreter(self):
        self.run_case("gte_mem")

    def test_early_loads_keep_stop_state(self):
        self.run_case("early_load")

    def test_swl_swr_match_interpreter(self):
        self.run_case("swlr")

    def test_request_only_blocks_run_directly(self):
        self.run_case("direct")

    def test_io_reads_and_changes_cycles(self):
        self.run_case("io_cycles")

    def test_budget_after_interpreter_and_io(self):
        self.run_case("exec_budget")

    def test_budget_limit(self):
        self.run_case("budget_limit")

    def test_cycle_multipliers(self):
        self.run_case("cycle_mult")

    def test_cycle_counter_wrap(self):
        self.run_case("cycle_wrap")

    def test_muldiv_stall(self):
        self.run_case("muldiv_stall")

    def test_muldiv_without_interpreter(self):
        self.run_case("muldiv_native")

    def test_muldiv_in_delay_slots(self):
        self.run_case("muldiv_slot")

    def test_dispatcher_requests(self):
        self.run_case("requests")

    def test_bios_callbacks(self):
        self.run_case("callbacks")

    def test_direct_overflow_exceptions(self):
        self.run_case("ov_direct")

    def test_pending_loads(self):
        self.run_case("dload")

    def test_pending_entry(self):
        self.run_case("entry")

    def test_cycle_step_change(self):
        self.run_case("step_change")

    def test_overflow_restart_keeps_link_source(self):
        self.run_case("replay_link")

    def test_due_irq_keeps_delay_slot_load_pending(self):
        self.run_case("load_irq")

    def test_load_lookahead_is_invalidated(self):
        self.run_case("load_lookahead")

    def test_load_at_code_cut_tracks_lookahead(self):
        self.run_case("load_coverage")

    def test_jr_to_hle_check_runs_branch_test(self):
        self.run_case("jr_hle")

    def test_jr_store_exit_keeps_bios_hook(self):
        self.run_case("jr_store_hook")

    def test_irq_precedes_hle_check(self):
        self.run_case("irq_hle")

    def test_exception_registers(self):
        self.run_case("exception_state")

    def test_call_and_return_stay_translated(self):
        self.run_case("call")

    def test_store_in_delay_slot(self):
        self.run_case("slot_store")

    def test_load_in_delay_slot(self):
        self.run_case("slot_load")

    def test_load_loop_stays_in_block(self):
        self.run_case("load_loop")

    def test_load_extension_and_stores(self):
        self.run_case("load_extend")

    def test_store_over_own_block(self):
        self.run_case("self_store")

    def test_far_links_between_blocks(self):
        self.run_case("link_far")

    def test_invalidation_unlinks_and_relinks(self):
        self.run_case("link_unlink")

    def test_linked_head_pc_and_unlinked_exit(self):
        self.run_case("link_exit")

    def test_conditional_fix_exit(self):
        self.run_case("fix_exit")

    def test_linked_head_irq_epc(self):
        self.run_case("link_irq")

    def test_mirror_block_drops_links(self):
        self.run_case("link_alias")

    def test_size_cut_links_to_body(self):
        self.run_case("link_fallthrough")

    def test_pending_irq_cause_with_cpu_interrupts_disabled(self):
        self.run_case("irq_cause")

    def test_pending_irq_with_cpu_interrupts_enabled(self):
        self.run_case("irq_enabled")

    def test_irq_check_scheduling(self):
        self.run_case("irq_scheduling")

    def test_irq_scheduled_when_draining_load_at_dispatch(self):
        self.run_case("load_entry_irq")

    def test_load_delay_branch_stops_once(self):
        self.run_case("load_branch")

    def test_load_delay_continues_at_expected_pc(self):
        self.run_case("load_continue")

    def test_cancelled_load_returns_before_expected_pc(self):
        self.run_case("load_cancel")

    def test_stop_when_exception_vector_equals_next_pc(self):
        self.run_case("stop")


if __name__ == "__main__":
    unittest.main()
