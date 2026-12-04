"""Create the single-group ext2 boot disk used by the Windows launcher."""

import argparse
import os
from pathlib import Path
from struct import pack_into
import tempfile
import uuid


BLOCK_SIZE = 1024
BLOCKS = 2048
BLOCKS_PER_GROUP = BLOCK_SIZE * 8
INODES = 128
INODE_SIZE = 256
FIRST_INODE = 11
FIRST_BLOCK = 1
GROUP_DESC = 2
BLOCK_BITMAP = 3
INODE_BITMAP = 4
INODE_TABLE = 5
ROOT_BLOCK = INODE_TABLE + INODES * INODE_SIZE // BLOCK_SIZE
BIN_BLOCK = ROOT_BLOCK + 1
RECOVERY_BLOCK = BIN_BLOCK + 1
ROOT_INODE, BIN_INODE, RECOVERY_INODE, CHILD_INODE = 2, 11, 12, 13
TYPE_FILE, TYPE_DIR = 1, 2


def write_bitmap(image, block, allocated, capacity):
    # Allocated entries are contiguous. Bits past the group are also reserved.
    bits = (1 << allocated) - 1
    bits |= ((1 << BLOCKS_PER_GROUP) - 1) ^ ((1 << capacity) - 1)
    start = block * BLOCK_SIZE
    image[start:start + BLOCK_SIZE] = bits.to_bytes(BLOCK_SIZE, 'little')


def write_inode(image, ino, mode, size, links, blocks):
    start = INODE_TABLE * BLOCK_SIZE + (ino - 1) * INODE_SIZE
    pack_into('<H2xI', image, start, mode, size)
    pack_into('<HI', image, start + 26, links, len(blocks) * (BLOCK_SIZE // 512))
    for index, block in enumerate(blocks):
        pack_into('<I', image, start + 40 + 4 * index, block)


def write_directory(image, block, entries):
    offset = block * BLOCK_SIZE
    end = offset + BLOCK_SIZE
    for index, (ino, file_type, name) in enumerate(entries):
        length = (8 + len(name) + 3) & ~3
        if index == len(entries) - 1:
            length = end - offset
        pack_into('<IHBB', image, offset, ino, length, len(name), file_type)
        image[offset + 8:offset + 8 + len(name)] = name
        offset += length


def make_image(child):
    child_count = (len(child) + BLOCK_SIZE - 1) // BLOCK_SIZE
    if not 1 <= child_count <= 12:
        raise ValueError('boot child ELF must fit in the 12 direct ext2 blocks')

    child_start = RECOVERY_BLOCK + 1
    child_blocks = range(child_start, child_start + child_count)
    allocated_blocks = child_blocks.stop - FIRST_BLOCK
    free_blocks = BLOCKS - FIRST_BLOCK - allocated_blocks
    free_inodes = INODES - CHILD_INODE
    image = bytearray(BLOCKS * BLOCK_SIZE)

    # Superblock with 1 KiB blocks, revision 1 and only the filetype feature.
    pack_into('<11I', image, BLOCK_SIZE, INODES, BLOCKS, 0, free_blocks, free_inodes,
              FIRST_BLOCK, 0, 0, BLOCKS_PER_GROUP, BLOCKS_PER_GROUP, INODES)
    pack_into('<4H', image, BLOCK_SIZE + 54, 0xFFFF, 0xEF53, 1, 1)
    pack_into('<IHHIHHIII', image, BLOCK_SIZE + 76, 1, 0, 0, FIRST_INODE,
              INODE_SIZE, 0, 0, 2, 0)
    image[BLOCK_SIZE + 104:BLOCK_SIZE + 120] = uuid.uuid4().bytes

    pack_into('<IIIHHH', image, GROUP_DESC * BLOCK_SIZE, BLOCK_BITMAP, INODE_BITMAP,
              INODE_TABLE, free_blocks, free_inodes, 3)
    write_bitmap(image, BLOCK_BITMAP, allocated_blocks, BLOCKS - FIRST_BLOCK)
    write_bitmap(image, INODE_BITMAP, CHILD_INODE, INODES)

    write_inode(image, ROOT_INODE, 0o40755, BLOCK_SIZE, 4, [ROOT_BLOCK])
    write_inode(image, BIN_INODE, 0o40755, BLOCK_SIZE, 2, [BIN_BLOCK])
    write_inode(image, RECOVERY_INODE, 0o40700, BLOCK_SIZE, 2, [RECOVERY_BLOCK])
    write_inode(image, CHILD_INODE, 0o100755, len(child), 1, child_blocks)
    write_directory(image, ROOT_BLOCK, [
        (ROOT_INODE, TYPE_DIR, b'.'), (ROOT_INODE, TYPE_DIR, b'..'),
        (BIN_INODE, TYPE_DIR, b'bin'), (RECOVERY_INODE, TYPE_DIR, b'lost+found'),
    ])
    write_directory(image, BIN_BLOCK, [
        (BIN_INODE, TYPE_DIR, b'.'), (ROOT_INODE, TYPE_DIR, b'..'),
        (CHILD_INODE, TYPE_FILE, b'child'),
    ])
    write_directory(image, RECOVERY_BLOCK, [
        (RECOVERY_INODE, TYPE_DIR, b'.'), (ROOT_INODE, TYPE_DIR, b'..'),
    ])
    start = child_start * BLOCK_SIZE
    image[start:start + len(child)] = child
    return image


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    parser.add_argument('child', type=Path)
    args = parser.parse_args()
    if args.output.is_file():
        return

    args.output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output.parent) as work:
        staged = Path(work) / 'disk.ext2'
        staged.write_bytes(make_image(args.child.read_bytes()))
        try:
            os.link(staged, args.output)
        except FileExistsError:
            if not args.output.is_file():
                raise


if __name__ == '__main__':
    main()
