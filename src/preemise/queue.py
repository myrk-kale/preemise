import queue

from ._sync import Condition, Lock

Empty = queue.Empty
Full = queue.Full
ShutDown = queue.ShutDown


class Queue[T](queue.Queue[T]):
    def __init__(self, maxsize: int = 0) -> None:
        super().__init__(maxsize)
        mutex = Lock()
        self.mutex = mutex  # type: ignore[assignment]
        self.not_empty = Condition(mutex)  # type: ignore[assignment]
        self.not_full = Condition(mutex)  # type: ignore[assignment]
        self.all_tasks_done = Condition(mutex)  # type: ignore[assignment]
