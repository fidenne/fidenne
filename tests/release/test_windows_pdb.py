# SPDX-License-Identifier: Apache-2.0
"""Read the linked PE32+ image without starting the host or the scanner."""
from pathlib import Path
import struct
import sys


def check(condition, message):
    if not condition:
        raise ValueError(message)


def check_codeview(image, expected):
    def u32(offset):
        return struct.unpack_from("<I", image, offset)[0]

    pe = u32(0x3C)
    check(image[:2] == b"MZ" and image[pe:pe + 4] == b"PE\0\0", "missing PE signature")
    sections = struct.unpack_from("<H", image, pe + 6)[0]
    optional_size = struct.unpack_from("<H", image, pe + 20)[0]
    optional = pe + 24
    # PE32+ data directory 6 (IMAGE_DIRECTORY_ENTRY_DEBUG).
    check(optional_size >= 112 + 7 * 8 and image[optional:optional + 2] == b"\x0b\x02"
          and u32(optional + 108) >= 7, "missing PE32+ debug directory")
    rva, size = struct.unpack_from("<II", image, optional + 112 + 6 * 8)
    check(rva and size and size % 28 == 0, "invalid debug directory size")
    for i in range(sections):
        section = optional + optional_size + i * 40
        address, raw_size, raw = struct.unpack_from("<III", image, section + 12)
        if address <= rva and rva + size <= address + raw_size:
            start = raw + rva - address
            break
    else:
        raise ValueError("debug directory outside file sections")
    check(start + size <= len(image), "truncated debug directory")
    found = False
    for entry in range(start, start + size, 28):
        if u32(entry + 12) != 2:  # IMAGE_DEBUG_TYPE_CODEVIEW
            continue
        length, offset = u32(entry + 16), u32(entry + 24)
        record = image[offset:offset + length]
        check(len(record) == length and record.startswith(b"RSDS"), "invalid CodeView record")
        # RSDS, 16-byte GUID, 4-byte age, then a NUL-terminated PDB name.
        name, nul, padding = record[24:].partition(b"\0")
        check(nul and not any(padding) and name == expected, "PDB reference is not its basename")
        found = True
    check(found, "missing CodeView record")


if __name__ == "__main__":
    exe, pdb = map(Path, sys.argv[1:])
    try:
        check(pdb.is_file() and pdb.stat().st_size > 0, "missing private symbols")
        check_codeview(exe.read_bytes(), pdb.name.encode("utf-8"))
    except (OSError, struct.error, ValueError) as error:
        # Do not echo the contents of a rejected record or an absolute path.
        sys.exit(str(error) if isinstance(error, ValueError) else "Cannot read PE or PDB")
