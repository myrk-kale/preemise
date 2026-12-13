from __future__ import annotations

import contextvars
import heapq
import itertools
import math
import os
import selectors
import socket
import sys
import threading
import time
from collections import deque
from collections.abc import Callable, Iterable, Mapping
from typing import Any
from weakref import WeakKeyDictionary

import greenlet

from . import _native

_gate = threading.RLock()
_tls = threading.local()
_ids = itertools.count(1)
_live: dict[int, Thread] = {}
_workers: list[_Worker] = []
_limit = min(4, os.process_cpu_count() or 1)
_quantum = 2000
_installed = False
_closing = False
_preemptions = 0
_frame_preemptions = 0
_forked = False


def _after_fork_in_child() -> None:
    """The workers and their tasks do not exist in a forked child."""
    global _forked, _closing
    if not (_installed or _workers):
        return
    _gate._at_fork_reinit()  # type: ignore[attr-defined]
    _forked = True
    _closing = False
    _live.clear()
    _workers.clear()


os.register_at_fork(after_in_child=_after_fork_in_child)


def configure(*, workers: int, quantum_us: int = 2000) -> None:
    global _limit, _quantum
    if type(workers) is not int or workers < 1:
        raise ValueError("workers must be a positive integer")
    if type(quantum_us) is not int or not 1 <= quantum_us <= 2**31 - 1:
        raise ValueError("invalid quantum_us")
    with _gate:
        if _installed:
            raise RuntimeError("call shutdown() before reconfiguring")
        _limit, _quantum = workers, quantum_us


def _install_evaluator() -> None:
    global _installed
    if not _installed:
        from . import _patch

        _patch.install()
        _native.install()
        _installed = True


def _task() -> Thread | None:
    return getattr(_tls, "task", None)


def current_thread() -> Thread | threading.Thread:
    return _task() or threading.current_thread()


def get_ident() -> int:
    task = _task()
    return task._id if task else threading.get_ident()


def enumerate() -> list[Thread | threading.Thread]:
    with _gate:
        return [threading.main_thread(), *_live.values()]


def active_count() -> int:
    with _gate:
        return 1 + len(_live)


def stats() -> dict[str, int]:
    with _gate:
        return {
            "workers": len(_workers),
            "tasks": len(_live),
            "preemptions": _preemptions,
            "frame_preemptions": _frame_preemptions,
            "loop_preemptions": _preemptions - _frame_preemptions,
            "stalls": sum(_native.stalls(w.demand) for w in _workers),
        }


def _deadline(timeout: float | None) -> float | None:
    if timeout is None:
        return None
    if not math.isfinite(timeout) or timeout > threading.TIMEOUT_MAX:
        raise OverflowError("invalid timeout")
    return time.monotonic() + max(0, timeout)


class _Waiter:
    """One-shot wait. All transitions except the actual sleep hold _gate."""

    def __init__(self) -> None:
        self.task = _task()
        self.event = None if self.task else threading.Event()
        self.done = False
        self.signalled = False
        self.parked = False
        self.until: float | None = None

    def wake(self, signal: bool = True) -> None:
        if self.done:
            return
        self.done = True
        self.signalled = signal
        if self.event:
            self.event.set()
        elif self.parked:
            assert self.task is not None
            self.task._worker.enqueue(self.task)
        self.task = None

    def wait(self, until: float | None) -> bool:
        self.until = until
        _gate.release()
        try:
            if self.event:
                self.event.wait(
                    None if until is None else max(0, until - time.monotonic())
                )
            else:
                _tls.root.switch(self)
        finally:
            _gate.acquire()
            self.wake(False)
        return self.signalled


def sleep(seconds: float) -> None:
    if seconds < 0:
        raise ValueError("negative sleep")
    if not _task():
        time.sleep(seconds)
    elif seconds == 0:
        _tls.root.switch()
    else:
        with _gate:
            _Waiter().wait(_deadline(seconds))


def _wait_io(sock: socket.socket, mask: int, timeout: float | None) -> bool:
    until = _deadline(timeout)
    task = _task()
    if not task or timeout == 0:
        with selectors.DefaultSelector() as poll:
            poll.register(sock, mask)
            return bool(poll.select(timeout))
    worker = task._worker
    with _gate:
        waiter = _Waiter()
        key = worker.poll.register(sock, mask, waiter)
        try:
            return waiter.wait(until)
        finally:
            worker.poll.unregister(key.fd)


