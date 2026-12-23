#!/usr/bin/env python3
"""Make ext2 images for testing, using mke2fs and debugfs.

test_image.py create <directory>       make a tree of files and images of it
test_image.py check <directory> <log>  compare what systemtest found in each image
"""

import os
import random
import re
import subprocess
import sys

MIB = 1024 * 1024
# systemtest only reads the end of files which are larger than this.
WHOLE_LIMIT = MIB
TAIL = 64 * 1024

# Name, size in MiB and arguments for mke2fs.
IMAGES = {
    "1k": (16, ["-b", "1024"]),
    "2k": (16, ["-b", "2048", "-O", "^filetype", "-I", "128"]),
    "4k": (32, ["-b", "4096", "-I", "256"]),
}


def data(size: int, seed: int) -> bytes:
    return random.Random(seed).randbytes(size)


def make_tree(root: str) -> None:
    def write(name: str, content: bytes) -> None:
        path = os.path.join(root, name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as file:
            file.write(content)

    # Tells systemtest to run its test.
    write("fs-test/hello.txt", b"Hello from ext2!\n")
    write("empty", b"")
    write("one-byte", b"x")
    # Around the ends of the direct and indirect blocks of each block size.
    for block in (1024, 2048, 4096):
        for blocks in (1, 12, 13):
            for extra in (-1, 0, 1):
                size = block * blocks + extra
                write(f"sizes/{size}", data(size, size))
    write("double-1k", data((12 + 256 + 300) * 1024 + 7, 1))
    write("double-2k", data((12 + 512 + 20) * 2048 + 7, 2))
    write("deep/" + "/".join("abcdefgh") + "/end", b"deep\n")
    for i in range(120):
        write(f"many/{i:03}-{'n' * (i % 100)}", b"%d" % i)
    write("n" * 255, b"longest name\n")
    write("ünïcode ☃", b"snow\n")
    os.makedirs(os.path.join(root, "empty-directory"))
    os.symlink("empty", os.path.join(root, "link"))
    os.symlink("x" * 200, os.path.join(root, "long-link"))
    os.link(os.path.join(root, "double-1k"), os.path.join(root, "hard-link"))
    os.mkfifo(os.path.join(root, "pipe"))
    # Holes, reaching into the blocks with two and three levels of pointers.
    with open(os.path.join(root, "sparse"), "wb") as file:
        file.seek(70 * MIB)
        file.write(data(5000, 3))
        file.seek(5 * MIB)
        file.write(b"middle")


def run(*args: str) -> None:
    result = subprocess.run(args, capture_output=True, text=True)
    if result.returncode != 0:
        sys.exit(f"{args}: {result.stdout}{result.stderr}")


def create(directory: str) -> None:
    tree = os.path.join(directory, "tree")
    os.makedirs(tree)
    make_tree(tree)
    for name, (size, args) in IMAGES.items():
        image = os.path.join(directory, name + ".img")
        run("mke2fs", "-q", "-t", "ext2", *args, "-d", tree, image, f"{size}M")
        # Leave unused entries behind.
        commands = [f"rm many/{i:03}-{'n' * (i % 100)}" for i in range(0, 120, 3)]
        subprocess.run(["debugfs", "-w", "-f", "-", image], check=True,
                       input="\n".join(commands), text=True, capture_output=True)
        # The 4k image also gets an index for each large directory, which looks
        # like unused entries to those who do not know about it.
        subprocess.run(["e2fsck", "-fpD" if name == "4k" else "-fp", image],
                       capture_output=True)
        run("e2fsck", "-fn", image)
    for i in range(0, 120, 3):
        os.remove(os.path.join(tree, f"many/{i:03}-{'n' * (i % 100)}"))
    run("mke2fs", "-q", "-t", "ext4", os.path.join(directory, "ext4.img"), "16M")
    with open(os.path.join(directory, "blank.img"), "wb") as file:
        file.truncate(MIB)


def fnv(content: bytes) -> int:
    value = 0x811C9DC5
    for byte in content:
        value = ((value ^ byte) * 0x01000193) & 0xFFFFFFFF
    return value


def expected_lines(tree: str) -> set[str]:
    lines = set()
    for parent, directories, files in os.walk(tree):
        for name in directories + files:
            path = os.path.join(parent, name)
            # The kernel only prints ASCII.
            shown = "".join(
                chr(byte) if 32 <= byte < 127 else "?"
                for byte in path[len(tree) :].encode()
            )
            if os.path.islink(path):
                lines.add(f"{shown} symlink")
            elif os.path.isdir(path):
                lines.add(f"{shown} directory")
            elif os.path.isfile(path):
                with open(path, "rb") as file:
                    content = file.read()
                if len(content) > WHOLE_LIMIT:
                    hashed = fnv(content[-TAIL:])
                else:
                    hashed = fnv(content)
                lines.add(f"{shown} file {len(content)} {hashed:08x}")
            else:
                lines.add(f"{shown} other")
    # Longer than a line of the log.
    return {line for line in lines if len(line.encode()) < 200}


def check(directory: str, log: str) -> int:
    with open(log, encoding="utf-8", errors="replace") as file:
        text = file.read()
    expected = expected_lines(os.path.join(directory, "tree"))
    sections = re.split(r"systemtest: checking files", text)[1:]
    if len(sections) != len(IMAGES):
        print(f"{len(sections)} filesystems were checked, not {len(IMAGES)}")
        return 1
    for section in sections:
        found = {
            line for line in re.findall(r"systemtest: found (/[^\r\n]*)", section)
            if len(line.encode()) < 200
        }
        # mke2fs adds this one.
        found.discard("/lost+found directory")
        if found != expected:
            print("missing:", sorted(expected - found)[:5])
            print("unexpected:", sorted(found - expected)[:5])
            return 1
    return 0


if __name__ == "__main__":
    if sys.argv[1:2] == ["create"] and len(sys.argv) == 3:
        create(sys.argv[2])
    elif sys.argv[1:2] == ["check"] and len(sys.argv) == 4:
        sys.exit(check(sys.argv[2], sys.argv[3]))
    else:
        sys.exit(__doc__)
