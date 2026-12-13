"""Blocking stdlib I/O inside logical threads must not hold the worker.

Every test runs on a single worker, so without the native I/O layer a task
blocked in the kernel would stop the others and the test would hang or take
the sum of all waits.
"""

import http.server
import os
import select
import selectors
import socket
import subprocess
import sys
import threading
import time
import urllib.request

import pytest

import preemise as p

pytestmark = pytest.mark.skipif(
    not sys.platform.startswith("linux"), reason="the native I/O layer is Linux only"
)


@pytest.fixture(autouse=True)
def runtime():
    p.configure(workers=1, quantum_us=500)
    yield
    p.shutdown()


def run(*targets, timeout=10.0):
    tasks = [p.Thread(target=t) for t in targets]
    for task in tasks:
        task.start()
    for task in tasks:
        task.join(timeout)
        assert not task.is_alive()


def test_blocking_socket_pair():
    left, right = socket.socketpair()
    received = []
    with left, right:
        run(lambda: received.append(left.recv(5)), lambda: right.sendall(b"hello"))
    assert received == [b"hello"]


def test_tcp_server_and_client_share_a_worker():
    server = socket.create_server(("127.0.0.1", 0))
    port = server.getsockname()[1]
    echoed = []

    def serve():
        conn, _ = server.accept()
        with conn:
            data = b""
            while len(data) < 200_000:
                data += conn.recv(65536)
            conn.sendall(data[::-1])

    def client():
        with socket.create_connection(("127.0.0.1", port)) as conn:
            payload = bytes(range(256)) * 782
            conn.sendall(payload[:200_000])
            data = b""
            while len(data) < 200_000:
                data += conn.recv(65536)
            echoed.append(data == payload[:200_000][::-1])

    with server:
        run(serve, client)
    assert echoed == [True]


def test_sleeps_overlap():
    start = time.monotonic()
    run(*[lambda: time.sleep(0.2) for _ in range(50)])
    assert time.monotonic() - start < 2


def test_socket_timeout_while_others_run():
    left, right = socket.socketpair()
    left.settimeout(0.2)
    outcome = []
    spins = [0]

    def wait():
        try:
            left.recv(1)
        except TimeoutError:
            outcome.append("timeout")

    def spin():
        end = time.monotonic() + 0.4
        while time.monotonic() < end:
            spins[0] += 1

    with left, right:
        run(wait, spin)
    assert outcome == ["timeout"] and spins[0]


def test_select_poll_and_selectors_on_pipes():
    read_end, write_end = os.pipe()
    seen: list[object] = []

    def selecting():
        seen.append(select.select([read_end], [], [], 5)[0] == [read_end])
        poller = select.poll()
        poller.register(read_end, select.POLLIN)
        seen.append(bool(poller.poll(5000)))
        with selectors.DefaultSelector() as sel:
            sel.register(read_end, selectors.EVENT_READ)
            seen.append(bool(sel.select(5)))
        seen.append(os.read(read_end, 10))

    def writing():
        time.sleep(0.05)
        os.write(write_end, b"x")

    try:
        run(selecting, writing)
    finally:
        os.close(read_end)
        os.close(write_end)
    assert seen == [True, True, True, b"x"]


def test_large_pipe_write_and_blocking_read():
    read_end, write_end = os.pipe()
    data = os.urandom(1 << 20)
    received = bytearray()

    def write_all():
        with os.fdopen(write_end, "wb") as f:
            f.write(data)

    def read_all():
        with os.fdopen(read_end, "rb") as f:
            received.extend(f.read())

    run(read_all, write_all)
    assert received == data


def test_subprocess_waits_overlap():
    start = time.monotonic()
    results = []

    def child():
        out = subprocess.run(
            [sys.executable, "-c", "import time; time.sleep(0.3); print('ok')"],
            capture_output=True,
            text=True,
            check=True,
        )
        results.append(out.stdout.strip())

    run(*[child for _ in range(4)])
    assert results == ["ok"] * 4
    assert time.monotonic() - start < 1.0


def test_name_resolution(tmp_path):
    answers = []
    run(
        lambda: answers.append(
            socket.getaddrinfo("localhost", 80, type=socket.SOCK_STREAM)
        )
    )
    assert answers and answers[0]


