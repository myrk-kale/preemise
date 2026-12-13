"""Paired wall-time measurements. Run each sample in a fresh interpreter."""

import argparse
import json
import os
import statistics
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

TASKS = 256
WORKERS = 4
CASES = ("increments", "calls", "outside", "short", "wait", "cpu")
MODES = ("native", "pool", "preemise")


def process(value: int) -> int:
    return value + 1


def increments(n: int) -> int:
    value = 0
    for _ in range(n):
        value += 1
    return value


def calls(n: int) -> int:
    value = 0
    while value < n:
        value = process(value)
    return value


def sample(mode: str, case: str) -> float:
    if sys._is_gil_enabled():
        raise RuntimeError("use a free-threaded interpreter for both participants")
    thread: type[threading.Thread | preemise.Thread]
    if mode == "preemise":
        import preemise

        preemise.configure(workers=WORKERS)
        thread = preemise.Thread
    else:
        thread = threading.Thread

    if case in ("increments", "calls", "outside"):
        operation = calls if case == "calls" else increments
        n = 500_000 if case == "calls" else 1_000_000
        samples = []

        def measure():
            for _ in range(6):
                start = time.perf_counter_ns()
                result = operation(n)
                elapsed = time.perf_counter_ns() - start
                assert result == n
                samples.append(elapsed)

        t = thread(target=None if case == "outside" else measure)
        t.start()
        t.join()
        if case == "outside":
            measure()
        assert len(samples) == 6
        return statistics.median(samples[1:]) / 1e6

    count, iterations = (100, 400_000) if case == "cpu" else (TASKS, 2000)
    results = [0] * count

    def task(index: int) -> None:
        if case == "wait":
            # The stdlib call: Preemise parks the task in the native layer.
            time.sleep(0.005)
        results[index] = increments(iterations)

    start = time.perf_counter_ns()
    if mode == "pool":
        with ThreadPoolExecutor(max_workers=WORKERS) as pool:
            list(pool.map(task, range(count)))
    else:
        tasks = [thread(target=task, args=(i,)) for i in range(count)]
        for t in tasks:
            t.start()
        for t in tasks:
            t.join()
        if mode == "preemise":
            preemise.shutdown()
    elapsed = time.perf_counter_ns() - start
    assert results == [iterations] * count
    if case == "cpu" and mode == "preemise":
        assert preemise.stats()["preemptions"] > 0
    return elapsed / 1e6


def compare(baseline: str, candidate: str, rounds: int) -> None:
    for executable in (baseline, candidate):
        subprocess.run(
            [
                executable,
                "-c",
                "import sys,os; print(sys.version,os.process_cpu_count(),'CPUs', flush=True)",
            ],
            check=True,
        )
    for case in CASES:
        modes = MODES if case in ("short", "wait", "cpu") else ("native", "preemise")
        data: dict[str, list[float]] = {m: [] for m in modes}
        for i in range(rounds):
            for mode in modes if i % 2 == 0 else reversed(modes):
                exe = candidate if mode == "preemise" else baseline
                output = subprocess.check_output(
                    [exe, str(Path(__file__).resolve()), "--sample", mode, case],
                    text=True,
                    timeout=20,
                    env={**os.environ, "PYTHONHASHSEED": "1"},
                )
                data[mode].append(float(output))
        medians = {m: round(statistics.median(values), 3) for m, values in data.items()}
        wins = sum(a < b for a, b in zip(data["preemise"], data["native"], strict=True))
        print(
            json.dumps(
                {"case": case, "median_ms": medians, "wins": wins, "samples_ms": data}
            ),
            flush=True,
        )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", default=sys.executable)
    parser.add_argument("--candidate", default=sys.executable)
    parser.add_argument("--rounds", type=int, default=7)
    parser.add_argument("--sample", nargs=2, help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.sample:
        print(round(sample(*args.sample), 3))
    else:
        compare(args.baseline, args.candidate, args.rounds)