def _park_io(fd: int, timeout: float) -> int:
    """Parks the current task for the native I/O layer (src/runtime/iohook.c).

    Waits until fd is readable (fd -1: timeout only) or timeout seconds pass
    (negative: no timeout). Returns 1 when ready, 0 on timeout and -1 when
    the caller must block for real: outside a task, or inside the runtime's
    own critical section.
    """
    task = _task()
    if task is None or _gate._is_owned():  # type: ignore[attr-defined]
        return -1
    worker = task._worker
    until = None if timeout < 0 else time.monotonic() + timeout
    with _gate:
        waiter = _Waiter()
        if fd >= 0:
            worker.poll.register(fd, selectors.EVENT_READ, waiter)
        try:
            return int(waiter.wait(until))
        finally:
            if fd >= 0:
                worker.poll.unregister(fd)


_native.set_io_park(_park_io)


def wait_readable(sock: socket.socket, timeout: float | None = None) -> bool:
    return _wait_io(sock, selectors.EVENT_READ, timeout)


def wait_writable(sock: socket.socket, timeout: float | None = None) -> bool:
    return _wait_io(sock, selectors.EVENT_WRITE, timeout)


class _Worker(threading.Thread):
    def __init__(self, index: int) -> None:
        super().__init__(
            name=f"preemise-{index}", daemon=True, context=contextvars.Context()
        )
        self.ready: deque[Thread] = deque()
        self.timers: list[tuple[float, int, _Waiter]] = []
        self.sequence = itertools.count()
        self.poll = selectors.DefaultSelector()
        self.reader, self.writer = socket.socketpair()
        self.reader.setblocking(False)
        self.writer.setblocking(False)
        self.poll.register(self.reader, selectors.EVENT_READ)
        self.idle = False
        self.stop_requested = False
        self.load = 0
        self.demand = _native.new_load()

    def notify(self) -> None:
        if self.idle:
            try:
                self.writer.send(b"x")
            except BlockingIOError:
                pass

    def ready_events(self) -> list[tuple[selectors.SelectorKey, int]]:
        if not isinstance(self.poll, selectors.EpollSelector):
            return self.poll.select(0)
        keys = self.poll.get_map()
        found = (keys.get(fd) for fd in _native.ready_fds(self.poll.fileno()))
        return [(key, 0) for key in found if key is not None]

    def enqueue(self, task: Thread) -> None:
        self.ready.append(task)
        self.notify()

    def run(self) -> None:
        _tls.root = greenlet.getcurrent()
        try:
            while True:
                with _gate:
                    if self.stop_requested:
                        return
                    now = time.monotonic()
                    while self.timers:
                        end, _, waiter = self.timers[0]
                        if end > now and not waiter.done:
                            break
                        heapq.heappop(self.timers)
                        waiter.wake(False)
                    timeout = None
                    if self.timers:
                        timeout = min(86400.0, self.timers[0][0] - now)
                    self.idle = not self.ready
                events: list[tuple[selectors.SelectorKey, int]] = []
                if self.idle:
                    events = self.poll.select(timeout)
                elif len(self.poll.get_map()) > 1:
                    events = self.ready_events()
                with _gate:
                    self.idle = False
                    for key, _ in events:
                        if key.data is None:
                            self.reader.recv(65536)
                        else:
                            key.data.wake()
                    if not self.ready:
                        continue
                    task = self.ready.popleft()
                self.step(task)
                del task
        finally:
            self.poll.close()
            self.reader.close()
            self.writer.close()

    def step(self, task: Thread) -> None:
        global _preemptions, _frame_preemptions
        if task._fiber is None:
            task._fiber = greenlet.greenlet(task._bootstrap)
            task._fiber.gr_context = task._context
            task._context = None
            task.native_id = threading.get_native_id()
        _tls.task = task
        try:
            result, elapsed = _native.dispatch(
                task._fiber.switch,
                _tls.root.switch,
                _gate._is_owned,  # type: ignore[attr-defined]
                _quantum,
                self.demand,
            )
        finally:
            _tls.task = None
        with _gate:
            task.cpu_ns += elapsed
            if type(result) is bool:
                task.preemptions += 1
                _preemptions += 1
                _frame_preemptions += int(not result)
            if task._fiber.dead:
                task._fiber = None
                del _live[task._id]
                self.load -= 1
                if self.load == 1:
                    _native.set_load(self.demand, False)
                for waiter in task._joins:
                    waiter.wake()
            elif isinstance(result, _Waiter) and not result.done:
                # A notification between releasing the gate and switching
                # wins without enqueuing a still-running fiber twice.
                result.parked = True
                if result.until is not None:
                    heapq.heappush(
                        self.timers, (result.until, next(self.sequence), result)
                    )
            else:
                self.ready.append(task)


