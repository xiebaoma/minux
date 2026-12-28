"""校验单数据集 VMA 基准测试输出（宿主机或 QEMU 串口日志），汇总 ns/op 中位数与离散度。"""

import argparse
import os
from pathlib import Path
import select
from statistics import median
import subprocess
import time


FULL_BATCHES = 11
WORKLOAD_OPS = (
    ("find_gap", 4096),
    ("fault", 256),
    ("map_auto", 256),
    ("map_hint", 256),
    ("unmap", 256),
    ("split", 256),
    ("fork", 10),
)
EXPECTED_OPS = dict(WORKLOAD_OPS)
PHASES = ("dup", "destroy")
PROMPT = b"minux$ "


def parse_series(fields, batches, expected_vmas, expected_ops, line):
    if len(fields) != 3 + batches:
        raise ValueError(f"expected {3 + batches} fields, got {len(fields)}: {line}")
    size_s, name, ops_s, *raw = fields
    size = int(size_s)
    ops = int(ops_s)
    values = [int(v) for v in raw]
    if size != expected_vmas or ops != expected_ops or min(values) <= 0:
        raise ValueError(f"invalid sample values: {line}")
    return name, [v / ops for v in values]


def parse(lines, smoke):
    mode, batches = ("smoke", 1) if smoke else ("full", FULL_BATCHES)
    samples = {}
    mm_samples = {}
    header = None
    done = False

    for raw_line in lines:
        line = raw_line.strip()
        if "Kernel panic" in line:
            raise ValueError(line)
        if not line.startswith("vma_"):
            continue
        tag, *fields = line.split()
        if tag == "vma_begin" and header is None:
            if len(fields) != 6:
                raise ValueError(line)
            run, count_s, ps_s, vmas_s, span_s, seed = fields
            page_size = int(ps_s)
            vmas = int(vmas_s)
            span_pages = int(span_s)
            if run != mode or int(count_s) != batches:
                raise ValueError(f"expected {mode} log with {batches} batches, got {run} {count_s}")
            if page_size <= 0 or (page_size & (page_size - 1)) != 0 or vmas < 16 or span_pages <= vmas:
                raise ValueError(f"invalid header values: {line}")
            header = (page_size, vmas, span_pages, seed)
        elif tag == "vma_ns" and header is not None and not done:
            if len(fields) < 3 or fields[1] not in EXPECTED_OPS:
                raise ValueError(f"unknown workload: {line}")
            name, per_op = parse_series(fields, batches, header[1], EXPECTED_OPS[fields[1]], line)
            if name in samples:
                raise ValueError(f"duplicate sample: {line}")
            samples[name] = per_op
        elif tag == "vma_mm" and header is not None and not done:
            if len(fields) < 3 or fields[1] not in PHASES:
                raise ValueError(f"unknown mm phase: {line}")
            phase, per_op = parse_series(fields, batches, header[1], EXPECTED_OPS["fork"], line)
            if phase in mm_samples:
                raise ValueError(f"duplicate mm phase sample: {line}")
            mm_samples[phase] = per_op
        elif tag == "vma_end" and not fields and header is not None and not done:
            done = True
        else:
            raise ValueError(f"unexpected record: {line}")

    if not done:
        raise ValueError("missing vma_end, check the log for a crash or early exit")
    expected = {name for name, _ in WORKLOAD_OPS}
    if samples.keys() != expected:
        bad = min(samples.keys() ^ expected)
        raise ValueError(f"missing or unexpected sample: {bad}")
    if mm_samples and mm_samples.keys() != set(PHASES):
        bad = min(mm_samples.keys() ^ set(PHASES))
        raise ValueError(f"missing or unexpected mm phase sample: {bad}")
    return header, samples, mm_samples


