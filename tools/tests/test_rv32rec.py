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
        # Known upstream warnings, as in components/pcsx/CMakeLists.txt
        "-Wno-error=empty-body", "-Wno-error=implicit-fallthrough",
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
                           REC / "rv32rec_decode.c", REC / "rv32rec_rvc.c",
                           REC / "rv32rec_gte.c", CORE / "libpcsxcore/gte_nf.c",
                           CORE / "libpcsxcore/gte_divider.c"]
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


class Rv32GteWritesTest(unittest.TestCase):
    def test_control_registers_change_only_through_ctc2(self):
        """rv32rec_gte_known stays right only if CP2C 0-30 change through
        gte.c's CTC2 (which calls GTE_CTC2_HOOK), generated CTC2 or a state
        load (a flush). No other code may write them."""
        write = re.compile(r"CP2C\s*\.\s*(?:r|p)\s*\[([^\]]*)\](?:\s*\.\s*\w+)*"
                           r"\s*[+\-*/|&^]?=(?!=)")
        found = []
        for d in ("components/pcsx/core/libpcsxcore", "components/pcsx/core/frontend",
                  "components/pcsx/rv32rec", "main", "boards", "components/pcsx_platform"):
            for f in sorted((REPO / d).rglob("*.c")):
                text = f.read_text(errors="ignore")
                found += [(f.name, m[1]) for m in write.finditer(text)]
        # CTC2 itself, FLAG from the bounded handlers, and the debug server
        # (not built)
        self.assertEqual(sorted(found), sorted([("gte.c", "reg"), ("debug.c", "reg")]
                                               + [("rv32rec_gte.c", "31")] * 4))
        cmake = (REPO / "components/pcsx/CMakeLists.txt").read_text()
        self.assertNotIn("debug.c", cmake)
        self.assertIn("GTE_CTC2_HOOK=rv32rec_gte_ctc2", cmake)
        gte = (CORE / "libpcsxcore/gte.c").read_text()
        ctc2 = gte[gte.index("void CTC2(struct psxCP2Regs *regs, u32 value, int reg) {"):]
        ctc2 = ctc2[:ctc2.index("\n}\n")]
        self.assertIn("GTE_CTC2_HOOK(reg);", ctc2)
        # GTE commands write no control register but FLAG.
        names = re.findall(r"#define (gte\w+) +\(+(?:\(s32 \*\))?regs->CP2C\.", gte)
        self.assertGreater(len(names), 30)
        for n in names:
            if n != "gteFLAG":
                self.assertIsNone(re.search(r"\b" + n + r"\b\s*[+\-*/|&^]?=(?!=)", gte), n)


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class Rv32GteTest(unittest.TestCase):
    def test_handlers_match_core_gte(self):
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / "rv32rec_gte_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                # Known upstream warnings, as in components/pcsx/CMakeLists.txt
                "-Wno-error=empty-body", "-Wno-error=implicit-fallthrough",
                "-Wno-unused-parameter", "-Wno-sign-compare",
                "-fsanitize=address,undefined", "-g", "-O1", "-DRV32REC_STATS",
                "-isystem", str(CORE / "libpcsxcore"), "-isystem", str(CORE / "include"),
                str(REPO / "tools/tests/rv32rec_gte_test.c"), str(REC / "rv32rec_gte.c"),
                str(CORE / "libpcsxcore/gte.c"), str(CORE / "libpcsxcore/gte_nf.c"),
                str(CORE / "libpcsxcore/gte_divider.c"),
                "-o", str(binary),
            ], capture_output=True, text=True, timeout=60)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True,
                                    timeout=120, env=GTE_ENV)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


