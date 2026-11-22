#!/usr/bin/env python3
"""Finds sp built from an upper part: lui, auipc or c.lui into sp, and a
write to sp that completes it. An interrupt saves its frame below the
current sp before it switches stacks (IDF riscv/vectors.S), so a partial sp
can overwrite memory. This does not check the ranges sp takes.

Usage: check_sp_writes.py [--objdump PATH] [--raw BASE] FILE...
FILE: ELF, object or archive; with --raw, a code dump loaded at BASE (hex).
A raw dump decodes data words as well, so a match there may be data.
Exit status 1 when any is found or nothing was disassembled."""
import argparse, re, subprocess, sys


def scan(text):
    func, upper, found, count = '?', None, [], 0
    for line in text.splitlines():
        m = re.match(r'^([0-9a-f]+) <([^>]+)>:', line)
        if m:
            func, upper = m.group(2), None
            continue
        m = re.match(r'^\s*([0-9a-f]+):\s+(\S+)\s*(.*)$', line)
        if not m:
            continue
        addr, op, ops = m.groups()
        count += 1
        regs = [r.strip() for r in ops.split('#')[0].split(',')]
        stores = op.startswith(('s', 'c.s', 'fs', 'c.fs', 'b', 'c.b', 'j', 'c.j'))
        writes_sp = regs[0] == 'x2' and not stores
        if writes_sp and op in ('lui', 'auipc', 'c.lui'):
            found.append((addr, func, op + ' ' + ops, 'upper part into sp'))
            upper = addr
            continue
        if writes_sp and upper and 'x2' in regs[1:]:
            found.append((addr, func, op + ' ' + ops, 'completes sp from ' + upper))
        upper = None
    return found, count


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--objdump', default='riscv32-esp-elf-objdump')
    p.add_argument('--raw')
    p.add_argument('files', nargs='+')
    a = p.parse_args()
    # a raw dump has no code section, so it needs -D
    cmd = [a.objdump, '-D' if a.raw else '-d', '--no-show-raw-insn', '-M', 'no-aliases,numeric']
    if a.raw:
        cmd += ['-b', 'binary', '-m', 'riscv:rv32', '--adjust-vma=0x' + a.raw]
    found, count = scan(subprocess.run(cmd + a.files, capture_output=True, text=True,
                                       check=True).stdout)
    for addr, func, ins, why in found:
        print(f'{addr} {func}: {ins} ({why})')
    print(f'{count} instructions, {len(found)} sp writes from an upper part')
    return 1 if found or not count else 0


if __name__ == '__main__':
    sys.exit(main())
