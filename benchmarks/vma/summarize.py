"""校验 VMA 基准测试输出（宿主机或 QEMU 串口日志），汇总每项操作的 ns/op 中位数与范围。"""

import argparse
import os
from pathlib import Path
import select
from statistics import median
import subprocess
import time


FULL_BATCHES = 11
SIZES = (16, 64, 256, 1024, 4096)
WORKLOAD_OPS = (
    ("find_gap", 4096),
    ("fault", 64),
    ("map_auto", 64),
    ("map_hint", 64),
    ("unmap", 64),
    ("split", 64),
    ("fork", 16),
)
EXPECTED_OPS = dict(WORKLOAD_OPS)
PHASES = ("dup", "destroy")
PROMPT = b"minux$ "


def parse_series(fields, batches, expected_ops, line):
    if len(fields) != 3 + batches:
        raise ValueError(f"expected {3 + batches} fields, got {len(fields)}: {line}")
    size_s, name, ops_s, *raw = fields
    size = int(size_s)
    ops = int(ops_s)
    values = [int(v) for v in raw]
    if size not in SIZES or ops != expected_ops or min(values) <= 0:
        raise ValueError(f"invalid sample values: {line}")
    return (size, name), [v / ops for v in values]


def parse(lines, smoke):
    mode, batches = ("smoke", 1) if smoke else ("full", FULL_BATCHES)
    samples = {}
    mm_samples = {}
    page_size = None
    done = False

    for raw_line in lines:
        line = raw_line.strip()
        if "Kernel panic" in line:
            raise ValueError(line)
        if not line.startswith("vma_"):
            continue
        tag, *fields = line.split()
        if tag == "vma_begin" and page_size is None:
            if len(fields) != 3:
                raise ValueError(line)
            run, count_s, ps_s = fields
            if run != mode or int(count_s) != batches:
                raise ValueError(f"expected {mode} log with {batches} batches, got {run} {count_s}")
            page_size = int(ps_s)
            if page_size <= 0 or (page_size & (page_size - 1)) != 0:
                raise ValueError(f"invalid page size: {line}")
        elif tag == "vma_ns" and page_size is not None and not done:
            if len(fields) < 3 or fields[1] not in EXPECTED_OPS:
                raise ValueError(f"unknown workload: {line}")
            key, per_op = parse_series(fields, batches, EXPECTED_OPS[fields[1]], line)
            if key in samples:
                raise ValueError(f"duplicate sample: {line}")
            samples[key] = per_op
        elif tag == "vma_mm" and page_size is not None and not done:
            if len(fields) < 3 or fields[1] not in PHASES:
                raise ValueError(f"unknown mm phase: {line}")
            key, per_op = parse_series(fields, batches, EXPECTED_OPS["fork"], line)
            if key in mm_samples:
                raise ValueError(f"duplicate mm phase sample: {line}")
            mm_samples[key] = per_op
        elif tag == "vma_end" and not fields and page_size is not None and not done:
            done = True
        else:
            raise ValueError(f"unexpected record: {line}")

    if not done:
        raise ValueError("missing vma_end, check the log for a crash or early exit")
    expected = {(n, name) for n in SIZES for name, _ in WORKLOAD_OPS}
    if samples.keys() != expected:
        bad = min(samples.keys() ^ expected)
        raise ValueError(f"missing or unexpected sample: {bad}")
    if mm_samples:
        expected_mm = {(n, phase) for n in SIZES for phase in PHASES}
        if mm_samples.keys() != expected_mm:
            bad = min(mm_samples.keys() ^ expected_mm)
            raise ValueError(f"missing or unexpected mm phase sample: {bad}")
    return page_size, samples, mm_samples


def read_until(proc, output, marker, start, timeout):
    deadline = time.monotonic() + timeout
    while output.find(marker, start) < 0:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise ValueError(f"timed out waiting for {marker!r}")
        if not select.select([proc.stdout], [], [], remaining)[0]:
            continue
        chunk = os.read(proc.stdout.fileno(), 8192)
        if not chunk:
            raise ValueError(f"QEMU exited early ({proc.poll()}) while waiting for {marker!r}")
        output.extend(chunk)
        if b"Kernel panic" in output:
            raise ValueError("kernel panic detected in QEMU serial output")
    return output.find(marker, start) + len(marker)


def run_qemu(command, log_path, smoke):
    if not command:
        raise ValueError("--qemu requires a launch command")
    log_path.parent.mkdir(parents=True, exist_ok=True)
    output = bytearray()
    proc = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT)
    try:
        pos = read_until(proc, output, PROMPT, 0, timeout=60)
        bench_cmd = b"vma_bench --smoke\r" if smoke else b"vma_bench\r"
        proc.stdin.write(bench_cmd)
        proc.stdin.flush()
        pos = read_until(proc, output, b"vma_end", pos, timeout=120 if smoke else 600)
        read_until(proc, output, PROMPT, pos, timeout=30)
        proc.stdin.write(b"poweroff\r")
        proc.stdin.flush()
        deadline = time.monotonic() + 30
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise ValueError("timed out waiting for QEMU poweroff")
            if select.select([proc.stdout], [], [], remaining)[0]:
                chunk = os.read(proc.stdout.fileno(), 8192)
                if not chunk:
                    break
                output.extend(chunk)
            elif proc.poll() is not None:
                break
        status = proc.wait(timeout=5)
        if status != 0:
            raise ValueError(f"QEMU exited with status {status}")
    finally:
        log_path.write_bytes(bytes(output))
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--smoke", action="store_true", help="只校验单批冒烟日志")
    parser.add_argument("--qemu", nargs=argparse.REMAINDER,
                        help="启动 QEMU 并在 minux$ 下自动运行 vma_bench 与 poweroff")
    args = parser.parse_args()
    try:
        if args.qemu is not None:
            run_qemu(args.qemu, args.log, args.smoke)
        lines = args.log.read_text(errors="replace").splitlines()
        page_size, samples, mm_samples = parse(lines, args.smoke)
    except (OSError, ValueError) as error:
        parser.exit(1, f"{args.log}: {error}\n")

    if args.smoke:
        extra = f", +{len(mm_samples)} mm phases" if mm_samples else ""
        print(f"VMA smoke passed: {len(samples)} series{extra}, page_bytes={page_size}, {args.log}")
        return

    print("page_bytes", page_size)
    print("vmas workload median_ns_per_op min_ns_per_op max_ns_per_op")
    for n in SIZES:
        for name, _ in WORKLOAD_OPS:
            values = samples[n, name]
            print(n, name, f"{median(values):.3f}", f"{min(values):.3f}", f"{max(values):.3f}")
        for phase in PHASES:
            if (n, phase) in mm_samples:
                values = mm_samples[n, phase]
                print(n, f"mm_{phase}", f"{median(values):.3f}",
                      f"{min(values):.3f}", f"{max(values):.3f}")


if __name__ == "__main__":
    main()
