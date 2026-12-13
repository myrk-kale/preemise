"""Failure modes with a defined outcome.

Each scenario runs in its own interpreter: forking, signals and shutdown
cannot be exercised safely inside the pytest process.
"""

import signal
import subprocess
import sys
import textwrap

import pytest

import preemise as p

pytestmark = pytest.mark.skipif(
    not sys.platform.startswith("linux"), reason="the native I/O layer is Linux only"
)


def run(script: str, timeout: float = 20.0) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, "-W", "ignore::DeprecationWarning", "-c", textwrap.dedent(script)],
        capture_output=True,
        text=True,
        timeout=timeout,
        check=False,
    )


def test_fork_inside_a_task_is_refused():
    result = run(
        """
        import os, preemise as p
        seen = []
        def work():
            try:
                os.fork()
            except RuntimeError as exc:
                seen.append(str(exc))
        t = p.Thread(target=work); t.start(); t.join(5)
        print(seen)
        """
    )
    assert result.returncode == 0, result.stderr
    assert "inside a Preemise task is not supported" in result.stdout


def test_forked_child_cannot_start_tasks_and_exits_cleanly():
    result = run(
        """
        import os, sys, time, preemise as p
        t = p.Thread(target=lambda: time.sleep(0.3)); t.start()
        pid = os.fork()
        if pid == 0:
            try:
                p.Thread(target=lambda: None).start()
            except RuntimeError as exc:
                print("child:", exc, flush=True)
                sys.exit(3)
            sys.exit(4)
        _, status = os.waitpid(pid, 0)
        t.join(5)
        print("exit", os.waitstatus_to_exitcode(status))
        """
    )
    assert result.returncode == 0, result.stderr
    assert "created by fork()" in result.stdout
    assert "exit 3" in result.stdout


def test_fork_before_the_runtime_starts_is_unaffected():
    result = run(
        """
        import os, sys, preemise as p
        pid = os.fork()
        if pid == 0:
            t = p.Thread(target=lambda: print("child task", flush=True))
            t.start(); t.join(5)
            sys.exit(0)
        _, status = os.waitpid(pid, 0)
        print("exit", os.waitstatus_to_exitcode(status))
        """
    )
    assert "child task" in result.stdout
    assert "exit 0" in result.stdout


def test_ctrl_c_interrupts_join_with_a_parked_task():
    result = run(
        """
        import os, signal, time, preemise as p
        r, w = os.pipe()
        t = p.Thread(target=lambda: os.read(r, 1), daemon=True); t.start()
        time.sleep(0.3)
        try:
            os.kill(os.getpid(), signal.SIGINT)
            t.join()
        except KeyboardInterrupt:
            print("interrupted", t.is_alive(), flush=True)
        """
    )
    assert result.returncode == 0, result.stderr
    assert "interrupted True" in result.stdout


def test_second_ctrl_c_ends_a_process_stuck_on_a_parked_task():
    # Same as threading: a non-daemon task keeps the process alive at exit and
    # an interrupt during that wait ends it.
    script = textwrap.dedent(
        """
        import os, time, preemise as p
        r, w = os.pipe()
        p.Thread(target=lambda: os.read(r, 1)).start()
        time.sleep(0.3)
        print("ready", flush=True)
        """
    )
    proc = subprocess.Popen(
        [sys.executable, "-c", script], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True
    )
    assert proc.stdout is not None
    assert proc.stdout.readline().strip() == "ready"
    try:
        proc.wait(timeout=1.5)
        pytest.fail("the process should still be waiting for the task")
    except subprocess.TimeoutExpired:
        pass
    proc.send_signal(signal.SIGINT)
    proc.wait(timeout=10)
    proc.stderr.close()  # type: ignore[union-attr]
    proc.stdout.close()


def test_failing_park_falls_back_to_blocking():
    result = run(
        """
        import os, sys, time, preemise as p
        from preemise import _native
        p.Thread(target=lambda: None).start()
        def broken(fd, timeout):
            raise ValueError("park is broken")
        _native.set_io_park(broken)
        hooks = []
        sys.unraisablehook = lambda u: hooks.append(type(u.exc_value).__name__)
        r, w = os.pipe()
        out = []
        reader = p.Thread(target=lambda: out.append(os.read(r, 5)))
        reader.start()
        time.sleep(0.2)
        os.write(w, b"hello")
        reader.join(5)
        print(out, hooks)
        """
    )
    assert result.returncode == 0, result.stderr
    assert "[b'hello']" in result.stdout
    assert "ValueError" in result.stdout


def test_shutdown_refuses_while_tasks_are_alive():
    p.configure(workers=1)
    release = p.Event()
    task = p.Thread(target=release.wait)
    task.start()
    try:
        with pytest.raises(RuntimeError, match="idle runtime"):
            p.shutdown()
    finally:
        release.set()
        task.join(5)
        p.shutdown()
