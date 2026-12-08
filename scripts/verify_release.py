# Verify a built merged zlib_ng_zcache KernelSU release zip.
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
    "libz_zcache.so",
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

    imports, exports = set(), set()
    dynsym = [s for s in secs if s[1] == 11]
    if dynsym:
        ds = dynsym[0]
        dstr = secs[ds[6]]
        entsz = ds[9] or 24
        for off in range(ds[4], ds[4] + ds[5], entsz):
            st_name, _info, _other, st_shndx, _val, _sz = struct.unpack_from("<IBBHQQ", data, off)
            if st_name == 0:
                continue
            p = dstr[4] + st_name
            end = data.index(b"\0", p)
            sym = data[p:end].decode("utf-8")
            if st_shndx == 0:
                imports.add(sym)
            else:
                exports.add(sym)

    return soname, needed, imports, exports


def verify_zip(path):
    assert os.path.isfile(path), f"Missing zip: {path}"
    with zipfile.ZipFile(path, "r") as z:
        names = set(z.namelist())
        assert names == EXPECTED_ENTRIES, (
            f"Unexpected entries: extra={names - EXPECTED_ENTRIES}, missing={EXPECTED_ENTRIES - names}"
        )

        for n in TEXT_FILES:
            b = z.read(n)
            assert b"\r\n" not in b, f"CRLF found in {n}"

        zcheck = z.read("zcheck")
        _, zcheck_needed, _, _ = parse_elf64_aarch64(zcheck, "zcheck", expect_type=3)
        assert "libz.so" not in zcheck_needed, f"zcheck must not link libz.so: {zcheck_needed}"

        vendor = z.read("libz_vendor.so")
        soname_v, _, _, _ = parse_elf64_aarch64(vendor, "libz_vendor.so", expect_type=3)
        assert soname_v == "libz.so", f"libz_vendor.so SONAME={soname_v}"

        zcache = z.read("libz_zcache.so")
        elf_count = zcache.count(b"\x7fELF")
        assert elf_count == 1, f"libz_zcache.so must be a single ELF (found {elf_count})"
        for forbidden in (b"ZSHIM-CORE-V1", b"libzcor", b"zcache-writer"):
            assert forbidden not in zcache, f"forbidden marker {forbidden!r} found in libz_zcache.so"

        soname_z, _, imports_z, exports_z = parse_elf64_aarch64(zcache, "libz_zcache.so", expect_type=3)
        assert soname_z == "libz.so", f"libz_zcache.so SONAME={soname_z}"
        for req in ("inflate", "inflateInit2_", "deflate", "crc32", "zlibVersion"):
            assert req in exports_z, f"libz_zcache.so missing export {req}"
        leaked = [s for s in exports_z if s.startswith(("zng_real_", "zcache_test_"))]
        assert not leaked, f"libz_zcache.so leaked internal/test exports: {leaked}"
        bad_imp = imports_z & {
            "pthread_create", "android_dlopen_ext", "dlopen", "dlsym",
            "pwritev", "fallocate", "mincore", "mmap", "posix_fadvise",
        }
        assert not bad_imp, f"libz_zcache.so has forbidden imports: {bad_imp}"

        conf = z.read("zcache.conf")
        trailer = f"ZSHIMCONF:{len(zcache):010d}:{len(conf):010d}\n".encode("ascii")
        assert len(trailer) == 32
        assembled = zcache + conf + trailer
        coff = int(assembled[-32:].decode("ascii")[10:20])
        clen = int(assembled[-32:].decode("ascii")[21:31])
        assert coff == len(zcache) and clen == len(conf) and coff + clen + 32 == len(assembled)

    print(f"verify_release PASS: {path}")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        raise SystemExit("usage: verify_release.py <zip_path> [...]")
    for p in sys.argv[1:]:
        verify_zip(p)
