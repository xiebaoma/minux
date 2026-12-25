"""Boot the same ext2 test image across kernel and shell persistence phases, then run e2fsck."""

import argparse
import os
from pathlib import Path
import re
import select
import shutil
import subprocess
import tempfile
import time

from mkext2 import tool


IMAGE = "{image}"
TIMEOUT = 20
PROMPT = b"minux$ "


def host_cksum(data):
    result = subprocess.run(["cksum"], input=data, capture_output=True, timeout=TIMEOUT)
    if result.returncode:
        raise RuntimeError(f"host cksum exited with status {result.returncode}: {result.stderr!r}")
    parts = result.stdout.split()
    if len(parts) < 2:
        raise RuntimeError(f"unexpected host cksum output: {result.stdout!r}")
    return parts[0] + b" " + parts[1]


def boot(qemu, image, phase, verbose):
    # QEMU interprets the suffix as a drive option. The image path stays the same.
    drive = str(image).replace(",", ",,") + (",readonly=on" if phase == "verify" else "")
    command = [arg.replace(IMAGE, drive) for arg in qemu] + ["-append", f"minux.test=ext2-{phase}"]
    result = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, errors="replace", timeout=TIMEOUT)
    output = result.stdout
    marker = re.search(rf"^\[       OK \] ext2 persistence {phase} \(([1-9][0-9]*)/\1\)$",
                       output, re.MULTILINE)
    if result.returncode or not marker or "[  FAILED  ]" in output or "Kernel panic" in output:
        raise RuntimeError(f"{phase} boot failed with QEMU status {result.returncode}\n{output}")
    if verbose:
        print(output, end="")
    print(f"{marker[0]} and QEMU exited normally", flush=True)


def run_shell_session(qemu, image, readonly, commands, verbose, *, shutdown=None):
    drive = str(image).replace(",", ",,") + (",readonly=on" if readonly else "")
    command = [arg.replace(IMAGE, drive) for arg in qemu] + ["-append", "minux.test=ext2-shell"]
    proc = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT)
    buf = bytearray()
    deadline = time.monotonic() + TIMEOUT

    def read_until(needle, start_offset=0):
        while True:
            idx = buf.find(needle, start_offset)
            if idx != -1:
                return idx
            rem = deadline - time.monotonic()
            if rem <= 0:
                tail = buf[-1024:].decode("utf-8", errors="replace")
                raise RuntimeError(f"timed out waiting for {needle!r}\n{tail}")
            ready, _, _ = select.select([proc.stdout], [], [], rem)
            if not ready:
                continue
            chunk = os.read(proc.stdout.fileno(), 4096)
            if not chunk:
                tail = buf[-1024:].decode("utf-8", errors="replace")
                raise RuntimeError(f"QEMU exited before {needle!r}\n{tail}")
            buf.extend(chunk)

    outputs = []
    try:
        prompt_at = read_until(PROMPT, 0)
        for cmd in commands:
            start = prompt_at + len(PROMPT)
            proc.stdin.write(cmd + b"\n")
            proc.stdin.flush()
            prompt_at = read_until(PROMPT, start)
            outputs.append(bytes(buf[start:prompt_at]))
        if shutdown:
            # The shell and its child still reference the removed script and cwd.
            proc.stdin.write(b"sh < /disk/pending\n")
            proc.stdin.flush()
            marker = b"Minux: reboot" if shutdown == b"reboot" else b"Minux: power off"
            end = read_until(marker + b"\r\n", prompt_at)
            if b": exit 0\r\n" not in buf[prompt_at:end]:
                raise RuntimeError("the shutdown script failed to remove its file and cwd")
            if shutdown == b"reboot":
                read_until(PROMPT, end)
        if shutdown != b"poweroff":
            proc.stdin.write(b"\x04")
        proc.stdin.close()
        while True:
            rem = deadline - time.monotonic()
            if rem <= 0:
                raise RuntimeError("timed out waiting for QEMU power-off")
            ready, _, _ = select.select([proc.stdout], [], [], rem)
            if not ready:
                if proc.poll() is not None:
                    break
                continue
            chunk = os.read(proc.stdout.fileno(), 4096)
            if not chunk:
                break
            buf.extend(chunk)
        rc = proc.wait(timeout=max(1.0, deadline - time.monotonic()))
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()

    text = buf.decode("utf-8", errors="replace")
    if verbose:
        print(text, end="")
    if rc != 0 or "Kernel panic" in text:
        raise RuntimeError(f"shell persistence boot failed (rc={rc})\n{text}")
    return outputs


