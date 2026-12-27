"""合并 fork_cow_bench 的整轮计时和 getrusage 阶段记录。"""


import csv
import sys
from pathlib import Path


def lines(path):
    return Path(path).read_text(errors="replace").splitlines()


def fixed(path):
    batches = {}
    for line in lines(path):
        if line.startswith("batch_ns "):
            size, writes, *times = map(int, line.split()[1:])
            if len(times) != 11 or min(times) <= 0 or (size, writes, 1) in batches:
                raise ValueError(line)
            for batch, ns in enumerate(times, 1):
                batches[size, writes, batch] = ns
    return batches


def fresh(path, profile):
    batches = {}
    key = None
    for line in lines(path):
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


def collect(plain_log, profile_log=None):
    fixed_times = fixed(plain_log)
    fresh_times = fresh(plain_log, False)
    phases = fresh(profile_log or plain_log, True)
    keys = {(mib, writes, batch) for mib in (16, 64, 256, 1024)
            for writes in (0, 1024) for batch in range(12)}
    if phases.keys() != keys or fresh_times.keys() != keys or fixed_times.keys() != {
            key for key in keys if key[2]}:
        raise ValueError("expected 4 sizes × 2 workloads × 11 batches and fresh warmups")

    yield ["MiB", "written", "batch", "fixed_ns", "first_ns", "repeat_ns",
           "first_dup_ns", "first_destroy_ns", "repeat_dup_ns", "repeat_destroy_ns",
           "dup_slots", "dup_present", "allocated", "gets", "first_writable",
           "repeat_writable", "destroy_slots", "destroy_present", "freed", "puts"]
    for key in sorted(fixed_times):
        samples = phases[key]
        _, dup, create, destroy, release = samples[0]
        # 同一批只合并计数一致的轮次。父映射首次写保护后，可写页数会变化。
        writable = samples[1][2][-1]
        for _, _, d, _, r in samples[1:]:
            if d != create[:-1] + [writable] or r != release:
                raise ValueError(f"counters changed within batch {key}")
        if release[-1] != 0:
            raise ValueError(f"unexpected writable count at exit {key}")
        yield [*key, fixed_times[key], *fresh_times[key], dup, destroy,
               sum(s[1] for s in samples[1:]), sum(s[3] for s in samples[1:]),
               *create, writable, *release[:-1]]


if __name__ == "__main__":
    if len(sys.argv) not in (2, 3):
        sys.exit("usage: fork_baseline.py run.log [profile.log]")
    rows = list(collect(*sys.argv[1:]))
    csv.writer(sys.stdout, lineterminator="\n").writerows(rows)
