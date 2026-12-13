from __future__ import annotations

import threading
import time
from collections import deque
from collections.abc import Callable
from typing import Any, TypeVar

from ._runtime import _deadline, _gate, _task, _Waiter, get_ident

_T = TypeVar("_T")


class Lock:
    _recursive = False

    def __init__(self) -> None:
        self._owner: int | None = None
        self._depth = 0
        self._queue: deque[tuple[int, _Waiter]] = deque()

    def acquire(self, blocking: bool = True, timeout: float = -1) -> bool:
        if (timeout != -1 and not blocking) or (timeout < 0 and timeout != -1):
            raise ValueError("invalid timeout")
        until = _deadline(None if timeout == -1 else timeout)
        ident = get_ident()
        with _gate:
            if self._owner is None or (self._recursive and self._owner == ident):
                self._owner = ident
                self._depth += 1
                return True
            if not blocking or timeout == 0:
                return False
            entry = ident, _Waiter()
            self._queue.append(entry)
            try:
                return entry[1].wait(until)
            finally:
                if not entry[1].signalled:
                    self._queue.remove(entry)

    def _is_owned(self) -> bool:
        with _gate:
            return self._owner == get_ident() if self._recursive else self._depth > 0

    def locked(self) -> bool:
        with _gate:
            return self._depth > 0

    def release(self) -> None:
        with _gate:
            if not self._is_owned():
                raise RuntimeError("cannot release un-acquired lock")
            self._depth -= 1
            if self._depth:
                return
            self._owner = None
            # Reserve ownership before waking the next task to prevent barging.
            for ident, waiter in self._queue:
                if not waiter.done:
                    self._queue.remove((ident, waiter))
                    self._owner = ident
                    self._depth = 1
                    waiter.wake()
                    break

    __enter__ = acquire

    def __exit__(self, *args: object) -> None:
        self.release()


class RLock(Lock):
    _recursive = True


class Condition:
    def __init__(self, lock: Lock | None = None) -> None:
        self._lock = lock or RLock()
        self.acquire = self._lock.acquire
        self.release = self._lock.release
        self.locked = self._lock.locked
        self._queue: deque[_Waiter] = deque()

    def __enter__(self) -> bool:
        return self.acquire()

    def __exit__(self, *args: object) -> None:
        self.release()

    def wait(self, timeout: float | None = None) -> bool:
        until = _deadline(timeout)
        depth = 0
        try:
            with _gate:
                if not self._lock._is_owned():
                    raise RuntimeError("cannot wait on un-acquired lock")
                waiter = _Waiter()
                self._queue.append(waiter)
                depth = self._lock._depth
                self._lock._depth = 1
                self.release()
                try:
                    return waiter.wait(until)
                finally:
                    if not waiter.signalled:
                        self._queue.remove(waiter)
        finally:
            if depth:
                self.acquire()
                self._lock._depth = depth

    def wait_for(self, predicate: Callable[[], _T], timeout: float | None = None) -> _T:
        until = _deadline(timeout)
        result = predicate()
        while not result:
            remaining = None if until is None else until - time.monotonic()
            if remaining is not None and remaining <= 0:
                break
            self.wait(remaining)
            result = predicate()
        return result

    def notify(self, n: int = 1) -> None:
        with _gate:
            if not self._lock._is_owned():
                raise RuntimeError("cannot notify on un-acquired lock")
            for waiter in tuple(self._queue):
                if n <= 0:
                    break
                if not waiter.done:
                    self._queue.remove(waiter)
                    waiter.wake()
                    n -= 1

    def notify_all(self) -> None:
        self.notify(len(self._queue))


class Event:
    def __init__(self) -> None:
        self._cond = Condition(Lock())
        self._flag = False

    def is_set(self) -> bool:
        with _gate:
            return self._flag

    def set(self) -> None:
        with self._cond:
            self._flag = True
            self._cond.notify_all()

    def clear(self) -> None:
        with self._cond:
            self._flag = False

    def wait(self, timeout: float | None = None) -> bool:
        with self._cond:
            return self._flag or self._cond.wait(timeout)


class local:
    """Attribute storage scoped to a logical task or the calling native thread."""

    __slots__ = ("__weakref__", "_native")

    def __init__(self) -> None:
        object.__setattr__(self, "_native", threading.local())

    @property
    def __dict__(self) -> dict[str, Any]:  # type: ignore[override]
        task = _task()
        if task is None:
            return self._native.__dict__
        return task._locals.setdefault(self, {})

    def __getattr__(self, name: str) -> Any:
        try:
            return self.__dict__[name]
        except KeyError:
            raise AttributeError(name) from None

    def __setattr__(self, name: str, value: Any) -> None:
        self.__dict__[name] = value

    def __delattr__(self, name: str) -> None:
        try:
            del self.__dict__[name]
        except KeyError:
            raise AttributeError(name) from None


class Semaphore(threading.Semaphore):
    def __init__(self, value: int = 1) -> None:
        super().__init__(value)
        self._cond = Condition(Lock())


class BoundedSemaphore(threading.BoundedSemaphore):
    def __init__(self, value: int = 1) -> None:
        super().__init__(value)
        self._cond = Condition(Lock())


class Barrier(threading.Barrier):
    def __init__(
        self,
        parties: int,
        action: Callable[[], None] | None = None,
        timeout: float | None = None,
    ) -> None:
        super().__init__(parties, action, timeout)
        self._cond = Condition(Lock())
