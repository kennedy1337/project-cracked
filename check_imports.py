"""check_imports.py - prove every name the driver imports exists in ntoskrnl.

kdmapper resolves each import with MmGetSystemRoutineAddress, so a name that
does not exist on this kernel makes the map fail with no useful error. This
reads the export directory of the live ntoskrnl and the import table of the
built driver, then prints the difference. Exit 1 on any unresolved name.
"""
import os
import struct
import sys

ROOT = os.path.dirname(os.path.abspath(__file__))


def sections(d):
    lfa = struct.unpack_from("<I", d, 0x3C)[0]
    nsec = struct.unpack_from("<H", d, lfa + 6)[0]
    optsz = struct.unpack_from("<H", d, lfa + 20)[0]
    so = lfa + 24 + optsz
    out = []
    for i in range(nsec):
        o = so + i * 40
        vs, va, rs, ra = struct.unpack_from("<IIII", d, o + 8)
        out.append((va, max(vs, rs), ra))
    return lfa, out


def rva2off(secs, rva):
    for va, size, ra in secs:
        if va <= rva < va + size:
            return ra + (rva - va)
    return None


def cstr(d, off):
    end = d.index(b"\0", off)
    return d[off:end].decode("latin1")


def imports(path):
    d = open(path, "rb").read()
    lfa, secs = sections(d)
    rva = struct.unpack_from("<I", d, lfa + 24 + 112 + 8)[0]
    names = []
    if not rva:
        return names
    o = rva2off(secs, rva)
    while True:
        desc = d[o:o + 20]
        if len(desc) < 20 or desc == b"\0" * 20:
            break
        oft, _ts, _fc, _name, ft = struct.unpack("<IIIII", desc)
        t = rva2off(secs, oft or ft)
        j = 0
        while True:
            v = struct.unpack_from("<Q", d, t + j * 8)[0]
            if v == 0:
                break
            if not (v & (1 << 63)):
                names.append(cstr(d, rva2off(secs, v & 0x7FFFFFFF) + 2))
            j += 1
        o += 20
    return names


def exports(path):
    d = open(path, "rb").read()
    lfa, secs = sections(d)
    e = rva2off(secs, struct.unpack_from("<I", d, lfa + 24 + 112)[0])
    n_rva = struct.unpack_from("<I", d, e + 32)[0]
    out = set()
    if not n_rva:
        return out
    np = rva2off(secs, n_rva)
    n = struct.unpack_from("<I", d, e + 24)[0]
    for i in range(n):
        r = struct.unpack_from("<I", d, np + i * 4)[0]
        out.add(cstr(d, rva2off(secs, r)))
    return out


def main():
    drv = os.path.join(ROOT, "3_src_driver", "driver.sys")
    kn = os.path.join(os.environ.get("SystemRoot", r"C:\Windows"),
                      "System32", "ntoskrnl.exe")
    need = imports(drv)
    have = exports(kn)
    print("driver   : %s" % drv)
    print("kernel   : %s (%d exports)" % (kn, len(have)))
    print("imports  : %d" % len(need))
    missing = [n for n in need if n not in have]
    for m in missing:
        print("  UNRESOLVED  %s" % m)
    if missing:
        print("\nIMPORTS_FAIL (%d unresolved)" % len(missing))
        return 1
    print("\nIMPORTS_OK - every import resolves on this kernel")
    return 0


if __name__ == "__main__":
    sys.exit(main())
