#!/usr/bin/env python3
"""Build and run a host test with the command in its header comment.

Run from anywhere:
  run.py --root REPO --work DIR [--needs TOOL...] [--replace OLD NEW] test.c

The header comment of a test has the commands for it, starting with the first line that
begins with cc, c++, python3 or truncate, so that a test can be built by hand too. Here
/tmp is replaced by a fresh work directory, and "[...]" for optional arguments is dropped.
Exits with 77 if a tool in --needs is missing, which ctest reports as skipped.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys

SKIP = 77
START = re.compile(r"(cc|c\+\+|python3|truncate)\s")


def header_commands(path):
    text = open(path, encoding="utf-8").read()
    match = re.match(r"\s*/\*(.*?)\*/", text, re.S)
    if match:
        body = match.group(1)
    else:
        body = "\n".join(line[2:] for line in text.splitlines() if line.startswith("//"))
    lines = [re.sub(r"^\s*\*?\s?", "", line) for line in body.splitlines()]
    for i, line in enumerate(lines):
        if START.match(line):
            return "\n".join(lines[i:])
    return None


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", required=True)
    parser.add_argument("--work", required=True)
    parser.add_argument("--needs", nargs="*", default=[])
    parser.add_argument("--replace", nargs=2, action="append", default=[])
    parser.add_argument("test")
    args = parser.parse_args()

    for tool in args.needs:
        if shutil.which(tool) is None:
            for directory in ("/sbin", "/usr/sbin"):
                if os.path.exists(os.path.join(directory, tool)):
                    break
            else:
                print(f"skipped, needs {tool}")
                return SKIP

    commands = header_commands(os.path.join(args.root, args.test))
    if commands is None:
        print(f"no commands in the header of {args.test}")
        return 1
    commands = re.sub(r"\s*\[[^\]]*\]", "", commands)
    commands = re.sub(r"/tmp\b", args.work, commands)
    for old, new in args.replace:
        if old not in commands:
            print(f"{old!r} is not in the commands of {args.test}")
            return 1
        commands = commands.replace(old, new)

    shutil.rmtree(args.work, ignore_errors=True)
    os.makedirs(args.work)
    env = dict(os.environ, PATH=os.environ["PATH"] + ":/sbin:/usr/sbin")
    return subprocess.run(["sh", "-e", "-c", commands], cwd=args.root, env=env).returncode


sys.exit(main())
