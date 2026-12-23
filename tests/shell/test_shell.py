"""Boot with an ext2 disk, type at the shell, and check what it shows."""

import os
import random
import shutil
import subprocess
import sys
import tempfile
import threading

TIMEOUT = 25
CTRL_C = b"\x03"


class Failure(Exception):
    pass


class Machine:
    def __init__(self, qemu, build_dir, cpu_count, disk):
        args = [qemu, "-machine", "virt,iommu-sys=on",
                "-cpu", "rv64,ssdbltrp=true,smdbltrp=true,zicfilp=true",
                "-m", "1G", "-smp", str(cpu_count),
                "-kernel", f"{build_dir}/kernel.elf",
                "-initrd", f"{build_dir}/initramfs.cpio", "-nographic"]
        if disk is not None:
            args += ["-drive", f"if=none,id=d,format=raw,readonly=on,file={disk}",
                     "-device", "virtio-blk-pci,drive=d,iommu_platform=on,"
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


def make_disk(directory, build_dir):
    tree = os.path.join(directory, "tree")
    os.makedirs(os.path.join(tree, "bin"))
    os.makedirs(os.path.join(tree, "docs", "with space"))
    for name in ("hello", "testconsole"):
        shutil.copy(f"{build_dir}/userspace/{name}.elf",
                    os.path.join(tree, "bin", name))
    text = "".join(f"{i} {random.Random(i).random()}\n" for i in range(4000))
    files = {"docs/long": text, "docs/note": "a note\n", "docs/no-end": "end",
             "docs/with space/x": "found\n", "docs/\x1b[2Jname": "",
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
    subprocess.run(["mke2fs", "-q", "-t", "ext2", "-d", tree, image, "32M"],
                   check=True)
    return image, text.encode()


def test_files(m, text):
    listed = sorted(m.run(b"ls").split(b"\n"))
    expect(listed, sorted([b"", b"lost+found/", b"bin/", b"docs/", b"huge"]))
    listed = sorted(m.run(b"ls docs").split(b"\n"))
    expect(listed, sorted([b"", b"long", b"note", b"no-end", b"with space/",
                           b"?[2Jname", b"link (link)"]))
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
    expect(m.run(b"cd docs", b"/docs"), b"")
    expect(m.run(b"pwd", b"/docs"), b"/docs\n")
    expect(m.run(b"cat note", b"/docs"), b"a note\n")
    expect(m.run(b"cat ../docs/note", b"/docs"), b"a note\n")
    expect(m.run(b"cd note", b"/docs"), b"note: not a directory\n")
    expect(m.run(b"cd missing", b"/docs"),
           b"missing: no such file or directory\n")
    # A program gets the current directory, and nothing above it.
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


def test_programs(m):
    expect(m.run(b"hello"), b"Hello!\n")
    expect(m.run(b"/bin/hello big world"), b"Hello, big world!\n")
    expect(m.run(b"testconsole arguments 'a b' \"\" c"),
           b"[testconsole][arguments][a b][][c]\n")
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


def test_with_disk(qemu, build_dir, cpu_count, disk, text):
    m = Machine(qemu, build_dir, cpu_count, disk)
    try:
        m.until(b"Type help for a list of commands.\r\n/ $ ")
        test_files(m, text)
        test_typing(m)
        test_programs(m)
        test_stopping(m)
    finally:
        m.close()


def test_without_disk(qemu, build_dir):
    m = Machine(qemu, build_dir, 2, None)
    try:
        m.until(b"/ $ ")
        expect(m.run(b"ls"), b".: there is no filesystem\n")
        expect(m.run(b"hello"), b"hello: unknown command, try help\n")
        if b"Ctrl-C" not in m.run(b"help"):
            raise Failure("help is missing")
    finally:
        m.close()


def main():
    qemu, build_dir = sys.argv[1:]
    failures = []
    with tempfile.TemporaryDirectory(dir=build_dir) as directory:
        disk, text = make_disk(directory, build_dir)

        def check(name, test, *args):
            try:
                test(qemu, build_dir, *args)
            except (Failure, OSError) as error:
                failures.append(f"{name}: {error}")

        threads = [threading.Thread(target=check, args=args) for args in (
            ("without a disk", test_without_disk),
            *((f"{n} CPUs", test_with_disk, n, disk, text) for n in (1, 2, 4)))]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
    if failures:
        sys.exit("\n".join(failures))


main()