def verify_shell_persistence(qemu, image, verbose):
    expected_filtered = b"beta-2\ngamma-3\ntail-end\n"
    expected_cksum = host_cksum(expected_filtered) + b" /disk/work/dst/filtered.txt"

    write_cmds = [
        b"mkdir -p /disk/work/src /disk/work/dst",
        b"echo alpha-1 | tee /disk/work/src/data.txt",
        b"echo beta-2 >> /disk/work/src/data.txt",
        b"echo gamma-3 >> /disk/work/src/data.txt",
        b"echo delta-4 >> /disk/work/src/data.txt",
        b"cp -r /disk/work/src /disk/work/backup",
        b"mv /disk/work/backup/data.txt /disk/work/dst/moved.txt",
        b"grep -E '[23]' /disk/work/dst/moved.txt | head -n 2 | tee /disk/work/dst/filtered.txt",
        b"echo tail-end >> /disk/work/dst/filtered.txt",
        b"rm -rf /disk/work/backup",
        b"cksum /disk/work/dst/filtered.txt",
    ]
    write_outs = run_shell_session(qemu, image, False, write_cmds, verbose)
    for cmd, out in zip(write_cmds, write_outs):
        if b": exit 0\r\n" not in out:
            raise RuntimeError(f"shell write command {cmd!r} did not exit 0:\n{out!r}")
    if expected_cksum not in write_outs[-1]:
        raise RuntimeError(f"shell write cksum mismatch: expected {expected_cksum!r}, got {write_outs[-1]!r}")
    print("[       OK ] ext2 persistence shell write (mkdir/cp/mv/rm/grep|head/tee/>>/cksum)", flush=True)

    verify_cmds = [
        b"ls /disk/work",
        b"cat /disk/work/dst/filtered.txt",
        b"tail -n 2 /disk/work/dst/moved.txt",
        b"cksum /disk/work/dst/filtered.txt",
        b"mkdir /disk/work/ro-fail",
    ]
    verify_outs = run_shell_session(qemu, image, True, verify_cmds, verbose)
    listing = verify_outs[0]
    if b"src" not in listing or b"dst" not in listing or b"backup" in listing:
        raise RuntimeError(f"unexpected ls /disk/work after reboot:\n{verify_outs[0]!r}")
    if b"\r\nbeta-2\r\ngamma-3\r\ntail-end\r\n" not in verify_outs[1]:
        raise RuntimeError(f"unexpected filtered.txt contents after reboot:\n{verify_outs[1]!r}")
    if b"\r\ngamma-3\r\ndelta-4\r\n" not in verify_outs[2]:
        raise RuntimeError(f"unexpected moved.txt tail after reboot:\n{verify_outs[2]!r}")
    if expected_cksum not in verify_outs[3]:
        raise RuntimeError(f"post-reboot cksum mismatch: expected {expected_cksum!r}, got {verify_outs[3]!r}")
    if b"Read-only file system" not in verify_outs[4] or b": exit 1\r\n" not in verify_outs[4]:
        raise RuntimeError(f"expected EROFS on read-only reboot mkdir:\n{verify_outs[4]!r}")
    print("[       OK ] ext2 persistence shell verify (read-only reboot + cksum match)", flush=True)


def check_disk(e2fsck, image, verbose):
    result = subprocess.run([e2fsck, "-fn", str(image)], stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, errors="replace", timeout=TIMEOUT)
    if result.returncode:
        raise RuntimeError(f"e2fsck -fn returned {result.returncode}\n{result.stdout}")
    if verbose:
        print(result.stdout, end="")
    print("[       OK ] ext2 persistence e2fsck -fn (exit 0)")


def main(args):
    e2fsck = tool("e2fsck")
    with tempfile.TemporaryDirectory(prefix="minux-ext2-") as temp:
        image = Path(temp) / "work.ext2"
        shutil.copyfile(args.origin, image)
        boot(args.qemu, image, "write", args.verbose)
        boot(args.qemu, image, "verify", args.verbose)
        verify_shell_persistence(args.qemu, image, args.verbose)
        check_disk(e2fsck, image, args.verbose)
        for action in (b"reboot", b"poweroff"):
            commands = [
                b"mkdir /disk/working",
                b"cd /disk/working",
                b"echo rm -r /disk/working /disk/pending > /disk/pending",
                b"echo " + action + b" >> /disk/pending",
                b"pwd",
            ]
            outputs = run_shell_session(args.qemu, image, False, commands, args.verbose, shutdown=action)
            if b"\r\n/disk/working\r\n" not in outputs[-1]:
                raise RuntimeError("shutdown test did not enter the temporary directory")
            check_disk(e2fsck, image, args.verbose)
            print(f"[       OK ] ext2 unlinked file and cwd across {action.decode()}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--verbose", action="store_true", help="show QEMU and e2fsck output")
    parser.add_argument("origin", type=Path, help="unmodified ext2 template")
    parser.add_argument("qemu", nargs=argparse.REMAINDER,
                        help="QEMU command with file={image} in the boot drive")
    args = parser.parse_args()
    if not any(arg.endswith("file=" + IMAGE) for arg in args.qemu):
        parser.error("the QEMU boot drive must use file=" + IMAGE)
    try:
        main(args)
    except subprocess.TimeoutExpired as exc:
        if exc.stdout:
            print(exc.stdout.decode(errors="replace"), end="")
        raise SystemExit(f"[  FAILED  ] ext2 persistence: {exc}") from exc
    except (OSError, RuntimeError) as exc:
        raise SystemExit(f"[  FAILED  ] ext2 persistence: {exc}") from exc
