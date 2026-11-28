import argparse
import bisect
import itertools
import json
import os
import struct
from capstone import Cs, CS_ARCH_X86, CS_MODE_32
from capstone.x86_const import X86_OP_IMM, X86_OP_MEM

from pe2xbe import parse_pe


def main() -> None:
    ap = argparse.ArgumentParser(description="Generate Pass-2 function seeds for xboxrecomp")
    ap.add_argument("--exe", required=True, help="Path to vanilla sh3.exe")
    ap.add_argument("--disasm-dir", required=True, help="Pass-1 disasm directory containing functions.json & xrefs.json")
    ap.add_argument("--observed", required=True, help="Text file with observed runtime seed VAs")
    ap.add_argument("--ghidra-functions", default=None, help="Optional Ghidra exported ghidra_functions.json")
    ap.add_argument("--out", required=True, help="Output seeds.json path")
    args = ap.parse_args()

    with open(args.exe, "rb") as f:
        d = f.read()
    pe = parse_pe(d)
    base = pe["base"]
    text = next(s for s in pe["secs"] if s["name"] == ".text")
    t0, t1 = base + text["va"], base + text["va"] + text["vs"]

    def off(va: int) -> int:
        return va - base + text["ro"] - text["va"]

    def byte_at(va: int) -> int:
        return d[off(va)]

    def looks_like_entry(va: int) -> bool:
        return (
            t0 <= va < t1
            and byte_at(va - 1) in (0xCC, 0x90, 0xC3)
            and byte_at(va) not in (0xCC, 0x90, 0x00)
        )

    funcs_path = os.path.join(args.disasm_dir, "functions.json")
    xrefs_path = os.path.join(args.disasm_dir, "xrefs.json")
    with open(funcs_path, "r", encoding="utf-8") as f:
        funcs = sorted((int(fn["start"], 16), int(fn["end"], 16)) for fn in json.load(f))
    starts = [a for a, _ in funcs]

    def containing(va: int):
        i = bisect.bisect_right(starts, va) - 1
        return funcs[i] if i >= 0 and va < funcs[i][1] else None

    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True

    def follows_transfer(va: int, fn_start: int) -> bool:
        last = None
        end = fn_start
        for ins in md.disasm(d[off(fn_start):off(va)], fn_start):
            if ins.mnemonic not in ("nop", "int3"):
                last = ins
            end = ins.address + ins.size
        return last is not None and end == va and last.mnemonic in ("ret", "jmp")

    def padded_entry(va: int) -> bool:
        run = 0
        while va - 1 - run >= t0 and byte_at(va - 1 - run) in (0x90, 0xCC):
            run += 1
        return va % 16 == 0 and run >= 2

    reach_cache = {}

    def reached(fn):
        if fn in reach_cache:
            return reach_cache[fn]
        start, end = fn
        seen, todo = set(), [start]
        while todo:
            a = todo.pop()
            while start <= a < end and a not in seen:
                ins = next(md.disasm(d[off(a):off(a) + 16], a), None)
                if ins is None:
                    break
                seen.add(a)
                seen.update(range(a + 1, a + ins.size))
                m = ins.mnemonic
                if m.startswith("j") and ins.operands and ins.operands[0].type == X86_OP_IMM:
                    todo.append(ins.operands[0].imm)
                    if m == "jmp":
                        break
                elif m == "jmp" and ins.operands and ins.operands[0].type == X86_OP_MEM:
                    mem = ins.operands[0].mem
                    if not mem.base and mem.index and mem.scale == 4:
                        t = mem.disp & 0xFFFFFFFF
                        while t0 <= t < t1:
                            target = struct.unpack_from("<I", d, off(t))[0]
                            if not start <= target < end:
                                break
                            todo.append(target)
                            t += 4
                    break
                elif m in ("ret", "jmp", "int3") or m.startswith("ret"):
                    break
                a += ins.size
        reach_cache[fn] = seen
        return seen

    def boundary_in_code(va: int) -> bool:
        return any(va in reached(fn) for fn in funcs if fn[0] <= va < fn[1])

    def gap_entry(va: int) -> bool:
        return containing(va) is None and t0 <= va < t1 and va % 16 == 0 and byte_at(va) not in (0xCC, 0x90, 0x00)

    ends_before = list(itertools.accumulate((e for _, e in funcs), max))

    data_ptrs = set()
    for sec in pe["secs"]:
        if sec is not text:
            for o in range(0, min(sec["rs"], sec["vs"]) - 3, 4):
                data_ptrs.add(struct.unpack_from("<I", d, sec["ro"] + o)[0])

    with open(xrefs_path, "r", encoding="utf-8") as f:
        xrefs = json.load(f)
    cands = set(data_ptrs)
    cands |= {int(x["to"], 16) for x in xrefs if x["type"] in ("data_imm", "call", "jump")}

    for o in range(off(t0), off(t1) - 5):
        if d[o] == 0xE8:
            t = (t0 + o - off(t0) + 5 + struct.unpack_from("<i", d, o + 1)[0]) & 0xFFFFFFFF
            if t0 <= t < t1 and t % 16 == 0 and looks_like_entry(t):
                cands.add(t)

    ghidra_added = 0
    if args.ghidra_functions and os.path.exists(args.ghidra_functions):
        with open(args.ghidra_functions, "r", encoding="utf-8") as f:
            g_funcs = json.load(f)
        for gf in g_funcs:
            va = int(gf["start"], 16)
            if t0 <= va < t1 and va not in cands:
                if (looks_like_entry(va) or va % 16 == 0) and not boundary_in_code(va):
                    cands.add(va)
                    ghidra_added += 1

    gap_entries = sorted(a for a in cands if gap_entry(a))

    def gap_label(va: int) -> bool:
        i = bisect.bisect_right(starts, va)
        hi = starts[i] if i < len(starts) else t1
        lo = ends_before[i - 1] if i else t0
        return any(
            va in reached((g, hi))
            for g in gap_entries[bisect.bisect_left(gap_entries, lo):bisect.bisect_left(gap_entries, va)]
        )

    def is_seed(va: int) -> bool:
        fn = containing(va)
        if fn is not None and va in data_ptrs and va % 16 == 0 and not boundary_in_code(va):
            return True
        if gap_entry(va):
            return not gap_label(va)
        if not looks_like_entry(va):
            return False
        return fn is None or padded_entry(va) or byte_at(va - 1) == 0xCC or follows_transfer(va, fn[0])

    observed = set()
    if os.path.exists(args.observed):
        with open(args.observed, "r", encoding="utf-8") as f:
            for line in f:
                s = line.strip()
                if s and not s.startswith("#"):
                    observed.add(int(s.split()[0], 16))

    seeds = sorted(a for a in cands if is_seed(a))
    trusted = {a for a in seeds if containing(a) and a in data_ptrs} | observed
    out_list = [
        {"start": f"0x{a:08X}", **({"observed": True} if a in trusted else {})}
        for a in sorted(set(seeds) | observed)
    ]
    with open(args.out, "w", encoding="utf-8") as f:
        json.dump(out_list, f, indent=0)
    print(
        f"{len(out_list)} total seeds ({len(seeds)} discovered, {len(observed)} observed, "
        f"{ghidra_added} Ghidra candidates admitted) -> {args.out}"
    )


if __name__ == "__main__":
    main()
