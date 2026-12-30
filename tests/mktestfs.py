"""Build a second ramfs archive for the RISC-V cross-mount tests."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def probe_pattern():
    return bytes((i * 17 + i // 1024) & 255 for i in range(17 * 1024 + 37))


def build(output, child):
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        root = Path(tmp)
        members = ["bin", "share", "share/probe", "share/many"]
        for name in members:
            (root / name).mkdir()
        shutil.copy(child, root / "bin/child")
        pattern = root / "share/probe/pattern"
        pattern.write_bytes(probe_pattern())
        pattern.chmod(0o644)
        members.extend(["bin/child", "share/probe/pattern"])
        for i in range(36):
            name = f"share/many/entry-{i:02d}-multi-block-dir"
            (root / name).touch()
            members.append(name)
        archive = root / "testfs.cpio"
        with archive.open("wb") as stream:
            subprocess.run(["cpio", "-o", "-H", "newc"], cwd=root,
                           input="".join(name + "\n" for name in members),
                           text=True, stdout=stream, check=True)
        archive.replace(output)


if __name__ == "__main__":
    build(Path(sys.argv[1]), Path(sys.argv[2]))
