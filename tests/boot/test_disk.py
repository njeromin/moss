#!/usr/bin/env python3
"""Create a disk image for initd's block device test, or check it afterwards.

Usage: test_disk.py create|check|check-unchanged IMAGE
"""

import struct
import sys

SECTORS = 8192
WORDS = 512 // 4
MAGIC = b"OS TEST DISK v1\0"
# The part which the test inverts.
WRITTEN = range(1024, 1024 + 128)


def sector_data(sector: int, inverted: bool) -> bytes:
    if sector == 0:
        return MAGIC.ljust(512, b"\0")
    flip = 0xFFFFFFFF if inverted else 0
    return struct.pack(
        f"<{WORDS}I",
        *(
            (sector * 0x9E3779B1 & 0xFFFFFFFF)
            ^ (word * 0x01000193 & 0xFFFFFFFF)
            ^ flip
            for word in range(WORDS)
        ),
    )


def image(written: range) -> bytes:
    return b"".join(sector_data(s, s in written) for s in range(SECTORS))


def main() -> int:
    mode, path = sys.argv[1:]
    if mode == "create":
        with open(path, "wb") as file:
            file.write(image(range(0)))
        return 0
    with open(path, "rb") as file:
        actual = file.read()
    expected = image(WRITTEN if mode == "check" else range(0))
    if actual == expected:
        return 0
    for sector in range(SECTORS):
        if actual[sector * 512 :][:512] != expected[sector * 512 :][:512]:
            print(f"{path}: sector {sector} is wrong")
            break
    return 1


if __name__ == "__main__":
    sys.exit(main())