# psxbios.c functions of the SYSCALL a0 = 1/2 path, with the macros and
# types they use, for the resident routine tests
BIOS_FUNCTIONS = [
    "loadRam32", "storeRam32", "castRam32ptr", "loadRam32ptr", "mips_return",
    "use_cycles", "mips_return_c", "returned_from_exception",
    "psxBiosSoftcallEnded", "softCallRun", "softCallInException", "psxBios_ReturnFromException",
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
    text += "".join(function(name) for name in BIOS_FUNCTIONS)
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


class Rv32PageTagWriterTest(unittest.TestCase):
    def test_page_tags_have_one_writer(self):
        """page_pair stays right only if every page_code change goes through
        page_set() in rv32rec.c (rec is cleared whole elsewhere)."""
        write = re.compile(r"page_(?:code|pair)\s*\[[^\]]*\]\s*[+\-*/|&^]?=(?!=)"
                           r"|(?<![&\w)\]])&\s*rec\s*\.\s*page_(?:code|pair)\b|memset\s*\(\s*rec\s*\.\s*page_")
        text = (REC / "rv32rec.c").read_text()
        body = text[text.index("static void page_set(u32 p, u8 bits)"):]
        body = body[:body.index("\n}\n")]
        self.assertEqual(len(write.findall(body)), 3)
        self.assertEqual(len(write.findall(text)), 3)
        for d in ("components/pcsx/core/libpcsxcore", "components/pcsx/core/frontend",
                  "components/pcsx/rv32rec", "main", "boards", "components/pcsx_platform"):
            for f in sorted((REPO / d).rglob("*.c")):
                if f.name != "rv32rec.c":
                    self.assertIsNone(re.search(r"\bpage_(?:code|pair)\b", f.read_text(errors="ignore"))
                                      if f.name != "rv32rec_gen.c" else None, f.name)


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class Rv32JitTest(unittest.TestCase):
    defines = ()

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
                   ["RV32REC", "RV32REC_STATS", "RV32REC_TEST_GTE", "RV32REC_TEST_BIOS",
                    "RV32REC_T1_TEST", "GTE_CTC2_HOOK=rv32rec_gte_ctc2", *cls.defines], [
            REPO / "tools/tests/rv32rec_core_test.c",
            REC / "rv32rec_gen.c",
            REC / "rv32rec_decode.c",
            REC / "rv32rec_rvc.c",
            REC / "rv32rec_gte.c",
            CORE / "libpcsxcore/psxevents.c",
            CORE / "libpcsxcore/psxhw.c",
            CORE / "libpcsxcore/gte.c",
            CORE / "libpcsxcore/gte_nf.c",
            CORE / "libpcsxcore/gte_divider.c",
        ], ["-std=gnu11", "-ffunction-sections", "-fdata-sections", gc_sections,
            "-I", directory.name])

    def run_case(self, case, env=ENV):
        # The slowest cases take about 15 s of CPU time; allow for a loaded host.
        result = subprocess.run([str(self.binary), case], capture_output=True, env=env,
                                text=True, timeout=240)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def run_image_modes(self, case):
        self.run_case(case)
        self.run_case(case, dict(ENV, RV32REC_TEST_IMG="0"))

    def test_clear_byte_offsets_and_ram_mirrors(self):
        self.run_case("clear")

    def test_init_keeps_code_buffer_and_tables(self):
        self.run_case("reinit")

    def test_loop_fast_forward_matches_interpreter(self):
        self.run_case("ff")

    def test_near_direct_branches(self):
        for lazy in ("0", "1"):
            with self.subTest(lazy=lazy):
                self.run_case("near", dict(ENV, RV32REC_TEST_LAZY=lazy))
        # The long branch forms: the opposite branch over the jump is not recorded
        for case in ("near", "fix_exit"):
            with self.subTest(case=case, far="1"):
                self.run_case(case, dict(ENV, RV32REC_TEST_FAR="1"))
        # Relaxed to the long form (opposite branch over a jump) in a near tail
        self.run_case("near_long")

    def test_tick_counterexamples(self):
        self.run_case("tick")
        self.run_case("tick", dict(ENV, RV32REC_TEST_TICK="1"))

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
        self.run_image_modes("ram_fold")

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
        self.run_image_modes("stores")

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

    def test_shared_routines_stay_in_room(self):
        self.run_case("shared_room")

    def test_rtps_routine_matches_interpreter(self):
        for rtps in ("1", "0"):
            with self.subTest(rtps=rtps):
                self.run_case("gte_rtps", dict(GTE_ENV, RV32REC_TEST_RTPS=rtps))

    def test_gpf_routine_matches_interpreter(self):
        for gpf in ("0", "1"):
            for nf in ("0", "1"):
                with self.subTest(gpf=gpf, nf=nf):
                    self.run_case("gte_gpf", dict(GTE_ENV, RV32REC_TEST_GPF=gpf, RV32REC_TEST_NF=nf))

    def test_dcpl_routine_matches_interpreter(self):
        for dcpl in ("0", "1"):
            for rtps in ("0", "1"):
                with self.subTest(dcpl=dcpl, rtps=rtps):
                    self.run_case("gte_dcpl", dict(GTE_ENV, RV32REC_TEST_DCPL=dcpl,
                                                   RV32REC_TEST_RTPS=rtps))

    def test_rtpt_routine_matches_interpreter(self):
        for rtps in ("1", "0"):
            with self.subTest(rtps=rtps):
                self.run_case("gte_rtpt", dict(GTE_ENV, RV32REC_TEST_RTPS=rtps))

    def test_gte_known_groups_match_interpreter(self):
        for rtps in ("1", "0"):
            with self.subTest(rtps=rtps):
                self.run_case("gte_known", dict(GTE_ENV, RV32REC_TEST_RTPS=rtps))

    def test_dpcs_routine_matches_interpreter(self):
        for rtps in ("1", "0"):
            with self.subTest(rtps=rtps):
                self.run_case("gte_dpcs", dict(GTE_ENV, RV32REC_TEST_RTPS=rtps))

    def test_flagless_gte_commands(self):
        for rtps in ("1", "0"):
            for nf in ("0", "1"):
                with self.subTest(rtps=rtps, nf=nf):
                    self.run_case("gte_nf", dict(GTE_ENV, RV32REC_TEST_NF=nf,
                                                 RV32REC_TEST_RTPS=rtps))

    def test_nclip_routine_at_an_exception(self):
        self.run_case("gte_nclip_obs", GTE_ENV)

    def test_nclip_routine(self):
        for nclip in ("0", "1"):
            with self.subTest(nclip=nclip):
                self.run_case("gte_nclip", dict(GTE_ENV, RV32REC_TEST_NCLIP=nclip))

    def test_gte_stall_routines_at_budget_cap(self):
        self.run_case("gte_timing", GTE_ENV)

    def test_muldiv_cycles_at_budget_cap(self):
        self.run_case("muldiv_timing", GTE_ENV)

    def test_cop2_transfers_skip_known_stall_checks(self):
        self.run_case("gte_static", GTE_ENV)

    def test_gte_join_facts_match_interpreter(self):
        self.run_case("gte_join", GTE_ENV)

    def test_gte_busy_cycle_does_not_wrap_into_stalls(self):
        self.run_case("gte_wrap", GTE_ENV)

    def test_forward_joins_match_the_interpreter(self):
        self.run_case("join_stress")

    def test_forward_joins_keep_registers_only_before_plain_work(self):
        self.run_case("join_plain")

    def test_forward_join_drops_a_register_one_arrival_lacks(self):
        self.run_case("join_arrivals")

    def test_forward_join_keeps_nothing_with_an_unseen_arrival(self):
        self.run_case("join_unseen")

    def test_jr_code_cache(self):
        for ways in ("0", "1", "2"):
            for lazy in ("0", "1"):
                with self.subTest(ways=ways, lazy=lazy):
                    env = dict(ENV, RV32REC_TEST_JRC=ways, RV32REC_TEST_LAZY=lazy)
                    for case in ("jrc", "jrc2", "jrc3", "jr_hle", "jr_hle_after_setup",
                                 "jr_store_hook", "jlook"):
                        self.run_case(case, env)
                    self.run_case("jrc3", dict(env, RV32REC_TEST_JRC_ANY="0"))

    def test_busy_thresholds_at_each_step_and_phase(self):
        self.run_case("busy_thresholds", GTE_ENV)

    def test_gte_phase_check_edges(self):
        self.run_case("gte_phase_edges", GTE_ENV)

    def test_gte_stalls_at_the_budget_cap(self):
        self.run_case("gte_stall_cap", GTE_ENV)

    def test_past_busy_cycles_in_a_state_run_the_same(self):
        self.run_case("busy_state", GTE_ENV)

    def test_pending_busy_cycle_stored_before_its_readers(self):
        self.run_case("busy_points", GTE_ENV)

    def test_pending_busy_cycle_at_a_stub(self):
        self.run_case("busy_retry", GTE_ENV)

    def test_resume_resume_only_with_its_block(self):
        self.run_case("resume_owner", GTE_ENV)

    def test_resume_falls_back_after_any_change(self):
        self.run_case("resume_controls", GTE_ENV)

    def test_resume_refused_after_a_block_leaves_dispatch(self):
        self.run_case("resume_removed", GTE_ENV)

    def test_resume_no_resume_into_reused_bytes(self):
        self.run_case("resume_reuse", GTE_ENV)

    def test_resume_no_token_at_the_vsync_check(self):
        self.run_case("resume_bios", GTE_ENV)

    def test_pending_busy_cycle_kept_after_a_slow_path(self):
        for case in ("busy_exits", "busy_exits_no_path"):
            with self.subTest(case=case):
                self.run_case(case, GTE_ENV)

    def test_pending_busy_cycle_around_a_callback(self):
        self.run_case("busy_callback", GTE_ENV)

    def test_dma_moving_the_cycle_far_ends_the_block(self):
        for lazy in ("0", "1"):
            with self.subTest(lazy=lazy):
                self.run_case("md_dma_wrap", dict(GTE_ENV, RV32REC_TEST_LAZY=lazy))

    def test_gte_handlers_match_dispatch(self):
        self.run_case("gte_handlers", GTE_ENV)

    def test_compressed_code_on_and_off(self):
        self.run_case("rvc", GTE_ENV)

    def test_lwc2_swc2_match_interpreter(self):
        self.run_image_modes("gte_mem")

    def test_lwc2_swc2_base_fold(self):
        self.run_case("cop2_fold")

    def test_known_alignment(self):
        self.run_case("mem_align")

    def test_lwl_lwr_pairs(self):
        self.run_case("pairs")

    def test_early_loads_keep_stop_state(self):
        self.run_case("early_load")

    def test_swl_swr_match_interpreter(self):
        self.run_case("swlr")

    def test_request_only_blocks_run_directly(self):
        self.run_case("direct")

    def test_code_regions_drop_in_turn(self):
        self.run_case("regions", GTE_ENV)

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

    def test_callback_stop_pcs_leave_at_the_head(self):
        self.run_case("cb_stop")

    def test_callback_entry_at_other_cb_addresses(self):
        # low part above 2047 (lui and negative offsets), offsets past 2047
        # (full li), a small negative low part
        for addr in ("0x58004874", "0x580047f8", "0x58004ff4"):
            with self.subTest(addr=addr):
                self.run_case("callbacks", dict(ENV, RV32REC_TEST_CB_ADDR=addr))
                self.run_case("busy_callback", dict(GTE_ENV, RV32REC_TEST_CB_ADDR=addr))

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

    def test_slow_paths_built_on_first_use(self):
        self.run_case("lazy")

    def test_link_patches_stop_at_a_failed_publication(self):
        self.run_case("link_fail")

    def test_block_that_fills_the_cursor_takes_it(self):
        self.run_case("cursor_exact")

    def test_dormant_blocks_revive(self):
        self.run_case("dormant")

    def test_dormant_owner_exit_waits_for_revival(self):
        self.run_case("dormant_owner_link")

    def test_unlink_keeps_other_targets_of_a_chain(self):
        self.run_case("unlink_chain")

    def test_flush_empties_all_dormant_lists(self):
        self.run_case("dormant_flush")

    def test_dormant_list_after_a_revival(self):
        self.run_case("dormant_group_list")

    def test_reused_span_records_start_clean(self):
        self.run_case("span_reuse")

    def test_saved_words_apart_from_built_paths(self):
        self.run_case("lazy_saved")

    def test_blocks_sleep_while_their_page_is_written(self):
        self.run_case("smc_dormant")

    def test_kept_link_of_a_page_moves_at_revival(self):
        self.run_case("kept_same_page")

    def test_kept_link_to_the_same_place_is_not_written(self):
        self.run_case("kept_same_place")

    def test_live_owner_link_is_cleared(self):
        self.run_case("kept_live_owner")

    def test_dormant_owner_link_leaves_the_lists(self):
        self.run_case("kept_detached")

    def test_cycle_and_self_links_through_dormancy(self):
        self.run_case("kept_cycle")

    def test_failed_publish_in_revival_keeps_records_listed(self):
        self.run_case("kept_publish_fail")

    def test_same_value_store_keeps_the_page(self):
        self.run_case("store_same")

    def test_kept_link_to_a_freed_target_is_cleared(self):
        self.run_case("kept_freed_target")

    def test_step_block_link_is_cleared(self):
        self.run_case("kept_step_owner")

    def test_running_block_leaves_after_writing_its_page(self):
        self.run_case("kept_running")

    def test_jr_ra_ways_follow_the_kept_link_rules(self):
        for ways in ("1", "2"):
            with self.subTest(ways=ways):
                self.run_case("kept_jrc", dict(ENV, RV32REC_TEST_JRC=ways))

    def test_spill_reads_checked_before_a_revival(self):
        self.run_case("dormant_spill")

    def test_block_built_again_at_its_old_place(self):
        self.run_case("dormant_aba")

    def test_hole_cut_by_room_left_for_the_cursor(self):
        self.run_case("hole_short")

    def test_freed_spans_join(self):
        self.run_case("span_join")

    def test_t1_records_sign_blocks(self):
        self.run_case("t1_sig")

    def test_region_retired_for_room(self):
        self.run_case("victim")

    def test_saved_words_in_their_own_region(self):
        self.run_case("data_region")

    def test_no_dormant_blocks_after_a_region_retire(self):
        self.run_case("pressure")

    def test_dormant_blocks_give_back_link_records(self):
        self.run_case("trim")

    def test_translations_dropped_at_the_output_end(self):
        self.run_case("emit_bound")

    def test_built_slow_paths_across_regions(self):
        self.run_case("lazy_regions")

    def test_built_slow_paths_when_nested(self):
        self.run_case("lazy_nested")

    def test_slow_paths_left_to_the_dispatcher(self):
        self.run_case("lazy_retry")

    def test_load_registers_on_every_path(self):
        for lazy in ("1", "0"):
            with self.subTest(lazy=lazy):
                self.run_case("a0_loads", dict(ENV, RV32REC_TEST_LAZY=lazy))

    def test_page_end_words_spill_into_the_next_page(self):
        for lazy in ("1", "0"):
            with self.subTest(lazy=lazy):
                self.run_case("page_spill", dict(ENV, RV32REC_TEST_LAZY=lazy))

    def test_page_end_words_take_irqs_as_the_interpreter(self):
        for lazy in ("1", "0"):
            with self.subTest(lazy=lazy):
                self.run_case("spill_irq", dict(ENV, RV32REC_TEST_LAZY=lazy))

    def test_timer_reads_in_generated_code(self):
        for lazy in ("1", "0"):
            with self.subTest(lazy=lazy):
                self.run_case("timer_reads", dict(ENV, RV32REC_TEST_LAZY=lazy))

    def test_stub_seen_old_after_a_failed_publication(self):
        self.run_case("lazy_stale")

    def test_slow_paths_written_in_full(self):
        for case in ("stores", "const_loads", "swlr", "partial", "unaligned_store",
                     "unaligned_load", "io_cycles", "biu_store", "callbacks", "gte_mem"):
            with self.subTest(case=case):
                self.run_case(case, dict(ENV, RV32REC_TEST_LAZY="0"))
        self.run_case("rvc", dict(GTE_ENV, RV32REC_TEST_LAZY="0"))

    def test_full_link_pool_leaves_exits_unlinked(self):
        self.run_case("link_full")

    def test_linked_head_pc_and_unlinked_exit(self):
        self.run_case("link_exit")

    def test_conditional_fix_exit(self):
        self.run_case("fix_exit")
        self.run_case("fix_exit", dict(ENV, RV32REC_TEST_NEAR="0"))

    def test_fused_branch_conditions_and_dues(self):
        self.run_case("fused_branch")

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

    def test_t1_guarded_loads(self):
        for case in ("t1_regions", "t1_interior", "t1_slots", "t1_slots5", "t1_writes", "t1_bounds",
                     "t1_ram_end",
                     "t1_keep", "t1_chain", "t1_branch", "t1_branch_io", "t1_pc0", "t1_retag", "t1_stale",
                     "t1_stores", "t1_smc", "t1_smc_span", "t1_smc_wide", "t1_pair_neighbor",
                     "t1_spad_end", "mem_align", "pairs",
                     "t1_nowrite", "t1_store_slots", "t1_slot_cover", "t1_f3", "t1_f3_align",
                     "t1_f3_pending", "t1_f3_link", "t1_f3_join", "t1_f3_cut", "t1_f3_gte", "t1_spad_first", "sp_peek",
                     "step_ready",
                     "t1_cop2", "t1_f2",
                     "t1_cop2_smc", "t1_cop2_iso"):
            for lazy in ("1", "0"):
                for t1 in ("1", "2"):
                    with self.subTest(case=case, lazy=lazy, t1=t1):
                        self.run_case(case, dict(ENV, RV32REC_TEST_LAZY=lazy,
                                                 RV32REC_TEST_T1=t1))


    def test_ram_images(self):
        for case in ("ram_images", "ram_img_image_boundary", "ram_img_page_code_alias",
                     "ram_img_nowrite_alias", "ram_img_prediction_miss", "ram_img_alignment_and_cop2", "ram_img_busy",
                     "ram_img_alu"):
            for far in ("0", "1"):
                for lazy in ("0", "1"):
                    for t1 in ("1", "2"):
                        with self.subTest(case=case, far=far, lazy=lazy, t1=t1):
                            env = dict(ENV, RV32REC_TEST_LAZY=lazy, RV32REC_TEST_T1=t1,
                                       RV32REC_TEST_IMG="1")
                            if far == "1":
                                env["RV32REC_TEST_FAR"] = "1"
                            self.run_case(case, env)

    def test_astore_code_page_stores(self):
        for case in ("astore_words", "astore_spill", "astore_nowrite", "astore_stop",
                     "astore_dirty", "astore_t1"):
            for lazy in ("0", "1"):
                for t1 in ("", "1"):
                    with self.subTest(case=case, lazy=lazy, t1=t1):
                        env = dict(ENV, RV32REC_TEST_LAZY=lazy)
                        if t1:
                            env["RV32REC_TEST_T1"] = t1
                        self.run_case(case, env)

    def test_stores_with_code_word_checks_off(self):
        for case in ("stores", "clear", "self_store", "smc_dormant", "t1_stores", "t1_smc",
                     "t1_smc_span", "t1_smc_wide", "t1_nowrite", "t1_cop2_smc",
                     "ram_img_page_code_alias", "ram_img_nowrite_alias"):
            with self.subTest(case=case):
                self.run_case(case, dict(ENV, RV32REC_TEST_STORE_BITS="0", RV32REC_TEST_T1="1"))

    def test_t1_stores_long_tail_forms(self):
        for case in ("t1_stores", "t1_smc", "t1_smc_span", "t1_smc_wide", "t1_pair_neighbor",
                     "t1_spad_end", "mem_align", "pairs",
                     "t1_nowrite", "t1_store_slots", "t1_slot_cover", "t1_regions", "t1_cop2", "t1_cop2_smc",
                     "t1_cop2_iso"):
            for rvc_lazy in ("1", "0"):
                with self.subTest(case=case, lazy=rvc_lazy):
                    self.run_case(case, dict(ENV, RV32REC_TEST_LAZY=rvc_lazy,
                                             RV32REC_TEST_T1="1", RV32REC_TEST_FAR="1"))

    def test_t1_failure_memory(self):
        self.run_case("t1_tables")
        self.run_case("t1_window")
        self.run_case("t1_build_off", dict(ENV, RV32REC_TEST_LAZY="1", RV32REC_TEST_T1="1"))
        for lazy in ("1", "0"):
            with self.subTest(case="t1_slow_cap", lazy=lazy):
                self.run_case("t1_slow_cap", dict(ENV, RV32REC_TEST_LAZY=lazy, RV32REC_TEST_T1="1"))
        for lazy in ("1", "0"):
            with self.subTest(lazy=lazy):
                self.run_case("t1_full_block", dict(ENV, RV32REC_TEST_LAZY=lazy))
        for t1 in ("1", "2"):
            with self.subTest(t1=t1):
                self.run_case("t1_io_run", dict(ENV, RV32REC_TEST_T1=t1))


