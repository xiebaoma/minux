"""Drive the RISC-V QEMU serial console with a bounded session deadline."""

import os
import re
import select
import subprocess
import sys
import time


PROMPT = rb"minux\$ "


class Console:
    def __init__(self, qemu, verbose):
        self.qemu = qemu
        self.verbose = verbose
        self.deadline = time.monotonic() + 15
        self.output = bytearray()

    def read_chunk(self, waiting_for="QEMU shutdown"):
        left = self.deadline - time.monotonic()
        if left <= 0 or not select.select([self.qemu.stdout], [], [], left)[0]:
            raise RuntimeError(f"timed out waiting for {waiting_for}")
        chunk = os.read(self.qemu.stdout.fileno(), 4096)
        self.output.extend(chunk)
        if self.verbose and chunk:
            sys.stdout.buffer.write(chunk)
            sys.stdout.buffer.flush()
        return chunk

    def wait_for(self, pattern, start=0):
        regex = re.compile(pattern)
        while not (match := regex.search(self.output, start)):
            if not self.read_chunk(repr(pattern)):
                raise RuntimeError(f"QEMU exited before {pattern!r}")
        return match

    def send(self, data):
        self.qemu.stdin.write(data)
        self.qemu.stdin.flush()

    def command(self, command, start):
        self.send(command + b"\n")
        prompt = self.wait_for(PROMPT, start)
        return bytes(self.output[start:prompt.start()]), prompt.end()


def run_qemu(command, verbose, test, *, pass_fds=(), shutdown=b"\x04"):
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, pass_fds=pass_fds) as qemu:
        console = Console(qemu, verbose)
        try:
            test(console)
            console.send(shutdown)
            while console.read_chunk():
                pass
            if qemu.wait(timeout=max(0.1, console.deadline - time.monotonic())):
                raise RuntimeError("QEMU returned a nonzero status")
        except (OSError, RuntimeError, subprocess.SubprocessError):
            if not verbose:
                sys.stderr.buffer.write(console.output[-6000:])
            raise
        finally:
            if qemu.poll() is None:
                qemu.terminate()
                try:
                    qemu.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    qemu.kill()
                    qemu.wait()
