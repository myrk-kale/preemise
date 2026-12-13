import contextvars
import ctypes
import gc
import os
import socket
import subprocess
import sys
import sysconfig
import threading
import time
import weakref

import pytest

import preemise as p
from preemise.queue import Queue


@pytest.fixture(autouse=True)
def runtime():
    p.configure(workers=1, quantum_us=500)
    yield
    p.shutdown()


def finish(*tasks: p.Thread) -> None:
    for task in tasks:
        task.join(5)
        assert not task.is_alive()


def test_free_threaded_build_keeps_gil_disabled():
    if sysconfig.get_config_var("Py_GIL_DISABLED") and "PYTHON_GIL" not in os.environ:
        assert not sys._is_gil_enabled()


@pytest.mark.parametrize("workers", [1, 4])
def test_no_yield(workers):
    p.configure(workers=workers, quantum_us=500)
    if sysconfig.get_config_var("Py_GIL_DISABLED"):
        assert not sys._is_gil_enabled()
    counters = [0] * 100
    stop = False
    before = p.stats()

    def spin(i):
        while not stop:
            counters[i] += 1

    tasks = [p.Thread(target=spin, args=(i,)) for i in range(100)]
    try:
        for task in tasks:
            task.start()
        end = time.monotonic() + 5
        for _ in range(3):
            previous = counters.copy()
            while any(a <= b for a, b in zip(counters, previous, strict=True)):
                assert time.monotonic() < end
                time.sleep(0.005)
        assert len({t.native_id for t in tasks}) == workers
        assert all(t.preemptions and t.cpu_ns for t in tasks)
        assert p.stats()["preemptions"] > before["preemptions"]
    finally:
        stop = True
        finish(*tasks)


def test_frame_evaluator_lifecycle():
    get_interp = ctypes.pythonapi.PyInterpreterState_Get
    get_interp.restype = ctypes.c_void_p
    get_eval = ctypes.pythonapi._PyInterpreterState_GetEvalFrameFunc
    get_eval.argtypes = [ctypes.c_void_p]
    get_eval.restype = ctypes.c_void_p
    interp = get_interp()
    original = get_eval(interp)
    observed = []
    task = p.Thread(target=lambda: observed.append(get_eval(interp)))
    task.start()
    finish(task)
    assert observed == [get_eval(interp)]
    assert observed[0] != original
    p.shutdown()
    assert get_eval(interp) == original


def test_identity_and_nested_join():
    local = p.local()
    value: contextvars.ContextVar[int] = contextvars.ContextVar("value")
    done = []
    lock = p.RLock()

    def inner():
        assert not lock.acquire(False)
        assert not hasattr(local, "x")
        local.x = value.set(2)
        p.sleep(0.01)
        done.append(p.get_ident())

    def outer():
        value.set(1)
        local.x = 42
        try:
            raise ValueError("outer")
        except ValueError as exc:
            with lock, lock:
                child = p.Thread(target=inner)
                child.start()
                child.join()
                assert done == [child.ident]
                assert sys.exception() is exc
                assert value.get() == 1 and local.x == 42
                assert p.current_thread() is task
                done.append(p.get_ident())

    task = p.Thread(target=outer)
    with pytest.raises(RuntimeError):
        task.join()
    task.start()
    with pytest.raises(RuntimeError):
        task.start()
    finish(task)
    assert len(set(done)) == 2


def test_waits():
    event = p.Event()
    lock = p.Lock()
    lock.acquire()
    results = []

    def wait():
        results.append(lock.acquire(timeout=0.01))
        results.append(event.wait(2))

    task = p.Thread(target=wait)
    task.start()
    task.join(0.001)
    assert task.is_alive()
    time.sleep(0.05)
    event.set()
    finish(task)
    lock.release()
    assert results == [False, True]


def test_socket():
    result: list[bytes | bool] = []
    left, right = socket.socketpair()
    with left, right:
        left.setblocking(False)

        def receive():
            if p.wait_readable(left, 1):
                result.append(left.recv(10))
            result.append(p.wait_readable(left, 0.01))

        reader = p.Thread(target=receive)
        writer = p.Thread(target=right.sendall, args=(b"ready",))
        reader.start()
        writer.start()
        finish(reader, writer)
        assert result == [b"ready", False]