class Rv32JitT1Test(Rv32JitTest):
    """Every JIT case with T1 guarded loads on"""
    t1 = "1"

    def run_case(self, case, env=ENV):
        super().run_case(case, dict(env, RV32REC_TEST_T1=self.t1))


class Rv32JitT1FailTest(Rv32JitT1Test):
    """Every JIT case with each T1 guard failing"""
    t1 = "2"


class Rv32JitSmallRoomTest(Rv32JitTest):
    """Every JIT case with 96 bytes kept per instruction: many translations
    pass the output end and are made again with fewer words"""
    defines = ("RV32REC_INSN_ROOM=96",)
    step_counts = unittest.skip("counts step blocks, which take 4 x RV32REC_INSN_ROOM")
    test_compressed_code_on_and_off = step_counts(Rv32JitTest.test_compressed_code_on_and_off)
    test_gte_commands_match_interpreter = step_counts(
        Rv32JitTest.test_gte_commands_match_interpreter)
    test_lwc2_swc2_match_interpreter = step_counts(Rv32JitTest.test_lwc2_swc2_match_interpreter)
    test_lwc2_swc2_base_fold = step_counts(Rv32JitTest.test_lwc2_swc2_base_fold)
    test_pending_entry = step_counts(Rv32JitTest.test_pending_entry)
    test_slow_paths_written_in_full = step_counts(Rv32JitTest.test_slow_paths_written_in_full)
    test_swl_swr_match_interpreter = step_counts(Rv32JitTest.test_swl_swr_match_interpreter)


