#!/usr/bin/env python3
"""Make an ext2 disk image for trying the system, or bring its programs up to date.

What programs have written to an existing image is kept. It is checked first, as the
machine may have been stopped while writing. Needs mke2fs, e2fsck and debugfs.
"""

import argparse
import fcntl
import os
import shutil
import subprocess
import sys
import tempfile

SIZE = "64M"
# As in userspace/services/initd/namespace, so this is the root whatever else there is.
LABEL = "moss_root"
LABEL_OFFSET = 1024 + 120


def run(*args: str, **options) -> subprocess.CompletedProcess:
    return subprocess.run(args, capture_output=True, **options)


def fail(image: str, result: subprocess.CompletedProcess) -> None:
    output = (result.stdout + result.stderr).decode(errors="replace")
    sys.exit(f"{output}Cannot use {image}. Delete it to get a new one.")


def create(image: str, files: str, programs: dict[str, str]) -> None:
    directory = os.path.dirname(image)
    with tempfile.TemporaryDirectory(dir=directory) as temporary:
        tree = os.path.join(temporary, "tree")
        shutil.copytree(files, tree)
        os.mkdir(os.path.join(tree, "bin"))
        for name, path in programs.items():
            shutil.copy(path, os.path.join(tree, "bin", name))
        new = os.path.join(temporary, "disk.img")
        result = run("mke2fs", "-q", "-t", "ext2", "-L", LABEL, "-d", tree, new, SIZE)
        if result.returncode != 0:
            fail(image, result)
        # Only a complete image gets this name.
        os.rename(new, image)
    print(f"Created {image}")


def update(image: str, programs: dict[str, str]) -> None:
    # QEMU locks the images which it uses. Changing one meanwhile would damage it.
    with open(image, "r+b") as file:
        try:
            fcntl.lockf(file, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            sys.exit(f"{image} is in use, probably by another QEMU")
    # One means that problems were corrected.
    result = run("e2fsck", "-f", "-p", image)
    if result.returncode > 1:
        # This can happen if it was stopped while renaming something.
        sys.exit(f"{result.stdout.decode(errors='replace')}Check {image} with "
                 f"\"e2fsck -f\" and answer its questions, or delete it to get a new one.")
    with open(image, "rb") as file:
        file.seek(LABEL_OFFSET)
        has_label = file.read(1) != b"\0"
    if not has_label:
        # From before it was given one.
        result = run("debugfs", "-w", "-R", f"set_super_value volume_name {LABEL}", image)
        if result.returncode != 0:
            fail(image, result)
    for name, path in programs.items():
        with open(path, "rb") as file:
            wanted = file.read()
        if run("debugfs", "-R", f"cat /bin/{name}", image).stdout == wanted:
            continue
        # Not by its full path, which could have spaces.
        commands = f"rm /bin/{name}\ncd /bin\nwrite {os.path.basename(path)} {name}\n"
        result = run("debugfs", "-w", "-f", "-", os.path.abspath(image),
                     input=commands.encode(), cwd=os.path.dirname(path))
        if run("debugfs", "-R", f"cat /bin/{name}", image).stdout != wanted:
            fail(image, result)
        print(f"Updated /bin/{name} on {image}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", required=True)
    parser.add_argument("--files", required=True, help="put on new images")
    parser.add_argument("programs", nargs="*", metavar="NAME=PATH")
    args = parser.parse_args()
    programs = dict(entry.split("=", 1) for entry in args.programs)
    if os.path.exists(args.image):
        update(args.image, programs)
    else:
        create(args.image, args.files, programs)


if __name__ == "__main__":
    main()
