"""Run a script with logical threads in its own import namespace."""

import builtins
import os
import runpy
import socket as native_socket
import sys
import time
from pathlib import Path
from types import ModuleType
from typing import Any

import preemise
from preemise import queue, socket


def main() -> None:
    if len(sys.argv) < 2:
        raise SystemExit("usage: python -m preemise script.py [args...]")
    sys.argv.pop(0)
    sys.path[0] = str(Path(sys.argv[0]).resolve().parent)
    preemise.configure(
        workers=int(
            os.environ.get("VTHREAD_WORKERS", str(min(4, os.process_cpu_count() or 1)))
        ),
        quantum_us=int(os.environ.get("VTHREAD_QUANTUM_US", "2000")),
    )
    modules: dict[str, ModuleType] = {"threading": preemise, "queue": queue}
    if not sys.platform.startswith("linux"):
        # Without the native I/O layer, route the entry script's sleeps and
        # sockets through Preemise.
        clock = ModuleType("time")
        vars(clock).update(vars(time))
        clock.sleep = preemise.sleep  # type: ignore[attr-defined]
        network = ModuleType("socket")
        vars(network).update(
            vars(native_socket), socket=socket.socket, socketpair=socket.socketpair
        )
        modules.update(time=clock, socket=network)

    def logical_import(
        name: str,
        globals: Any = None,
        locals: Any = None,
        fromlist: Any = (),
        level: int = 0,
    ) -> ModuleType:
        if not level and name in modules:
            return modules[name]
        return builtins.__import__(name, globals, locals, fromlist, level)

    namespace = {**vars(builtins), "__import__": logical_import}
    runpy.run_path(sys.argv[0], {"__builtins__": namespace}, run_name="__main__")


if __name__ == "__main__":
    main()