def test_queue_gc():
    class Message:
        back: Message

    p.configure(workers=2, quantum_us=500)
    q = Queue[Message](4)
    refs = []
    received = []
    barrier = p.Barrier(2, timeout=3)

    def produce():
        barrier.wait()
        for _ in range(6400):
            item = Message()
            item.back = item
            refs.append(weakref.ref(item))
            q.put(item)
        q.join()

    def consume():
        barrier.wait()
        for _ in range(6400):
            obj = q.get()
            received.append(obj is obj.back)
            q.task_done()

    a, b = p.Thread(target=produce), p.Thread(target=consume)
    a.start()
    b.start()
    finish(a, b)
    assert len(received) == 6400 and all(received)
    gc.collect()
    gc.collect()
    assert not any(ref() for ref in refs)


def test_launcher(tmp_path):
    script = tmp_path / "app.py"
    script.write_text("""import threading, time
def run():
    time.sleep(.01)
    print(threading.get_ident(), threading.get_native_id())
for _ in range(4):
    threading.Thread(target=run).start()
""")
    output = subprocess.check_output(
        [sys.executable, "-m", "preemise", str(script)],
        text=True,
        timeout=5,
        env={**os.environ, "VTHREAD_WORKERS": "1"},
    )
    lines = [line.split() for line in output.splitlines()]
    assert len({line[0] for line in lines}) == 4
    assert len({line[1] for line in lines}) == 1


def test_exception(monkeypatch):
    errors: list[threading.ExceptHookArgs] = []
    monkeypatch.setattr(p, "excepthook", errors.append)
    task = p.Thread(target=int, args=("bad",))
    task.start()
    finish(task)
    assert errors[0].thread is task and errors[0].exc_type is ValueError


def test_stream():
    from preemise.socket import socketpair

    left, right = socketpair()
    result = []
    with left, right:
        left.settimeout(1)
        reader = p.Thread(target=lambda: result.append(left.recv(8)))
        writer = p.Thread(target=right.sendall, args=(b"ok",))
        reader.start()
        writer.start()
        finish(reader, writer)
        assert result == [b"ok"]
        left.settimeout(0.005)
        with pytest.raises(TimeoutError):
            left.recv(1)


def test_condition_depth_and_contention():
    cond = p.Condition()
    ready = p.Event()
    results = []
    sem = p.BoundedSemaphore(1)

    def sleep_until_signalled():
        with cond, cond:
            ready.set()
            results.append(cond.wait(1))
            results.append(sem.acquire(timeout=0.01))
        results.append(sem.acquire(timeout=1))

    def wake():
        ready.wait()
        with sem:
            with cond:
                cond.notify()
            p.sleep(0.05)

    tasks = [p.Thread(target=f) for f in (sleep_until_signalled, wake)]
    for task in tasks:
        task.start()
    finish(*tasks)
    assert results == [True, False, True]


def test_no_monitoring_slots():
    slots = [sys.monitoring.get_tool(i) for i in range(6)]
    events = [sys.monitoring.get_events(i) for i in range(6)]
    task = p.Thread()
    task.start()
    finish(task)
    assert slots == [sys.monitoring.get_tool(i) for i in range(6)]
    assert events == [sys.monitoring.get_events(i) for i in range(6)]


def test_launcher_cpu_progress_without_join(tmp_path):
    script = tmp_path / "cpu.py"
    script.write_text("""import threading
counts = [0] * 100
stop = False

def work(i):
    while not stop:
        counts[i] += 1

def finish():
    global stop
    for _ in range(3):
        snapshot = counts.copy()
        while any(a <= b for a, b in zip(counts, snapshot)):
            pass
    stop = True
    print(len(counts), threading.stats()["workers"])

for i in range(100):
    threading.Thread(target=work, args=(i,)).start()
threading.Thread(target=finish).start()
""")
    output = subprocess.check_output(
        [sys.executable, "-m", "preemise", str(script)],
        text=True,
        timeout=10,
        env={**os.environ, "VTHREAD_WORKERS": "1", "VTHREAD_QUANTUM_US": "500"},
    )
    assert output.strip() == "100 1"


