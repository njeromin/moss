"""Boot, and check that systemtest sends back everything typed at the serial port, in
order and without losses. The kernel prints to the same port, but not meanwhile."""

import random
import subprocess
import sys
import threading

READY = b"systemtest: serial port is ready"
SIZE = 48 * 1024
TIMEOUT = 40


def run(qemu, build_dir, cpu_count):
    process = subprocess.Popen(
        [qemu, "-machine", "virt,iommu-sys=on",
         "-cpu", "rv64,ssdbltrp=true,smdbltrp=true,zicfilp=true",
         "-m", "1G", "-smp", str(cpu_count),
         "-kernel", f"{build_dir}/kernel.elf",
         "-initrd", f"{build_dir}/initramfs-test.cpio", "-nographic"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    timer = threading.Timer(TIMEOUT, process.kill)
    timer.start()
    try:
        log = b""
        for line in process.stdout:
            log += line
            if READY in line:
                break
        else:
            return "it is not ready:\n" + log.decode(errors="replace")[-2000:]

        # QEMU keeps Ctrl-a for itself, and the enter key gets a line feed added.
        source = random.Random(cpu_count)
        allowed = [byte for byte in range(256) if byte not in (0x01, 0x0D)]
        data = bytes(source.choices(allowed, k=SIZE)) + b"end\r"

        def send():
            position = 0
            while position < len(data):
                # Single keys as well as more than any buffer holds.
                size = source.choice([1, 3, 16, 17, 300, 9000])
                process.stdin.write(data[position:position + size])
                process.stdin.flush()
                position += size

        sender = threading.Thread(target=send, daemon=True)
        sender.start()
        expected = data + b"\n"
        received = process.stdout.read(len(expected))
        if received != expected:
            at = next((i for i, (a, b) in enumerate(zip(received, expected))
                       if a != b), len(received))
            return (f"wrong after {at} of {len(expected)} bytes: "
                    f"{received[at:at + 80]!r}")
        return None
    finally:
        timer.cancel()
        process.kill()
        process.wait()


def main():
    qemu, build_dir = sys.argv[1:]
    problems = {}

    def check(cpu_count):
        problems[cpu_count] = run(qemu, build_dir, cpu_count)

    threads = [threading.Thread(target=check, args=(n,)) for n in (1, 2, 4)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    for cpu_count, problem in sorted(problems.items()):
        if problem is not None:
            sys.exit(f"With {cpu_count} CPUs, {problem}")
    if len(problems) != len(threads):
        sys.exit("A test did not finish")


main()
