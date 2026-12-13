"""Training run for the profile-guided build of the evaluator.

setup.py runs this with the target interpreter against the instrumented
extension. It loads the extension by path, so it works in an isolated build
environment without the runtime dependencies. The load mixes the opcode
families of typical code and is kept apart from benchmarks/evaluator.py,
so the benchmark does not measure its own training.
"""

from __future__ import annotations

import collections
import dataclasses
import importlib.util
import json
import random
import re
import sys
from collections.abc import Iterator


@dataclasses.dataclass
class Item:
    name: str
    price: float
    qty: int

    def total(self) -> float:
        return self.price * self.qty


def numbers(n: int) -> Iterator[int]:
    for i in range(n):
        yield i * 3 % 7


def work() -> tuple[object, ...]:
    rnd = random.Random(1)
    items = [Item(f"i{i}", rnd.random() * 10, rnd.randrange(5)) for i in range(3000)]
    total = sum(item.total() for item in items)
    data = json.dumps([dataclasses.asdict(item) for item in items[:500]])
    decoded = json.loads(data)
    words = collections.Counter(re.findall(r"\w+", data))
    ordered = sorted(items, key=lambda item: (item.qty, item.name))
    by_name = {item.name: item for item in ordered}
    acc = 0
    for name, item in by_name.items():
        if item.qty > 2 and name.endswith("7"):
            acc += len(name)
        elif item.price < 1.0:
            acc -= 1
    try:
        for i in range(2000):
            if i == 1999:
                raise ValueError(i)
    except ValueError as exc:
        acc += exc.args[0]
    odd = [x for x in numbers(20000) if x & 1]
    residues = {x % 13 for x in odd}
    series = 0.0
    for i in range(1, 20000):
        series += (i**0.5) / i - series * 1e-6
    text = "-".join(str(i) for i in range(2000)).upper().split("-")
    return total, len(decoded), len(words), acc, len(residues), series, len(text)


def main() -> None:
    spec = importlib.util.spec_from_file_location("preemise._native", sys.argv[1])
    assert spec and spec.loader
    native = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(native)
    load = native.new_load()
    native.set_load(load, False)
    native.install()
    try:
        for _ in range(15):
            native.dispatch(work, lambda _loop: None, lambda: True, 2**31 - 1, load)
    finally:
        native.uninstall()


if __name__ == "__main__":
    main()