def test_new_arrival_after_solo_execution():
    entered = threading.Event()
    stop = False

    def spin():
        entered.set()
        while not stop:
            pass

    prior = p.stats()["loop_preemptions"]
    first = p.Thread(target=spin)
    second = p.Thread()
    first.start()
    try:
        assert entered.wait(2)
        time.sleep(0.02)
        assert first.preemptions == 0
        second.start()
        second.join(2)
        assert not second.is_alive()
        assert first.preemptions
        assert p.stats()["loop_preemptions"] > prior
    finally:
        stop = True
        finish(first)


def test_gc_during_preemption():
    p.configure(workers=4, quantum_us=250)
    stop = False
    results = []

    def spin(i):
        try:
            raise LookupError(i)
        except LookupError as exc:
            while not stop:
                if sys.exception() is not exc:
                    return
            results.append(i)

    tasks = [p.Thread(target=spin, args=(i,)) for i in range(40)]
    try:
        for task in tasks:
            task.start()
        end = time.monotonic() + 5
        while not all(t.preemptions >= 2 for t in tasks):
            assert time.monotonic() < end
            gc.collect()
            time.sleep(0.002)
    finally:
        stop = True
        finish(*tasks)
    assert sorted(results) == list(range(40))


def test_loop_after_detached_cpu_call():
    import hashlib

    started = threading.Event()
    stop = False

    def work():
        started.set()
        hashlib.pbkdf2_hmac("sha256", b"data", b"test", 100_000)
        while not stop:
            pass

    first = p.Thread(target=work)
    second = p.Thread()
    first.start()
    try:
        assert started.wait(2)
        second.start()
        second.join(3)
        assert not second.is_alive()
    finally:
        stop = True
        finish(first)


def test_generator_throw_and_recursion_across_slices():
    traces = []
    ready = p.Barrier(2, timeout=3)

    def numbers(i):
        try:
            yield i
        except LookupError as exc:
            ready.wait()
            n = 0
            while n < 500_000:
                n += 1
            assert exc is sys.exception()
            yield n
        finally:
            traces.append(("closed", i))

    def recurse(i, depth):
        if depth:
            return recurse(i, depth - 1)
        stream = numbers(i)
        assert next(stream) == i
        assert stream.throw(LookupError(i)) == 500_000
        stream.close()
        return i

    def run(i):
        traces.append(("returned", recurse(i, 12)))

    tasks = [p.Thread(target=run, args=(i,)) for i in range(2)]
    for task in tasks:
        task.start()
    finish(*tasks)
    assert sorted(traces) == [
        ("closed", 0),
        ("closed", 1),
        ("returned", 0),
        ("returned", 1),
    ]
    assert sum(t.preemptions for t in tasks) > 0


def test_no_call_counter_preserves_frame_and_bytecode():
    counts = [0, 0]
    stop = False
    frames = []

    def increment(index):
        original_frame = sys._getframe()
        x = 0
        while not stop:
            x += 1
            counts[index] = x
        frames.append((sys._getframe() is original_frame, counts[index] == x))

    original_code = increment.__code__
    original_bytes = original_code.co_code
    tasks = [p.Thread(target=increment, args=(i,)) for i in range(2)]
    before = p.stats()["loop_preemptions"]
    try:
        for task in tasks:
            task.start()
        end = time.monotonic() + 3
        while min(t.preemptions for t in tasks) < 5:
            assert time.monotonic() < end
            time.sleep(0.002)
    finally:
        stop = True
        finish(*tasks)
    assert frames == [(True, True), (True, True)]
    assert min(counts) > 0
    assert p.stats()["loop_preemptions"] >= before + 10
    assert increment.__code__ is original_code
    assert original_code.co_code == original_bytes
