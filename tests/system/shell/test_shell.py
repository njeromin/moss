"""Boot with an ext2 disk, type at the shell, and check what it shows."""

import datetime
import json
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time

TIMEOUT = 45
DATE = datetime.datetime(2031, 2, 3, 4, 5, 6, tzinfo=datetime.timezone.utc)
CTRL_C = b"\x03"
CTRL_D = b"\x04"
# These need mlibc.
MLIBC_PROGRAMS = ("mlibctest", "lua")

WORDS_LUA = """
local words = {}
function words.count(line) return select(2, line:gsub("%S+", "")) end
return words
"""
COUNT_LUA = """
local words = require "words"
local lines, count, sum = 0, 0, 0
for line in io.lines(arg[1]) do
  lines, count = lines + 1, count + words.count(line)
  sum = sum + line:match("%S+$")
end
io.write(string.format("%d lines, %d words, %.3f\\n", lines, count, sum))
"""


class Failure(Exception):
    pass


class Machine:
    def __init__(self, qemu, build_dir, cpu_count, disk, writable=False,
                 extra_disks=(), arguments="root=label:moss_root"):
        args = [qemu, "-machine", "virt,iommu-sys=on",
                "-cpu", "rv64,ssdbltrp=true,smdbltrp=true,zicfilp=true",
                "-m", "1G", "-smp", str(cpu_count),
                "-kernel", f"{build_dir}/kernel.elf",
                "-initrd", f"{build_dir}/initramfs.cpio", "-nographic",
                "-rtc", "base=utc" if writable else
                f"base={DATE:%Y-%m-%dT%H:%M:%S}"]
        if disk is not None:
            args += ["-drive", f"if=none,id=d,format=raw,file={disk},"
                     f"readonly={'off' if writable else 'on'}",
                     "-device", "virtio-blk-pci,drive=d,iommu_platform=on,"
                     "disable-legacy=on"]
        if arguments is not None:
            args += ["-append", arguments]
        for i, extra in enumerate(extra_disks):
            args += ["-drive", f"if=none,id=e{i},format=raw,file={extra},"
                     f"readonly={'off' if writable else 'on'}",
                     "-device", f"virtio-blk-pci,drive=e{i},iommu_platform=on,"
                     "disable-legacy=on"]
        self.process = subprocess.Popen(args, stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT)
        self.timer = threading.Timer(TIMEOUT, self.process.kill)
        self.timer.start()

    def close(self):
        self.timer.cancel()
        self.process.kill()
        self.process.wait()

    def send(self, data):
        self.process.stdin.write(data)
        self.process.stdin.flush()

    def until(self, text):
        """Return what comes before the text."""
        output = bytearray()
        while not output.endswith(text):
            byte = self.process.stdout.read(1)
            if not byte:
                raise Failure(f"no {text!r} after {bytes(output[-1500:])!r}")
            output += byte
        return bytes(output[:-len(text)])

    def run(self, line, directory=b"/"):
        """Type a line and return the output, without its carriage returns."""
        self.send(line + b"\r")
        self.until(line + b"\r\n")
        return self.until(directory + b" $ ").replace(b"\r\n", b"\n")


def expect(actual, expected):
    if actual != expected:
        raise Failure(f"{actual[-1500:]!r} is not {expected[-1500:]!r}")


def has_mlibc(build_dir):
    return os.path.exists(f"{build_dir}/userspace/{MLIBC_PROGRAMS[0]}.elf")


