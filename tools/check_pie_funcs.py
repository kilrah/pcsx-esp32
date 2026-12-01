#!/usr/bin/env python3
"""Lists the functions that use PIE instructions (esp.*, not the esp.lp*
hardware loop ones) and compares the set with a known list. The GTE
routines keep the rotation matrix in q4-q6 between calls; each PIE function
that can run in the emulator task must clear the q bit after it runs, so a
new PIE function must be added to the list together with that clear.

Usage: check_pie_funcs.py [--objdump PATH] [--list FILE] [--raw BASE] FILE...
--list: one function name per line ('#' starts a comment); a name ending
in '?' is in some configurations only and may be missing.
--raw: FILE is a memory dump loaded at BASE (hex), e.g. the HP ROM (--end
END limits the scan); prints
every word with a PIE opcode and fails when there is one (data decodes
too; check hits by hand).
Exit status 1 when the sets differ or nothing was disassembled."""
import argparse, re, subprocess, sys

KNOWN = '''
# CPU0 emulator task; the hook runs after it:
spu_mix_esp_pie              # spu_mix.c: after the calls in spu_mix() and spu_mix_check()
spu_mix_check
mdec_rgb24_esp_pie           # mdec_rgb24.c: convert(), MDEC run on the caller
mdec_rgb24_check
bgr555_to_rgb565             # cspace_rgb565.c: synchronous vout_flip (libretro.c:442)
bgr555_to_rgb565_esp_pie
vram_copy48_esp_pie          # q0-q2 only, outside q4-q7: no hook
# CPU0 only with GPU thread rendering off; the hook checks the core:
unai_poly_4bpp_gd_esp_pie_k
unai_poly_check
unai_poly_fill_half
unai_poly_gouraud_d_esp_pie
unai_poly_lit_clear
unai_poly_lit8_fill_pie      # unai_poly.c: lit8_fill_v(), GTE_PIE_USED() after the call
unai_poly_lit8p_fill_pie?    # CONFIG_PCSX_GPU_APPROX only; lit8p_fill_v(), GTE_PIE_USED() after
unai_poly_4bpp_gd_esp_pie_k_ap?  # CONFIG_PCSX_GPU_APPROX only; the same hooks as _k
unai_poly_4bpp_gd_esp_pie_k_a2?  # CONFIG_PCSX_GPU_APPROX only; the same hooks as _k
unai_poly_4bpp_gd_esp_pie_k_b0   # blending mode 0 form; the same hooks as _k (gd_pie())
# CPU1 tasks or the RTOS:
audio_dot_esp_pie
p4_audio_dot_check
rtos_save_pie_coproc
rtos_save_pie_coproc_nosave
'''


PIE_OPCODES = {0x1b, 0x1f, 0x3b, 0x3f, 0x5b, 0x5f, 0x7b, 0x7f}


def scan(text):
    func, funcs, count = '?', set(), 0
    for line in text.splitlines():
        m = re.match(r'^[0-9a-f]+ <([^>]+)>:', line)
        if m:
            func = m.group(1)
            continue
        m = re.match(r'^\s*[0-9a-f]+:\s+(\S+)', line)
        if not m:
            continue
        count += 1
        op = m.group(1)
        if op.startswith('esp.') and not op.startswith('esp.lp'):
            funcs.add(func)
    return funcs, count


def names(text):
    """(names that must use PIE, names that may: '?' at the end)"""
    listed = {l.split('#')[0].strip() for l in text.splitlines()} - {''}
    return ({n for n in listed if not n.endswith('?')},
            {n[:-1] for n in listed if n.endswith('?')})


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--objdump', default='riscv32-esp-elf-objdump')
    p.add_argument('--list')
    p.add_argument('--raw')
    p.add_argument('--end', help='with --raw: scan addresses below END (hex) only, e.g. the code part')
    p.add_argument('files', nargs='+')
    a = p.parse_args()
    if a.raw:
        out = subprocess.run([a.objdump, '-D', '-b', 'binary', '-m', 'riscv:rv32', '--adjust-vma=0x' + a.raw]
                             + a.files, capture_output=True, text=True, check=True).stdout
        # A raw dump has no ISA attributes, so esp.* print as .insn or RV64
        # forms: take every 32-bit word with a PIE major opcode (TRM v0.7 4.7
        # formats; none is a valid RV32 opcode).
        hits, text = [], []
        for l in out.splitlines():
            m = re.match(r'^\s*[0-9a-f]+:\s+([0-9a-f]{8})\s', l)
            if m and a.end and int(l.split(':')[0], 16) >= int(a.end, 16):
                continue
            if m and int(m.group(1), 16) & 0x7f in PIE_OPCODES:
                w = int(m.group(1), 16).to_bytes(4, 'little')
                # four printable bytes: most likely string data
                (text if all(0x20 <= b < 0x7f for b in w) else hits).append(l.strip())
        for h in hits:
            print(h)
        count = sum(1 for l in out.splitlines() if re.match(r'^\s*[0-9a-f]+:', l))
        print(f'{count} instructions, {len(hits)} words with a PIE opcode, {len(text)} more as text')
        return 1 if hits or not count else 0
    known, optional = names(open(a.list).read()) if a.list else names(KNOWN)
    funcs, count = scan(subprocess.run([a.objdump, '-d', '--no-show-raw-insn'] + a.files,
                                       capture_output=True, text=True, check=True).stdout)
    new, missing = funcs - known - optional, known - funcs
    for f in sorted(new):
        print(f'new PIE function: {f}')
    for f in sorted(missing):
        print(f'listed but no PIE: {f}')
    print(f'{count} instructions, {len(funcs)} PIE functions')
    return 1 if new or missing or not count else 0


if __name__ == '__main__':
    sys.exit(main())
