# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
CORE = REPO / "components/pcsx/core"
REC = REPO / "components/pcsx/rv32rec"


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
                sources = [REC / "rv32rec.c", REC / "rv32rec_gen.c"]
            build_core(binary, "rv32rec_test.c", defines, sources)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_interpreter_baseline(self):
        self.run_core(["DRC_DISABLE"])

    def test_interpreter_skeleton(self):
        self.run_core(["RV32REC", "RV32REC_INTERPRETER"])

    def test_cache_exception_requires_interpreter_only(self):
        self.run_core(["RV32REC"])


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class Rv32JitTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(directory.cleanup)
        cls.binary = Path(directory.name) / "rv32rec_jit_test"
        # Discard unused core entry points and their dependencies.
        gc_sections = "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections"
        build_core(cls.binary, "rv32rec_jit_test.c", ["RV32REC", "RV32REC_STATS"], [
            REPO / "tools/tests/rv32rec_core_test.c",
            REC / "rv32rec_gen.c",
            CORE / "libpcsxcore/psxevents.c",
            CORE / "libpcsxcore/psxhw.c",
        ], ["-ffunction-sections", "-fdata-sections", gc_sections])

    def run_case(self, case):
        result = subprocess.run([str(self.binary), case], capture_output=True,
                                text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_clear_byte_offsets_and_ram_mirrors(self):
        self.run_case("clear")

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

    def test_io_reads_and_changes_cycles(self):
        self.run_case("io_cycles")

    def test_budget_after_interpreter_and_io(self):
        self.run_case("exec_budget")

    def test_cycle_multipliers(self):
        self.run_case("cycle_mult")

    def test_cycle_counter_wrap(self):
        self.run_case("cycle_wrap")

    def test_muldiv_stall(self):
        self.run_case("muldiv_stall")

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
