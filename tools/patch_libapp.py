#!/usr/bin/env python3
"""Static patcher for the HyperOS 4 launcher's libapp.so.

Approach (the one public working mods use for this launcher): the executable
LOAD segment is extended over the zero padding that follows .text, islands are
written into that padding, and each patch site's first instruction becomes a
branch to its island. An island runs the displaced instruction, bumps a counter
in a data page (also inside the extended segment), and branches back.

Only x16/x17 are used; the patch sites are function entries, so the incoming
condition flags are dead.

Usage:
    python tools/patch_libapp.py <in.so> <out.so> [--counter Name:0xVA ...]

The patched image keeps every existing byte; only the segment header, the
padding and the patched instruction words change.
"""
import struct
import sys

EXEC_SEG_END = 0x1C50000      # next LOAD (RW) starts here
ISLAND_BASE = 0x1C46800       # islands live in the zero padding
DATA_PAGE = 0x1C4C000         # counters for the probe to read
ISLAND_SIZE = 64
DART_PROLOGUE = 0xA9BF79FD    # stp x29, x30, [sp, #-16]!


def find_phdrs(data: bytes):
    e_phoff, = struct.unpack_from("<Q", data, 0x20)
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 0x36)
    return e_phoff, e_phentsize, e_phnum


def exec_segment(data: bytes):
    e_phoff, e_phentsize, e_phnum = find_phdrs(data)
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, p_flags = struct.unpack_from("<II", data, off)
        if p_type != 1 or not (p_flags & 0x1):  # PT_LOAD with PF_X
            continue
        p_offset, p_vaddr, _, p_filesz, p_memsz = struct.unpack_from("<QQQQQ", data, off + 8)
        return off, p_offset, p_vaddr, p_filesz, p_memsz
    raise SystemExit("no executable PT_LOAD")


def branch_imm(src: int, dst: int) -> int:
    delta = dst - src
    if delta % 4:
        raise SystemExit(f"branch not 4-byte aligned: {src:#x} -> {dst:#x}")
    imm = delta // 4
    if not -(1 << 25) <= imm < (1 << 25):
        raise SystemExit(f"branch out of range: {src:#x} -> {dst:#x}")
    return 0x14000000 | (imm & 0x03FFFFFF)


def island_code(displaced: int, target: int, page: int, slot: int) -> bytes:
    imm12 = slot  # counter slot -> byte offset slot*8, encoded as imm12 = slot
    code = struct.pack("<I", displaced)                 # relocated first insn
    code += struct.pack("<I", 0x58000050)               # ldr x16, #8
    code += struct.pack("<I", 0x14000003)               # b +12 (skip the literal)
    code += struct.pack("<Q", page)                     # literal: data page
    code += struct.pack("<I", 0xF9400000 | (imm12 << 10) | (16 << 5) | 17)  # ldr x17,[x16,#slot*8]
    code += struct.pack("<I", 0x91000000 | (1 << 10) | (17 << 5) | 17)      # add x17,x17,#1
    code += struct.pack("<I", 0xF9000000 | (imm12 << 10) | (16 << 5) | 17)  # str x17,[x16,#slot*8]
    here = ISLAND_BASE + slot * ISLAND_SIZE + len(code)
    code += struct.pack("<I", branch_imm(here, target + 4))                 # b target+4
    return code.ljust(ISLAND_SIZE, b"\x00")


def main() -> None:
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    src, dst = sys.argv[1], sys.argv[2]
    sites = []
    for arg in sys.argv[3:]:
        if arg.startswith("--counter="):
            name, va = arg.split("=", 1)[1].split(":")
            sites.append((name, int(va, 0)))
    if not sites:
        raise SystemExit("no --counter=Name:0xVA given")

    data = bytearray(open(src, "rb").read())
    ph, p_offset, p_vaddr, p_filesz, p_memsz = exec_segment(data)
    print(f"exec LOAD: off={p_offset:#x} vaddr={p_vaddr:#x} filesz={p_filesz:#x} memsz={p_memsz:#x}")

    if p_vaddr + p_filesz != 0x1C466D0:
        raise SystemExit("unexpected .text end; refusing to patch a different build")

    # Extend the executable segment over the zero padding.
    new_size = EXEC_SEG_END - p_vaddr
    struct.pack_into("<Q", data, ph + 8 + 24, new_size)  # p_filesz
    struct.pack_into("<Q", data, ph + 8 + 32, new_size)  # p_memsz
    print(f"segment extended to {new_size:#x} ({EXEC_SEG_END - 0x1C466D0:#x} bytes of padding)")

    for slot, (name, va) in enumerate(sites):
        word, = struct.unpack_from("<I", data, va)
        if word != DART_PROLOGUE:
            raise SystemExit(f"{name}: unexpected first instruction {word:#x}")
        island_va = ISLAND_BASE + slot * ISLAND_SIZE
        code = island_code(word, va, DATA_PAGE, slot)
        data[island_va:island_va + len(code)] = code
        struct.pack_into("<I", data, va, branch_imm(va, island_va))
        print(f"slot {slot}: {name} {va:#x} -> island {island_va:#x}")

    open(dst, "wb").write(data)
    print(f"written {dst} ({len(data)} bytes)")


if __name__ == "__main__":
    main()
