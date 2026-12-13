# Preemise 0.2.0b1 (beta, for controlled production use)

Preemptive logical threads for CPython 3.15.3, built on greenlet, a PEP 523
evaluator and a native blocking I/O layer. This is a beta: use it where you
can watch it and roll it back. It is not a 1.0.

## What is in this release

- Scheduler with a CPU-time quantum, preempted from inside the evaluator
  (no `sys.monitoring`, no loop rewriting, stock CPython only).
- Linux blocking I/O layer: libc calls and stdlib locks, queues and
  sockets park the task and free the worker. File I/O, DNS and `waitpid`
  go to a helper thread pool.
- `python -m preemise` launcher, `preemise.Thread`, locks, events, queues
  and `stats()` (including `stalls`).
- Wheels for CPython 3.15.3 with and without the GIL, on x86-64 and ARM64.
  Both ABIs pass the 34-test suite on both architectures in CI.

## Supported scope

- Linux only. macOS builds and tests, but has no native I/O layer.
- CPython `==3.15.3` exactly. The package reads interpreter internals, so
  each CPython patch release needs a new Preemise release.
- The free-threaded build is the recommended one; the GIL build is also
  tested.
- Tracing, coverage, profilers and debuggers that install their own PEP 523
  evaluator are incompatible, as are JIT builds, subinterpreters and
  `fork()` after startup.

## Known gaps

- Wheels are tagged `linux_x86_64` / `linux_aarch64`, not manylinux, and
  are attached here, not on PyPI. Install with
  `pip install <wheel url>` or from the sdist.
- Not yet done: sanitizer runs (ASan, UBSan, TSan), multi-hour soak tests,
  and a compatibility matrix for real libraries (ssl, requests, httpx,
  psycopg, redis-py, SQLAlchemy, boto3).
- Failure behaviour for Ctrl-C with parked tasks, exceptions raised while
  parking, and a second evaluator is documented but not hardened.
- No work stealing: a task stays on the worker where it started.
- No benchmarks on production x86-64 hardware yet; the numbers in the
  README come from Linux ARM64 in Docker.
- Syscalls that bypass libc, native locks inside extensions, and direct
  file and stdout writes still block the worker.
