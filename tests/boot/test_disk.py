#!/usr/bin/env python3
"""Create a disk image for systemtest's block device test, or check it afterwards.

Usage: test_disk.py create|check|check-unchanged IMAGE
"""

import struct
import sys

SECTORS = 8192
WORDS = 512 // 4
MAGIC = b"OS TEST DISK v1\0"
# The part which the test inverts.
WRITTEN = range(1024, 1024 + 128)
# The stress test changes these at random, and records how in a table with one
# number for each sector.
STRESS = range(4096, 4096 + 2048)
VERSIONS = range(3072, 3072 + 16)
VERSION_FACTOR = 0x85EBCA6B


def sector_data(sector: int, flip: int = 0, add: int = 0) -> bytes:
    if sector == 0:
        return MAGIC.ljust(512, b"\0")
    return struct.pack(
        f"<{WORDS}I",
        *(
            (((sector * 0x9E3779B1) ^ (word * 0x01000193) ^ flip) + add)
            & 0xFFFFFFFF
            for word in range(WORDS)
        ),
    )


def original() -> list[bytes]:
    return [sector_data(sector) for sector in range(SECTORS)]


def after_test(actual: bytes) -> list[bytes]:
    """What a disk should hold, given the versions which are stored on it."""
    expected = original()
    for sector in WRITTEN:
        expected[sector] = sector_data(sector, flip=0xFFFFFFFF)
    table = actual[VERSIONS.start * 512 : VERSIONS.stop * 512]
    versions = struct.unpack(f"<{len(STRESS)}I", table)
    if len(set(versions)) < len(STRESS) // 2:
        sys.exit("the stress test has not changed enough")
    for sector, version in zip(STRESS, versions):
        expected[sector] = sector_data(sector, add=version * VERSION_FACTOR)
    for index, sector in enumerate(VERSIONS):
        expected[sector] = table[index * 512 :][:512]
    return expected


def main() -> int:
    mode, path = sys.argv[1:]
    if mode == "create":
        with open(path, "wb") as file:
            file.write(b"".join(original()))
        return 0
    with open(path, "rb") as file:
        actual = file.read()
    if len(actual) != SECTORS * 512:
        print(f"{path}: wrong size")
        return 1
    expected = after_test(actual) if mode == "check" else original()
    wrong = [s for s in range(SECTORS) if actual[s * 512 :][:512] != expected[s]]
    if not wrong:
        return 0
    print(f"{path}: {len(wrong)} sectors are wrong, starting with {wrong[0]}")
    return 1


if __name__ == "__main__":
    sys.exit(main())