def stats(values):
    ordered = sorted(values)
    med = median(ordered)
    lo, hi = ordered[0], ordered[-1]
    p25 = ordered[len(ordered) // 4]
    p75 = ordered[(len(ordered) * 3) // 4]
    iqr_pct = (p75 - p25) / med * 100.0
    span_pct = (hi - lo) / med * 100.0
    return med, p25, p75, lo, hi, iqr_pct, span_pct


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


def run_qemu(command, log_path, smoke, vmas):
    if not command:
        raise ValueError("--qemu requires a launch command")
    log_path.parent.mkdir(parents=True, exist_ok=True)
    output = bytearray()
    proc = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT)
    try:
        pos = read_until(proc, output, PROMPT, 0, timeout=60)
        parts = ["vma_bench"]
        if smoke:
            parts.append("--smoke")
        if vmas is not None:
            parts.extend(["--vmas", str(vmas)])
        proc.stdin.write((" ".join(parts) + "\r").encode())
        proc.stdin.flush()
        pos = read_until(proc, output, b"vma_end", pos, timeout=180 if smoke else 900)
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


def print_single(header, samples, mm_samples):
    page_size, vmas, span_pages, seed = header
    print(f"vmas={vmas} span_pages={span_pages} page_bytes={page_size} seed=0x{seed}")
    print("workload median_ns p25_ns p75_ns min_ns max_ns iqr_pct span_pct")
    for name, _ in WORKLOAD_OPS:
        med, p25, p75, lo, hi, iqr_pct, span_pct = stats(samples[name])
        print(name, f"{med:.3f}", f"{p25:.3f}", f"{p75:.3f}",
              f"{lo:.3f}", f"{hi:.3f}", f"{iqr_pct:.1f}%", f"{span_pct:.1f}%")
    for phase in PHASES:
        if phase in mm_samples:
            med, p25, p75, lo, hi, iqr_pct, span_pct = stats(mm_samples[phase])
            print(f"mm_{phase}", f"{med:.3f}", f"{p25:.3f}", f"{p75:.3f}",
                  f"{lo:.3f}", f"{hi:.3f}", f"{iqr_pct:.1f}%", f"{span_pct:.1f}%")


def print_compare(base_log, opt_log):
    h_a, s_a, m_a = parse(base_log.read_text(errors="replace").splitlines(), False)
    h_b, s_b, m_b = parse(opt_log.read_text(errors="replace").splitlines(), False)
    if h_a[1:] != h_b[1:]:
        raise ValueError(f"dataset mismatch: {h_a[1:]} vs {h_b[1:]}")
    print(f"vmas={h_a[1]} span_pages={h_a[2]} seed=0x{h_a[3]} page_bytes={h_a[0]}/{h_b[0]}")
    print("workload base_median_ns opt_median_ns speedup base_iqr_pct opt_iqr_pct")
    for name, _ in WORKLOAD_OPS:
        ma, _, _, _, _, ia, _ = stats(s_a[name])
        mb, _, _, _, _, ib, _ = stats(s_b[name])
        print(name, f"{ma:.3f}", f"{mb:.3f}", f"{ma / mb:.2f}x", f"{ia:.1f}%", f"{ib:.1f}%")
    for phase in PHASES:
        if phase in m_a and phase in m_b:
            ma, _, _, _, _, ia, _ = stats(m_a[phase])
            mb, _, _, _, _, ib, _ = stats(m_b[phase])
            print(f"mm_{phase}", f"{ma:.3f}", f"{mb:.3f}", f"{ma / mb:.2f}x",
                  f"{ia:.1f}%", f"{ib:.1f}%")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--smoke", action="store_true", help="只校验单批冒烟日志")
    parser.add_argument("--vmas", type=int, help="覆盖运行时的 VMA 数量（默认 32768）")
    parser.add_argument("--compare", type=Path, help="与另一份同数据集正式日志对比加速比")
    parser.add_argument("--qemu", nargs=argparse.REMAINDER,
                        help="启动 QEMU 并在 minux$ 下自动运行 vma_bench 与 poweroff")
    args = parser.parse_args()
    try:
        if args.compare is not None:
            print_compare(args.log, args.compare)
            return
        if args.qemu is not None:
            run_qemu(args.qemu, args.log, args.smoke, args.vmas)
        lines = args.log.read_text(errors="replace").splitlines()
        header, samples, mm_samples = parse(lines, args.smoke)
    except (OSError, ValueError) as error:
        parser.exit(1, f"{args.log}: {error}\n")

    if args.smoke:
        extra = f", +{len(mm_samples)} mm phases" if mm_samples else ""
        print(f"VMA smoke passed: vmas={header[1]} span_pages={header[2]} "
              f"page_bytes={header[0]} ({len(samples)} workloads{extra}), {args.log}")
        return

    print_single(header, samples, mm_samples)


if __name__ == "__main__":
    main()
