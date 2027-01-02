"""Host-only automated tests for fsck.mxfs on clean and corrupted MXFS v1 images."""

import hashlib
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest


BLOCK = 4096
INODE_SIZE = 256
MXFS_MAGIC = b"MXFS"
EXTENT_MAGIC = 0x5845584D
S_IFDIR = 0o040000
S_IFREG = 0o100000
S_IFLNK = 0o120000
DT_DIR = 4
DT_REG = 8

SUPER = struct.Struct("<4sIII7Q")
INODE_BASE = struct.Struct("<IIIIQQ")
INODE_TS = struct.Struct("<qII")
INODE_EXT_META = struct.Struct("<II24s")
EXTENT_HDR = struct.Struct("<IHHII")
EXTENT_REC = struct.Struct("<IIQ")
DIRENT_HDR = struct.Struct("<QHBB")


def sha256(path: Path) -> bytes:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.digest()


def set_bit(buf: bytearray, base_block: int, bit: int, val: int) -> None:
    pos = base_block * BLOCK + bit // 8
    mask = 1 << (bit % 8)
    if val:
        buf[pos] |= mask
    else:
        buf[pos] &= ~mask


def pack_inode(
    mode: int,
    nlink: int,
    size: int = 0,
    blocks: int = 0,
    *,
    depth: int = 0,
    records=(),
    uid: int = 0,
    gid: int = 0,
    atime=(0, 0, 0),
    mtime=(0, 0, 0),
    ctime=(0, 0, 0),
    btime=(0, 0, 0),
    flags: int = 0,
    generation: int = 0,
    reserved: bytes = bytes(24),
    eh_magic: int = EXTENT_MAGIC,
    eh_entries=None,
    eh_flags: int = 0,
    eh_reserved: int = 0,
) -> bytes:
    raw = bytearray(INODE_SIZE)
    INODE_BASE.pack_into(raw, 0, mode, nlink, uid, gid, size, blocks)
    INODE_TS.pack_into(raw, 32, *atime)
    INODE_TS.pack_into(raw, 48, *mtime)
    INODE_TS.pack_into(raw, 64, *ctime)
    INODE_TS.pack_into(raw, 80, *btime)
    INODE_EXT_META.pack_into(raw, 96, flags, generation, reserved)
    entries = len(records) if eh_entries is None else eh_entries
    EXTENT_HDR.pack_into(raw, 128, eh_magic, entries, depth, eh_flags, eh_reserved)
    for i, rec in enumerate(records[:7]):
        EXTENT_REC.pack_into(raw, 144 + i * 16, *rec)
    return bytes(raw)


def pack_leaf(records, *, magic=EXTENT_MAGIC, entries=None, depth=0, flags=0, reserved=0) -> bytes:
    raw = bytearray(BLOCK)
    count = len(records) if entries is None else entries
    EXTENT_HDR.pack_into(raw, 0, magic, count, depth, flags, reserved)
    for i, rec in enumerate(records[:255]):
        EXTENT_REC.pack_into(raw, 16 + i * 16, *rec)
    return bytes(raw)


def pack_dir_block(entries) -> bytes:
    """Pack [(ino, kind, name_bytes, optional_rec_len), ...] covering a 4 KiB block."""
    raw = bytearray(BLOCK)
    pos = 0
    for idx, item in enumerate(entries):
        ino, kind, name = item[0], item[1], item[2]
        min_len = (12 + len(name) + 7) & ~7
        if min_len < 16:
            min_len = 16
        if len(item) >= 4 and item[3] is not None:
            rec_len = item[3]
        elif idx + 1 == len(entries):
            rec_len = BLOCK - pos
        else:
            rec_len = min_len
        DIRENT_HDR.pack_into(raw, pos, ino, rec_len, len(name), kind)
        raw[pos + 12:pos + 12 + len(name)] = name
        pos += rec_len
    if pos < BLOCK:
        DIRENT_HDR.pack_into(raw, pos, 0, BLOCK - pos, 0, 0)
    return bytes(raw)


def put_inode(image: bytearray, table_start: int, ino: int, raw_inode: bytes) -> None:
    off = table_start * BLOCK + (ino - 1) * INODE_SIZE
    image[off:off + INODE_SIZE] = raw_inode


class FsckMxfsTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmpdir = Path(tmp.name)
        self.disk = self.tmpdir / "disk.img"

    def make_formatted(self, blocks: int) -> bytearray:
        with self.disk.open("wb") as f:
            f.truncate(blocks * BLOCK)
        res = subprocess.run([MKFS, str(self.disk)], capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stderr)
        return bytearray(self.disk.read_bytes())

    def run_fsck(self, path=None, *extra_args):
        target = self.disk if path is None else path
        args = [FSCK, *( [str(target)] if target is not None else [] ), *extra_args]
        exists = isinstance(target, Path) and target.is_file()
        before = sha256(target) if exists else None
        res = subprocess.run(args, capture_output=True, text=True, timeout=15)
        if exists:
            self.assertEqual(sha256(target), before, "fsck.mxfs modified the image")
        return res

    def expect_clean(self, raw=None):
        if raw is not None:
            self.disk.write_bytes(raw)
        res = self.run_fsck()
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("Filesystem is clean.", res.stdout)
        for stage in ("Superblock:", "Inode table:", "Extent trees:",
                      "Directories:", "Block bitmap:", "Inode bitmap:"):
            self.assertIn(stage, res.stdout)
        self.assertEqual(res.stderr, "")

    def expect_corrupt(self, raw: bytes, *substrings: str):
        self.disk.write_bytes(raw)
        res = self.run_fsck()
        self.assertEqual(res.returncode, 1, f"stdout={res.stdout!r} stderr={res.stderr!r}")
        self.assertIn("ERROR:", res.stderr)
        for s in substrings:
            self.assertIn(s, res.stderr)

    def build_rich_valid_image(self):
        """64-block image (16 inodes: bmap=1, imap=2, table=3, data_start=4)."""
        img = self.make_formatted(64)
        # Layout for 64 blocks, 16 inodes: table_start=3 (1 block), data_start=4.
        # Root dir (ino 1): 1 block (blk 4), subdirs: empty_dir(3), slot_dir(4), multi_dir(5)
        # Files in root: empty_reg(2), sparse_inline(6), ext_leaf_file(7)
        # In multi_dir(5): 2 directory blocks (blk 6, 7), child reg file (ino 8, blk 14)
        # slot_dir(4): 1 directory block (blk 5) containing only free slots (ino == 0)
        # sparse_inline(6): size = 10 * BLOCK + 9, extents [(1, 1, 8), (4, 2, 9)] (blocks=3)
        # ext_leaf_file(7): depth=1, 2 external leaves (blk 11, 12), data blks 13 and 15 (blocks=4)
        root_entries = [
            (2, DT_REG, b"empty.txt"),
            (3, DT_DIR, b"empty_dir"),
            (4, DT_DIR, b"retained_slots"),
            (5, DT_DIR, b"multi_dir"),
            (0, 0, b"", 64),  # free slot inside root directory
            (6, DT_REG, b"sparse.bin"),
            (7, DT_REG, b"indexed.bin"),
        ]
        img[4 * BLOCK:5 * BLOCK] = pack_dir_block(root_entries)
        img[5 * BLOCK:6 * BLOCK] = pack_dir_block([(0, 0, b"", 128), (0, 0, b"")])
        img[6 * BLOCK:7 * BLOCK] = pack_dir_block([(0, 0, b"", 32), (8, DT_REG, b"child.dat")])
        img[7 * BLOCK:8 * BLOCK] = pack_dir_block([(0, 0, b"")])

        img[11 * BLOCK:12 * BLOCK] = pack_leaf([(2, 1, 13)])
        img[12 * BLOCK:13 * BLOCK] = pack_leaf([(9, 1, 15)])

        # Exercise non-zero reserved superblock bytes & inode reserved fields allowed by spec.
        img[72:80] = b"RESERVED"

        put_inode(img, 3, 1, pack_inode(S_IFDIR | 0o755, 5, BLOCK, 1, records=[(0, 1, 4)]))
        put_inode(img, 3, 2, pack_inode(S_IFREG | 0o644, 1, 0, 0))
        put_inode(img, 3, 3, pack_inode(S_IFDIR | 0o750, 2, 0, 0))
        put_inode(img, 3, 4, pack_inode(S_IFDIR | 0o700, 2, BLOCK, 1, records=[(0, 1, 5)]))
        put_inode(img, 3, 5, pack_inode(S_IFDIR | 0o755, 2, 2 * BLOCK, 2, records=[(0, 2, 6)]))
        put_inode(
            img, 3, 6,
            pack_inode(
                S_IFREG | 0o600, 1, 10 * BLOCK + 9, 3,
                records=[(1, 1, 8), (4, 2, 9)],
                uid=1000, gid=1000,
                atime=(-500, 999999999, 0),
                flags=0xCAFE, generation=7,
                reserved=b"\xAA" * 24,
            ),
        )
        put_inode(
            img, 3, 7,
            pack_inode(
                S_IFREG | 0o644, 1, 10 * BLOCK, 4,
                depth=1, records=[(2, 0, 11), (9, 0, 12)],
            ),
        )
        put_inode(img, 3, 8, pack_inode(S_IFREG | 0o644, 1, 100, 1, records=[(0, 1, 14)]))

        for ino in range(1, 9):
            set_bit(img, 2, ino - 1, 1)
        for blk in range(4, 16):
            set_bit(img, 1, blk, 1)

        meta = {"table": 3, "data_start": 4}
        return img, meta

    def test_cli_and_operational_errors(self):
        self.assertEqual(subprocess.run([FSCK], capture_output=True).returncode, 2)
        self.make_formatted(8)
        self.assertEqual(self.run_fsck(self.disk, "extra").returncode, 2)
        self.assertEqual(subprocess.run([FSCK, "--repair", str(self.disk)],
                                        capture_output=True).returncode, 2)
        self.assertEqual(self.run_fsck(self.tmpdir / "missing.img").returncode, 2)
        self.assertEqual(self.run_fsck(self.tmpdir).returncode, 2)

    def test_clean_valid_images(self):
        for blocks in (5, 64, 16384, 32768, 32769, 131076):
            with self.subTest(blocks=blocks):
                self.make_formatted(blocks)
                self.expect_clean()
        rich, _ = self.build_rich_valid_image()
        self.expect_clean(rich)

    def test_superblock_and_truncation_errors(self):
        base = self.make_formatted(16)

        # Truncation & size mismatches.
        for raw, msg in (
            (b"", "truncated"),
            (bytes(512), "truncated"),
            (bytes(base[:15 * BLOCK + 123]), "multiple of block size"),
            (bytes(base[:12 * BLOCK]), "truncated"),
            (bytes(base) + bytes(BLOCK), "size mismatch"),
            (bytes(16 * BLOCK), "magic"),
        ):
            with self.subTest(msg=msg):
                self.expect_corrupt(raw, msg)

        valid_sb = list(SUPER.unpack_from(base, 0))
        cases = [
            (0, b"XFSM", "magic"),
            (1, 0, "version"),
            (1, 2, "version"),
            (2, 512, "block_size"),
            (3, 128, "inode_size"),
            (10, 0, "root_ino"),
            (10, 2, "root_ino"),
            (4, 0, "block_count"),
            (4, (1 << 64) - 1, "block_count"),
            (5, 0, "inode_count"),
            (5, 208, "inode_count"),
            (6, 0, "region layout"),
            (7, 1, "region layout"),
            (8, 4, "region layout"),
            (9, 5, "region layout"),
        ]
        for field_idx, bad_val, msg in cases:
            with self.subTest(field=field_idx, value=bad_val):
                img = bytearray(base)
                fields = valid_sb.copy()
                fields[field_idx] = bad_val
                SUPER.pack_into(img, 0, *fields)
                self.expect_corrupt(img, msg)

    def test_bitmap_metadata_and_reserved_tail_bits(self):
        base = self.make_formatted(16)  # data_start = 4, inodes = 4

        img = bytearray(base)
        set_bit(img, 1, 0, 0)
        self.expect_corrupt(img, "metadata block 0")

        img = bytearray(base)
        set_bit(img, 1, 3, 0)
        self.expect_corrupt(img, "metadata block 3")

        img = bytearray(base)
        set_bit(img, 1, 16, 0)
        self.expect_corrupt(img, "block bitmap reserved tail bit 16")

        img = bytearray(base)
        set_bit(img, 2, 4, 0)
        self.expect_corrupt(img, "inode bitmap reserved tail bit 4")

        # Multi-block block bitmap tail bit check (32769 blocks -> block bitmap blocks 1 & 2).
        multi = self.make_formatted(32769)
        set_bit(multi, 1, 32770, 0)
        self.expect_corrupt(multi, "block bitmap reserved tail bit 32770")

    def test_inode_and_root_corruption(self):
        rich, _ = self.build_rich_valid_image()

        # Root inode marked free, uninitialized, regular file, wrong nlink.
        img = bytearray(rich)
        set_bit(img, 2, 0, 0)
        self.expect_corrupt(img, "root inode 1 is marked free")

        img = bytearray(rich)
        put_inode(img, 3, 1, bytes(INODE_SIZE))
        self.expect_corrupt(img, "root inode 1 is uninitialized")

        img = bytearray(rich)
        put_inode(img, 3, 1, pack_inode(S_IFREG | 0o644, 1, BLOCK, 1, records=[(0, 1, 4)]))
        self.expect_corrupt(img, "root inode 1 is not a directory")

        img = bytearray(rich)
        put_inode(img, 3, 1, pack_inode(S_IFDIR | 0o755, 4, BLOCK, 1, records=[(0, 1, 4)]))
        self.expect_corrupt(img, "directory inode 1 has nlink 4, expected 5")

        # File type, mode bits, timestamps, size, nlink.
        img = bytearray(rich)
        put_inode(img, 3, 2, pack_inode(S_IFLNK | 0o777, 1))
        self.expect_corrupt(img, "inode 2", "file type")

        img = bytearray(rich)
        put_inode(img, 3, 2, pack_inode(S_IFREG | 0o200644, 1))
        self.expect_corrupt(img, "inode 2", "mode bits")

        img = bytearray(rich)
        put_inode(img, 3, 2, pack_inode(S_IFREG | 0o644, 1, atime=(0, 10**9, 0)))
        self.expect_corrupt(img, "inode 2", "timestamp")

        img = bytearray(rich)
        put_inode(img, 3, 2, pack_inode(S_IFREG | 0o644, 1, mtime=(0, 0, 1)))
        self.expect_corrupt(img, "inode 2", "timestamp")

        img = bytearray(rich)
        put_inode(img, 3, 2, pack_inode(S_IFREG | 0o644, 2))
        self.expect_corrupt(img, "inode 2", "nlink 2")

        img = bytearray(rich)
        put_inode(img, 3, 2, pack_inode(S_IFREG | 0o644, 0))
        self.expect_corrupt(img, "inode 2", "nlink 0")

        img = bytearray(rich)
        put_inode(img, 3, 3, pack_inode(S_IFDIR | 0o755, 1))
        self.expect_corrupt(img, "directory inode 3", "nlink 1")

        img = bytearray(rich)
        put_inode(img, 3, 3, pack_inode(S_IFDIR | 0o755, 3))
        self.expect_corrupt(img, "directory inode 3 has nlink 3, expected 2")

        img = bytearray(rich)
        put_inode(img, 3, 2, pack_inode(S_IFREG | 0o644, 1, size=(1 << 32) * BLOCK))
        self.expect_corrupt(img, "inode 2", "maximum file size")

        img = bytearray(rich)
        put_inode(img, 3, 4, pack_inode(S_IFDIR | 0o700, 2, size=BLOCK + 8, blocks=1, records=[(0, 1, 5)]))
        self.expect_corrupt(img, "directory inode 4", "not a multiple")

        # Unzeroed free inode slot (ino 12 is unallocated).
        img = bytearray(rich)
        img[3 * BLOCK + 11 * INODE_SIZE] = 0xFF
        self.expect_corrupt(img, "free inode 12 has non-zero on-disk slot")

        # Non-zero slot beyond inode_count (80 blocks -> 20 inodes across 2 table blocks, slot 25 unused).
        img80 = self.make_formatted(80)
        img80[3 * BLOCK + 24 * INODE_SIZE] = 0x01
        self.expect_corrupt(img80, "unused inode table slot 25")

    def test_extent_tree_and_block_conflict_errors(self):
        rich, _ = self.build_rich_valid_image()

        # Root header corruptions.
        for kw, msg in (
            ({"eh_magic": 0x12345678}, "bad extent root magic"),
            ({"depth": 2, "eh_entries": 1}, "unsupported extent depth"),
            ({"eh_entries": 8}, "exceeds max 7"),
            ({"eh_flags": 1}, "flags or reserved"),
            ({"depth": 1, "records": ()}, "zero entries"),
        ):
            with self.subTest(msg=msg):
                img = bytearray(rich)
                put_inode(img, 3, 2, pack_inode(S_IFREG | 0o644, 1, **kw))
                self.expect_corrupt(img, "inode 2", msg)

        # Inline extent corruptions on inode 6.
        for size, blocks, recs, msg in (
            (10 * BLOCK, 1, [(0, 0, 8)], "zero-length extent"),
            (10 * BLOCK, 2, [(0xFFFFFFFF, 2, 8)], "overflows u32"),
            (10 * BLOCK, 3, [(2, 2, 8), (3, 1, 10)], "overlapping"),
            (10 * BLOCK, 2, [(5, 1, 8), (2, 1, 9)], "out-of-order"),
            (2 * BLOCK, 3, [(1, 1, 8), (4, 2, 9)], "beyond EOF"),
            (10 * BLOCK, 2, [(1, 1, 8), (4, 2, 9)], "mismatches actual mapped blocks"),
            (10 * BLOCK, 1, [(0, 1, 3)], "out of data area"),
            (10 * BLOCK, 2, [(0, 2, 63)], "out of data area"),
            (10 * BLOCK, 2, [(0, 1, 8), (2, 1, 8)], "duplicate physical block 8"),
            (10 * BLOCK, 1, [(0, 1, 4)], "duplicate physical block 4"),  # shared with root dir
        ):
            with self.subTest(recs=recs, msg=msg):
                img = bytearray(rich)
                put_inode(img, 3, 6, pack_inode(S_IFREG | 0o600, 1, size, blocks, records=recs))
                self.expect_corrupt(img, msg)

        # Directory holes (middle hole and trailing hole).
        img = bytearray(rich)
        put_inode(img, 3, 5, pack_inode(S_IFDIR | 0o755, 2, 2 * BLOCK, 1, records=[(1, 1, 6)]))
        self.expect_corrupt(img, "directory inode 5 has logical hole")

        img = bytearray(rich)
        put_inode(img, 3, 5, pack_inode(S_IFDIR | 0o755, 2, 2 * BLOCK, 1, records=[(0, 1, 6)]))
        self.expect_corrupt(img, "directory inode 5 has trailing logical hole")

        # External leaf & index corruptions on inode 7 (leaves at 11, 12; data at 13, 15).
        img = bytearray(rich)
        put_inode(img, 3, 7, pack_inode(S_IFREG | 0o644, 1, 10 * BLOCK, 4, depth=1,
                                        records=[(2, 1, 11), (9, 0, 12)]))
        self.expect_corrupt(img, "inode 7", "reserved")

        img = bytearray(rich)
        put_inode(img, 3, 7, pack_inode(S_IFREG | 0o644, 1, 10 * BLOCK, 4, depth=1,
                                        records=[(9, 0, 11), (9, 0, 12)]))
        self.expect_corrupt(img, "inode 7", "not strictly increasing")

        img = bytearray(rich)
        put_inode(img, 3, 7, pack_inode(S_IFREG | 0o644, 1, 10 * BLOCK, 4, depth=1,
                                        records=[(2, 0, 11), (9, 0, 11)]))
        self.expect_corrupt(img, "duplicate physical block 11")

        # Data vs leaf block conflicts (same-inode and cross-inode).
        img = bytearray(rich)
        img[11 * BLOCK:12 * BLOCK] = pack_leaf([(2, 1, 12)])  # data block 12 == second leaf 12
        self.expect_corrupt(img, "duplicate physical block 12")

        img = bytearray(rich)
        put_inode(img, 3, 7, pack_inode(S_IFREG | 0o644, 1, 10 * BLOCK, 4, depth=1,
                                        records=[(2, 0, 8), (9, 0, 12)]))  # leaf 8 == ino 6's data
        self.expect_corrupt(img, "duplicate physical block 8")

        # Leaf header / parent key / cross-leaf overlap.
        img = bytearray(rich)
        img[11 * BLOCK:12 * BLOCK] = pack_leaf([], entries=0)
        self.expect_corrupt(img, "leaf block 11", "invalid entries 0")

        img = bytearray(rich)
        img[11 * BLOCK:12 * BLOCK] = pack_leaf([(2, 1, 13)], entries=256)
        self.expect_corrupt(img, "leaf block 11", "invalid entries 256")

        img = bytearray(rich)
        img[11 * BLOCK:12 * BLOCK] = pack_leaf([(2, 1, 13)], depth=1)
        self.expect_corrupt(img, "leaf block 11", "invalid depth 1")

        img = bytearray(rich)
        img[11 * BLOCK:12 * BLOCK] = pack_leaf([(3, 1, 13)])  # parent index says logical 2
        self.expect_corrupt(img, "mismatches leaf block 11 first extent 3")

        img = bytearray(rich)
        set_bit(img, 1, 16, 1)
        set_bit(img, 1, 17, 1)
        img[11 * BLOCK:12 * BLOCK] = pack_leaf([(2, 8, 13)])  # logical [2, 10) overlaps leaf 2 at 9
        # Need contiguous free blocks for [13..20] to reach overlap check cleanly:
        for b in range(13, 21):
            set_bit(img, 1, b, 1)
        put_inode(img, 3, 8, pack_inode(S_IFREG | 0o644, 1, 100, 1, records=[(0, 1, 21)]))
        set_bit(img, 1, 21, 1)
        img[12 * BLOCK:13 * BLOCK] = pack_leaf([(9, 1, 22)])
        set_bit(img, 1, 22, 1)
        put_inode(img, 3, 7, pack_inode(S_IFREG | 0o644, 1, 12 * BLOCK, 11, depth=1,
                                        records=[(2, 0, 11), (9, 0, 12)]))
        self.expect_corrupt(img, "inode 7 has overlapping or out-of-order extent at logical block 9")

    def test_directory_entry_and_cycle_errors(self):
        rich, _ = self.build_rich_valid_image()

        # rec_len = 0 (must not infinite-loop), < 16, unaligned, crossing block, trailing < 16 bytes, bad name_len.
        for bad_rec, bad_nlen, msg in (
            (0, 9, "invalid rec_len 0"),
            (8, 1, "invalid rec_len 8"),
            (18, 1, "invalid rec_len 18"),
            (BLOCK + 8, 1, "invalid rec_len"),
            (24, 20, "name_len 20 exceeds rec_len 24"),
        ):
            with self.subTest(rec=bad_rec, nlen=bad_nlen):
                img = bytearray(rich)
                DIRENT_HDR.pack_into(img, 5 * BLOCK, 0, bad_rec, bad_nlen, 0)
                self.expect_corrupt(img, "directory inode 4", msg)

        img = bytearray(rich)
        DIRENT_HDR.pack_into(img, 5 * BLOCK, 0, BLOCK - 8, 0, 0)
        self.expect_corrupt(img, "directory inode 4", "leaves 8 trailing bytes")

        # Illegal names: empty, embedded NUL, '/', '.', '..'.
        for bad_name in (b"", b"a\x00b", b"a/b", b".", b".."):
            with self.subTest(bad_name=bad_name):
                img = bytearray(rich)
                img[6 * BLOCK:7 * BLOCK] = pack_dir_block([(8, DT_REG, bad_name)])
                self.expect_corrupt(img, "directory inode 5", "illegal entry name")

        # Duplicate name in same block and across two directory blocks.
        img = bytearray(rich)
        img[6 * BLOCK:7 * BLOCK] = pack_dir_block([(8, DT_REG, b"dup"), (8, DT_REG, b"dup")])
        self.expect_corrupt(img, "directory inode 5 has duplicate filename 'dup'")

        img = bytearray(rich)
        img[6 * BLOCK:7 * BLOCK] = pack_dir_block([(8, DT_REG, b"cross_dup")])
        img[7 * BLOCK:8 * BLOCK] = pack_dir_block([(2, DT_REG, b"cross_dup")])
        self.expect_corrupt(img, "directory inode 5 has duplicate filename 'cross_dup'")

        # Dangling entry (free inode 10) and out-of-range inode (99).
        img = bytearray(rich)
        img[7 * BLOCK:8 * BLOCK] = pack_dir_block([(10, DT_REG, b"dangling")])
        self.expect_corrupt(img, "entry 'dangling' references free inode 10")

        img = bytearray(rich)
        img[7 * BLOCK:8 * BLOCK] = pack_dir_block([(99, DT_REG, b"oob")])
        self.expect_corrupt(img, "entry 'oob' references out-of-range inode 99")

        # Type mismatch & invalid type.
        img = bytearray(rich)
        img[6 * BLOCK:7 * BLOCK] = pack_dir_block([(8, 99, b"child.dat")])
        self.expect_corrupt(img, "invalid type 99")

        img = bytearray(rich)
        img[6 * BLOCK:7 * BLOCK] = pack_dir_block([(8, DT_DIR, b"child.dat")])
        self.expect_corrupt(img, "mismatches inode 8 mode")

        # Hard link to regular file (both root and multi_dir link to ino 2).
        img = bytearray(rich)
        img[7 * BLOCK:8 * BLOCK] = pack_dir_block([(2, DT_REG, b"hardlink")])
        self.expect_corrupt(img, "multiply references inode 2")

        # Directory cycles: entry -> root (1), self-loop (4 -> 4), 2-node cycle (3 <-> 4), unreachable cycle (9 <-> 10).
        img = bytearray(rich)
        img[5 * BLOCK:6 * BLOCK] = pack_dir_block([(1, DT_DIR, b"to_root")])
        self.expect_corrupt(img, "directory cycle", "inode 1")

        img = bytearray(rich)
        img[5 * BLOCK:6 * BLOCK] = pack_dir_block([(4, DT_DIR, b"self")])
        self.expect_corrupt(img, "directory cycle", "inode 4")

        img = bytearray(rich)
        set_bit(img, 1, 20, 1)
        img[20 * BLOCK:21 * BLOCK] = pack_dir_block([(4, DT_DIR, b"back_to_4")])
        put_inode(img, 3, 3, pack_inode(S_IFDIR | 0o750, 3, BLOCK, 1, records=[(0, 1, 20)]))
        img[5 * BLOCK:6 * BLOCK] = pack_dir_block([(3, DT_DIR, b"to_3")])
        self.expect_corrupt(img, "directory cycle")

        img = bytearray(rich)
        set_bit(img, 2, 8, 1)  # ino 9
        set_bit(img, 2, 9, 1)  # ino 10
        set_bit(img, 1, 20, 1)
        set_bit(img, 1, 21, 1)
        img[20 * BLOCK:21 * BLOCK] = pack_dir_block([(10, DT_DIR, b"to_10")])
        img[21 * BLOCK:22 * BLOCK] = pack_dir_block([(9, DT_DIR, b"to_9")])
        put_inode(img, 3, 9, pack_inode(S_IFDIR | 0o755, 3, BLOCK, 1, records=[(0, 1, 20)]))
        put_inode(img, 3, 10, pack_inode(S_IFDIR | 0o755, 3, BLOCK, 1, records=[(0, 1, 21)]))
        self.expect_corrupt(img, "allocated but unreachable inode 9")

    def test_global_bitmap_consistency_errors(self):
        rich, _ = self.build_rich_valid_image()

        # 1. Allocated but unreachable empty regular inode (ino 9).
        img = bytearray(rich)
        set_bit(img, 2, 8, 1)
        put_inode(img, 3, 9, pack_inode(S_IFREG | 0o644, 1))
        self.expect_corrupt(img, "allocated but unreachable inode 9")

        # 2. Allocated but unreachable regular inode owning an allocated data block (blk 25).
        img = bytearray(rich)
        set_bit(img, 2, 8, 1)
        set_bit(img, 1, 25, 1)
        put_inode(img, 3, 9, pack_inode(S_IFREG | 0o644, 1, 12, 1, records=[(0, 1, 25)]))
        self.expect_corrupt(img, "allocated but unreachable inode 9")

        # 3. Allocated but unreferenced data block (leaked block 30).
        img = bytearray(rich)
        set_bit(img, 1, 30, 1)
        self.expect_corrupt(img, "allocated but unreferenced block 30")

        # 4. Inode referencing free data block (clear block 14 used by ino 8).
        img = bytearray(rich)
        set_bit(img, 1, 14, 0)
        self.expect_corrupt(img, "inode 8 references free block 14")

        # 5. Inode referencing free external extent leaf block (clear block 11 used by ino 7).
        img = bytearray(rich)
        set_bit(img, 1, 11, 0)
        self.expect_corrupt(img, "inode 7 references free block 11")

        # 6. Directory referencing inode marked free in inode bitmap (clear bit for ino 8).
        img = bytearray(rich)
        set_bit(img, 2, 7, 0)
        self.expect_corrupt(img, "directory inode 5 entry 'child.dat' references free inode 8")


if __name__ == "__main__":
    MKFS, FSCK = sys.argv[1:3]
    unittest.main(argv=sys.argv[:1], verbosity=2)
