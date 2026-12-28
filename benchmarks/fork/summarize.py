"""从一次 QEMU 串口输出汇总 fork 创建、退出和内核阶段的单轮中位耗时。"""

import sys
from pathlib import Path
from statistics import median


def fixed(lines):
    batches = {}
    for line in lines:
        if line.startswith("batch_ns "):
            size, writes, *times = map(int, line.split()[1:])
            if len(times) != 11 or min(times) <= 0 or (size, writes, 1) in batches:
                raise ValueError(line)
            for batch, ns in enumerate(times, 1):
                batches[size, writes, batch] = ns
    return batches


def fresh(lines, profile):
    batches = {}
    key = None
    for line in lines:
        if line.startswith("fresh "):
            if key is not None:
                raise ValueError("incomplete batch")
            key = tuple(map(int, line.split()[1:]))
            samples = []
        elif key is not None and "fork_mm " in line:
            phase, *fields = line.split("fork_mm ")[1].split()
            pid, ns, *counts = map(int, fields)
            if len(counts) != 5 or ns <= 0:
                raise ValueError(line)
            if phase == "dup" and (not samples or len(samples[-1]) == 5):
                samples.append([pid, ns, counts])
            elif phase == "destroy" and samples and samples[-1][0] == pid:
                samples[-1].extend([ns, counts])
            else:
                raise ValueError(line)
        elif key is not None and line.startswith("elapsed_ns "):
            first, repeat = map(int, line.split()[1:])
            if samples and (len(samples) != 11 or any(len(s) != 5 for s in samples)):
                raise ValueError((key, len(samples)))
            if bool(samples) != profile:
                key = None
                continue
            if first <= 0 or repeat <= 0 or key in batches:
                raise ValueError(key)
            batches[key] = samples if profile else (first, repeat)
            key = None
    if key is not None:
        raise ValueError("missing elapsed_ns")
    return batches


def summarize(lines):
    fixed_times = fixed(lines)
    fresh_times = fresh(lines, False)
    phases = fresh(lines, True)
    sizes = (16, 64, 256, 1024)
    keys = {(mib, writes, batch) for mib in sizes
            for writes in (0, 1024) for batch in range(12)}
    if phases.keys() != keys or fresh_times.keys() != keys or fixed_times.keys() != {
            key for key in keys if key[2]}:
        raise ValueError("expected --fixed, --fresh and --profile in one log")

    print("MiB written fixed_ms first_ms repeat_ms first_dup_ms first_destroy_ms "
          "repeat_dup_ms repeat_destroy_ms")
    counters = {}
    for mib in sizes:
        for writes in (0, 1024):
            batches = []
            for batch in range(1, 12):
                key = mib, writes, batch
                first, repeat = fresh_times[key]
                initial, *rest = phases[key]
                batches.append((fixed_times[key] / 10, first, repeat / 10,
                                initial[1], initial[3],
                                sum(s[1] for s in rest) / 10,
                                sum(s[3] for s in rest) / 10))
                # 写保护前的可写叶项数可能随轮次变化，表中只比较前四项。
                for _, _, dup, _, destroy in phases[key]:
                    values = (*dup[:4], *destroy[:4])
                    if counters.setdefault((mib, writes), values) != values:
                        raise ValueError(f"page table counters changed in {key}")
            print(mib, writes, *(f"{median(col) / 1e6:.4f}" for col in zip(*batches)))

    print("MiB written dup_slots dup_present allocated gets "
          "destroy_slots destroy_present freed puts")
    for key, counts in counters.items():
        print(*key, *counts)


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("usage: summarize.py run.log")
    summarize(Path(sys.argv[1]).read_text(errors="replace").splitlines())
