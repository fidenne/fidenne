# SPDX-License-Identifier: Apache-2.0
"""Check the linked host bytes, including wide strings at either alignment."""
from pathlib import Path
import re
import sys


def check_paths(image):
    absolute = re.compile(r"(?:[a-z]:/|//)[^\0\r\n]{0,1024}?/(?:silk|celt|src)/[^\0\r\n]{1,200}\.c\0")
    relative = re.compile(r"\.\./opus-1\.6\.1/(silk|celt|src)/[^\0\r\n]{1,200}\.c\0")
    groups = set()
    count = 0
    for text in (image.decode("latin1"), image.decode("utf-16le", errors="replace"),
                 image[1:].decode("utf-16le", errors="replace")):
        text = text.lower().replace("\\", "/")
        count += len(absolute.findall(text))
        groups.update(relative.findall(text))
    if count:
        raise ValueError(f"Absolute C source paths in linked host: {count}")
    if groups != {"silk", "celt", "src"}:
        raise ValueError("Missing relative Opus diagnostics in linked host")


if __name__ == "__main__":
    try:
        check_paths(Path(sys.argv[1]).read_bytes())
    except ValueError as error:
        sys.exit(str(error))
