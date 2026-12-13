"""Synchronous stream operations on nonblocking file descriptors."""

import errno
import socket as _socket
import time
from collections.abc import Callable
from functools import partial
from typing import Any

from ._runtime import _deadline, wait_readable, wait_writable


class socket(_socket.socket):
    def __init__(
        self,
        family: int = -1,
        type: int = -1,
        proto: int = -1,
        fileno: int | None = None,
    ) -> None:
        super().__init__(family, type, proto, fileno)
        self.settimeout(_socket.getdefaulttimeout())

    def settimeout(self, value: float | None) -> None:
        if value is not None and value < 0:
            raise ValueError("timeout must be nonnegative")
        _deadline(value)
        self._timeout = value
        super().setblocking(False)

    def setblocking(self, flag: bool) -> None:
        self.settimeout(None if flag else 0.0)

    def gettimeout(self) -> float | None:
        return self._timeout

    def getblocking(self) -> bool:
        return self._timeout != 0

    def _retry[T](
        self, operation: Callable[[], T], write: bool, end: float | None
    ) -> T:
        wait = wait_writable if write else wait_readable
        while True:
            try:
                return operation()
            except BlockingIOError:
                if self._timeout == 0:
                    raise
            remaining = None if end is None else end - time.monotonic()
            if (remaining is not None and remaining <= 0) or not wait(self, remaining):
                raise TimeoutError("timed out")

    def recv(self, bufsize: int, flags: int = 0) -> bytes:
        receive = super().recv
        return self._retry(
            lambda: receive(bufsize, flags), False, _deadline(self._timeout)
        )

    def send(self, data: Any, flags: int = 0) -> int:
        send = super().send
        return self._retry(lambda: send(data, flags), True, _deadline(self._timeout))

    def sendall(self, data: Any, flags: int = 0) -> None:
        send = super().send
        end = _deadline(self._timeout)
        view = memoryview(data).cast("B")
        while view:
            count = self._retry(partial(send, view, flags), True, end)
            if not count:
                raise ConnectionError("socket closed during send")
            view = view[count:]

    def connect(self, address: Any) -> None:
        try:
            super().connect(address)
        except BlockingIOError as exc:
            if self._timeout == 0 or exc.errno not in (
                errno.EINPROGRESS,
                errno.EALREADY,
            ):
                raise
            if not wait_writable(self, self._timeout):
                raise TimeoutError("timed out") from None
            error = self.getsockopt(_socket.SOL_SOCKET, _socket.SO_ERROR)
            if error:
                raise OSError(
                    error, errno.errorcode.get(error, "connect failed")
                ) from None

    def accept(self) -> tuple[socket, Any]:
        peer, address = self._retry(super().accept, False, _deadline(self._timeout))
        return socket(fileno=peer.detach()), address


def socketpair(
    family: int = _socket.AF_UNIX, type: int = _socket.SOCK_STREAM, proto: int = 0
) -> tuple[socket, socket]:
    left, right = _socket.socketpair(family, type, proto)
    return socket(fileno=left.detach()), socket(fileno=right.detach())
