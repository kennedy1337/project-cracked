#!/usr/bin/env python3
"""Rebuild gen_offsets.py's CSV inputs from an Il2CppDumper dump.cs.

Il2CppDumper writes a single dump.cs; gen_offsets.py reads types.csv,
fields.csv and methods.csv, which older dumps shipped as separate exports.
This script regenerates those three files from dump.cs so one dump directory
serves both tools. Field offsets and method RVAs are copied verbatim from the
dump - nothing is computed or guessed here.

Usage: python tools/dumpcs_to_csv.py <dump-dir>
Reads <dump-dir>/dump.cs and writes types.csv, fields.csv, methods.csv there.
"""

import csv
import re
import sys
from pathlib import Path

NAMESPACE_RE = re.compile(r"^// Namespace: (?P<namespace>.*)$")
TYPE_RE = re.compile(
    r"^(?P<declaration>.*?\b(?:class|struct|interface|enum)\s+(?P<name>[^\s:]+).*?)"
    r"// TypeDefIndex: (?P<index>\d+)\s*$")
FIELD_RE = re.compile(r"^\t(?P<declaration>.*?)\s*; // 0x(?P<offset>[0-9A-Fa-f]+)\s*$")
METHOD_RE = re.compile(r"^\t// RVA: (?P<rva>-?\w+) Offset: .*$")
SECTION_FIELDS = "\t// Fields"
SECTION_METHODS = "\t// Methods"


def convert(dump_dir):
    dump_dir = Path(dump_dir)
    dump_cs = dump_dir / "dump.cs"
    types, fields, methods = [], [], []
    namespace = ""
    current = None
    in_fields = False
    pending_rva = None

    with dump_cs.open(encoding="utf-8", errors="replace") as handle:
        for line in handle:
            line = line.rstrip("\n")
            match = NAMESPACE_RE.match(line)
            if match:
                namespace = match.group("namespace")
                continue
            if not line.startswith("\t"):
                match = TYPE_RE.match(line)
                if match:
                    current = match.group("declaration").strip()
                    types.append({
                        "type_declaration": current,
                        "namespace": namespace,
                        "name": match.group("name"),
                        "type_def_index": match.group("index"),
                    })
                    in_fields = False
                    pending_rva = None
                    continue
                if line == "}":
                    current = None
                    in_fields = False
                    pending_rva = None
                continue
            if current is None:
                continue
            if line == SECTION_FIELDS:
                in_fields = True
                continue
            if line == SECTION_METHODS:
                in_fields = False
                continue
            if in_fields:
                match = FIELD_RE.match(line)
                if match:
                    fields.append({
                        "type_declaration": current,
                        "declaration": match.group("declaration").strip(),
                        "offset_hex": match.group("offset"),
                    })
                continue
            match = METHOD_RE.match(line)
            if match:
                pending_rva = match.group("rva")
                continue
            if pending_rva is not None:
                methods.append({
                    "type_declaration": current,
                    "name": line.strip().split("(")[0].split()[-1],
                    "rva": pending_rva,
                })
                pending_rva = None

    for name, rows in (("types.csv", types), ("fields.csv", fields), ("methods.csv", methods)):
        with (dump_dir / name).open("w", encoding="utf-8", newline="") as handle:
            writer = csv.DictWriter(handle, fieldnames=list(rows[0].keys()) if rows else [])
            if rows:
                writer.writeheader()
                writer.writerows(rows)
    print("types.csv   : %d rows" % len(types))
    print("fields.csv  : %d rows" % len(fields))
    print("methods.csv : %d rows" % len(methods))
    return 0


def main(argv):
    if len(argv) != 2:
        sys.stderr.write("usage: python tools/dumpcs_to_csv.py <dump-dir>\n")
        return 2
    return convert(argv[1])


if __name__ == "__main__":
    sys.exit(main(sys.argv))
