"""Create a blank raw disk for Minux on RISC-V QEMU."""

import argparse
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path, nargs="?", default="mxfs.img",
                        help="output path (default: %(default)s)")
    parser.add_argument("--size-mib", type=int, default=128,
                        help="capacity in MiB (default: %(default)s)")
    args = parser.parse_args()
    if args.size_mib <= 0:
        parser.error("--size-mib must be positive")

    try:
        image = args.image.open("xb")
    except OSError as error:
        parser.error(str(error))

    try:
        with image:
            image.truncate(args.size_mib * 1024 * 1024)
    except (OSError, OverflowError) as error:
        args.image.unlink()
        parser.error(str(error))


if __name__ == "__main__":
    main()
