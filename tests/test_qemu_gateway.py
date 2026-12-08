"""Boot Minux on QEMU user networking and check its kernel gateway probe."""

import argparse
import re
import subprocess
import sys


def main(args):
    try:
        qemu = subprocess.run(args.qemu, input=b"", stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, timeout=12)
        output = qemu.stdout
    except subprocess.TimeoutExpired as exc:
        sys.stderr.buffer.write(exc.output or b"")
        raise SystemExit("[  FAILED  ] QEMU gateway probe timed out") from exc
    if args.verbose:
        sys.stdout.buffer.write(output)
        sys.stdout.buffer.flush()
    summary = re.search(rb"==== (\d+)/(\d+) passed, all OK ====", output)
    if qemu.returncode or not summary or summary[1] != summary[2] or not re.search(
            rb"\[       OK \] ICMP gateway \(\d+/\d+\)", output):
        if not args.verbose:
            sys.stderr.buffer.write(output)
        raise SystemExit("[  FAILED  ] QEMU gateway probe")
    print("[       OK ] ICMP Echo Reply from the QEMU gateway (10.0.2.2)")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--verbose", action="store_true")
    parser.add_argument("qemu", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if not args.qemu:
        parser.error("missing QEMU command")
    main(args)
