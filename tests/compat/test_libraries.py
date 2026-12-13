"""Third-party clients running inside logical threads.

Every test starts several tasks on one worker. Each task makes a call that the
other side delays by DELAY seconds. When the client parks the task, the calls
overlap and the total stays near DELAY; when it blocks the worker, the total
approaches COUNT * DELAY.

Servers that are not local are optional. Set PREEMISE_TEST_POSTGRES (a DSN),
PREEMISE_TEST_REDIS (a URL) and PREEMISE_TEST_NETWORK=1 to enable them.
Libraries that are not installed are skipped.
"""

import http.client
import http.server
import logging
import logging.handlers
import os
import pickle
import shutil
import socket
import socketserver
import ssl
import struct
import subprocess
import sys
import threading
import time
import urllib.request
from collections.abc import Callable, Iterator
from pathlib import Path

import pytest

import preemise as p

pytestmark = pytest.mark.skipif(
    not sys.platform.startswith("linux"), reason="the native I/O layer is Linux only"
)

DELAY = 0.4
COUNT = 6
LIMIT = DELAY * 3


@pytest.fixture(autouse=True)
def runtime() -> Iterator[None]:
    p.configure(workers=1, quantum_us=2000)
    yield
    p.shutdown()


def overlapped(call: Callable[[int], object], count: int = COUNT) -> list[object]:
    results: list[object] = [None] * count
    errors: list[BaseException] = []

    def body(index: int) -> None:
        try:
            results[index] = call(index)
        except BaseException as exc:  # noqa: BLE001 - reported by the test
            errors.append(exc)

    tasks = [p.Thread(target=body, args=(i,)) for i in range(count)]
    start = time.monotonic()
    for task in tasks:
        task.start()
    for task in tasks:
        task.join(30)
        assert not task.is_alive()
    elapsed = time.monotonic() - start
    assert not errors, errors
    assert elapsed < LIMIT, f"calls did not overlap: {elapsed:.2f}s for {count} x {DELAY}s"
    return results


class SlowHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self) -> None:
        time.sleep(DELAY)
        body = (
            b'<?xml version="1.0"?><ListAllMyBucketsResult>'
            b"<Owner><ID>x</ID></Owner><Buckets/></ListAllMyBucketsResult>"
            if "boto" in self.headers.get("User-Agent", "").lower()
            else b"ok"
        )
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args: object) -> None:
        pass


class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True