class Rv32JitSmallLinksTest(unittest.TestCase):
    """256 link records, filled by real compiles: recovery at depth zero
    frees records before a block or step block is built, and builds the
    owners that lost an exit again"""
    defines = ("RV32REC_LINKS=256",)
    setUpClass = classmethod(Rv32JitTest.setUpClass.__func__)
    run_case = Rv32JitTest.run_case

    def test_shortage_frees_records_first(self):
        for case in ("link_zero", "one_link", "cursor_only", "step_only"):
            with self.subTest(case=case):
                self.run_case(case)

    def test_lost_owner_built_again(self):
        self.run_case("link_lost")

    def test_block_worth_kept_free(self):
        self.run_case("link_dense")

    def test_jr_way_without_record(self):
        self.run_case("link_jrc")

    def test_publication_failure_in_recovery(self):
        self.run_case("link_publish_fail")

    def test_step_blocks_alone(self):
        self.run_case("link_step_loop")


class Rv32JitSmallSlowTest(unittest.TestCase):
    """Built slow paths limited to 48 bytes: larger ones run through the
    dispatcher"""
    defines = ("RV32REC_SLOW_MAX=48",)
    setUpClass = classmethod(Rv32JitTest.setUpClass.__func__)
    run_case = Rv32JitTest.run_case

    def test_slow_paths_past_their_room(self):
        self.run_case("emit_bound")

    def test_pending_busy_cycle_at_a_stub_without_a_path(self):
        for case in ("busy_retry", "busy_points", "busy_callback", "busy_exits",
                     "busy_exits_no_path"):
            with self.subTest(case=case):
                self.run_case(case, GTE_ENV)


class Rv32JitSmallSlowTickEdgeTest(Rv32JitSmallSlowTest):
    """The same with rec_tick at a page offset of 0x7fc: st lies past the
    12-bit reach of the address of the first field"""
    defines = ("RV32REC_SLOW_MAX=48", "RV32REC_TEST_TICK_ADDR=0x580307fc")


if __name__ == "__main__":
    unittest.main()
