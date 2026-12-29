"""校验单数据集 VFS dentry 基准测试输出（宿主机或 QEMU 串口日志），汇总耗时中位数、离散度与内存开销。"""

import argparse
import os
from pathlib import Path
import select
from statistics import median
import subprocess
import time


FULL_BATCHES = 11
WORKLOAD_OPS = (
    ("lookup_flat", 2048),
    ("lookup_tree", 2048),
    ("open_close", 1024),
    ("lookup_miss", 512),
    ("create", 256),
    ("unlink", 256),
    ("rename", 256),
    ("readdir", 4),
)
EXPECTED_OPS = dict(WORKLOAD_OPS)
PROMPT = b"minux$ "


def parse_series(fields, batches, expected_dentries, expected_ops, line):
    if len(fields) != 3 + batches:
        raise ValueError(f"expected {3 + batches} fields, got {len(fields)}: {line}")
    size_s, name, ops_s, *raw = fields
    size = int(size_s)
    ops = int(ops_s)
    values = [int(v) for v in raw]
    if size != expected_dentries or ops != expected_ops or min(values) <= 0:
        raise ValueError(f"invalid sample values: {line}")
    return name, [v / ops for v in values]


def parse(lines, smoke):
    mode, batches = ("smoke", 1) if smoke else ("full", FULL_BATCHES)
    samples = {}
    mem_info = None
    lifecycle = None
    header = None
    done = False

    for raw_line in lines:
        line = raw_line.strip()
        if "Kernel panic" in line:
            raise ValueError(line)
        if not line.startswith("dentry_"):
            continue
        tag, *fields = line.split()
        if tag == "dentry_begin" and header is None:
            if len(fields) != 7:
                raise ValueError(line)
            run, count_s, dentries_s, flat_s, dirs_s, heap_s, seed = fields
            dentries = int(dentries_s)
            flat_entries = int(flat_s)
            tree_dirs = int(dirs_s)
            heap_names = int(heap_s)
            if run != mode or int(count_s) != batches:
                raise ValueError(f"expected {mode} log with {batches} batches, got {run} {count_s}")
            if dentries < 64 or flat_entries <= 0 or flat_entries >= dentries or tree_dirs <= 0:
                raise ValueError(f"invalid header values: {line}")
            header = (dentries, flat_entries, tree_dirs, heap_names, seed)
        elif tag == "dentry_ns" and header is not None and not done:
            if len(fields) < 3 or fields[1] not in EXPECTED_OPS:
                raise ValueError(f"unknown workload: {line}")
            name, per_op = parse_series(fields, batches, header[0], EXPECTED_OPS[fields[1]], line)
            if name in samples:
                raise ValueError(f"duplicate sample: {line}")
            samples[name] = per_op
        elif tag == "dentry_mem" and header is not None and not done and mem_info is None and lifecycle is None:
            if len(fields) != 7:
                raise ValueError(f"invalid dentry_mem record: {line}")
            size, total_kb, free_before, free_loaded, free_after, build_ns, teardown_ns = (
                int(v) for v in fields
            )
            if size != header[0] or total_kb <= 0 or build_ns <= 0 or teardown_ns <= 0:
                raise ValueError(f"invalid dentry_mem values: {line}")
            mem_info = {
                "total_kb": total_kb,
                "free_before_kb": free_before,
                "free_loaded_kb": free_loaded,
                "free_after_kb": free_after,
                "dataset_kb": free_before - free_loaded,
                "retained_kb": free_before - free_after,
                "peak_used_kb": total_kb - free_loaded,
            }
            lifecycle = (build_ns, teardown_ns)
        elif tag == "dentry_lifecycle" and header is not None and not done and lifecycle is None and mem_info is None:
            if len(fields) != 3:
                raise ValueError(f"invalid dentry_lifecycle record: {line}")
            size, build_ns, teardown_ns = (int(v) for v in fields)
            if size != header[0] or build_ns <= 0 or teardown_ns <= 0:
                raise ValueError(f"invalid dentry_lifecycle values: {line}")
            lifecycle = (build_ns, teardown_ns)
        elif tag == "dentry_end" and not fields and header is not None and not done:
            done = True
        else:
            raise ValueError(f"unexpected record: {line}")

    if not done:
        raise ValueError("missing dentry_end, check the log for a crash or early exit")
    expected = {name for name, _ in WORKLOAD_OPS}
    if samples.keys() != expected:
        bad = min(samples.keys() ^ expected)
        raise ValueError(f"missing or unexpected sample: {bad}")
    if lifecycle is None:
        raise ValueError("missing dentry_mem or dentry_lifecycle record")
    return header, samples, mem_info, lifecycle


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


def run_qemu(command, log_path, smoke, dentries):
    if not command:
        raise ValueError("--qemu requires a launch command")
    log_path.parent.mkdir(parents=True, exist_ok=True)
    output = bytearray()
    proc = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT)
    try:
        pos = read_until(proc, output, PROMPT, 0, timeout=60)
        parts = ["dentry_bench"]
        if smoke:
            parts.append("--smoke")
        if dentries is not None:
            parts.extend(["--dentries", str(dentries)])
        proc.stdin.write((" ".join(parts) + "\r").encode())
        proc.stdin.flush()
        pos = read_until(proc, output, b"dentry_end", pos, timeout=180 if smoke else 900)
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


