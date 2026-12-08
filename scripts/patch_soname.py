# Patch DT_SONAME string of an ELF64 shared library in place (new name must not be longer).
import struct, sys

path, new = sys.argv[1], sys.argv[2].encode()
data = bytearray(open(path, "rb").read())
assert data[:4] == b"\x7fELF" and data[4] == 2
e_shoff, = struct.unpack_from("<Q", data, 0x28)
e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 0x3A)
secs = []
for i in range(e_shnum):
    o = e_shoff + i * e_shentsize
    name, typ, flags, addr, off, size, link, info, align, entsize = struct.unpack_from("<IIQQQQIIQQ", data, o)
    secs.append((name, typ, addr, off, size, link))
dyn = [s for s in secs if s[1] == 6][0]  # SHT_DYNAMIC
dynstr = secs[dyn[5]]
soname_off = None
for i in range(0, dyn[4], 16):
    tag, val = struct.unpack_from("<qQ", data, dyn[3] + i)
    if tag == 14:  # DT_SONAME
        soname_off = val
assert soname_off is not None
p = dynstr[3] + soname_off
end = data.index(b"\0", p)
old = bytes(data[p:end])
assert len(new) <= len(old), (old, new)
# make sure no other dynamic entry references the same string
for i in range(0, dyn[4], 16):
    tag, val = struct.unpack_from("<qQ", data, dyn[3] + i)
    if tag in (1, 15, 29) and val == soname_off:
        raise SystemExit("string shared with another entry")
data[p:p + len(old)] = new + b"\0" * (len(old) - len(new))
open(path, "wb").write(data)
print(f"SONAME {old.decode()} -> {new.decode()}")
