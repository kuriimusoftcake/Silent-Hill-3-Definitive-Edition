import bisect
import json
import sys
from capstone import Cs, CS_ARCH_X86, CS_MODE_32

BASE = 0x400000


def main() -> None:
    if len(sys.argv) != 3:
        sys.exit("Usage: fix_functions.py <sh3.exe> <functions.json>")

    with open(sys.argv[1], "rb") as f:
        d = f.read()
    with open(sys.argv[2], "r", encoding="utf-8") as f:
        fs = json.load(f)

    by = {int(fn["start"], 16): fn for fn in fs}
    starts = sorted(by)
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    drop = set()

    for i, a in enumerate(starts):
        fn = by[a]
        if a in drop or fn["detection_method"] in ("gap_prologue", "tail_jump_alias"):
            continue
        inner = starts[i + 1:bisect.bisect_left(starts, int(fn["end"], 16))]
        if not inner:
            continue
        bounds, pc = set(), a
        for ins in md.disasm(d[a - BASE:inner[-1] + 16 - BASE], a):
            if ins.address > inner[-1]:
                break
            bounds.add(ins.address)
            pc = ins.address + ins.size
            if ins.mnemonic in ("ret", "int3") or (ins.mnemonic == "jmp" and ins.address > inner[0]):
                break
        for s in inner:
            if s < pc and s not in bounds:
                drop.add(s)
                end = max(int(fn["end"], 16), int(by[s]["end"], 16))
                fn["end"], fn["size"] = f"0x{end:08X}", end - a
                print(f"0x{s:08X} starts inside an instruction of 0x{a:08X}: merged -> end 0x{end:08X}")

    def jumps_into(fn, lo: int, hi: int) -> bool:
        a = int(fn["start"], 16)
        return any(
            ins.mnemonic.startswith("j")
            and ins.op_str.startswith("0x")
            and lo <= int(ins.op_str, 16) < hi
            for ins in md.disasm(d[a - BASE:int(fn["end"], 16) - BASE], a)
        )

    for n in starts:
        nf = by[n]
        if n in drop or nf["detection_method"] != "gap_prologue":
            continue
        end = int(nf["end"], 16)
        enders = [
            fn
            for a, fn in by.items()
            if a < n and a not in drop and int(fn["end"], 16) == n and jumps_into(fn, n, end)
        ]
        for fn in enders:
            fn["end"], fn["size"] = f"0x{end:08X}", end - int(fn["start"], 16)
            print(f"0x{n:08X} (gap_prologue) jumped into by {fn['start']}: merged -> end 0x{end:08X}")
        if enders:
            drop.add(n)

    kept = [fn for fn in fs if int(fn["start"], 16) not in drop]
    with open(sys.argv[2], "w", encoding="utf-8") as f:
        json.dump(kept, f, indent=1)
    print(f"fix_functions: dropped {len(drop)}, kept {len(kept)} functions")


if __name__ == "__main__":
    main()
