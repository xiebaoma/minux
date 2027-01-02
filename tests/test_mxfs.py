"""Check MXFS v1, non-destructive boot and file persistence on private images."""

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
INODE_SIZE = 256
EXTENT_MAGIC = 0x5845584D  # "MXEX"
S_IFDIR = 0o040000
S_IFREG = 0o100000
ROOT_MODE = S_IFDIR | 0o755
SUPER = struct.Struct("<4sIII7Q")
INODE_BASE = struct.Struct("<IIIIQQ")
INODE_TS = struct.Struct("<qII")
INODE_EXT_META = struct.Struct("<II24s")
EXTENT_HDR = struct.Struct("<IHHII")
EXTENT_REC = struct.Struct("<IIQ")


def pack_root_inode():
    buf = bytearray(INODE_SIZE)
    INODE_BASE.pack_into(buf, 0, ROOT_MODE, 2, 0, 0, 0, 0)
    EXTENT_HDR.pack_into(buf, 128, EXTENT_MAGIC, 0, 0, 0, 0)
    return bytes(buf)


def unpack_inode(raw):
    assert len(raw) == INODE_SIZE
    mode, nlink, uid, gid, size, blocks = INODE_BASE.unpack_from(raw, 0)
    atime = INODE_TS.unpack_from(raw, 32)
    mtime = INODE_TS.unpack_from(raw, 48)
    ctime = INODE_TS.unpack_from(raw, 64)
    btime = INODE_TS.unpack_from(raw, 80)
    flags, generation, reserved = INODE_EXT_META.unpack_from(raw, 96)
    eh_magic, eh_entries, eh_depth, eh_flags, eh_reserved = EXTENT_HDR.unpack_from(raw, 128)
    extents = [EXTENT_REC.unpack_from(raw, 144 + i * 16) for i in range(7)]
    return {
        "mode": mode, "nlink": nlink, "uid": uid, "gid": gid,
        "size": size, "blocks": blocks,
        "atime": atime, "mtime": mtime, "ctime": ctime, "btime": btime,
        "flags": flags, "generation": generation, "reserved": reserved,
        "extent_hdr": (eh_magic, eh_entries, eh_depth, eh_flags, eh_reserved),
        "extents": extents,
    }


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

    def fsck(self, expect_ok=True):
        before = digest(self.disk)
        result = subprocess.run([FSCK, self.disk], capture_output=True, text=True)
        self.assertEqual(digest(self.disk), before, "fsck.mxfs modified the raw image")
        if expect_ok:
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("Filesystem is clean.", result.stdout)
        else:
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn("ERROR:", result.stderr)
        return result

    def boot_command(self, kernel, driver=None):
        filename = (driver or str(self.disk)).replace(",", ",,")
        return [arg.replace("@KERNEL@", kernel).replace("@IMAGE@", filename) for arg in QEMU]

    def boot(self, expected, *, driver=None, mounted=False):
        def check(console):
            prompt = console.wait_for(PROMPT).end()
            lines = console.output.decode(errors="replace").splitlines()
            self.assertEqual([line for line in lines if line.startswith("mxfs: ")], expected)
            if mounted:
                self.assertIn("vfs: mounted MXFS on /disk (read-write)", lines)
            else:
                self.assertIn("/disk is volatile ramfs", console.output.decode(errors="replace"))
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

    def test_inode(self):
        # 80 blocks -> 20 inodes across two inode table blocks (blocks 3 and 4).
        self.blank(80 * BLOCK)
        self.mkfs()
        command = self.boot_command(TEST_KERNEL)

        result = subprocess.run(command + ["-append", "minux.test=mxfs-inode-write"],
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
        log = result.stdout.decode(errors="replace")
        self.assertEqual(result.returncode, 0, log)
        self.assertIn("[       OK ] mxfs inode", log)
        self.assertIn("[       OK ] mxfs persistence", log)

        # Independently parse raw on-disk bitmaps and 256-byte inode slots on the host.
        image = self.disk.read_bytes()
        bbmap = image[BLOCK:2 * BLOCK]
        used_blocks = {*range(0, 5), 5, 6, 8}
        for blk in range(80):
            bit = (bbmap[blk // 8] >> (blk % 8)) & 1
            self.assertEqual(bit, 1 if blk in used_blocks else 0, f"block bitmap bit {blk}")
        for bit_idx in range(80, 128):
            self.assertEqual((bbmap[bit_idx // 8] >> (bit_idx % 8)) & 1, 1)

        live = {1, 2, *range(4, 15), 16, 17}
        ibmap = image[2 * BLOCK:3 * BLOCK]
        for ino in range(1, 21):
            bit = (ibmap[(ino - 1) // 8] >> ((ino - 1) % 8)) & 1
            self.assertEqual(bit, 1 if ino in live else 0, f"bitmap bit for ino {ino}")
        for bit_idx in range(20, 64):
            self.assertEqual((ibmap[bit_idx // 8] >> (bit_idx % 8)) & 1, 1)

        def slot(ino):
            start = 3 * BLOCK + (ino - 1) * INODE_SIZE
            return image[start:start + INODE_SIZE]

        self.assertEqual(slot(1), pack_root_inode())
        ino2 = unpack_inode(slot(2))
        self.assertEqual((ino2["mode"], ino2["nlink"], ino2["uid"], ino2["gid"]),
                         (S_IFREG | 0o600, 3, 101, 202))
        self.assertEqual((ino2["size"], ino2["blocks"]), (0x100002000, 0))
        self.assertEqual(ino2["mtime"], (1735689600, 123456789, 0))
        self.assertEqual((ino2["flags"], ino2["generation"]), (0x11, 7))
        self.assertEqual((ino2["reserved"][0], ino2["reserved"][23]), (0xA5, 0x5A))
        self.assertEqual(ino2["extent_hdr"], (EXTENT_MAGIC, 0, 0, 0, 0))

        ino16 = unpack_inode(slot(16))
        self.assertEqual((ino16["mode"], ino16["size"], ino16["blocks"]),
                         (S_IFREG | 0o640, 20480, 3))
        self.assertEqual(ino16["extent_hdr"], (EXTENT_MAGIC, 2, 0, 0, 0))
        self.assertEqual(ino16["extents"][:2], [(0, 2, 5), (4, 1, 8)])
        self.assertEqual(ino16["extents"][2:], [(0, 0, 0)] * 5)

        ino17 = unpack_inode(slot(17))
        self.assertEqual((ino17["mode"], ino17["uid"], ino17["gid"], ino17["size"], ino17["generation"]),
                         (S_IFREG | 0o640, 500, 600, 4096, 9))
        self.assertEqual(ino17["btime"], (1700000000, 999999999, 0))

        for deleted in (3, 15, 18, 19, 20):
            self.assertEqual(slot(deleted), bytes(INODE_SIZE), f"deleted slot {deleted}")

        # Second independent QEMU boot reads back, skips inode 16's blocks and reallocates freed inodes.
        result = subprocess.run(command + ["-append", "minux.test=mxfs-inode-readback"],
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
        log = result.stdout.decode(errors="replace")
        self.assertEqual(result.returncode, 0, log)
        self.assertIn("[       OK ] mxfs persistence", log)

        image = self.disk.read_bytes()
        bbmap = image[BLOCK:2 * BLOCK]
        self.assertEqual(bbmap, bitmap(BLOCK, 80, 10))
        self.assertEqual(image[2 * BLOCK:3 * BLOCK], b"\xff" * BLOCK)
        for reused in (3, 15, 18, 19, 20):
            parsed = unpack_inode(slot(reused))
            self.assertEqual((parsed["mode"], parsed["nlink"], parsed["size"], parsed["extent_hdr"]),
                             (S_IFREG | 0o644, 1, 0, (EXTENT_MAGIC, 0, 0, 0, 0)))

    def test_files(self):
        self.blank(1152 * BLOCK)
        self.mkfs()
        command = self.boot_command(TEST_KERNEL)
        for mode in ("mxfs-file-write", "mxfs-file-readback"):
            result = subprocess.run(command + ["-append", f"minux.test={mode}"],
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=90)
            log = result.stdout.decode(errors="replace")
            self.assertEqual(result.returncode, 0, log)
            self.assertNotIn("[  FAILED  ]", log, log)
            self.assertIn("[       OK ] mxfs persistence", log)
            if mode == "mxfs-file-write":
                self.assertIn("[       OK ] mxfs file", log)
                image = self.disk.read_bytes()
                self.check_files(image)
            else:
                self.assertEqual(digest(self.disk), hashlib.sha256(image).digest(),
                                 "readback boot modified the image")

    def check_files(self, image):
        # Construct logical bytes independently of the kernel's insertion order.
        dense = bytearray((i * 37 + 11) % 256 for i in range(2 * BLOCK + 31))
        dense[:2] = b"MX"
        dense[BLOCK - 4:BLOCK + 5] = b"boundary!"
        dense.extend(b"tail")
        sparse = bytearray(256 * BLOCK) + b"sparse"
        for i in range(1, 16, 2):
            sparse[i * BLOCK + 13] = ord("v")
        fragmented = bytearray(599 * BLOCK + 4)
        for i in range(300):
            fragmented[(2 * i + 1) * BLOCK + 3] = 1 + i % 251

        used = set(range(21))

        def claim(block):
            self.assertTrue(21 <= block < 1152 and block not in used, block)
            used.add(block)
            return image[block * BLOCK:(block + 1) * BLOCK]

        for ino, expected, blocks, depth, entries in (
            (2, dense, 3, 0, 1), (3, sparse, 10, 1, 1), (4, fragmented, 302, 1, 2),
        ):
            start = 3 * BLOCK + (ino - 1) * INODE_SIZE
            inode = unpack_inode(image[start:start + INODE_SIZE])
            self.assertEqual((inode["mode"], inode["size"], inode["blocks"]),
                             (S_IFREG | 0o644, len(expected), blocks))
            self.assertEqual(inode["extent_hdr"], (EXTENT_MAGIC, entries, depth, 0, 0))
            self.assertEqual(inode["extents"][entries:], [(0, 0, 0)] * (7 - entries))
            for ts in ("atime", "mtime", "ctime", "btime"):
                self.assertEqual(inode[ts], (0, 0, 0))
            records = inode["extents"][:entries]
            before = len(used)
            if depth:
                leaves = []
                for key, reserved, child in records:
                    self.assertEqual(reserved, 0)
                    leaf = claim(child)
                    magic, count, level, flags, pad = EXTENT_HDR.unpack_from(leaf)
                    self.assertTrue(0 < count <= 255)
                    self.assertEqual((magic, level, flags, pad), (EXTENT_MAGIC, 0, 0, 0))
                    end = 16 + count * 16
                    items = list(EXTENT_REC.iter_unpack(leaf[16:end]))
                    self.assertEqual(items[0][0], key)
                    self.assertEqual(leaf[end:], bytes(BLOCK - end))
                    leaves.extend(items)
                records = leaves
            actual = bytearray((len(expected) + BLOCK - 1) // BLOCK * BLOCK)
            prev_end = 0
            for logical, length, physical in records:
                self.assertGreaterEqual(logical, prev_end)
                self.assertGreater(length, 0)
                prev_end = logical + length
                self.assertLessEqual(prev_end * BLOCK, len(actual))
                for i in range(length):
                    off = (logical + i) * BLOCK
                    actual[off:off + BLOCK] = claim(physical + i)
            self.assertEqual(len(used) - before, blocks)
            self.assertEqual(actual, expected.ljust(len(actual), b"\0"))
        self.assertEqual(used, set(range(21 + 315)))
        self.assertEqual(image[BLOCK:2 * BLOCK], bitmap(BLOCK, 1152, 21 + 315))
        self.assertEqual(image[2 * BLOCK:3 * BLOCK], bitmap(BLOCK, 288, 4))
        self.assertEqual(image[3 * BLOCK:3 * BLOCK + INODE_SIZE], pack_root_inode())

    def test_lifecycle(self):
        self.blank(256 * BLOCK)
        self.mkfs()
        for phase in ("lifecycle", "shutdown"):
            cmd = self.boot_command(TEST_KERNEL) + ["-append", f"minux.test=mxfs-{phase}"]
            run = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=45)
            log = run.stdout.decode(errors="replace")
            self.assertEqual(run.returncode, 0, log)
            self.assertNotIn("[  FAILED  ]", log, log)
            self.assertIn("Minux: power off" if phase == "shutdown" else
                          "[       OK ] mxfs persistence", log)
            self.check_lifecycle(self.disk.read_bytes(), phase == "shutdown")
            self.fsck()
        self.boot(layout_log(256, 64, 2, 3, 7), mounted=True)

    def check_lifecycle(self, image, removed):
        # Follow names, independent of Next Fit allocation order. All live nodes here fit one block.
        used, live = set(range(7)), set()

        def contents(ino, mode, links):
            self.assertTrue(1 <= ino <= 64 and ino not in live)
            live.add(ino)
            pos = 3 * BLOCK + (ino - 1) * INODE_SIZE
            node = unpack_inode(image[pos:pos + INODE_SIZE])
            self.assertEqual((node["mode"], node["nlink"], node["blocks"]), (mode, links, 1))
            self.assertEqual(node["extent_hdr"], (EXTENT_MAGIC, 1, 0, 0, 0))
            logical, length, block = node["extents"][0]
            self.assertEqual((logical, length), (0, 1))
            self.assertTrue(7 <= block < 256 and block not in used)
            used.add(block)
            self.assertEqual(node["size"], BLOCK if mode & S_IFDIR else 4)
            return image[block * BLOCK:(block + 1) * BLOCK]

        def entries(data):
            names = {}
            pos = 0
            while pos < BLOCK:
                ino, rec, length, kind = struct.unpack_from("<QHBB", data, pos)
                self.assertTrue(16 <= rec <= BLOCK - pos and rec % 8 == 0 and length <= rec - 12)
                if ino:
                    name = data[pos + 12:pos + 12 + length]
                    self.assertNotIn(name, names)
                    names[name] = (ino, kind)
                else:
                    self.assertEqual((length, kind), (0, 0))
                self.assertFalse(any(data[pos + 12 + length:pos + rec]))
                pos += rec
            return names

        root = entries(contents(1, ROOT_MODE, 2 if removed else 3))
        if removed:
            self.assertEqual(root, {})  # Retain the empty root block for reuse.
        else:
            for name, mode, links in ((b"a", 0o750, 3), (b"b", 0o700, 2)):
                self.assertEqual(list(root), [name])
                ino, kind = root[name]
                self.assertEqual(kind, 4)
                root = entries(contents(ino, S_IFDIR | mode, links))
            self.assertEqual(list(root), [b"data"])
            ino, kind = root[b"data"]
            self.assertEqual(kind, 8)
            self.assertEqual(contents(ino, S_IFREG | 0o644, 1), b"keep".ljust(BLOCK, b"\0"))
        for ino in set(range(1, 65)) - live:
            pos = 3 * BLOCK + (ino - 1) * INODE_SIZE
            self.assertFalse(any(image[pos:pos + INODE_SIZE]), ino)
        for index, count, bits in ((1, 256, used), (2, 64, {i - 1 for i in live})):
            expected = bytearray(bitmap(BLOCK, count, 0))
            for bit in bits:
                expected[bit // 8] |= 1 << (bit % 8)
            self.assertEqual(image[index * BLOCK:(index + 1) * BLOCK], expected)

    def test_namespace(self):
        self.blank(512 * BLOCK)
        self.mkfs()
        before = None
        for phase, count in (("write", 84), ("readback", 85)):
            cmd = self.boot_command(TEST_KERNEL) + ["-append", f"minux.test=mxfs-vfs-{phase}"]
            run = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
            log = run.stdout.decode(errors="replace")
            self.assertEqual(run.returncode, 0, log)
            self.assertNotIn("[  FAILED  ]", log, log)
            self.assertIn("[       OK ] mxfs persistence", log)
            files = self.check_namespace(self.disk.read_bytes(), count)
            self.fsck()
            if before:
                self.assertEqual(files[:-1], before)
            before = files

    def check_namespace(self, image, count):
        # Parse every record independently, including padding, both bitmaps and adjacent inodes.
        used = set(range(11))
        self.assertEqual(image[2 * BLOCK:3 * BLOCK], bitmap(BLOCK, 128, count + 1))

        def content(ino, mode):
            start = 3 * BLOCK + (ino - 1) * INODE_SIZE
            node = unpack_inode(image[start:start + INODE_SIZE])
            self.assertEqual((node["mode"], node["nlink"]), (mode, 2 if ino == 1 else 1))
            magic, n, depth, flags, reserved = node["extent_hdr"]
            self.assertEqual((magic, depth, flags, reserved), (EXTENT_MAGIC, 0, 0, 0))
            data = bytearray()
            for logical, length, physical in node["extents"][:n]:
                self.assertEqual(logical * BLOCK, len(data))
                self.assertGreater(length, 0)
                for block in range(physical, physical + length):
                    self.assertLess(block, 512)
                    self.assertNotIn(block, used)
                    used.add(block)
                    data += image[block * BLOCK:(block + 1) * BLOCK]
            self.assertEqual(len(data), node["blocks"] * BLOCK)
            size = node["size"]
            self.assertEqual(node["blocks"], (size + BLOCK - 1) // BLOCK)
            self.assertEqual(data[size:], bytes(len(data) - size))
            return bytes(data[:size])

        root = content(1, ROOT_MODE)
        self.assertEqual(len(root), 3 * BLOCK)
        entries = []
        for base in range(0, len(root), BLOCK):
            pos = base
            while pos < base + BLOCK:
                ino, rec, length, kind = struct.unpack_from("<QHBB", root, pos)
                self.assertGreaterEqual(rec, 16)
                self.assertEqual(rec % 8, 0)
                self.assertLessEqual(pos + rec, base + BLOCK)
                if ino:
                    self.assertEqual((rec, length, kind), (112, 100, 8))
                    entries.append((ino, root[pos + 12:pos + 12 + length]))
                else:
                    self.assertEqual((pos + rec, length, kind), (base + BLOCK, 0, 0))
                self.assertFalse(any(root[pos + 12 + length:pos + rec]))
                pos += rec
        self.assertEqual(entries, [(i + 2, f"{i:02}".encode() + b"x" * 98) for i in range(count)])
        files = [content(ino, S_IFREG | 0o644) for ino, _ in entries]
        self.assertEqual(files[0], b"heLLo")
        for data in files[1:3]:
            self.assertIn(data, (b"P" * 1536 + b"C" * 1536, b"C" * 1536 + b"P" * 1536))
        self.assertEqual(files[3:84], [b""] * 81)
        if count == 85:
            self.assertEqual(files[84], b"new")
        self.assertEqual(used, set(range(17 + (count == 85))))
        self.assertEqual(image[BLOCK:2 * BLOCK], bitmap(BLOCK, 512, len(used)))
        return files

    def test_no_disk(self):
        def check(console):
            prompt = console.wait_for(PROMPT).end()
            self.assertIn(b"no disk; /disk is volatile ramfs", console.output)
            _, prompt = console.command(b"echo temporary > /disk/a", prompt)
            output, _ = console.command(b"cat /disk/a", prompt)
            self.assertIn(b"\r\ntemporary\r\n", output)

        command = self.boot_command(KERNEL)
        start = command.index("-drive")
        self.assertEqual(command[start + 2:start + 4], ["-device", "virtio-blk-device,drive=vd0"])
        captured = {}

        def wrap(console):
            check(console)
            captured["console"] = console

        run_qemu(command[:start] + command[start + 4:], False, wrap, shutdown=b"poweroff\n")
        self.assertIn(b"Minux: power off", captured["console"].output)
        self.assertNotIn(b"Filesystem sync failed", captured["console"].output)

    def test_shell_mount(self):
        self.blank(256 * BLOCK)
        self.mkfs()

        def check(console):
            prompt = console.wait_for(PROMPT).end()
            self.assertIn(b"vfs: mounted MXFS on /disk (read-write)", console.output)
            for command, expected in (
                (b"echo hello-mxfs > /disk/hello.txt", None),
                (b"cat /disk/hello.txt", b"\r\nhello-mxfs\r\n"),
                (b"ls /disk", b"hello.txt"),
                (b"cd /disk", None),
                (b"pwd", b"\r\n/disk\r\n"),
                (b"echo hi > ./hello.txt", None),
                (b"echo next >> hello.txt", None),
                (b"cat ./hello.txt", b"\r\nhi\r\nnext\r\n"),
                (b"mkdir -p tree/sub", None),
                (b"echo file > tree/sub/x", None),
                (b"echo denied > tree/sub", b"cannot open"),
                (b"rm tree/sub/x", None),
                (b"rmdir tree/sub", None),
                (b"echo check > tree/sub", None),
                (b"cat tree/sub", b"\r\ncheck\r\n"),
                (b"rm -r tree", None),
                (b"echo gone > tree", None),
                (b"cat tree", b"\r\ngone\r\n"),
                (b"cd ..", None),
                (b"pwd", b"\r\n/\r\n"),
            ):
                output, prompt = console.command(command, prompt)
                if expected:
                    self.assertIn(expected, output)

        run_qemu(self.boot_command(KERNEL), False, check, shutdown=b"poweroff\n")
        self.fsck()
        # A corrupt record must prevent writable mounting even with a valid superblock.
        raw = bytearray(self.disk.read_bytes())
        root = unpack_inode(raw[3 * BLOCK:3 * BLOCK + INODE_SIZE])
        directory = root["extents"][0][2] * BLOCK
        struct.pack_into("<H", raw, directory + 8, 0)
        self.disk.write_bytes(raw)
        self.boot(layout_log(256, 64, 2, 3, 7))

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
                    expected_table = pack_root_inode() + bytes((data - table) * BLOCK - INODE_SIZE)
                    self.assertEqual(image.read((data - table) * BLOCK), expected_table)
                self.boot(layout_log(blocks, inodes, ib, table, data), mounted=True)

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
        self.boot(expected, mounted=True)
        before = digest(self.disk)
        # Preserve GNU Make's jobserver pipes when running under make -j.
        subprocess.run([os.environ.get("MAKE", "make"), "-s", "-W", "init/main.c",
                        f"DISK={self.disk}", "all"], check=True, close_fds=False)
        self.assertEqual(digest(self.disk), before)
        self.boot(expected, mounted=True)

    def test_probe(self):
        self.blank(16 * BLOCK)
        self.boot(["mxfs: blank superblock"])
        self.disk.write_bytes(b"foreign" + bytes(16 * BLOCK - 7))
        self.boot(["mxfs: bad magic (not MXFS)"])
        self.blank(16 * BLOCK + 512)
        self.boot(["mxfs: invalid device capacity"])

        # Old pre-v6.5 images with an all-zero root inode must be rejected.
        header = SUPER.pack(b"MXFS", 1, BLOCK, 256, 16, 17, 1, 2, 3, 5, 1)
        self.disk.write_bytes(header.ljust(16 * BLOCK, b"\0"))
        self.boot(["mxfs: uninitialized root inode"])

        # A valid non-default inode density with a formatted root inode must pass.
        raw = bytearray(header.ljust(16 * BLOCK, b"\0"))
        raw[3 * BLOCK:3 * BLOCK + INODE_SIZE] = pack_root_inode()
        self.disk.write_bytes(raw)
        self.boot(layout_log(16, 17, 2, 3, 5))
        conf = self.disk.with_suffix(".conf")
        conf.write_text('[inject-error]\nevent = "none"\niotype = "read"\nerrno = "5"\nsector = "5"\n')
        self.boot(["mxfs: superblock read failed (-5)"], driver=f"blkdebug:{conf}:{self.disk}")
        conf.write_text('[inject-error]\nevent = "none"\niotype = "read"\nerrno = "5"\nsector = "24"\n')
        self.boot(["mxfs: root inode read failed (-5)"], driver=f"blkdebug:{conf}:{self.disk}")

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

    def test_shutdown_sync_and_faults(self):
        # 1. Healthy filesystem entering shutdown, then final Flush itself fails inside vfs_sync_all()
        #    for both poweroff and reboot: logs clear error and still completes hardware op.
        for mode, banner, extra in (
            ("mxfs-shutdown-flush-fail", "Minux: power off", []),
            ("mxfs-reboot-flush-fail", "Minux: reboot", ["-no-reboot"]),
        ):
            with self.subTest(mode=mode):
                self.blank(64 * BLOCK)
                self.mkfs()
                cmd = self.boot_command(TEST_KERNEL) + ["-append", f"minux.test={mode}"] + extra
                run = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
                log = run.stdout.decode(errors="replace")
                self.assertEqual(run.returncode, 0, log)
                self.assertIn("mxfs: filesystem sync failed (-5)", log)
                self.assertIn("Filesystem sync failed (-5), data loss possible", log)
                self.assertIn(banner, log)

        # 2. Filesystem already frozen before shutdown (one-shot flush error consumed during runtime):
        #    both poweroff and reboot must NOT report sync success even though device flush recovered.
        conf = self.disk.with_suffix(".conf")
        for action, banner, extra in (
            (b"poweroff\n", b"Minux: power off", []),
            (b"reboot\n", b"Minux: reboot", ["-no-reboot"]),
        ):
            with self.subTest(frozen_action=action):
                self.blank(64 * BLOCK)
                self.mkfs()
                conf.write_text('[inject-error]\nevent = "none"\niotype = "flush"\nerrno = "5"\nonce = "on"\n')
                holder = {}

                def freeze_before_shutdown(console):
                    prompt = console.wait_for(PROMPT).end()
                    self.assertIn(b"vfs: mounted MXFS on /disk (read-write)", console.output)
                    _, prompt = console.command(b"echo trigger > /disk/bad", prompt)
                    holder["console"] = console

                cmd = self.boot_command(KERNEL, driver=f"blkdebug:{conf}:{self.disk}") + extra
                run_qemu(cmd, False, freeze_before_shutdown, shutdown=action)
                out = holder["console"].output
                self.assertIn(b"mxfs: filesystem sync failed (-5)", out)
                self.assertIn(b"Filesystem sync failed (-5), data loss possible", out)
                self.assertIn(banner, out)

        # 3. Reclamation failure while releasing the last reference to an unlinked file during shutdown.
        self.blank(64 * BLOCK)
        self.mkfs()

        def prepare_victim(console):
            prompt = console.wait_for(PROMPT).end()
            _, prompt = console.command(b"echo rm /disk/script > /disk/script", prompt)
            console.command(b"echo poweroff >> /disk/script", prompt)

        run_qemu(self.boot_command(KERNEL), False, prepare_victim, shutdown=b"poweroff\n")
        self.fsck()

        # Sector 8 is block 1 (block bitmap). Unlinking only updates directory data + inode table;
        # shutdown delayed reclamation is the first operation to write block 1 to free the data block.
        conf.write_text('[inject-error]\nevent = "none"\niotype = "write"\nerrno = "5"\nsector = "8"\n')
        holder = {}

        def fail_shutdown_reclaim(console):
            console.wait_for(PROMPT)
            holder["console"] = console

        run_qemu(
            self.boot_command(KERNEL, driver=f"blkdebug:{conf}:{self.disk}"),
            False,
            fail_shutdown_reclaim,
            shutdown=b"sh < /disk/script\n",
        )
        out = holder["console"].output
        self.assertIn(b"mxfs: cannot reclaim inode 2 (-5), filesystem frozen", out)
        self.assertIn(b"mxfs: filesystem sync failed (-5)", out)
        self.assertIn(b"Filesystem sync failed (-5), data loss possible", out)
        self.assertIn(b"Minux: power off", out)

    def test_cross_boot_persistence(self):
        # 512 blocks (2 MiB, 128 inodes: bmap=1, imap=2, table=3..10, data_start=11).
        self.blank(512 * BLOCK)
        self.mkfs()
        self.fsck()

        def count_allocated_bits(block_idx, valid_bits):
            raw = self.disk.read_bytes()[block_idx * BLOCK:(block_idx + 1) * BLOCK]
            return sum((raw[i // 8] >> (i % 8)) & 1 for i in range(valid_bits))

        # Boot 1: multi-level dirs, multi-block file + overwrite + append, truncate-to-zero,
        # sparse file, external extent leaf file, deletes, and open unlinked file + deleted dir at poweroff.
        cmd1 = self.boot_command(TEST_KERNEL) + ["-append", "minux.test=mxfs-persist-boot1"]
        run1 = subprocess.run(cmd1, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
        log1 = run1.stdout.decode(errors="replace")
        self.assertEqual(run1.returncode, 0, log1)
        self.assertNotIn("[  FAILED  ]", log1, log1)
        self.assertNotIn("Filesystem sync failed", log1, log1)
        self.assertIn("Minux: power off", log1)
        self.fsck()

        # Verify external extent leaf file actually upgraded to depth=1 on disk.
        img1 = self.disk.read_bytes()
        depth1_found = False
        for ino in range(1, 129):
            if (img1[2 * BLOCK + (ino - 1) // 8] >> ((ino - 1) % 8)) & 1:
                parsed = unpack_inode(img1[3 * BLOCK + (ino - 1) * INODE_SIZE:
                                           3 * BLOCK + ino * INODE_SIZE])
                if parsed["extent_hdr"][2] == 1:
                    depth1_found = True
                    self.assertEqual(parsed["blocks"], 13)
        self.assertTrue(depth1_found, "expected depth=1 external extent leaf inode")

        used_blocks_1 = count_allocated_bits(1, 512)
        used_inodes_1 = count_allocated_bits(2, 128)

        # Boot 2: reuse the exact same raw image without reformatting; verify byte-for-byte contents,
        # sparse holes, deleted visibility, reuse of freed inodes/blocks, modify files, and poweroff.
        cmd2 = self.boot_command(TEST_KERNEL) + ["-append", "minux.test=mxfs-persist-boot2"]
        run2 = subprocess.run(cmd2, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
        log2 = run2.stdout.decode(errors="replace")
        self.assertEqual(run2.returncode, 0, log2)
        self.assertNotIn("[  FAILED  ]", log2, log2)
        self.assertNotIn("Filesystem sync failed", log2, log2)
        self.assertIn("Minux: power off", log2)
        self.fsck()

        # Boot 2 removed 1 empty dir and created 2 files (+1 net inode) and wrote 3 new data blocks.
        self.assertEqual(count_allocated_bits(2, 128), used_inodes_1 + 1)
        self.assertEqual(count_allocated_bits(1, 512), used_blocks_1 + 3)
        # Reclaimed inodes from Boot 1 left holes below the highest allocated inode that remain valid/reusable;
        # fsck already verified zero duplicate allocations and exact bitmap consistency.

        # Boot 3 -> real kernel `reboot` -> Boot 4 inside the SAME QEMU instance using release KERNEL,
        # followed by clean poweroff and final host fsck.mxfs verification.
        def real_reboot_session(console):
            console.deadline += 20
            prompt = console.wait_for(PROMPT).end()
            self.assertIn(b"vfs: mounted MXFS on /disk (read-write)", console.output)
            out, prompt = console.command(b"cat /disk/app/zeroed.txt", prompt)
            self.assertIn(b"\r\nboot2-line\r\n", out)
            ck1, prompt = console.command(b"cksum /disk/app/src/core/multi.bin", prompt)
            self.assertIn(b" 13321 /disk/app/src/core/multi.bin", ck1)

            for c in (
                b"mkdir -p /disk/app/after_reboot",
                b"echo warm-reboot-ok > /disk/app/after_reboot/note.txt",
                b"echo boot3-append >> /disk/app/zeroed.txt",
                b"rm /disk/app/reused2.dat",
            ):
                _, prompt = console.command(c, prompt)

            # Trigger real kernel reboot (prepare_shutdown -> vfs_sync_all -> sbi_reboot) without restarting QEMU.
            console.send(b"reboot\n")
            reboot_mark = console.wait_for(rb"Minux: reboot", prompt).end()
            self.assertNotIn(b"Filesystem sync failed", console.output[prompt:reboot_mark])
            remount_mark = console.wait_for(rb"vfs: mounted MXFS on /disk \(read-write\)", reboot_mark).end()
            prompt = console.wait_for(PROMPT, remount_mark).end()

            out, prompt = console.command(b"cat /disk/app/after_reboot/note.txt", prompt)
            self.assertIn(b"\r\nwarm-reboot-ok\r\n", out)
            out, prompt = console.command(b"cat /disk/app/zeroed.txt", prompt)
            self.assertIn(b"\r\nboot2-line\r\nboot3-append\r\n", out)
            out, prompt = console.command(b"cat /disk/app/reused2.dat", prompt)
            self.assertIn(b"cat: /disk/app/reused2.dat: open failed", out)
            ck2, prompt = console.command(b"cksum /disk/app/src/core/multi.bin", prompt)
            self.assertEqual(ck1.strip(), ck2.strip())
            _, prompt = console.command(b"echo post-reboot-final >> /disk/app/after_reboot/note.txt", prompt)

        run_qemu(self.boot_command(KERNEL), False, real_reboot_session, shutdown=b"poweroff\n")
        self.fsck()

        # Final cold boot readback after poweroff + final fsck.mxfs check.
        def final_readback(console):
            prompt = console.wait_for(PROMPT).end()
            out, _ = console.command(b"cat /disk/app/after_reboot/note.txt", prompt)
            self.assertIn(b"\r\nwarm-reboot-ok\r\npost-reboot-final\r\n", out)

        run_qemu(self.boot_command(KERNEL), False, final_readback, shutdown=b"poweroff\n")
        self.fsck()


if __name__ == "__main__":
    MKFS, FSCK, KERNEL, TEST_KERNEL, *QEMU = sys.argv[1:]
    unittest.main(argv=sys.argv[:1], verbosity=2)