def make_disk(directory, build_dir):
    tree = os.path.join(directory, "tree")
    os.makedirs(os.path.join(tree, "bin"))
    os.makedirs(os.path.join(tree, "docs", "with space"))
    programs = ("hello", "testconsole")
    if has_mlibc(build_dir):
        programs += MLIBC_PROGRAMS
    for name in programs:
        shutil.copy(f"{build_dir}/userspace/{name}.elf",
                    os.path.join(tree, "bin", name))
    text = "".join(f"{i} {random.Random(i).random()}\n" for i in range(4000))
    files = {"docs/long": text, "docs/note": "a note\n", "docs/no-end": "end",
             "docs/with space/x": "found\n", "docs/\x1b[2Jname": "",
             "docs/count.lua": COUNT_LUA, "docs/words.lua": WORDS_LUA,
             "bin/broken": "not a program", "bin/empty": ""}
    for name, content in files.items():
        with open(os.path.join(tree, name), "w", encoding="utf-8") as file:
            file.write(content)
    # Cut short, so that loading it fails after it has begun.
    with open(os.path.join(tree, "bin/hello"), "rb") as file:
        whole = file.read()
    with open(os.path.join(tree, "bin/short"), "wb") as file:
        file.write(whole[:len(whole) // 8])
    os.symlink("note", os.path.join(tree, "docs", "link"))
    with open(os.path.join(tree, "huge"), "wb") as file:
        file.truncate(200 * 1024 * 1024)
    image = os.path.join(directory, "disk.img")
    subprocess.run(["mke2fs", "-q", "-t", "ext2", "-L", "moss_root", "-d", tree, image, "32M"],
                   check=True)
    return image, text.encode()


def test_files(m, text):
    listed = sorted(m.run(b"ls").split(b"\n"))
    expect(listed, sorted([b"", b"lost+found/", b"bin/", b"docs/", b"huge"]))
    listed = sorted(m.run(b"ls docs").split(b"\n"))
    expect(listed, sorted([b"", b"long", b"note", b"no-end", b"with space/",
                           b"?[2Jname", b"link (link)", b"count.lua",
                           b"words.lua"]))
    expect(m.run(b"ls /docs/note"), b"/docs/note\n")
    expect(m.run(b"cat docs/long"), text)
    expect(m.run(b"cat docs/note docs/missing docs/note"),
           b"a note\ndocs/missing: no such file or directory\na note\n")
    expect(m.run(b"cat docs/no-end"), b"end\n")
    expect(m.run(b"cat docs"), b"docs: is a directory\n")
    expect(m.run(b"cat docs/link"),
           b"docs/link: links and special files are not supported\n")
    expect(m.run(b"cat 'docs/with space/x'"), b"found\n")
    expect(m.run(b"cat 'docs"), b"missing closing quote\n")
    # This disk is read-only.
    expect(m.run(b"rm docs/note"), b"docs/note: the disk cannot be written to\n")
    expect(m.run(b"mkdir new"), b"new: the disk cannot be written to\n")
    expect(m.run(b"mv docs new"), b"new: the disk cannot be written to\n")
    expect(m.run(b"cp docs/note new"), b"new: the disk cannot be written to\n")
    expect(m.run(b"cd docs", b"/docs"), b"")
    expect(m.run(b"pwd", b"/docs"), b"/docs\n")
    expect(m.run(b"cat note", b"/docs"), b"a note\n")
    expect(m.run(b"cat ../docs/note", b"/docs"), b"a note\n")
    expect(m.run(b"cd note", b"/docs"), b"note: not a directory\n")
    expect(m.run(b"cd missing", b"/docs"),
           b"missing: no such file or directory\n")
    # A program gets the current directory, and can leave it, but not the root.
    expect(m.run(b"testconsole names", b"/docs"), b"/docs[/]\n")
    expect(m.run(b"testconsole file", b"/docs"), b"a note\n")
    expect(m.run(b"cd ../.."), b"")


def test_typing(m):
    m.send(b"cat docs/notx\x7fe\r")
    m.until(b"notx\b \be\r\n")
    expect(m.until(b"/ $ "), b"a note\r\n")
    m.send(b"wrong\x15pwd\r")
    m.until(b"pwd\r\n")
    expect(m.until(b"/ $ "), b"/\r\n")
    m.send("é\x7fpwd\r".encode())
    m.until("é\b \bpwd\r\n".encode())
    expect(m.until(b"/ $ "), b"/\r\n")
    m.send(b"\x1b[A\x1b[1;5C\x1bOPpwd\r")
    expect(m.until(b"/ $ "), b"pwd\r\n/\r\n")
    m.send(b"half" + CTRL_C)
    expect(m.until(b"/ $ "), b"half^C\r\n")
    m.send(b"\r")
    expect(m.until(b"/ $ "), b"\r\n")
    # Pasted lines.
    m.send(b"pwd\r\ncat docs/note\r\n")
    expect(m.until(b"/ $ "), b"pwd\r\n/\r\n")
    expect(m.until(b"/ $ "), b"cat docs/note\r\na note\r\n")
    m.send(b"x" * 1100 + b"\x15")
    m.until(b"x" * 1023 + b"\a" * 77)
    m.until(b"\b \b" * 1023)
    expect(m.run(b"pwd"), b"/\n")
    expect(m.run(b"clear"), b"\x1b[2J\x1b[H\n")


def test_programs(m):
    expect(m.run(b"hello"), b"Hello!\n")
    expect(m.run(b"/bin/hello big world"), b"Hello, big world!\n")
    expect(m.run(b"testconsole arguments 'a b' \"\" c"),
           b"[testconsole][arguments][a b][][c]\n")
    expect(m.run(b"testconsole names"), b"/[/]\n")
    expect(m.run(b"missing"), b"missing: unknown command, try help\n")
    expect(m.run(b"bin/missing"), b"bin/missing: no such file or directory\n")
    expect(m.run(b"/bin"), b"/bin: is a directory\n")
    for name in (b"broken", b"empty", b"short"):
        expect(m.run(name), name + b": is not a program for this machine\n")
    expect(m.run(b"/huge"), b"/huge: is too large to run\n")
    expect(m.run(b"testconsole lines"),
           b"".join(b"line %04d\n" % i for i in range(2000)))
    m.send(b"testconsole echo\r")
    m.until(b"ready\r\n")
    m.send(b"some keys\r")
    m.until(b"some keys\r")
    m.send(b"q")
    expect(m.until(b"/ $ "), b"q\r\n")
    # The kernel shares the port, so its message may be mixed with what is typed.
    m.send(b"testconsole crash\r")
    output = iter(m.until(b"/ $ "))
    if not all(byte in output for byte in b"crashed: Store/AMO page fault"):
        raise Failure("the crash is not shown")
    m.send(b"testconsole crash\r")
    output = m.until(b"/ $ ")
    if not output.endswith(b"testconsole: crashed\r\n"):
        raise Failure(f"the shell does not show the crash: {output!r}")
    for _ in range(20):
        expect(m.run(b"testconsole fail"),
               b"failing\ntestconsole: exited with status -12\n")
    expect(m.run(b"testconsole"), b"testconsole: exited with status 1\n")


def test_stopping(m):
    for action, shown in ((b"spin", b"spinning\r\n"), (b"flood", b"flood flood"),
                          (b"echo", b"ready\r\n")):
        m.send(b"testconsole " + action + b"\r")
        m.until(shown)
        m.send(CTRL_C)
        m.until(b"^C\r\n/ $ ")
    m.send(b"testconsole silent\r")
    m.until(b"silent\r\n")
    m.send(CTRL_C)
    m.until(b"/ $ ")
    # This claims to have ended.
    expect(m.run(b"testconsole hide"), b"")
    m.send(b"cat huge\r")
    m.until(b"\0" * 100000)
    m.send(b"ignored" + CTRL_C)
    m.until(b"/ $ ")
    expect(m.run(b"pwd"), b"/\n")
    # More often than there are capability slots.
    for _ in range(70):
        expect(m.run(b"hello again"), b"Hello, again!\n")


def test_mlibc(m):
    expect(m.run(b"mlibctest"),
           b"mlibc works: pi is 3.14159, and this is buffered\natexit\n")
    expect(m.run(b"mlibctest args 'a b' \"\""),
           b"0: mlibctest\n1: args\n2: a b\n3: \n4: end\n"
           b"mlibctest: exited with status 3\n")
    m.send(b"mlibctest input\r")
    m.until(b"input\r\n")
    m.send(b"onx\x7fe\r")
    m.until(b"onx\b \be\r\ngot 4: one\r\n")
    m.send(b"wrong\x15two\r")
    m.until(b"two\r\ngot 4: two\r\n")
    m.send(CTRL_D)
    expect(m.until(b"/ $ "), b"end\r\n")
    # The shell and the filesystem go on without any memory to spare.
    for _ in range(2):
        m.send(b"mlibctest hoard\r")
        m.until(b"hoarded\r\n")
        m.send(CTRL_C)
        m.until(b"^C\r\n/ $ ")
        expect(m.run(b"cat docs/note"), b"a note\n")
        expect(m.run(b"hello"), b"Hello!\n")
    expect(m.run(b"mlibctest abort"), b"mlibctest: exited with status 134\n")


def test_lua(m, text):
    expect(m.run(b"lua -e 'print(2^63, 7 // 2, 0.1, #arg, ...)' "
                 b"-e 'print(string.rep(\"ab\", 3))'"),
           b"9.2233720368547758e+18\t3\t0.1\t4\nababab\n")
    lines = text.decode().splitlines()
    total = sum(float(line.split()[1]) for line in lines)
    m.run(b"cd docs", b"/docs")
    expect(m.run(b"lua -e 'for _, name in ipairs{\"note\", \"/docs/note\", "
                 b"\"../docs/note\", \"../../docs/note\"} do "
                 b"io.write(io.open(name):read(\"a\")) end'", b"/docs"),
           b"a note\n" * 4)
    expect(m.run(b"lua count.lua long", b"/docs"),
           b"%d lines, %d words, %.3f\n" % (len(lines), 2 * len(lines), total))
    m.run(b"cd ..")
    shown = m.run(b"lua -e 'local function f() return 1 + f() end f()'")
    if b"stack overflow" not in shown:
        raise Failure(f"endless recursion is not shown: {shown!r}")
    expect(m.run(b"lua -e 'print(io.open(\"new\", \"w\"))'"),
           b"nil\tnew: Read-only file system (EROFS)\t30\n")
    expect(m.run(b"lua -e 'os.exit(5)'"), b"lua: exited with status 5\n")

    shown = m.run(b"lua -e 'print(os.time(), os.date(\"%Y-%m-%d %H:%M:%S\"))'")
    seconds, date = shown.decode().rstrip("\n").split("\t")
    start = int(DATE.timestamp())
    # The date is read twice, and a second may begin in between.
    expected = [f"{DATE + datetime.timedelta(seconds=int(seconds) - start + i):%Y-%m-%d %H:%M:%S}"
                for i in (0, 1)]
    if not start <= int(seconds) <= start + TIMEOUT or date not in expected:
        raise Failure(f"wrong date: {shown!r}")

    m.send(b"lua\r")
    m.until(b"\r\n> ")
    m.send(b"x = 6 * 8\x7f7\r")
    m.until(b"\r\n> ")
    m.send(b"x\r")
    expect(m.until(b"> "), b"x\r\n42\r\n")
    m.send(b"for i = 1, 2 do\r")
    m.until(b"\r\n>> ")
    m.send(b"print(i) end\r")
    expect(m.until(b"> "), b"print(i) end\r\n1\r\n2\r\n")
    m.send(b"error('oops')\r")
    m.until(b"oops")
    m.until(b"> ")
    m.send(CTRL_D)
    m.until(b"/ $ ")


def test_with_disk(qemu, build_dir, cpu_count, disk, text):
    m = Machine(qemu, build_dir, cpu_count, disk)
    try:
        m.until(b"Type help for a list of commands.\r\n/ $ ")
        test_files(m, text)
        test_typing(m)
        test_programs(m)
        if has_mlibc(build_dir):
            test_mlibc(m)
            test_lua(m, text)
        test_stopping(m)
    finally:
        m.close()


# e2fsck corrects these without losing anything.
def check_disk(disk, clean):
    """Without clean, the machine was stopped while it wrote to the disk."""
    result = subprocess.run(["e2fsck", "-fn", disk], capture_output=True, text=True)
    if clean and result.returncode != 0:
        raise Failure(f"damaged disk: {result.stdout}")
    # What is used but not marked so could be used twice. e2fsck can repair the rest by
    # itself, which is done to a copy.
    unmarked = re.search(r"bitmap differences: .*\+", result.stdout)
    copy = disk + "-repaired"
    shutil.copy(disk, copy)
    repair = subprocess.run(["e2fsck", "-fp", copy], capture_output=True, text=True)
    os.remove(copy)
    if unmarked or repair.returncode > 1:
        raise Failure(f"damaged disk: {result.stdout}{repair.stdout}")


def read_file(disk, name):
    return subprocess.run(["debugfs", "-R", f"cat {name}", disk], check=True,
                          stdout=subprocess.PIPE, stderr=subprocess.DEVNULL).stdout


def test_writing(qemu, build_dir, original, text):
    disk = original + "-writable"
    shutil.copy(original, disk)
    prompt = b"Type help for a list of commands.\r\n/ $ "
    large = b"0123456789" * 40000
    changed = bytearray(text)
    changed[50000:50005] = b"HELLO"
    m = Machine(qemu, build_dir, 2, disk, writable=True)
    try:
        if b", writable\r\n" not in m.until(prompt):
            raise Failure("the disk is not writable")
        start = int(time.time())
        expect(m.run(b"lua -e 'f = io.open(\"docs/note\", \"a\") f:write(\"more\\n\")'"), b"")
        expect(m.run(b"cat docs/note"), b"a note\nmore\n")
        expect(m.run(b"lua -e 'f = io.open(\"docs/long\", \"r+\") f:seek(\"set\", 50000) "
                     b"f:write(\"HELLO\")'"), b"")
        expect(m.run(b"cat docs/long"), bytes(changed))
        expect(m.run(b"lua -e 'f = io.open(\"docs/no-end\", \"w\") "
                     b"f:write(string.rep(\"0123456789\", 40000))'"), b"")
        # Opening it for writing removes what was there.
        expect(m.run(b"lua -e 'io.open(\"docs/count.lua\", \"w\")'"), b"")
        expect(m.run(b"cat docs/count.lua"), b"")
        expect(m.run(b"mlibctest names"), b"names work\n")
        expect(m.run(b"lua -e 'f = io.open(\"made\", \"w\") f:write(\"new\\n\")'"), b"")
        expect(m.run(b"cat made"), b"new\n")
        expect(m.run(b"lua -e 'print(os.remove(\"docs/count.lua\"), os.remove(\"bin\"))'"),
               b"true\tnil\tbin: Directory not empty (ENOTEMPTY)\t39\n")
        for line, output in (
                (b"mkdir dir dir/sub made dir/x/y",
                 b"made: already exists\ndir/x/y: no such file or directory\n"),
                (b"cp docs/long dir", b""), (b"cp made dir/sub/copy", b""),
                (b"cp made made", b"made: cannot be copied to itself\n"),
                (b"cp dir other", b"dir: is a directory\n"),
                (b"cp missing other", b"missing: no such file or directory\n"),
                (b"cp docs/note made", b""), (b"cat made", b"a note\nmore\n"),
                (b"mv dir/sub/copy made", b""), (b"cat made", b"new\n"),
                (b"mv dir dir/sub", b"dir: cannot be moved there\n"),
                (b"mv missing dir", b"missing: no such file or directory\n"),
                (b"mv made missing/x", b"missing/x: no such file or directory\n"),
                (b"mv made", b"mv: give what there is, and where it should go\n"),
                (b"rmdir dir made",
                 b"dir: directory is not empty\nmade: not a directory\n"),
                (b"rm dir /", b"dir: is a directory\n/: has to stay where it is\n"),
                (b"mv dir/sub .", b""), (b"mv dir moved", b""),
                (b"rmdir sub", b""), (b"cp moved/long moved/short", b""),
                (b"rm moved/long", b""), (b"ls moved", b"short\n")):
            expect(m.run(line), output)
        time.sleep(2.5)  # It is marked as clean once nothing has changed for a second.
    finally:
        m.close()
    check_disk(disk, clean=True)
    for name, content in (("docs/note", b"a note\nmore\n"), ("docs/long", bytes(changed)),
                          ("docs/no-end", large), ("made", b"new\n"),
                          ("moved/short", bytes(changed))):
        expect(read_file(disk, name), content)
    listed = subprocess.run(["debugfs", "-R", "ls -p docs", disk], check=True,
                            capture_output=True, text=True).stdout
    if "/count.lua/" in listed or "/note/" not in listed:
        raise Failure(f"docs has {listed}")
    shown = subprocess.run(["debugfs", "-R", "stat docs/note", disk], check=True,
                           capture_output=True, text=True).stdout
    modified = int(re.search(r"mtime: 0x([0-9a-f]+)", shown)[1], 16)
    if not start - 2 <= modified <= time.time() + 2:
        raise Failure(f"changed at {modified}, not {start}")

    # Turn it off while it writes.
    m = Machine(qemu, build_dir, 2, disk, writable=True)
    try:
        m.until(prompt)
        expect(m.run(b"cat docs/note"), b"a note\nmore\n")
        m.send(b"lua -e 'print(\"go\") while true do os.remove(\"temporary\") "
               b"io.open(\"temporary.new\", \"w\"):write(\"x\") "
               b"os.rename(\"temporary.new\", \"temporary\") for _, mode in ipairs{\"w\", \"r+\"} do "
               b"f = io.open(\"docs/no-end\", mode) for i = 1, 200 do "
               b"f:write(string.rep(\"x\", 5000)) end f:close() end end'\r")
        m.until(b"\r\ngo\r\n")
        time.sleep(1.5)
    finally:
        m.close()
    check_disk(disk, clean=False)
    expect(read_file(disk, "docs/long"), bytes(changed))
    m = Machine(qemu, build_dir, 2, disk, writable=True)
    try:
        if b"read-only until it is checked" not in m.until(prompt):
            raise Failure("the disk is used without checking it")
        expect(m.run(b"cat docs/note"), b"a note\nmore\n")
    finally:
        m.close()


def test_two_disks(qemu, build_dir, original):
    disk = original + "-first"
    extra = original + "-second"
    shutil.copy(original, disk)
    with tempfile.TemporaryDirectory(dir=build_dir) as tree:
        os.mkdir(os.path.join(tree, "photos"))
        for name, content in (("photos/cat", "meow\n"), ("note", "other\n")):
            with open(os.path.join(tree, name), "w", encoding="utf-8") as file:
                file.write(content)
        shutil.copy(f"{build_dir}/userspace/testconsole.elf", os.path.join(tree, "program"))
        subprocess.run(["mke2fs", "-q", "-t", "ext2", "-d", tree, extra, "8M"], check=True)
    m = Machine(qemu, build_dir, 2, disk, writable=True, extra_disks=[extra])
    try:
        m.until(b"Type help for a list of commands.\r\n/ $ ")
        for line, output in (
                (b"ls /mnt", b"disk1/\n"),
                (b"cat mnt/disk1/note docs/note", b"other\na note\n"),
                (b"cat /mnt/disk1/../../docs/note", b"a note\n"),
                (b"cat /mnt/disk2/note", b"/mnt/disk2/note: no such file or directory\n"),
                (b"mnt/disk1/program names", b"/[/][/mnt/disk1]\n"),
                (b"cp docs/note mnt/disk1", b""), (b"cat mnt/disk1/note", b"a note\n"),
                (b"cp docs/long mnt/disk1/photos", b""),
                (b"mv mnt/disk1/photos/cat docs", b""), (b"cat docs/cat", b"meow\n"),
                (b"ls mnt/disk1/photos", b"long\n"),
                (b"mv docs mnt/disk1", b"docs: directories cannot be moved to another disk\n"),
                (b"mv mnt/disk1/photos mnt/disk1/pictures", b""),
                (b"mv missing mnt/disk1", b"missing: no such file or directory\n"),
                (b"mv mnt/disk1 other", b"mnt/disk1: has to stay where it is\n"),
                (b"rmdir mnt/disk1 mnt", b"mnt/disk1: has to stay where it is\n"
                                         b"mnt: has to stay where it is\n"),
                (b"mkdir mnt mnt/new", b"mnt: already exists\n"
                                       b"mnt/new: is protected\n")):
            expect(m.run(line), output)
        if b"\nmnt/\n" not in b"\n" + m.run(b"ls"):
            raise Failure("mnt is not listed")
        m.run(b"cd mnt/disk1", b"/mnt/disk1")
        expect(m.run(b"cat note ../../docs/cat", b"/mnt/disk1"), b"a note\nmeow\n")
        if has_mlibc(build_dir):
            expect(m.run(b"lua -e 'print(io.open(\"note\"):read()) "
                         b"print(io.open(\"/docs/cat\"):read()) "
                         b"io.open(\"made\", \"w\"):write(\"lua\") "
                         b"print(os.rename(\"made\", \"/made\")) "
                         b"print(os.rename(\"made\", \"/mnt/disk1/renamed\")) "
                         b"print(os.remove(\"/mnt\"))'", b"/mnt/disk1"),
                   b"a note\nmeow\nnil\tInvalid cross-device link (EXDEV)\t18\ntrue\n"
                   b"nil\t/mnt: Device or resource busy (EBUSY)\t16\n")
            expect(m.run(b"mlibctest mounts", b"/mnt/disk1"), b"mounts work\n")
        time.sleep(2.5)
    finally:
        m.close()
    check_disk(disk, clean=True)
    check_disk(extra, clean=True)
    expect(read_file(extra, "pictures/long"), read_file(original, "docs/long"))
    expect(read_file(disk, "docs/cat"), b"meow\n")


def make_small_disk(path, files, *options):
    with tempfile.TemporaryDirectory(dir=os.path.dirname(path)) as tree:
        for name, content in files.items():
            os.makedirs(os.path.dirname(os.path.join(tree, name)), exist_ok=True)
            with open(os.path.join(tree, name), "wb") as file:
                file.write(content)
        subprocess.run(["mke2fs", "-q", "-t", "ext2", *options, "-d", tree, path, "4M"],
                       check=True)
    return path


NAMESPACE_FILE = b"""# Where the disks are.
/home label:home
"/my photos" uuid:01234567-89ab-cdef-0123-456789abcdef  # with a space
/gone label:gone
/home/again label:home
/home uuid:01234567-89ab-cdef-0123-456789abcdef
/ label:home
oops
"""


def test_namespace_file(qemu, build_dir, directory):
    """The root is neither the first disk nor the last one."""
    with open(f"{build_dir}/userspace/testconsole.elf", "rb") as file:
        program = file.read()
    disks = [
        make_small_disk(f"{directory}/other.img", {"name": b"other\n"}),
        make_small_disk(f"{directory}/home.img", {"name": b"home\n"}, "-L", "home"),
        make_small_disk(f"{directory}/root.img",
                        {"name": b"root\n", "etc/namespace": NAMESPACE_FILE,
                         "bin/testconsole": program}, "-L", "moss_root"),
        # As long as a label can be, so it does not end on the disk.
        make_small_disk(f"{directory}/photos.img", {"name": b"photos\n"}, "-L", "sixteen letters!",
                        "-U", "01234567-89ab-cdef-0123-456789abcdef")]
    m = Machine(qemu, build_dir, 2, None, extra_disks=disks)
    try:
        log = m.until(b"Type help for a list of commands.\r\n/ $ ")
        for line in (b'disk 1 "" is at /mnt/disk1', b'disk 2 "home" is at /home',
                     b'disk 3 "moss_root" is at /\r\n', b'disk 4 "sixteen letters!" is at /my photos',
                     b"/etc/namespace line 4: there is no such disk",
                     b"/etc/namespace line 5: this disk has another path already",
                     b"/etc/namespace line 6: there is another disk at this path",
                     b"/etc/namespace line 7: there is another disk at this path",
                     b"/etc/namespace line 8: the path has to be absolute"):
            if b"initd: " + line not in log:
                raise Failure(f"no {line!r} in {log[-3000:]!r}")
        if log.count(b"/etc/namespace line") != 5:
            raise Failure(f"other problems in {log[-3000:]!r}")
        expect(m.run(b"cat name home/name '/my photos/name' mnt/disk1/name"),
               b"root\nhome\nphotos\nother\n")
        listed = sorted(m.run(b"ls").split(b"\n"))
        expect(listed, sorted([b"", b"name", b"etc/", b"bin/", b"home/", b"my photos/",
                               b"mnt/", b"lost+found/"]))
        expect(m.run(b"testconsole names"), b"/[/mnt/disk1][/home][/][/my photos]\n")
    finally:
        m.close()


def test_same_labels(qemu, build_dir, directory):
    """The root is the first with its label. For other paths, nothing says which is meant."""
    config = {"etc/namespace": b"/same label:same\n"}
    disks = [make_small_disk(f"{directory}/same{i}.img", {"name": b"%d\n" % i, **files},
                             "-L", label)
             for i, (label, files) in enumerate((
                 ("same", {}), ("moss_root", config), ("moss_root", {}), ("same", {})))]
    m = Machine(qemu, build_dir, 2, None, extra_disks=disks)
    try:
        log = m.until(b"Type help for a list of commands.\r\n/ $ ")
        if b"\x1b[2J" in log:
            raise Failure("the warning is hidden")
        for line in (b"several disks are like this, using the first\r\n",
                     b"/etc/namespace line 1: several disks are like this\r\n"):
            if line not in log:
                raise Failure(f"no {line!r} in {log[-2000:]!r}")
        expect(m.run(b"cat name /mnt/disk1/name /mnt/disk2/name /mnt/disk3/name"),
               b"1\n0\n2\n3\n")
    finally:
        m.close()


def test_root_argument(qemu, build_dir, directory):
    uuid = "89abcdef-0123-4567-89ab-cdef01234567"
    disks = [make_small_disk(f"{directory}/moss.img", {"name": b"moss\n"}, "-L", "moss_root"),
             make_small_disk(f"{directory}/wanted.img",
                             {"name": b"wanted\n", "etc/namespace": b"/first label:moss_root\n"},
                             "-L", "my disk", "-U", uuid)]
    names = b"cat name mnt/disk1/name mnt/disk2/name"
    missing = b"name: no such file or directory\nmoss\nwanted\n"
    clear = b"\x1b[2J"
    results = []

    def check(arguments, problem, command, output):
        m = Machine(qemu, build_dir, 1, None, extra_disks=disks, arguments=arguments)
        try:
            log = m.until(b"Type help for a list of commands.\r\n/ $ ")
            # Problems have to stay on the screen.
            if (clear in log) != (problem is None) or (problem or b"") not in log or \
                    (problem is None and b"root= in" in log):
                raise Failure(f"{arguments}: {log[-2000:]!r}")
            expect(m.run(command), output)
        except Failure as error:
            results.append(str(error))
        finally:
            m.close()

    # Two at a time, as others run too.
    cases = (
        (f"quiet root=uuid:{uuid}", None, b"cat name first/name", b"wanted\nmoss\n"),
        ('root=label:gone root=label:"my disk"', None, b"cat name first/name", b"wanted\nmoss\n"),
        (None, b"root= in the boot arguments: it is missing", names, missing),
        ("quiet", b"root= in the boot arguments: it is missing", names, missing),
        ("root=label:gone", b"root= in the boot arguments: there is no such disk", names, missing),
        ("root=disk1", b"has to be followed by label: or uuid:", b"ls", b"mnt/\n"))
    for i in range(0, len(cases), 2):
        threads = [threading.Thread(target=check, args=case) for case in cases[i:i + 2]]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
    if results:
        raise Failure("; ".join(results))


def make_partitioned_disk(path, table, partitions):
    """Put images at the offsets which sfdisk picks for a table with their sizes."""
    script = f"label: {table}\n" + "".join(
        f"size={os.path.getsize(image) // 512}, type=L\n" for image in partitions)
    size = 4 * 1024 * 1024 + sum(os.path.getsize(image) + 1024 * 1024 for image in partitions)
    with open(path, "wb") as file:
        # Not zero, so that changes outside the partitions show.
        file.write(b"\xa5" * size)
        file.seek(0)
        file.write(bytes(1024 * 1024))
        file.seek(-1024 * 1024, os.SEEK_END)
        file.write(bytes(1024 * 1024))
    subprocess.run(["sfdisk", "-q", path], input=script.encode(), check=True)
    shown = subprocess.run(["sfdisk", "--json", path], check=True, capture_output=True).stdout
    entries = json.loads(shown)["partitiontable"]["partitions"]
    offsets = [entry["start"] * 512 for entry in entries]
    with open(path, "r+b") as file:
        for image, offset in zip(partitions, offsets, strict=True):
            with open(image, "rb") as source:
                file.seek(offset)
                file.write(source.read())
    return offsets


def test_partitions(qemu, build_dir, directory, original, text):
    root = original + "-partition"
    home = make_small_disk(f"{directory}/p-home.img", {"name": b"home\n"}, "-L", "home")
    old = make_small_disk(f"{directory}/p-old.img", {"name": b"old\n"}, "-L", "old")
    shutil.copy(original, root)
    # The root is not the first partition, so neither position nor size match the disk.
    # Neither has a filesystem, and the second one is too small for any.
    empty = f"{directory}/p-empty.img"
    tiny = f"{directory}/p-tiny.img"
    for path, size in (empty, 1024 * 1024), (tiny, 1024):
        with open(path, "wb") as file:
            file.write(bytes(size))
    images = {"gpt": [home, root], "dos": [empty, old, tiny]}
    offsets = {}
    before = {}
    for table, partitions in images.items():
        path = f"{directory}/{table}.img"
        offsets[table] = make_partitioned_disk(path, table, partitions)
        with open(path, "rb") as file:
            before[table] = file.read()
    # A table which is damaged in both places must not be used.
    with open(f"{directory}/damaged.img", "wb") as file:
        damaged = bytearray(before["gpt"])
        damaged[512 + 30] ^= 1
        damaged[-512 + 30] ^= 1
        file.write(damaged)
    m = Machine(qemu, build_dir, 2, None, writable=True, extra_disks=[
        f"{directory}/{name}.img" for name in ("gpt", "dos", "damaged")])
    try:
        log = m.until(b"Type help for a list of commands.\r\n/ $ ")
        for line in (b"partd: partition 1, 4 MiB", b"partd: partition 2, 32 MiB",
                     b"partd: partition table is damaged",
                     b"initd: partition 1 has no known filesystem",
                     b"initd: partition 3 has no known filesystem"):
            if line not in log:
                raise Failure(f"no {line!r} in {log[-3000:]!r}")
        expect(m.run(b"cat mnt/disk1/name mnt/disk2/name docs/note"), b"home\nold\na note\n")
        expect(m.run(b"cat docs/long"), text)
        for directory_name in (b"mnt/disk1", b"mnt/disk2"):
            expect(m.run(b"cp docs/long " + directory_name), b"")
            expect(m.run(b"cat " + directory_name + b"/long"), text)
        expect(m.run(b"mv mnt/disk1/name docs"), b"")
        time.sleep(2.5)
    finally:
        m.close()
    for table, partitions in images.items():
        with open(f"{directory}/{table}.img", "rb") as file:
            after = file.read()
        at = 0
        for image, offset in zip(partitions, offsets[table]):
            size = os.path.getsize(image)
            if after[at:offset] != before[table][at:offset]:
                raise Failure(f"{table}: changed outside of the partitions")
            with open(image, "wb") as file:
                file.write(after[offset:offset + size])
            at = offset + size
        if after[at:] != before[table][at:]:
            raise Failure(f"{table}: changed after the partitions")
    for image in (home, root, old):
        check_disk(image, clean=True)
    expect(read_file(home, "long"), text)
    expect(read_file(old, "long"), text)
    expect(read_file(root, "docs/name"), b"home\n")


def test_fat(qemu, build_dir, directory, original, text):
    root = original + "-fat"
    image = f"{directory}/fat.img"
    tree = f"{directory}/fat"
    shutil.copy(original, root)
    config = f"{directory}/fat-namespace"
    with open(config, "w", encoding="utf-8") as file:
        file.write('/stick label:"MY STICK"\n')
    for command in "mkdir etc", f"write {config} etc/namespace":
        subprocess.run(["debugfs", "-w", "-R", command, root], check=True, capture_output=True)
    os.makedirs(f"{tree}/many/deep")
    files = {"long": text, "empty": b"", "empty too": b"", "many/deep/x": b"found\n"}
    files |= {f"many/file number {i}.txt": b"%d\n" % i for i in range(100)}
    for name, content in files.items():
        with open(f"{tree}/{name}", "wb") as file:
            file.write(content)
    shutil.copy(f"{build_dir}/userspace/hello.elf", f"{tree}/hello")
    with open(image, "wb") as file:
        file.truncate(64 * 1024 * 1024)
    subprocess.run(["mkfs.fat", "-F", "32", "-n", "MY STICK", image], check=True, stdout=subprocess.DEVNULL)
    subprocess.run(["mcopy", "-s", "-i", image]
                   + [f"{tree}/{name}" for name in sorted(os.listdir(tree))] + ["::"], check=True)
    # It says that it is FAT32, but has clusters of no size.
    damaged = f"{directory}/fat-damaged.img"
    shutil.copy(image, damaged)
    with open(damaged, "r+b") as file:
        file.seek(13)
        file.write(b"\0")
    with open(image, "rb") as file:
        before = file.read()
    m = Machine(qemu, build_dir, 2, root, writable=True, extra_disks=[image, damaged])
    try:
        log = m.until(b"Type help for a list of commands.\r\n/ $ ")
        if b"fatd: disk has no FAT32 filesystem which can be used" not in log:
            raise Failure(f"damage was not noticed in {log[-3000:]!r}")
        if b'"MY STICK" is at /stick' not in log:
            raise Failure(f"the label was not used in {log[-3000:]!r}")
        expect(sorted(m.run(b"ls stick").split(b"\n")),
               [b"", b"empty", b"empty too", b"hello", b"long", b"many/"])
        expect(sorted(m.run(b"ls stick/many").split(b"\n")),
               sorted([b"", b"deep/"] + [b"file number %d.txt" % i for i in range(100)]))
        expect(m.run(b"cat stick/many/deep/x 'stick/many/FILE number 99.txt'"),
               b"found\n99\n")
        expect(m.run(b"cp stick/long docs/copy"), b"")
        expect(m.run(b"cat docs/copy"), text)
        expect(m.run(b"/stick/hello"), b"Hello!\n")
        expect(m.run(b"cat stick/none"), b"stick/none: no such file or directory\n")
        for command in (b"rm stick/long", b"cp docs/note stick/new",
                        b"cp stick/empty 'stick/empty too'"):
            if b"the disk cannot be written to" not in m.run(command):
                raise Failure(f"{command!r} was not refused")
    finally:
        m.close()
    with open(image, "rb") as file:
        if file.read() != before:
            raise Failure("the FAT disk was changed")


def test_without_disk(qemu, build_dir):
    m = Machine(qemu, build_dir, 2, None, arguments=None)
    try:
        m.until(b"\x1b[2J\x1b[H")  # Hides the messages before it.
        m.until(b"/ $ ")
        expect(m.run(b"ls"), b".: there is no filesystem\n")
        expect(m.run(b"hello"), b"hello: unknown command, try help\n")
        if b"Ctrl-C" not in m.run(b"help"):
            raise Failure("help is missing")
    finally:
        m.close()


def main():
    qemu, build_dir = sys.argv[1:]
    if not has_mlibc(build_dir):
        print("mlibc was not built, so it is not tested")
    failures = []
    with tempfile.TemporaryDirectory(dir=build_dir) as directory:
        disk, text = make_disk(directory, build_dir)

        def check(name, test, *args):
            try:
                test(qemu, build_dir, *args)
            except (Failure, OSError) as error:
                failures.append(f"{name}: {error}")

        writing = [("writing", test_writing, disk, text)] if has_mlibc(build_dir) else []
        threads = [threading.Thread(target=check, args=args) for args in (
            ("without a disk", test_without_disk), ("two disks", test_two_disks, disk),
            ("namespace file", test_namespace_file, directory), ("same labels", test_same_labels, directory),
            ("root argument", test_root_argument, directory),
            ("partitions", test_partitions, directory, disk, text),
            ("fat", test_fat, directory, disk, text), *writing,
            *((f"{n} CPUs", test_with_disk, n, disk, text) for n in (1, 2, 4)))]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
    if failures:
        sys.exit("\n".join(failures))


main()