def test_regular_files(tmp_path):
    path = tmp_path / "data.bin"
    data = os.urandom(3 << 20)
    back = []

    def files():
        with open(path, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        with open(path, "rb") as f:
            back.append(f.read())
        fd = os.open(path, os.O_RDONLY)
        try:
            back.append(os.pread(fd, 16, 1000))
        finally:
            os.close(fd)

    run(files)
    assert back == [data, data[1000:1016]]


def test_http_client_and_server_share_a_worker():
    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            body = b"x" * 100_000
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *args):
            pass

    server = http.server.HTTPServer(("127.0.0.1", 0), Handler)
    url = f"http://127.0.0.1:{server.server_port}/"
    bodies = []

    def fetch():
        with urllib.request.urlopen(url, timeout=5) as response:
            bodies.append(len(response.read()))

    with server:
        run(server.handle_request, fetch)
    assert bodies == [100_000]


def test_loops_keep_being_preempted_while_a_task_waits_on_io():
    left, right = socket.socketpair()
    stop = threading.Event()
    received = []
    counters = [0, 0]

    def spin(i):
        while not stop.is_set():
            counters[i] += 1

    spinners = [p.Thread(target=spin, args=(i,)) for i in range(2)]
    reader = p.Thread(target=lambda: received.append(left.recv(1)))
    with left, right:
        for task in (reader, *spinners):
            task.start()
        time.sleep(0.2)
        before = counters.copy()
        time.sleep(0.2)
        progressed = all(a > b for a, b in zip(counters, before, strict=True))
        right.sendall(b"!")
        reader.join(5)
        stop.set()
        for task in spinners:
            task.join(5)
    assert progressed and received == [b"!"]
    assert all(task.preemptions for task in spinners)


def test_concurrent_imports_wait_for_each_other(tmp_path, monkeypatch):
    # Module execution parks on file reads; a second task importing the same
    # module must wait for the first instead of seeing it half initialized.
    package = tmp_path / "slowpkg"
    package.mkdir()
    (package / "__init__.py").write_text(
        "import time\ntime.sleep(0.2)\nfrom . import part\nVALUE = part.VALUE\n"
    )
    (package / "part.py").write_text("VALUE = 42\n")
    monkeypatch.syspath_prepend(str(tmp_path))
    values = []

    def load():
        import slowpkg  # type: ignore[import-not-found]

        values.append(slowpkg.VALUE)

    try:
        run(*[load for _ in range(8)])
    finally:
        sys.modules.pop("slowpkg", None)
        sys.modules.pop("slowpkg.part", None)
    assert values == [42] * 8


def test_stdlib_lock_held_across_io():
    # A threading.Lock held while a task waits on I/O must park a second task
    # on the same worker rather than block the worker.
    lock = threading.Lock()
    left, right = socket.socketpair()
    order: list[object] = []

    def holder():
        with lock:
            order.append("held")
            order.append(left.recv(1))

    def contender():
        time.sleep(0.05)
        with lock:
            order.append("second")

    def sender():
        time.sleep(0.2)
        right.sendall(b"x")

    with left, right:
        run(holder, contender, sender)
    assert order == ["held", b"x", "second"]


def test_queue_and_event_park_tasks():
    import queue

    q: queue.Queue[int] = queue.Queue()
    event = threading.Event()
    got = []

    def consumer():
        got.append(q.get(timeout=5))
        event.wait(5)
        got.append(event.is_set())

    def producer():
        time.sleep(0.05)
        q.put(7)
        time.sleep(0.05)
        event.set()

    run(consumer, producer)
    assert got == [7, True]


def test_uncovered_block_is_reported_as_stall():
    import _thread

    native = _thread.allocate_lock()  # a raw native lock: not cooperative
    native.acquire()
    tasks = [p.Thread(target=native.acquire), p.Thread(target=lambda: None)]
    for task in tasks:
        task.start()
    try:
        deadline = time.monotonic() + 5
        while p.stats()["stalls"] == 0:
            assert time.monotonic() < deadline
            time.sleep(0.01)
    finally:
        native.release()
        for task in tasks:
            task.join(5)
    assert not any(task.is_alive() for task in tasks)
