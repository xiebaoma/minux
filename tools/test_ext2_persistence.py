"""Boot the same ext2 test image twice, then check its metadata on the host."""

import argparse
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

from mkext2 import tool


IMAGE = "{image}"
TIMEOUT = 20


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
        check_disk(e2fsck, image, args.verbose)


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
