#!/usr/bin/env python3
"""Stamp the overlay with the build identity of a target GameAssembly.dll.

The port's IL2CPP offsets are only valid for one game build. This script reads
the PE TimeDateStamp and SizeOfImage out of a GameAssembly.dll image and writes
them into 2_src_port/rr_build_stamp.h, where rr_build_gate() compares them with
the live module. Regenerate after every game patch.

Usage: python gen_build_stamp.py <path-to-GameAssembly.dll>
"""

import re
import struct
import sys
from pathlib import Path

# PE layout (PE32+ / x64 images only).
E_LFANEW_OFF    = 0x3C   # DOS header field: file offset of the PE signature
NT_TS_OFF       = 0x08   # TimeDateStamp, relative to the NT (PE) header
NT_OPT_OFF      = 0x18   # OptionalHeader start, relative to the NT header
NT_SIZEIMG_OFF  = 0x50   # SizeOfImage, relative to the NT header
PE32P_MAGIC     = 0x20B

STAMP_H = Path(__file__).resolve().parent.parent / "2_src_port" / "rr_build_stamp.h"


def fail(msg):
    sys.stderr.write("gen_build_stamp: %s\n" % msg)
    return 1


def read_stamp(path):
    """Return (TimeDateStamp, SizeOfImage) or raise ValueError."""
    data = path.read_bytes()
    if len(data) < 0x40:
        raise ValueError("%s is only %d bytes, too small for a PE image"
                         % (path, len(data)))
    if struct.unpack_from("<H", data, 0)[0] != 0x5A4D:
        raise ValueError("%s has no MZ signature; not a PE image" % path)

    pe = struct.unpack_from("<I", data, E_LFANEW_OFF)[0]
    if pe < 0x40 or pe + NT_SIZEIMG_OFF + 4 > len(data):
        raise ValueError("%s has an out-of-range e_lfanew (0x%X)" % (path, pe))
    if struct.unpack_from("<I", data, pe)[0] != 0x00004550:
        raise ValueError("%s has no PE signature at 0x%X" % (path, pe))

    magic = struct.unpack_from("<H", data, pe + NT_OPT_OFF)[0]
    if magic != PE32P_MAGIC:
        raise ValueError("%s is not a PE32+ image (OptionalHeader.Magic=0x%X)"
                         % (path, magic))

    ts = struct.unpack_from("<I", data, pe + NT_TS_OFF)[0]
    size = struct.unpack_from("<I", data, pe + NT_SIZEIMG_OFF)[0]
    return ts, size


def read_old(path):
    """Return the (ts, size) currently written in the header."""
    text = path.read_text(encoding="utf-8")
    out = []
    for name in ("RR_EXPECT_PE_TS", "RR_EXPECT_IMAGE_SIZE"):
        m = re.search(r"^#define\s+%s\s+(0x[0-9A-Fa-f]+)u?[ \t]*$" % name,
                      text, re.MULTILINE)
        out.append(int(m.group(1), 16) if m else None)
    return out


def rewrite(path, ts, size):
    text = path.read_text(encoding="utf-8")
    for name, value in (("RR_EXPECT_PE_TS", ts), ("RR_EXPECT_IMAGE_SIZE", size)):
        pat = re.compile(r"^#define\s+%s\s+0x[0-9A-Fa-f]+u?[ \t]*$" % name,
                         re.MULTILINE)
        line = "#define %-20s 0x%08Xu" % (name, value)
        text, n = pat.subn(line, text)
        if n != 1:
            raise ValueError("could not find exactly one '#define %s' line in %s"
                             % (name, path))
    path.write_text(text, encoding="utf-8")


def main(argv):
    if len(argv) != 2:
        return fail("usage: python gen_build_stamp.py <path-to-GameAssembly.dll>")

    dll = Path(argv[1])
    if not dll.is_file():
        return fail("%s does not exist or is not a file" % dll)
    if not STAMP_H.is_file():
        return fail("stamp header missing: %s" % STAMP_H)

    try:
        ts, size = read_stamp(dll)
    except (ValueError, OSError) as exc:
        return fail(str(exc))

    old_ts, old_size = read_old(STAMP_H)
    try:
        rewrite(STAMP_H, ts, size)
    except (ValueError, OSError) as exc:
        return fail(str(exc))

    def fmt(v):
        return "not found" if v is None else "0x%08X" % v

    print("source : %s" % dll)
    print("header : %s" % STAMP_H)
    print("old    : ts=%s size=%s" % (fmt(old_ts), fmt(old_size)))
    print("new    : ts=0x%08X size=0x%08X" % (ts, size))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
