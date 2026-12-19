"""Cold-boot the x86-64 selftest images and exercise the COM1 shell."""

import argparse
from contextlib import contextmanager
import os
from pathlib import Path
import re
import select
import shutil
import subprocess
import tempfile
import time


PROMPT = b"minux$ "


class SerialConsole:
    def __init__(self, proc):
        self.proc = proc
        self.output = bytearray()

    def read(self, timeout):
        if not select.select([self.proc.stdout], [], [], timeout)[0]:
            return
        chunk = os.read(self.proc.stdout.fileno(), 8192)
        if not chunk:
            raise RuntimeError(f"QEMU exited unexpectedly ({self.proc.poll()})")
        self.output.extend(chunk)
        if re.search(rb"(?:Kernel panic - not syncing:|\[  FAILED  \])[^\n]*\n", self.output):
            raise RuntimeError("kernel selftest or boot failed")

    def wait_for(self, marker, start=0, timeout=30, count=1):
        deadline = time.monotonic() + timeout
        while self.output[start:].count(marker) < count:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise RuntimeError(f"timed out waiting for {marker!r}")
            self.read(remaining)
        end = self.output.find(marker, start) + len(marker)
        for _ in range(count - 1):
            end = self.output.find(marker, end) + len(marker)
        return end

    def send(self, keys):
        self.proc.stdin.write(keys)
        self.proc.stdin.flush()

    def require_blocked(self, start):
        deadline = time.monotonic() + 0.25
        while time.monotonic() < deadline:
            self.read(max(0, deadline - time.monotonic()))
            if PROMPT in self.output[start:]:
                raise RuntimeError("shell returned to its prompt before the foreground read")

    def command(self, command, expected=None):
        start = len(self.output)
        self.send(command + b"\r")
        end = self.wait_for(PROMPT, start, timeout=15)
        reply = bytes(self.output[start:end])
        if expected is not None and b"\r\n" + expected + b"\r\n" not in reply:
            raise RuntimeError(f"{command!r}: missing output line {expected!r}")
        return reply


@contextmanager
def boot(args, target, log_dir):
    image = args.build_dir / target / "boot-fat32.img"
    log = log_dir / f"{target or 'shell'}.log"
    with tempfile.TemporaryDirectory(prefix="minux-x86-") as directory:
        variables = Path(directory) / "ovmf-vars.fd"
        shutil.copyfile(args.ovmf_vars, variables)
        command = [arg.replace("{vars}", str(variables)).replace("{image}", str(image))
                   for arg in args.qemu]
        # Instruction-counted time makes sub-millisecond timer checks reproducible.
        if target in ("timer-test", "sched-test"):
            command.extend(["-icount", "shift=3,sleep=off"])
        proc = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT)
        terminal = SerialConsole(proc)
        try:
            yield terminal
        except Exception:
            print(terminal.output[-5000:].decode(errors="replace"), flush=True)
            raise
        finally:
            if proc.poll() is None:
                proc.terminate()
            try:
                rest, _ = proc.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                rest, _ = proc.communicate()
            terminal.output.extend(rest)
            log.write_bytes(terminal.output)


