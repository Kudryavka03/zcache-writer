# Append the core library to the shim at a 16 KiB aligned offset + trailer.
import struct, sys
shim, core, out = sys.argv[1], sys.argv[2], sys.argv[3]
a = open(shim, "rb").read()
b = open(core, "rb").read()
assert a[:4] == b"\x7fELF" and b[:4] == b"\x7fELF"
ALIGN = 16384
off = (len(a) + ALIGN - 1) // ALIGN * ALIGN
data = a + b"\0" * (off - len(a)) + b
data += struct.pack("<16sQQ", b"ZSHIM-CORE-V1\0\0\0", off, len(b))
open(out, "wb").write(data)
print(f"shim={len(a)} core={len(b)} at 0x{off:x} total={len(data)}")
