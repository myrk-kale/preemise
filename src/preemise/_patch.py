"""Process-wide cooperative replacements for the stdlib's thread locks.

The native I/O layer parks a logical thread inside blocking calls. Logical
threads on one worker share an OS thread, so a native lock held across such
a call would block the whole worker when another task on it contends, and
ownership checks keyed by the OS thread would let a second task in. The
locks below take the native fast path, wait natively in OS threads and park
logical threads. RLock owners and import locks use the logical thread
identity. Installed once, before the first logical thread runs.
"""

from __future__ import annotations

import _thread
import functools
import os
import threading
import types
from collections import deque
from importlib import _bootstrap
from typing import Any

from ._runtime import _deadline, _gate, _task, _Waiter, get_ident

_native_lock = _thread.allocate_lock
_installed = False


class Lock:
    __slots__ = ("__weakref__", "_native", "_waiters")

    def __init__(self) -> None:
        self._native = _native_lock()
        self._waiters: deque[_Waiter] = deque()

    def acquire(self, blocking: bool = True, timeout: float = -1) -> bool:
        if not blocking and timeout != -1:
            raise ValueError("can't specify a timeout for a non-blocking call")
        if timeout < 0 and timeout != -1:
            raise ValueError("timeout value must be a non-negative number")
        if self._native.acquire(False):
            return True
        if not blocking:
            return False
        if _task() is None:
            return self._native.acquire(True, timeout)
        until = _deadline(None if timeout == -1 else timeout)
        while True:
            with _gate:
                waiter = _Waiter()
                # Registered before the retry, so a release after a failed
                # retry finds the waiter.
                self._waiters.append(waiter)
                if self._native.acquire(False):
                    waiter.wake(False)
                    return True
                if not waiter.wait(until):
                    return self._native.acquire(False)

    __enter__ = acquire

    def __exit__(self, *exc: object) -> None:
        self.release()

    def release(self) -> None:
        self._native.release()
        if self._waiters:
            with _gate:
                while self._waiters:
                    waiter = self._waiters.popleft()
                    if not waiter.done:
                        waiter.wake()
                        break

    def locked(self) -> bool:
        return self._native.locked()

    def _at_fork_reinit(self) -> None:
        self._native._at_fork_reinit()  # type: ignore[attr-defined]
        self._waiters.clear()

    def __repr__(self) -> str:
        state = "locked" if self.locked() else "unlocked"
        return f"<{state} preemise lock object at {id(self):#x}>"


class RLock:
    __slots__ = ("__weakref__", "_block", "_count", "_owner")

    def __init__(self) -> None:
        self._block = Lock()
        self._owner: int | None = None
        self._count = 0

    def acquire(self, blocking: bool = True, timeout: float = -1) -> bool:
        me = get_ident()
        if self._owner == me:
            self._count += 1
            return True
        if not self._block.acquire(blocking, timeout):
            return False
        self._owner = me
        self._count = 1
        return True

    __enter__ = acquire

    def __exit__(self, *exc: object) -> None:
        self.release()

    def release(self) -> None:
        if self._owner != get_ident():
            raise RuntimeError("cannot release un-acquired lock")
        self._count -= 1
        if not self._count:
            self._owner = None
            self._block.release()

    def locked(self) -> bool:
        return self._block.locked()

    def _is_owned(self) -> bool:
        return self._owner == get_ident()

    def _recursion_count(self) -> int:
        return self._count if self._owner == get_ident() else 0

    def _release_save(self) -> tuple[int, int | None]:
        if not self._count:
            raise RuntimeError("cannot release un-acquired lock")
        state = self._count, self._owner
        self._count = 0
        self._owner = None
        self._block.release()
        return state

    def _acquire_restore(self, state: tuple[int, int | None]) -> None:
        self._block.acquire()
        self._count, self._owner = state

    def _at_fork_reinit(self) -> None:
        self._block._at_fork_reinit()
        self._owner = None
        self._count = 0


def _forbid_fork_in_tasks(real: Any) -> Any:
    @functools.wraps(real)
    def guarded(*args: Any, **kwargs: Any) -> Any:
        if _task() is not None:
            raise RuntimeError(
                f"os.{real.__name__}() inside a Preemise task is not supported; "
                "use subprocess or multiprocessing with the spawn method"
            )
        return real(*args, **kwargs)

    return guarded


def install() -> None:
    """Replaces the lock factories of threading and of the import system."""
    global _installed
    if _installed:
        return
    patched: Any = threading
    patched.Lock = Lock
    patched._allocate_lock = Lock
    patched.RLock = RLock
    imports = types.ModuleType("_thread")
    vars(imports).update(vars(_thread))
    vars(imports).update(allocate_lock=Lock, RLock=RLock, get_ident=get_ident)
    bootstrap: Any = _bootstrap
    bootstrap._thread = imports
    for name in ("fork", "forkpty"):
        if hasattr(os, name):
            setattr(os, name, _forbid_fork_in_tasks(getattr(os, name)))
    _installed = True