def test_shell(terminal):
    route = terminal.wait_for(b"Minux: COM1 IRQ 4 -> GSI 4, I/O APIC pin 4, vector 0x24")
    terminal.wait_for(PROMPT, route)
    terminal.command(b"ls /", b"bin  dev  init  proc  tmp")
    terminal.command(b"echo ok | wc -l", b"1")

    terminal.command(b"echo first > /tmp/note")
    terminal.command(b"echo second >> /tmp/note")
    terminal.command(b"cat /tmp/note | wc -l", b"2")
    terminal.command(b"mkdir /tmp/work")
    terminal.command(b"cp /tmp/note /tmp/work/copy")
    terminal.command(b"cd /tmp/work")
    terminal.command(b"pwd", b"/tmp/work")
    listing = terminal.command(b"ls -l")
    if not re.search(rb"\r\n-rw[-rwx]+\s+1\s+[^\r\n]*copy\r\n", listing):
        raise RuntimeError("ls -l did not return a regular file and its link count")
    terminal.command(b"cat copy", b"first")
    terminal.command(b"grep second copy | head -n 1", b"second")
    terminal.command(b"mv copy moved")
    terminal.command(b"cat moved", b"second")
    terminal.command(b"rm moved")
    terminal.command(b"cd /")
    terminal.command(b"rm -r /tmp/work")
    terminal.command(b"ls /tmp", b"note")

    payload = b"x" * 160
    terminal.command(b"echo " + payload + b" > /tmp/data0")
    for i in range(1, 6):
        previous = f"/tmp/data{i-1}".encode()
        terminal.command(b"cat " + previous + b" " + previous + f" > /tmp/data{i}".encode())
    terminal.command(b"cat /tmp/data5 | cat | wc -l", b"32")
    expected = subprocess.run(["cksum"], input=(payload + b"\n") * 32,
                              capture_output=True, check=True).stdout.strip()
    terminal.command(b"cat /tmp/data5 | cksum", expected)

    start = len(terminal.output)
    terminal.send(b"echo editX")
    terminal.wait_for(b"echo editX", start)
    terminal.require_blocked(start)
    terminal.send(b"\x7f\r")
    end = terminal.wait_for(PROMPT, start)
    if b"\b \b\r\nedit\r\n" not in terminal.output[start:end]:
        raise RuntimeError("COM1 canonical editing or backspace failed")

    start = len(terminal.output)
    terminal.send(b"cat | cat\r")
    terminal.wait_for(b"cat | cat\r\n", start)
    terminal.require_blocked(start)
    terminal.send(b"tty-ready\r")
    terminal.wait_for(b"tty-ready\r\n", start, count=2)
    terminal.require_blocked(start)
    start = len(terminal.output)
    terminal.send(b"\x03")
    end = terminal.wait_for(PROMPT, start)
    stopped = re.findall(rb"user task (\d+): signal 2\r\n", terminal.output[start:end])
    if b"^C\r\n" not in terminal.output[start:end] or len(set(stopped)) != 2:
        raise RuntimeError("Ctrl-C did not terminate both foreground pipeline members")
    terminal.command(b"echo recovered", b"recovered")
    ps = terminal.command(b"ps")
    if b" sh\r\n" not in ps or b" cat\r\n" in ps:
        raise RuntimeError("shell or foreground process reaping is incorrect")
    if not re.search(rb"\r\nMem:\s+\d+\s+\d+\s+\d+\r\n", terminal.command(b"free")):
        raise RuntimeError("free did not report memory counters")
    if not re.search(rb"\r\nup \d+\.\d{2} seconds\r\n", terminal.command(b"uptime")):
        raise RuntimeError("uptime did not report the monotonic clock")
    terminal.command(b"ping -c 1 127.0.0.1", b"1 packets transmitted, 1 received")
    print("[       OK ] COM1 shell, TTY editing, pipes, files and Ctrl-C", flush=True)


def test_fault(terminal):
    expected = terminal.wait_for(b"Minux: page fault selftest expected RIP=")
    actual = terminal.wait_for(b"Minux: x86 exception vector=0x000000000000000e error=0x0000000000000002 RIP=", expected)
    end = terminal.wait_for(b"\r\n", actual)
    expected_frame = re.search(rb"expected RIP=(0x[0-9a-f]+) CR2=(0x[0-9a-f]+)\r\n",
                               terminal.output[:actual])
    actual_frame = re.search(rb"RIP=(0x[0-9a-f]+) CR2=(0x[0-9a-f]+)\r\n",
                             terminal.output[actual - len(b"RIP="):end])
    if not expected_frame or not actual_frame or expected_frame.groups() != actual_frame.groups():
        raise RuntimeError("page fault diagnosis did not match the expected RIP and CR2")
    rip, cr2 = (int(value, 16) for value in actual_frame.groups())
    if not 0xffff800000000000 <= rip < 0xffffc00000000000 or not 0 < cr2 < 0x0000800000000000:
        raise RuntimeError("expected a high-half kernel fault at its former low address")
    print("[       OK ] x86 high-half page fault diagnosis", flush=True)


def run(args):
    log_dir = args.build_dir / "test-logs" / args.memory
    log_dir.mkdir(parents=True, exist_ok=True)
    timer = f" tick={args.hz} Hz\r\n".encode()
    print(f"[ x86-64 QEMU {args.memory} ]", flush=True)
    with boot(args, "", log_dir) as terminal:
        terminal.wait_for(timer)
        test_shell(terminal)
    with boot(args, "fault-test", log_dir) as terminal:
        test_fault(terminal)
    for target, marker in (
        ("memory-test", b"Minux: x86 memory selftest passed"),
        ("timer-test", b"Minux: x86 timer selftest passed"),
        ("sched-test", b"Minux: x86 scheduler selftest passed"),
        ("user-test", b"Minux: x86 user-mode selftest passed"),
    ):
        with boot(args, target, log_dir) as terminal:
            if target != "memory-test":
                terminal.wait_for(timer)
            start = terminal.wait_for(marker, timeout=90)
            terminal.wait_for(b"\r\n", start)
            for line in terminal.output.splitlines():
                if line.startswith(b"[       OK ]") or marker in line:
                    print(line.decode(errors="replace"), flush=True)
    print(f"[       OK ] x86-64 QEMU {args.memory} (serial logs: {log_dir})", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--memory", required=True)
    parser.add_argument("--hz", type=int, default=100, help="expected kernel CONFIG_HZ")
    parser.add_argument("--ovmf-vars", type=Path, required=True)
    parser.add_argument("qemu", nargs=argparse.REMAINDER)
    options = parser.parse_args()
    try:
        run(options)
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"[  FAILED  ] x86-64 QEMU: {error}\n")
