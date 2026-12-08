# Package the KernelSU module zip.
import hashlib
import os
import sys
import zipfile

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(root, "out", "zlib_ng_zcache_ksu_v1.2.zip")
os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)

text = [
    "module.prop",
    "post-fs-data.sh",
    "service.sh",
    "action.sh",
    "uninstall.sh",
    "common.sh",
    "customize.sh",
    "zcache.conf",
]
binf = {
    "libz_shim.so": os.path.join(root, "out", "libz.so"),
    "libz_plain.so": os.path.join(root, "prebuilt", "libz_plain.so"),
    "libz_vendor.so": os.path.join(root, "prebuilt", "libz_vendor.so"),
}

with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
    for n in text:
        data = open(os.path.join(root, "module", n), "rb").read().replace(b"\r\n", b"\n")
        z.writestr(n, data)
    z.writestr("skip_mount", b"")
    for n, p in binf.items():
        data = open(p, "rb").read()
        z.writestr(n, data)
        print(f"{n:16s} {len(data):8d}  md5={hashlib.md5(data).hexdigest()}")
print("wrote", out, os.path.getsize(out))
