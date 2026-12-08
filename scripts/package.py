# Package the KernelSU module zip.
import argparse
import hashlib
import os
import zipfile

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ap = argparse.ArgumentParser(description="Package KernelSU zcache module zip")
ap.add_argument("out_zip", nargs="?", default=os.path.join(root, "out", "zlib_ng_zcache_ksu_v1.8.zip"))
ap.add_argument("--shim", default=os.path.join(root, "out", "libz.so"))
ap.add_argument("--zcheck", default=os.path.join(root, "out", "zcheck"))
ap.add_argument("--plain", default=os.path.join(root, "prebuilt", "libz_plain.so"))
ap.add_argument("--vendor", default=os.path.join(root, "prebuilt", "libz_vendor.so"))
args = ap.parse_args()

out = args.out_zip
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
    "zcheck": args.zcheck,
    "libz_shim.so": args.shim,
    "libz_plain.so": args.plain,
    "libz_vendor.so": args.vendor,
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
