"""Check MXFS v1, read-only boot and persistent allocation on private images."""

import fcntl
import hashlib
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from qemu_console import PROMPT, run_qemu


BLOCK = 4096
SUPER = struct.Struct("<4sIII7Q")


def bitmap(size, count, used):
    # A little-endian integer numbers bits from the LSB of the first byte.
    free = ((1 << count) - 1) ^ ((1 << used) - 1)
    return (((1 << (8 * size)) - 1) ^ free).to_bytes(size, "little")


def layout_log(blocks, inodes, inode_bitmap, inode_table, data):
    return [
        f"mxfs: v1 blocks={blocks} inodes={inodes} block_size=4096 inode_size=256 root_ino=1",
        f"mxfs: block_bitmap=1 inode_bitmap={inode_bitmap} inode_table={inode_table} "
        f"data_start={data} data_blocks={blocks - data}",
    ]


def digest(path):
    result = hashlib.sha256()
    with path.open("rb") as image:
        for chunk in iter(lambda: image.read(1024 * 1024), b""):
            result.update(chunk)
    return result.digest()


class MxfsTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.disk = Path(tmp.name) / "disk.img"

    def blank(self, size):
        with self.disk.open("wb") as image:
            image.truncate(size)

    def mkfs(self, *options, error=None):
        result = subprocess.run([MKFS, *options, self.disk], capture_output=True, text=True)
        if error is None:
            self.assertEqual(result.returncode, 0, result.stderr)
        else:
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(error, result.stderr)
        return result.stdout

    def boot_command(self, kernel, driver=None):
        filename = (driver or str(self.disk)).replace(",", ",,")
        return [arg.replace("@KERNEL@", kernel).replace("@IMAGE@", filename) for arg in QEMU]

    def boot(self, expected, *, driver=None):
        def check(console):
            prompt = console.wait_for(PROMPT).end()
            lines = console.output.decode(errors="replace").splitlines()
            self.assertEqual([line for line in lines if line.startswith("mxfs: ")], expected)
            _, prompt = console.command(b"echo alive > /tmp/mxfs", prompt)
            output, _ = console.command(b"cat /tmp/mxfs", prompt)
            self.assertIn(b"\r\nalive\r\n", output)

        before = digest(self.disk)
        run_qemu(self.boot_command(KERNEL, driver), False, check, shutdown=b"poweroff\n")
        self.assertEqual(digest(self.disk), before, "kernel modified the raw image")

    def test_space(self):
        self.blank(16 * BLOCK)
        self.mkfs()
        expected = bytearray(self.disk.read_bytes())
        expected[4 * BLOCK:] = b"\xa5" * (12 * BLOCK)
        self.disk.write_bytes(expected)
        command = self.boot_command(TEST_KERNEL)

        # Boot 1 frees block 4 and inode 2. Boot 2 reuses them and skips 5 and 3.
        for mode, blocks, inodes, zero_end in (
            ("mxfs-write", 0x2f, 0x05, 6),
            ("mxfs-readback", 0x7f, 0x0f, 7),
        ):
            result = subprocess.run(command + ["-append", f"minux.test={mode}"],
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
            log = result.stdout.decode(errors="replace")
            self.assertEqual(result.returncode, 0, log)
            if mode == "mxfs-write":
                self.assertIn("[       OK ] mxfs space", log)
            self.assertIn("[       OK ] mxfs persistence", log)
            expected[BLOCK] = blocks
            expected[2 * BLOCK] = inodes | 0xf0
            expected[4 * BLOCK:zero_end * BLOCK] = bytes((zero_end - 4) * BLOCK)
            self.assertEqual(self.disk.read_bytes(), bytes(expected), mode)

    def test_format(self):
        # Minimum disk, 64 MiB, exact and partial bitmap blocks, second inode bitmap.
        for blocks, inodes, ib, table, data in (
            (5, 1, 2, 3, 4),
            (16384, 4096, 2, 3, 259),
            (32768, 8192, 2, 3, 515),
            (32769, 8192, 3, 4, 516),
            (131076, 32769, 6, 8, 2057),
        ):
            with self.subTest(blocks=blocks):
                self.blank(blocks * BLOCK)
                output = self.mkfs()
                self.assertIn(f"data_start={data} data_blocks={blocks - data}", output)
                self.assertEqual(self.disk.stat().st_size, blocks * BLOCK)
                header = SUPER.pack(b"MXFS", 1, BLOCK, 256, blocks, inodes, 1, ib, table, data, 1)
                with self.disk.open("rb") as image:
                    self.assertEqual(image.read(BLOCK), header.ljust(BLOCK, b"\0"))
                    self.assertEqual(image.read((ib - 1) * BLOCK), bitmap((ib - 1) * BLOCK, blocks, data))
                    self.assertEqual(image.read((table - ib) * BLOCK), bitmap((table - ib) * BLOCK, inodes, 1))
                    self.assertEqual(image.read((data - table) * BLOCK), bytes((data - table) * BLOCK))
                self.boot(layout_log(blocks, inodes, ib, table, data))

    def test_overwrite_protection(self):
        self.mkfs("--force", error=str(self.disk))
        self.assertFalse(self.disk.exists())
        for size, error in ((0, "too small"), (4 * BLOCK, "too small"), (6 * BLOCK + 1, "multiple")):
            self.blank(size)
            self.mkfs("--force", error=error)
            self.assertEqual(self.disk.read_bytes(), bytes(size))

        # The first block can be blank even though the disk contains data.
        original = bytes(8 * BLOCK - 1) + b"!"
        self.disk.write_bytes(original)
        ino = self.disk.stat().st_ino
        with self.disk.open("r+b") as image:
            fcntl.lockf(image, fcntl.LOCK_EX)
            self.mkfs("--force", error="lock")
        self.mkfs(error="--force")
        self.assertEqual(self.disk.read_bytes(), original)
        self.mkfs("--force")
        formatted = self.disk.read_bytes()
        self.assertEqual(formatted[4 * BLOCK:], original[4 * BLOCK:])
        self.mkfs(error="--force")
        self.assertEqual(self.disk.read_bytes(), formatted)
        self.disk.write_bytes(b"\xff" * (4 * BLOCK) + original[4 * BLOCK:])
        self.mkfs("-f")
        self.assertEqual(self.disk.stat().st_ino, ino)
        self.assertEqual(self.disk.read_bytes(), formatted)

    def test_rebuild_and_reboot(self):
        subprocess.run([sys.executable, "tools/mkblankdisk.py", "--size-mib", "64", self.disk], check=True)
        self.mkfs()
        expected = layout_log(16384, 4096, 2, 3, 259)
        self.boot(expected)
        before = digest(self.disk)
        # Preserve GNU Make's jobserver pipes when running under make -j.
        subprocess.run([os.environ.get("MAKE", "make"), "-s", "-W", "init/main.c",
                        f"DISK={self.disk}", "all"], check=True, close_fds=False)
        self.assertEqual(digest(self.disk), before)
        self.boot(expected)

    def test_probe(self):
        self.blank(16 * BLOCK)
        self.boot(["mxfs: blank superblock"])
        self.disk.write_bytes(b"foreign" + bytes(16 * BLOCK - 7))
        self.boot(["mxfs: bad magic (not MXFS)"])
        self.blank(16 * BLOCK + 512)
        self.boot(["mxfs: invalid device capacity"])

        # A valid non-default inode density must not be rejected by the kernel.
        header = SUPER.pack(b"MXFS", 1, BLOCK, 256, 16, 17, 1, 2, 3, 5, 1)
        self.disk.write_bytes(header.ljust(16 * BLOCK, b"\0"))
        self.boot(layout_log(16, 17, 2, 3, 5))
        conf = self.disk.with_suffix(".conf")
        conf.write_text('[inject-error]\nevent = "none"\niotype = "read"\nerrno = "5"\nsector = "5"\n')
        self.boot(["mxfs: superblock read failed (-5)"], driver=f"blkdebug:{conf}:{self.disk}")

    def test_corrupt_superblocks(self):
        valid = [b"MXFS", 1, BLOCK, 256, 16, 4, 1, 2, 3, 4, 1]
        count = "invalid block or inode count"
        layout = "invalid region layout"
        maximum = (1 << 64) - 1
        for field, value, error in (
            (0, b"XFSM", "bad magic (not MXFS)"), (1, 2, "unsupported version 2"),
            (2, 512, "invalid block size"), (3, 128, "invalid inode size"),
            (10, 0, "invalid root inode"), (10, 2, "invalid root inode"),
            (4, 15, count), (4, maximum, count), (5, 0, count), (5, maximum, count),
            (5, 208, count),  # inode table leaves no data block
            (6, 0, layout), (7, 1, layout), (8, 4, layout), (9, 16, layout),
            (9, maximum, layout), (5, 17, layout),  # inode table too short
        ):
            with self.subTest(field=field, value=value):
                fields = valid.copy()
                fields[field] = value
                self.disk.write_bytes(SUPER.pack(*fields).ljust(16 * BLOCK, b"\0"))
                self.boot(["mxfs: " + error])


if __name__ == "__main__":
    MKFS, KERNEL, TEST_KERNEL, *QEMU = sys.argv[1:]
    unittest.main(argv=sys.argv[:1], verbosity=2)
