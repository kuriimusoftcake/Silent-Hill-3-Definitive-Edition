import argparse
import hashlib
import json
import struct

ENTRY_RETAIL_XOR = 0xA8FC57AB
THUNK_RETAIL_XOR = 0x5B6D40B6
XBE_WRITABLE, XBE_PRELOAD, XBE_EXECUTABLE = 1, 2, 4
PE_EXECUTE, PE_WRITE = 0x20000000, 0x80000000

CERT, SECHDR, NAMES, ZEROS, DBGPATH = 0x180, 0x360, 0x4C0, 0x560, 0x580


def parse_pe(d: bytes) -> dict:
    pe = struct.unpack_from("<I", d, 0x3C)[0]
    assert d[pe:pe + 4] == b"PE\0\0" and struct.unpack_from("<H", d, pe + 4)[0] == 0x14C, "not a PE32 i386"
    (nsec,) = struct.unpack_from("<H", d, pe + 6)
    (optsz,) = struct.unpack_from("<H", d, pe + 20)
    opt = pe + 24
    (ep,) = struct.unpack_from("<I", d, opt + 16)
    (base,) = struct.unpack_from("<I", d, opt + 28)
    size_image, size_hdrs = struct.unpack_from("<II", d, opt + 56)
    stack_commit, heap_res, heap_commit = struct.unpack_from("<4xIII", d, opt + 72)
    (timestamp,) = struct.unpack_from("<I", d, pe + 8)
    (imp_rva,) = struct.unpack_from("<I", d, opt + 96 + 8)
    (tls_rva,) = struct.unpack_from("<I", d, opt + 96 + 9 * 8)
    assert tls_rva == 0, f"PE TLS directory not supported (RVA=0x{tls_rva:08X})"
    secs = []
    for i in range(nsec):
        name, vs, va, rs, ro, _, _, _, _, ch = struct.unpack_from("<8sIIIIIIHHI", d, opt + optsz + i * 40)
        secs.append(dict(name=name.rstrip(b"\0").decode("latin1"), vs=vs, va=va, rs=rs, ro=ro, ch=ch))
    assert size_hdrs <= 0x1000 and all(s["ro"] >= 0x1000 for s in secs)
    return dict(
        base=base,
        ep=ep,
        size_image=size_image,
        stack_commit=stack_commit,
        heap_res=heap_res,
        heap_commit=heap_commit,
        timestamp=timestamp,
        imp_rva=imp_rva,
        secs=secs,
    )


def parse_imports(d: bytes, pe: dict) -> list:
    def off(rva: int) -> int:
        for s in pe["secs"]:
            if s["va"] <= rva < s["va"] + max(s["vs"], s["rs"]):
                return rva - s["va"] + s["ro"]
        raise ValueError(f"RVA not in any section: 0x{rva:08X}")

    def cstr(o: int) -> str:
        return d[o:d.index(b"\0", o)].decode("latin1")

    out, o = [], off(pe["imp_rva"])
    while True:
        ilt, _, _, name_rva, iat = struct.unpack_from("<IIIII", d, o)
        o += 20
        if not name_rva:
            return out
        dll_name = cstr(off(name_rva))
        t, slot = off(ilt or iat), pe["base"] + iat
        while (e := struct.unpack_from("<I", d, t)[0]):
            fn = f"#{e & 0xFFFF}" if e & 0x80000000 else cstr(off(e) + 2)
            out.append(dict(dll=dll_name, name=fn, iat=f"0x{slot:08X}"))
            t, slot = t + 4, slot + 4


def build_xbe(d: bytes, pe: dict) -> bytes:
    base = pe["base"]
    h = bytearray(0x1000)
    h[0:4] = b"XBEH"
    struct.pack_into(
        "<IIIIIIIIII",
        h,
        0x104,
        base,
        0x1000,
        pe["size_image"],
        0x178,
        pe["timestamp"],
        base + CERT,
        len(pe["secs"]),
        base + SECHDR,
        0,
        (base + pe["ep"]) ^ ENTRY_RETAIL_XOR,
    )
    struct.pack_into(
        "<IIIIIIIIIIII",
        h,
        0x12C,
        0,
        pe["stack_commit"],
        pe["heap_res"],
        pe["heap_commit"],
        base,
        pe["size_image"],
        0,
        pe["timestamp"],
        base + DBGPATH,
        base + DBGPATH,
        0,
        (base + ZEROS) ^ THUNK_RETAIL_XOR,
    )
    struct.pack_into("<III", h, CERT, 0x1D0, pe["timestamp"], 0x4B4E0002)
    title = "Silent Hill 3".encode("utf-16-le")
    h[CERT + 12:CERT + 12 + len(title)] = title
    h[DBGPATH:DBGPATH + 8] = b"sh3.exe\0"
    for i, s in enumerate(pe["secs"]):
        flags = XBE_PRELOAD
        flags |= XBE_EXECUTABLE if s["ch"] & PE_EXECUTE else 0
        flags |= XBE_WRITABLE if s["ch"] & PE_WRITE else 0
        name_va = base + NAMES + i * 16
        h[NAMES + i * 16:NAMES + i * 16 + len(s["name"])] = s["name"].encode("latin1")
        struct.pack_into(
            "<IIIIIIIII",
            h,
            SECHDR + i * 56,
            flags,
            base + s["va"],
            s["vs"],
            s["ro"],
            min(s["rs"], s["vs"]),
            name_va,
            0,
            base + ZEROS,
            base + ZEROS,
        )
    return bytes(h) + d[0x1000:]


def main() -> None:
    ap = argparse.ArgumentParser(description="Wrap 32-bit sh3.exe PE as XBE for xboxrecomp")
    ap.add_argument("exe", help="Input PE32 executable")
    ap.add_argument("xbe", help="Output XBE file")
    ap.add_argument("--imports", help="Optional output JSON for PE IAT imports")
    args = ap.parse_args()

    with open(args.exe, "rb") as f:
        d = f.read()
    sha1 = hashlib.sha1(d).hexdigest().upper()
    pe = parse_pe(d)
    with open(args.xbe, "wb") as f:
        f.write(build_xbe(d, pe))
    if args.imports:
        imps = parse_imports(d, pe)
        with open(args.imports, "w", encoding="utf-8") as f:
            json.dump(imps, f, indent=1)
        print(f"imports: {len(imps)} entries -> {args.imports}")
    print(
        f"{args.xbe}: sha1={sha1} base=0x{pe['base']:08X} "
        f"entry=0x{pe['base'] + pe['ep']:08X} {len(pe['secs'])} sections"
    )


if __name__ == "__main__":
    main()
