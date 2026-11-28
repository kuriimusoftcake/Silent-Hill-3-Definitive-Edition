import pathlib
import re

GEN_DIR = pathlib.Path(r"S:\src\recomp\gen")

HOOKED_FUNCS = [
    "sub_00402B60",
    "sub_004193A0",
    "sub_00419760",
    "sub_0041B2C0",
    "sub_0041BAF0",
    "sub_0041BE50",
    "sub_0043AB80",
    "sub_0043ABC0",
    "sub_004579F0",
    "sub_004686A0",
    "sub_00471800",
    "sub_00472250",
    "sub_00472EA0",
    "sub_00473030",
    "sub_00474260",
    "sub_0047EAA0",
    "sub_0048B3A0",
    "sub_00495B60",
    "sub_00498110",
    "sub_00499160",
    "sub_0049FAC0",
    "sub_004A66F0",
    "sub_004A79C0",
    "sub_004ACE10",
    "sub_004B3D50",
    "sub_004B4670",
    "sub_004C7DC0",
    "sub_004C8190",
    "sub_004D4700",
    "sub_004DC770",
    "sub_004DD300",
    "sub_005D7620",
    "sub_005D80C0",
    "sub_005D83E0",
    "sub_005D8760",
    "sub_005D97D0",
    "sub_005D9A50",
    "sub_005DAFA0",
    "sub_005DB320",
    "sub_005DBC30",
    "sub_005DBD80",
    "sub_005DCF70",
    "sub_005DD170",
    "sub_005DDA70",
    "sub_005DDB60",
    "sub_005DDDC0",
    "sub_005DE3E0",
    "sub_005DE580",
    "sub_005DE810",
    "sub_005E2300",
    "sub_005E4310",
    "sub_005E5BF0",
    "sub_005E62A0",
    "sub_005E68F0",
    "sub_005E81C0",
    "sub_005E88B0",
    "sub_005ECED0",
    "sub_005F0950",
    "sub_00603930",
    "sub_00603AF0",
    "sub_006040E0",
    "sub_0060CC90",
    "sub_0060DA50",
    "sub_00682BA0",
]


def main():
    renamed = set()
    for p in sorted(GEN_DIR.glob("recomp_*.c")):
        if p.name in ("recomp_dispatch.c", "recomp_stubs_unresolved.c"):
            continue
        text = p.read_text(encoding="utf-8", errors="ignore")
        new_text = text
        changed = False
        for fn in HOOKED_FUNCS:
            pat = re.compile(rf"^void {fn}\(void\)", re.M)
            if pat.search(new_text):
                new_text = pat.sub(f"void {fn}_gen(void)", new_text, count=1)
                renamed.add(fn)
                changed = True
            elif f"void {fn}_gen(void)" in new_text:
                renamed.add(fn)
        if changed:
            p.write_text(new_text, encoding="utf-8")
            print(f"Updated {p.name}")

    missing = [fn for fn in HOOKED_FUNCS if fn not in renamed]
    if missing:
        raise SystemExit(f"ERROR: could not find definitions for: {missing}")

    print(f"All {len(HOOKED_FUNCS)} hook wrappers ready.")


if __name__ == "__main__":
    main()