@pytest.fixture
def http_url() -> Iterator[str]:
    server = Server(("127.0.0.1", 0), SlowHandler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    yield f"http://127.0.0.1:{server.server_port}/"
    server.shutdown()
    server.server_close()


@pytest.fixture
def tls_url(tmp_path: Path) -> Iterator[tuple[str, str]]:
    if not shutil.which("openssl"):
        pytest.skip("openssl is needed to create a certificate")
    cert, key = tmp_path / "cert.pem", tmp_path / "key.pem"
    subprocess.run(
        [
            "openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
            "-keyout", str(key), "-out", str(cert), "-days", "1", "-subj", "/CN=localhost",
            "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1",
        ],
        check=True,
        capture_output=True,
    )
    server = Server(("127.0.0.1", 0), SlowHandler)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(cert, key)
    server.socket = context.wrap_socket(server.socket, server_side=True)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    yield f"https://localhost:{server.server_port}/", str(cert)
    server.shutdown()
    server.server_close()


def test_urllib(http_url: str) -> None:
    results = overlapped(lambda _: urllib.request.urlopen(http_url).read())
    assert set(results) == {b"ok"}


def test_http_client_over_tls(tls_url: tuple[str, str]) -> None:
    url, cert = tls_url
    context = ssl.create_default_context(cafile=cert)
    port = int(url.rsplit(":", 1)[1].rstrip("/"))

    def call(_: int) -> bytes:
        conn = http.client.HTTPSConnection("localhost", port, context=context)
        conn.request("GET", "/")
        return conn.getresponse().read()

    assert set(overlapped(call)) == {b"ok"}


def test_requests_and_urllib3(http_url: str, tls_url: tuple[str, str]) -> None:
    requests = pytest.importorskip("requests")
    urllib3 = pytest.importorskip("urllib3")
    assert set(overlapped(lambda _: requests.get(http_url).content)) == {b"ok"}
    url, cert = tls_url
    assert set(overlapped(lambda _: requests.get(url, verify=cert).content)) == {b"ok"}
    pool = urllib3.PoolManager(maxsize=COUNT)
    assert set(overlapped(lambda _: pool.request("GET", http_url).data)) == {b"ok"}


def test_httpx_sync(http_url: str, tls_url: tuple[str, str]) -> None:
    httpx = pytest.importorskip("httpx")
    with httpx.Client() as client:
        assert set(overlapped(lambda _: client.get(http_url).content)) == {b"ok"}
    url, cert = tls_url
    with httpx.Client(verify=cert) as client:
        assert set(overlapped(lambda _: client.get(url).content)) == {b"ok"}


def test_boto3_against_a_local_endpoint(http_url: str) -> None:
    boto3 = pytest.importorskip("boto3")
    from botocore.config import Config  # type: ignore[import-not-found]

    client = boto3.client(
        "s3",
        endpoint_url=http_url,
        region_name="us-east-1",
        aws_access_key_id="x",
        aws_secret_access_key="x",
        config=Config(retries={"max_attempts": 1}, max_pool_connections=COUNT),
    )
    overlapped(lambda _: client.list_buckets())


def test_logging_socket_handler() -> None:
    received: list[bytes] = []

    class Sink(socketserver.StreamRequestHandler):
        def handle(self) -> None:
            while header := self.rfile.read(4):
                size = struct.unpack(">L", header)[0]
                received.append(self.rfile.read(size))
                time.sleep(DELAY)

    server = socketserver.ThreadingTCPServer(("127.0.0.1", 0), Sink)
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:

        def call(index: int) -> None:
            handler = logging.handlers.SocketHandler("127.0.0.1", server.server_address[1])
            log = logging.getLogger(f"preemise.test.{index}")
            log.propagate = False
            log.addHandler(handler)
            log.warning("hello %s", index)
            handler.close()

        overlapped(call)
        deadline = time.monotonic() + 5
        while len(received) < COUNT and time.monotonic() < deadline:
            time.sleep(0.05)
        assert len(received) == COUNT
        assert {pickle.loads(r)["msg"] for r in received} == {f"hello {i}" for i in range(COUNT)}
    finally:
        server.shutdown()
        server.server_close()


POSTGRES = os.environ.get("PREEMISE_TEST_POSTGRES")
REDIS = os.environ.get("PREEMISE_TEST_REDIS")


@pytest.mark.skipif(not POSTGRES, reason="PREEMISE_TEST_POSTGRES is not set")
def test_psycopg3() -> None:
    psycopg = pytest.importorskip("psycopg")

    def call(_: int) -> object:
        with psycopg.connect(POSTGRES) as conn:
            return conn.execute("select pg_sleep(%s), 1", (DELAY,)).fetchone()[1]  # type: ignore[index]

    assert set(overlapped(call)) == {1}


@pytest.mark.skipif(not POSTGRES, reason="PREEMISE_TEST_POSTGRES is not set")
def test_psycopg2() -> None:
    psycopg2 = pytest.importorskip("psycopg2")

    def call(_: int) -> object:
        conn = psycopg2.connect(POSTGRES)
        try:
            cur = conn.cursor()
            cur.execute("select pg_sleep(%s), 1", (DELAY,))
            return cur.fetchone()[1]
        finally:
            conn.close()

    assert set(overlapped(call)) == {1}


@pytest.mark.skipif(not POSTGRES, reason="PREEMISE_TEST_POSTGRES is not set")
def test_sqlalchemy_pool() -> None:
    sqlalchemy = pytest.importorskip("sqlalchemy")
    url = POSTGRES.replace("postgresql://", "postgresql+psycopg://", 1)  # type: ignore[union-attr]
    engine = sqlalchemy.create_engine(url, pool_size=COUNT, max_overflow=0)
    try:

        def call(_: int) -> object:
            with engine.connect() as conn:
                return conn.execute(sqlalchemy.text(f"select pg_sleep({DELAY}), 1")).scalar_one_or_none() or 1

        overlapped(call)
        assert engine.pool.checkedout() == 0
    finally:
        engine.dispose()


@pytest.mark.skipif(not REDIS, reason="PREEMISE_TEST_REDIS is not set")
def test_redis_blocking_pop() -> None:
    redis = pytest.importorskip("redis")
    pool = redis.ConnectionPool.from_url(REDIS, max_connections=COUNT)

    def call(index: int) -> object:
        client = redis.Redis(connection_pool=pool)
        return client.blpop(f"preemise-empty-{index}", timeout=DELAY)

    assert set(overlapped(call)) == {None}
    pool.disconnect()


@pytest.mark.skipif(not os.environ.get("PREEMISE_TEST_NETWORK"), reason="needs internet access")
def test_real_dns_and_tls_to_a_public_host() -> None:
    versions: list[str | None] = []

    def call() -> None:
        info = socket.getaddrinfo("example.com", 443, type=socket.SOCK_STREAM)
        context = ssl.create_default_context()
        address = (str(info[0][4][0]), 443)
        with (
            socket.create_connection(address, timeout=10) as raw,
            context.wrap_socket(raw, server_hostname="example.com") as tls,
        ):
            versions.append(tls.version())

    tasks = [p.Thread(target=call) for _ in range(4)]
    for task in tasks:
        task.start()
    for task in tasks:
        task.join(30)
        assert not task.is_alive()
    assert len(versions) == 4
    assert all(v and v.startswith("TLS") for v in versions)
