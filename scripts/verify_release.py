# Verify a built zlib_ng_zcache KernelSU release zip.
import os
import struct
import sys
import zipfile

EXPECTED_ENTRIES = {
    "module.prop",
    "post-fs-data.sh",
    "service.sh",
    "action.sh",
    "uninstall.sh",
    "common.sh",
    "customize.sh",
    "zcache.conf",
    "skip_mount",
    "zcheck",
    "libz_shim.so",
    "libz_plain.so",
    "libz_vendor.so",
}

TEXT_FILES = {
    "module.prop",
    "post-fs-data.sh",
    "service.sh",
    "action.sh",
    "uninstall.sh",
    "common.sh",
    "customize.sh",
    "zcache.conf",
}


def parse_elf64_aarch64(data, name, expect_type):
    assert len(data) >= 64, f"{name}: too short"
    assert data[:4] == b"\x7fELF", f"{name}: bad ELF magic"
    assert data[4] == 2 and data[5] == 1, f"{name}: not ELF64 LE"
    e_type, e_machine = struct.unpack_from("<HH", data, 16)
    assert e_type == expect_type, f"{name}: unexpected e_type={e_type} (expected {expect_type})"
    assert e_machine == 183, f"{name}: unexpected e_machine={e_machine} (expected AArch64=183)"
    e_shoff, = struct.unpack_from("<Q", data, 0x28)
    e_shentsize, e_shnum, _ = struct.unpack_from("<HHH", data, 0x3A)
    secs = []
    for i in range(e_shnum):
        o = e_shoff + i * e_shentsize
        secs.append(struct.unpack_from("<IIQQQQIIQQ", data, o))
    dyn = [s for s in secs if s[1] == 6]
    assert dyn, f"{name}: missing SHT_DYNAMIC"
    dyn = dyn[0]
    dynstr = secs[dyn[6]]
    needed, soname = [], None
    for i in range(0, dyn[5], 16):
        tag, val = struct.unpack_from("<qQ", data, dyn[4] + i)
        if tag == 0:
            break
        if tag == 1 or tag == 14:
            p = dynstr[4] + val
            end = data.index(b"\0", p)
            s = data[p:end].decode("utf-8")
            if tag == 1:
                needed.append(s)
            else:
                soname = s
    return soname, needed


def verify_zip(path):
    assert os.path.isfile(path), f"Missing zip: {path}"
    with zipfile.ZipFile(path, "r") as z:
        names = set(z.namelist())
        assert names == EXPECTED_ENTRIES, f"Unexpected entries: extra={names - EXPECTED_ENTRIES}, missing={EXPECTED_ENTRIES - names}"

        for n in TEXT_FILES:
            b = z.read(n)
            assert b"\r\n" not in b, f"CRLF found in {n}"

        zcheck = z.read("zcheck")
        _, zcheck_needed = parse_elf64_aarch64(zcheck, "zcheck", expect_type=3)
        assert "libz.so" not in zcheck_needed, f"zcheck must not link libz.so: {zcheck_needed}"

        plain = z.read("libz_plain.so")
        soname_p, _ = parse_elf64_aarch64(plain, "libz_plain.so", expect_type=3)
        assert soname_p == "libz.so", f"libz_plain.so SONAME={soname_p}"

        vendor = z.read("libz_vendor.so")
        soname_v, _ = parse_elf64_aarch64(vendor, "libz_vendor.so", expect_type=3)
        assert soname_v == "libz.so", f"libz_vendor.so SONAME={soname_v}"

        shim = z.read("libz_shim.so")
        assert len(shim) > 32
        magic, core_off, core_sz = struct.unpack("<16sQQ", shim[-32:])
        assert magic == b"ZSHIM-CORE-V1\0\0\0", f"Bad shim trailer magic: {magic!r}"
        assert core_off % 16384 == 0, f"Core offset not 16 KiB aligned: {core_off}"
        assert core_off + core_sz + 32 == len(shim), "Core bounds mismatch"

        soname_s, _ = parse_elf64_aarch64(shim[:core_off], "libz_shim(outer)", expect_type=3)
        assert soname_s == "libz.so", f"libz_shim.so SONAME={soname_s}"

        core = shim[core_off:core_off + core_sz]
        soname_c, _ = parse_elf64_aarch64(core, "libz_shim(embedded core)", expect_type=3)
        assert soname_c == "libzcor", f"embedded core SONAME={soname_c}"

        conf = z.read("zcache.conf")
        trailer = f"ZSHIMCONF:{len(shim):010d}:{len(conf):010d}\n".encode("ascii")
        assert len(trailer) == 32
        assembled = shim + conf + trailer
        coff = int(assembled[-32:].decode("ascii")[10:20])
        clen = int(assembled[-32:].decode("ascii")[21:31])
        assert coff == len(shim) and clen == len(conf) and coff + clen + 32 == len(assembled)

    print(f"verify_release PASS: {path}")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        raise SystemExit("usage: verify_release.py <zip_path> [...]")
    for p in sys.argv[1:]:
        verify_zip(p)
