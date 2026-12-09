"""Check the kernel probe and shell ping using QEMU user networking."""

import argparse
import os
import re
import select
import subprocess
import sys
import time


PROMPT = rb"minux\$ "


def test_session(qemu, verbose):
    deadline = time.monotonic() + 12
    output = bytearray()

    def read_chunk():
        left = deadline - time.monotonic()
        if left <= 0 or not select.select([qemu.stdout], [], [], left)[0]:
            raise RuntimeError("timed out reading QEMU serial output")
        chunk = os.read(qemu.stdout.fileno(), 4096)
        output.extend(chunk)
        if verbose and chunk:
            sys.stdout.buffer.write(chunk)
            sys.stdout.buffer.flush()
        return chunk

    def wait_for(pattern, start=0):
        regex = re.compile(pattern)
        while not (match := regex.search(output, start)):
            if not read_chunk():
                raise RuntimeError(f"QEMU exited before {pattern!r}")
        return match

    def send(data):
        qemu.stdin.write(data)
        qemu.stdin.flush()

    def start_ping(arguments, start):
        send(b"ping " + arguments + b"\n")
        return wait_for(rb"user task (\d+): exec /bin/ping\r\n", start)

    def wait_exit(proc, status, start):
        return wait_for(rb"user task " + proc[1] + rb": exit " + status + rb"\r\n", start).end()

    try:
        kernel = wait_for(rb"\[       OK \] ICMP gateway \(\d+/\d+\)\r\n")
        summary = wait_for(rb"==== (\d+)/(\d+) passed, all OK ====", kernel.end())
        if summary[1] != summary[2]:
            raise RuntimeError("kernel selftest count mismatch")
        prompt = wait_for(PROMPT, summary.end()).end()

        loop = start_ping(b"-c 1 127.0.0.1", prompt)
        got = wait_for(rb"bytes from 127\.0\.0\.1: icmp_seq=1 time=\d+\.\d{3} ms\r\n", loop.end())
        totals = wait_for(rb"1 packets transmitted, 1 received\r\n", got.end())
        prompt = wait_for(PROMPT, wait_exit(loop, b"0", totals.end())).end()

        gateway = start_ping(b"-c2 -W1 10.0.2.2", prompt)
        first = wait_for(rb"bytes from 10\.0\.2\.2: icmp_seq=1 time=\d+\.\d{3} ms\r\n", gateway.end())
        second = wait_for(rb"bytes from 10\.0\.2\.2: icmp_seq=2 time=\d+\.\d{3} ms\r\n", first.end())
        totals = wait_for(rb"2 packets transmitted, 2 received\r\n", second.end())
        prompt = wait_for(PROMPT, wait_exit(gateway, b"0", totals.end())).end()

        started = time.monotonic()
        silent = start_ping(b"-c 1 -W 1 10.0.2.99", prompt)
        expired = wait_for(rb"Request timeout for icmp_seq=1\r\n", silent.end())
        if time.monotonic() - started < 0.85:
            raise RuntimeError("ping timed out before its one-second wait")
        totals = wait_for(rb"1 packets transmitted, 0 received\r\n", expired.end())
        prompt = wait_for(PROMPT, wait_exit(silent, b"1", totals.end())).end()

        invalid = start_ping(b"127.0.0.256", prompt)
        usage = wait_for(rb"usage: ping", invalid.end())
        prompt = wait_for(PROMPT, wait_exit(invalid, b"2", usage.end())).end()

        continuous = start_ping(b"10.0.2.2", prompt)
        got = wait_for(rb"bytes from 10\.0\.2\.2: icmp_seq=1 time=\d+\.\d{3} ms\r\n", continuous.end())
        send(b"\x03")
        killed = wait_for(rb"user task " + continuous[1] + rb": signal 2\r\n", got.end())
        prompt = wait_for(PROMPT, killed.end()).end()
        send(b"echo after-ping\n")
        echoed = wait_for(rb"\r\nafter-ping\r\n", prompt)
        wait_for(PROMPT, echoed.end())

        send(b"\x04")
        while read_chunk():
            pass
        if qemu.wait(timeout=max(0.1, deadline - time.monotonic())):
            raise RuntimeError("QEMU returned a nonzero status")
    except (OSError, RuntimeError, subprocess.TimeoutExpired):
        if not verbose:
            sys.stderr.buffer.write(output[-6000:])
        raise


def main(args):
    qemu = subprocess.Popen(args.qemu, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT)
    try:
        test_session(qemu, args.verbose)
    finally:
        if qemu.poll() is None:
            qemu.terminate()
            try:
                qemu.wait(timeout=2)
            except subprocess.TimeoutExpired:
                qemu.kill()
                qemu.wait()
    print("[       OK ] ICMP Echo Reply from the QEMU gateway (10.0.2.2)")
    print("[       OK ] shell ping (loopback, gateway, count, RTT, timeout and Ctrl-C)")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--verbose", action="store_true")
    parser.add_argument("qemu", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if not args.qemu:
        parser.error("missing QEMU command")
    try:
        main(args)
    except (OSError, RuntimeError, subprocess.TimeoutExpired) as exc:
        raise SystemExit(f"[  FAILED  ] QEMU gateway and ping: {exc}") from exc
