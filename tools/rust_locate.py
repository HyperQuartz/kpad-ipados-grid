#!/usr/bin/env python3
"""Locate Rust grid functions in libapp_launcher.so by string xref + symbol table.

Pure-Python ELF walker: mirrors the upstream home_layout_elf_targets.h needles,
but resolves function bounds from the .gnu_debugdata symbol list instead of
.eh_frame (we already extracted ldsyms.txt).
"""
import sys

PT_LOAD = 1
PF_X = 1


def load_symbols(path):
    syms = []
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            parts = line.split()
            if len(parts) < 4:
                continue
            try:
                addr = int(parts[0], 16)
                size = int(parts[1], 16)
            except ValueError:
                continue
            syms.append((addr, size, parts[3]))
    syms.sort()
    return syms


def owning_symbol(syms, addr):
    import bisect
    i = bisect.bisect_right(syms, (addr, 1 << 64, "")) - 1
    if i >= 0:
        a, s, n = syms[i]
        if a <= addr < a + s:
            return (a, s, n)
    return None


def main():
    so_path, syms_path = sys.argv[1], sys.argv[2]
    data = open(so_path, "rb").read()
    # ELF64 program headers
    e_phoff = int.from_bytes(data[0x20:0x28], "little")
    e_phentsize = int.from_bytes(data[0x36:0x38], "little")
    e_phnum = int.from_bytes(data[0x38:0x3a], "little")
    segs = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type = int.from_bytes(data[off:off + 4], "little")
        p_flags = int.from_bytes(data[off + 4:off + 8], "little")
        p_offset = int.from_bytes(data[off + 8:off + 16], "little")
        p_vaddr = int.from_bytes(data[off + 16:off + 24], "little")
        p_filesz = int.from_bytes(data[off + 32:off + 40], "little")
        if p_type == PT_LOAD:
            segs.append((p_vaddr, p_filesz, p_offset, p_flags))
    print("PT_LOAD:", [(hex(v), hex(s), hex(o), f) for v, s, o, f in segs])

    syms = load_symbols(syms_path)
    print(f"symbols: {len(syms)}")

    def va_to_off(va):
        for v, s, o, _ in segs:
            if v <= va < v + s:
                return o + (va - v)
        return None

    def find_needle(needle):
        hits = []
        for v, s, o, flags in segs:
            if flags & PF_X:
                continue
            blob = data[o:o + s]
            start = 0
            while True:
                i = blob.find(needle.encode(), start)
                if i < 0:
                    break
                hits.append(v + i)
                start = i + 1
        return hits

    def refs_to(literal):
        out = []
        for v, s, o, flags in segs:
            if not (flags & PF_X):
                continue
            blob = data[o:o + s]
            for at in range(0, len(blob) - 8, 4):
                w0 = int.from_bytes(blob[at:at + 4], "little")
                w1 = int.from_bytes(blob[at + 4:at + 8], "little")
                if (w0 & 0x9f000000) != 0x90000000:  # ADRP
                    continue
                rd = w0 & 0x1f
                immhi = (w0 >> 5) & 0x7ffff
                immlo = (w0 >> 29) & 3
                imm = (immhi << 2) | immlo
                if imm & (1 << 20):
                    imm -= 1 << 21
                page = ((v + at) & ~0xfff) + (imm << 12)
                for k in (1, 2):
                    if at + 4 * (k + 1) > len(blob):
                        break
                    wk = int.from_bytes(blob[at + 4 * k:at + 4 * k + 4], "little")
                    if (wk & 0xffc00000) == 0x91000000:  # ADD imm 64
                        rn = (wk >> 5) & 0x1f
                        imm12 = (wk >> 10) & 0xfff
                        if rn == rd:
                            target = page + imm12
                            if abs(target - literal) <= 4:
                                out.append(v + at + 4 * k)
                            break
        return out

    needles = [
        " cal_grid_size: x:",
        " get_grid_height_with_search_and_indicator: square_hot_seat_cell_height:",
        " resolve_dimen_px: resource_id:",
        "DeviceParam { cell_x: {}, cell_y: {}, cell_x_min: {}, cell_y_min: {} }",
    ]
    for needle in needles:
        hits = find_needle(needle)
        print(f"\nneedle {needle!r}: literals {[hex(h) for h in hits]}")
        for lit in hits:
            for site in refs_to(lit):
                sym = owning_symbol(syms, site)
                print(f"  ref site {hex(site)} -> {sym}")

    # Extra: list symbols whose names look like the getters / rules.
    import re
    for pat in ("get_cell_width", "grid_config10GridConfig", "phone_device_rules",
                "cell_count", "device_param", "make_grid"):
        print(f"\n=== symbols matching {pat} ===")
        for a, s, n in syms:
            if pat in n:
                print(f"{a:#x} {s:#x} {n[-110:]}")


if __name__ == "__main__":
    main()