class Thread:
    def __init__(
        self,
        group: None = None,
        target: Callable[..., Any] | None = None,
        name: str | None = None,
        args: Iterable[Any] = (),
        kwargs: Mapping[str, Any] | None = None,
        *,
        daemon: bool | None = None,
        context: contextvars.Context | None = None,
    ) -> None:
        if group is not None:
            raise ValueError("group must be None")
        self.cpu_ns = self.preemptions = 0
        self._id = -next(_ids)
        self.name = name or f"Thread-{-self._id}"
        self._target = target
        self._args = args
        self._kwargs = kwargs if kwargs is not None else {}
        self._daemon = current_thread().daemon if daemon is None else daemon
        self._context = context
        self._started = False
        self._worker: _Worker
        self._fiber: Any = None
        self._joins: set[_Waiter] = set()
        self._locals: WeakKeyDictionary[Any, dict[str, Any]] = WeakKeyDictionary()
        self.native_id: int | None = None

    @property
    def ident(self) -> int | None:
        return self._id if self._started else None

    @property
    def daemon(self) -> bool:
        return self._daemon

    @daemon.setter
    def daemon(self, value: bool) -> None:
        with _gate:
            if self._started:
                raise RuntimeError("thread already started")
            self._daemon = value

    def is_alive(self) -> bool:
        with _gate:
            return self._id in _live

    def start(self) -> None:
        with _gate:
            if _forked:
                raise RuntimeError(
                    "Preemise cannot start tasks in a process created by fork(); "
                    "use subprocess or multiprocessing with the spawn method"
                )
            if self._started or _closing:
                raise RuntimeError("thread already started or runtime shutting down")
            _install_evaluator()
            if self._context is None and sys.flags.thread_inherit_context:
                self._context = contextvars.copy_context()
            if len(_workers) < _limit and all(w.load for w in _workers):
                worker = _Worker(len(_workers))
                worker.start()
                _workers.append(worker)
            self._worker = min(_workers, key=lambda w: w.load)
            self._started = True
            _live[self._id] = self
            self._worker.load += 1
            if self._worker.load == 2:
                _native.set_load(self._worker.demand, True)
            self._worker.enqueue(self)

    def run(self) -> None:
        if self._target is not None:
            self._target(*self._args, **self._kwargs)

    def _bootstrap(self) -> None:
        try:
            self.run()
        except BaseException:  # noqa: BLE001 - report uncaught task errors at the thread boundary
            import preemise

            try:
                preemise.excepthook(threading.ExceptHookArgs((*sys.exc_info(), self)))  # type: ignore[arg-type]
            except BaseException:  # noqa: BLE001 - a broken hook must not kill the worker
                sys.excepthook(*sys.exc_info())  # type: ignore[arg-type]
        finally:
            self._target = None
            self._args = ()
            self._kwargs = {}
            self._locals.clear()

    def join(self, timeout: float | None = None) -> None:
        if self is _task():
            raise RuntimeError("cannot join current thread")
        with _gate:
            if not self._started:
                raise RuntimeError("cannot join thread before it is started")
            if self._id in _live:
                waiter = _Waiter()
                self._joins.add(waiter)
                try:
                    waiter.wait(_deadline(timeout))
                finally:
                    self._joins.remove(waiter)


def shutdown() -> None:
    global _closing, _installed
    with _gate:
        if _live or _closing:
            raise RuntimeError("shutdown requires an idle runtime")
        _closing = True
        for worker in _workers:
            worker.stop_requested = True
            worker.notify()
    try:
        for worker in _workers:
            worker.join()
        with _gate:
            _workers.clear()
            if _installed:
                _native.uninstall()
                _installed = False
    finally:
        with _gate:
            _closing = False


def _at_exit() -> None:
    while True:
        with _gate:
            pending = next((t for t in _live.values() if not t.daemon), None)
            idle = not _live
        if pending is None:
            if idle:
                shutdown()
            return
        pending.join()


threading._register_atexit(_at_exit)  # type: ignore[attr-defined]
