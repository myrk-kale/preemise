"""Cost of running code in the Preemise evaluator, without any switch.

Each sample runs one workload in a fresh interpreter, either through the
default CPython evaluator or inside ``_native.dispatch`` with an uncontended
worker, so the monitor never requests a preemption. The two modes of a pair
share a hash seed. Running both evaluators in one process makes them share
adaptive bytecode and allocator state, which skews the comparison, and a
whole process can land in a slow mode with either evaluator, so the result
is the median over many processes.
"""

from __future__ import annotations

import json
import os
import statistics
import subprocess
import sys
import time
from collections.abc import Callable
from pathlib import Path

from preemise import _native


def increments() -> int:
    value = 0
    for _ in range(2_000_000):
        value += 1
    return value


def add(a: int, b: int) -> int:
    return a + b


def calls() -> int:
    value = 0
    i = 0
    while i < 500_000:
        value = add(value, i)
        i += 1
    return value


def floats() -> float:
    x, y, vx, vy = 0.0, 1.0, 0.5, 0.0
    for _ in range(400_000):
        r = (x * x + y * y) ** 0.5
        ax, ay = -x / (r * r * r), -y / (r * r * r)
        vx += ax * 0.001
        vy += ay * 0.001
        x += vx * 0.001
        y += vy * 0.001
    return x + y


class Point:
    __slots__ = ("x", "y")

    def __init__(self, x: int, y: int) -> None:
        self.x = x
        self.y = y

    def moved(self, dx: int) -> Point:
        return Point(self.x + dx, self.y)


def objects() -> int:
    p = Point(0, 0)
    for i in range(200_000):
        p = p.moved(i & 3)
    return p.x


def containers() -> int:
    counts: dict[str, int] = {}
    words = ["alpha", "beta", "gamma", "delta"]
    for i in range(300_000):
        key = words[i & 3]
        counts[key] = counts.get(key, 0) + 1
    return sum(counts.values())


WORKLOADS: dict[str, Callable[[], object]] = {
    "increments": increments,
    "calls": calls,
    "floats": floats,
    "objects": objects,
    "containers": containers,
}


def sample(mode: str, name: str, rounds: int) -> float:
    fn = WORKLOADS[name]

    def timed() -> float:
        start = time.perf_counter()
        fn()
        return (time.perf_counter() - start) * 1000

    def run() -> float:
        fn()
        fn()
        return statistics.median([timed() for _ in range(rounds)])

    if mode == "native":
        return run()
    load = _native.new_load()
    _native.set_load(load, False)

    def suspend(_loop: bool) -> None:
        raise AssertionError("unexpected preemption")

    _native.install()
    try:
        result = _native.dispatch(run, suspend, lambda: True, 2**31 - 1, load)[0]
    finally:
        _native.uninstall()
    assert isinstance(result, float)
    return result


def main() -> None:
    if sys.argv[1:2] == ["--sample"]:
        print(sample(sys.argv[2], sys.argv[3], int(sys.argv[4])))
        return
    processes = int(sys.argv[1]) if len(sys.argv) > 1 else 10
    names = sys.argv[2:] or list(WORKLOADS)
    for name in names:
        data: dict[str, list[float]] = {"native": [], "preemise": []}
        for i in range(processes):
            modes = ("native", "preemise") if i % 2 == 0 else ("preemise", "native")
            for mode in modes:
                output = subprocess.check_output(
                    [
                        sys.executable,
                        str(Path(__file__).resolve()),
                        "--sample",
                        mode,
                        name,
                        "7",
                    ],
                    text=True,
                    env={**os.environ, "PYTHONHASHSEED": str(i)},
                )
                data[mode].append(float(output))
        n, p = statistics.median(data["native"]), statistics.median(data["preemise"])
        print(
            json.dumps(
                {
                    "case": name,
                    "native_ms": round(n, 3),
                    "preemise_ms": round(p, 3),
                    "overhead_pct": round((p / n - 1) * 100, 1),
                }
            ),
            flush=True,
        )


if __name__ == "__main__":
    main()
