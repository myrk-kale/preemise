# Preemise

Experimental preemptive logical threads for stock CPython 3.15.3 on Linux
and macOS. The extension installs a PEP 523 evaluator and runs Python loops
with or without the GIL. Use the free-threaded build for parallel execution.
Building the extension requires a C compiler and the matching CPython
development headers, including the internal headers. No interpreter rebuild
or application bytecode rewriting is required.

```sh
uv sync --locked --python 3.15.3t
uv run --python 3.15.3t python app.py
```

```python
import preemise as threading

threading.configure(workers=1, quantum_us=2000)
counts = [0] * 100
stop = False


def work(i):
    while not stop:
        counts[i] += 1


tasks = [threading.Thread(target=work, args=(i,)) for i in range(100)]
for task in tasks:
    task.start()
while not all(counts):
    threading.sleep(0.01)
stop = True
for task in tasks:
    task.join()
print(min(counts), threading.stats())
threading.shutdown()
```

To run a single existing script with its original `import threading`:

```sh
VTHREAD_WORKERS=4 VTHREAD_QUANTUM_US=2000 uv run --python 3.15.3t python -m preemise app.py
```

The launcher redirects direct imports of threading and queue in the entry
script to Preemise (on macOS also time.sleep and socket). Blocking I/O needs no redirection: once the first
logical thread starts, stdlib and extension calls made from logical threads
stop holding their worker (see [Blocking I/O](#blocking-io)). The default worker limit is the smaller of four and the available
CPU count. The first start launches the monitor. Call shutdown after all tasks
finish to join workers, stop the monitor and release runtime resources before
reconfiguring. Interpreter shutdown waits for non-daemon tasks.

## How scheduling works

Each worker owns a FIFO ready queue and runs one stackful greenlet at a time.
A new task goes to a least-loaded worker and stays there. Each dispatch has a
separate CPU budget. One native monitor sleeps when all workers have at
most one live task. It samples CPU clocks on contended workers at roughly
100 µs intervals. The default budget is 2 ms of worker CPU.

### PEP 523 evaluator

The first logical thread installs the frame evaluator for the interpreter.
Frames outside a logical dispatch use CPython's default evaluator. On a
worker, [eval.c](src/evaluator/eval.c) executes the frame using the matching
tier-one opcode handlers. It checks a per-worker atomic flag at loop back
edges, frame resumes and eligible calls after processing CPython's pending
events. The handlers save and restore the stack pointer around these checks.
The flag lives as long as the worker, so a task resumed after a context
switch sees the current dispatch's budget.

When the budget expires, the monitor sets that flag. Only the worker switches
stacks. A checkpoint defers the switch while tracing, handling an error,
near recursion limits, in a CPython critical section or holding the runtime
lock. Calls into C can overrun the budget. The monitor does not attach to
Python or create objects. The evaluator takes no event slots and does not
depend on reference-count finalization.

`shutdown()` restores the original evaluator. The old `monitor_loops`
argument and `VTHREAD_FRAME_ONLY` setting have been removed. Both interpreter
variants use the same evaluator. The exact patch version is pinned because
the [opcode handlers and frame layout](src/evaluator/README.md) are private
to that release. The PSF license is included in [LICENSE.cpython](LICENSE.cpython).

### Blocking I/O

Preemption happens at evaluator checkpoints, so a task blocked in the kernel
would hold its worker until the call returned. Two process-wide layers,
installed when the first logical thread starts, prevent that. Outside
logical threads both behave exactly as before.

- [iohook.c](src/runtime/iohook.c) rewrites the GOT entries that loaded
  objects use to reach blocking libc functions: the interpreter and its
  extension modules (socket, select, ssl, os, time, subprocess), third-party
  extensions and their shared libraries, including ones loaded later. Inside
  a logical thread, a socket, pipe, terminal or epoll call that would block
  parks the task on the worker's selector, and sleeps park on a timer.
  Calls without readiness notification run on a helper thread while the
  task is parked: regular file reads (directly from the page cache where
  the filesystem supports RWF_NOWAIT), name resolution, `waitpid` and
  `fsync`. Critical sections that the caller suspended stay out of the
  shared thread state while it is parked.
- [_patch.py](src/preemise/_patch.py) replaces `threading.Lock`, `RLock`
  and the locks of the import system with versions that park logical
  threads and wait natively in OS threads. Without it, a lock held across
  a parked call would deadlock a worker, and concurrent imports would see
  half-initialized modules. `Condition`, `Event`, `Semaphore`,
  `queue.Queue` and `concurrent.futures` build on these locks.

Not covered: system calls that bypass libc, native locks inside C
extensions, page faults on mapped files, and `stdio` `FILE` reads inside C
code. Writes to regular files and to stdout/stderr stay direct: they copy
into kernel buffers, and parking inside them would let another task
re-enter the shared buffered file object. `stats()["stalls"]` counts the
times a worker with waiting tasks sat for 50 ms in a call that used no
CPU, which points at such a block.

`stats()` reports live workers and tasks, total preemptions, the split
between backward jumps (`loop_preemptions`) and other checkpoints
(`frame_preemptions`), and `stalls`. Each Thread exposes cpu_ns and preemptions updated after
each slice. Logical ident values are negative and distinct from native_id,
which becomes available on first dispatch.

## Compatibility boundaries

- Thread supports start, run, join, daemon, name, is_alive and excepthook.
  Local attributes and context variables follow the task. C TLS and the
  standard library's threading.local follow the worker.
- Waiting on stdlib locks, queues, events and blocking I/O parks the task
  and leaves its worker available (Linux; see Blocking I/O). Preemise
  Lock, RLock, Event, Condition, Semaphore, BoundedSemaphore, Barrier,
  sleep and preemise.queue.Queue remain available. Logical threads on a
  worker share its OS thread: C code that checks ownership by thread
  identity, such as a buffered file object used by two tasks at once,
  sees them as one thread. A raw native lock (`_thread.allocate_lock`, or
  one inside an extension) still blocks the worker.
- preemise.socket, wait_readable and wait_writable remain for explicit
  waits. On macOS the native I/O layer is not installed; use them there.
- Use a release build with tier-one execution. JIT builds, subinterpreters, fork
  after startup, nested greenlet schedulers, arbitrary native callbacks
  holding locks and simultaneous tracing tools are unsupported. Avoid
  running unverified extensions inside tasks. `open`, `stat` and other
  metadata calls run directly.

## Performance

Run `uv run --locked --python 3.15.3t python benchmarks/compare.py`.
[Raw measurements](benchmarks/linux-arm64.txt) are from Linux ARM64 in
Colima with four CPUs, CPython 3.15.3t, four workers and the default budget.
Each participant ran in a fresh process in alternating order over seven rounds.
Times are medians in milliseconds. The native participants do not import Preemise.

| Workload | threading.Thread | ThreadPoolExecutor (4) | Preemise |
| --- | ---: | ---: | ---: |
| 256 tasks × 2,000 increments | 15.599 | 3.339 | 5.534 |
| Same with a 5 ms `time.sleep` per task | 24.438 | 384.085 | 12.267 |
| 100 tasks × 400,000 increments | 143.114 | 135.834 | 136.953 |

Batch timing includes task creation, execution, joins and shutdown. The pool
has only four simultaneous blocking sleeps. The CPU case requires preemptions.
The shorter tasks can complete within a single quantum. Single-worker loop
measurements in the raw output time only the loop after warmup. One million increments
took 9.752 ms in a logical task and 10.489 ms in a native thread. The same
loop on the main thread with an idle worker took 10.468 ms versus 10.480 ms
without Preemise.

`benchmarks/evaluator.py` isolates the cost of the evaluator itself: the
same function on the same thread, through the default evaluator or inside an
uncontended task, each sample in a fresh process. Over ten process pairs per
workload, the extension evaluator was faster than the default one on 3.15.3t
for every workload except dict-heavy code (3.4% slower), and on 3.15.3 it
ranged from 7% faster on calls to 8.9% slower on floats. The extension is
built with profile-guided optimization; see
[src/evaluator/README.md](src/evaluator/README.md).

## Development

```sh
uv run --locked --python 3.15.3t python -m pytest
uv run --locked --python 3.15.3 python -m pytest
uv run --locked --python 3.15.3 mypy
uv run --locked --python 3.15.3 ruff check .
uv build
```

After editing C sources, rebuild with `uv sync --reinstall-package preemise`
using the desired Python variant. The two ABIs require separate wheels.