def print_single(header, samples, mem_info, lifecycle):
    dentries, flat_entries, tree_dirs, heap_names, seed = header
    build_ns, teardown_ns = lifecycle
    print(f"dentries={dentries} flat_entries={flat_entries} tree_dirs={tree_dirs} "
          f"heap_names={heap_names} seed=0x{seed}")
    print("workload median_ns p25_ns p75_ns min_ns max_ns iqr_pct span_pct")
    for name, _ in WORKLOAD_OPS:
        med, p25, p75, lo, hi, iqr_pct, span_pct = stats(samples[name])
        print(name, f"{med:.3f}", f"{p25:.3f}", f"{p75:.3f}",
              f"{lo:.3f}", f"{hi:.3f}", f"{iqr_pct:.1f}%", f"{span_pct:.1f}%")
    print(f"lifecycle build_ms={build_ns / 1e6:.3f} ({build_ns / dentries:.1f} ns/entry) "
          f"teardown_ms={teardown_ns / 1e6:.3f}")
    if mem_info is not None:
        per_entry_b = mem_info["dataset_kb"] * 1024.0 / dentries
        print(f"memory total_kb={mem_info['total_kb']} "
              f"free_before_kb={mem_info['free_before_kb']} "
              f"free_loaded_kb={mem_info['free_loaded_kb']} "
              f"free_after_kb={mem_info['free_after_kb']} "
              f"dataset_kb={mem_info['dataset_kb']} ({per_entry_b:.1f} B/entry) "
              f"retained_kb={mem_info['retained_kb']}")


def print_compare(base_log, opt_log):
    h_a, s_a, m_a, l_a = parse(base_log.read_text(errors="replace").splitlines(), False)
    h_b, s_b, m_b, l_b = parse(opt_log.read_text(errors="replace").splitlines(), False)
    if h_a != h_b:
        raise ValueError(f"dataset mismatch: {h_a} vs {h_b}")
    dentries, flat_entries, tree_dirs, heap_names, seed = h_a
    print(f"dentries={dentries} flat_entries={flat_entries} tree_dirs={tree_dirs} "
          f"heap_names={heap_names} seed=0x{seed}")
    print("workload base_median_ns opt_median_ns speedup base_iqr_pct opt_iqr_pct")
    for name, _ in WORKLOAD_OPS:
        ma, _, _, _, _, ia, _ = stats(s_a[name])
        mb, _, _, _, _, ib, _ = stats(s_b[name])
        print(name, f"{ma:.3f}", f"{mb:.3f}", f"{ma / mb:.2f}x", f"{ia:.1f}%", f"{ib:.1f}%")
    print(f"build_ms {l_a[0] / 1e6:.3f} -> {l_b[0] / 1e6:.3f} ({l_a[0] / l_b[0]:.2f}x) | "
          f"teardown_ms {l_a[1] / 1e6:.3f} -> {l_b[1] / 1e6:.3f} ({l_a[1] / l_b[1]:.2f}x)")
    if m_a is not None and m_b is not None:
        static_delta_kb = m_a["free_before_kb"] - m_b["free_before_kb"]
        dataset_delta_kb = m_b["dataset_kb"] - m_a["dataset_kb"]
        peak_overhead_kb = m_a["free_loaded_kb"] - m_b["free_loaded_kb"]
        extra_b_per_entry = peak_overhead_kb * 1024.0 / dentries
        print("memory_metric base_kb opt_kb delta_kb")
        print(f"free_before_kb {m_a['free_before_kb']} {m_b['free_before_kb']} "
              f"{-static_delta_kb:+d} (boot/static overhead: {static_delta_kb:+d} kB)")
        print(f"dataset_kb {m_a['dataset_kb']} {m_b['dataset_kb']} {dataset_delta_kb:+d}")
        print(f"free_loaded_kb {m_a['free_loaded_kb']} {m_b['free_loaded_kb']} "
              f"{-peak_overhead_kb:+d} (peak extra RAM: {peak_overhead_kb:+d} kB, "
              f"{extra_b_per_entry:+.1f} B/dentry)")
        print(f"retained_kb {m_a['retained_kb']} {m_b['retained_kb']} "
              f"{m_b['retained_kb'] - m_a['retained_kb']:+d}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--smoke", action="store_true", help="只校验单批冒烟日志")
    parser.add_argument("--dentries", type=int, help="覆盖运行时的目录项总数（默认 65536）")
    parser.add_argument("--compare", type=Path, help="与另一份同数据集正式日志对比加速比与内存开销")
    parser.add_argument("--qemu", nargs=argparse.REMAINDER,
                        help="启动 QEMU 并在 minux$ 下自动运行 dentry_bench 与 poweroff")
    args = parser.parse_args()
    try:
        if args.compare is not None:
            print_compare(args.log, args.compare)
            return
        if args.qemu is not None:
            run_qemu(args.qemu, args.log, args.smoke, args.dentries)
        lines = args.log.read_text(errors="replace").splitlines()
        header, samples, mem_info, lifecycle = parse(lines, args.smoke)
    except (OSError, ValueError) as error:
        parser.exit(1, f"{args.log}: {error}\n")

    if args.smoke:
        mem_note = (
            f", dataset={mem_info['dataset_kb']} kB"
            if mem_info is not None else ""
        )
        print(f"Dentry smoke passed: dentries={header[0]} flat={header[1]} "
              f"tree_dirs={header[2]} heap_names={header[3]} "
              f"({len(samples)} workloads{mem_note}), {args.log}")
        return

    print_single(header, samples, mem_info, lifecycle)


if __name__ == "__main__":
    main()
