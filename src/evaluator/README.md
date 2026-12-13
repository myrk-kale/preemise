# Tier-one evaluator

The four unmodified headers in `cpython/` come from the `Python/` directory
of the [CPython 3.15.3 source release](https://www.python.org/ftp/python/3.15.3/Python-3.15.3.tar.xz).
SHA-256 of the archive is `56662f9aa410e0477977b21dcda5f81884e5e0083c915e7259d2f4ccde4fb1a8`.
The PSF license and history are in LICENSE.cpython.

eval.c adapts the frame prologue, trampoline and error exit from Python/ceval.c.
It uses the generated tier-one dispatch table with extension-owned periodic
checks. It compiles into the extension against the installed CPython headers.
The host executable and standard library are unchanged. When updating the
supported patch version, synchronize all four headers and compare the entry
and exit paths with the matching upstream evaluator before changing the guard.

## Performance

The official executables are linked with LTO and PGO. Their opcode handlers
inline small runtime functions that an extension can only call through the
dynamic linker, and the extension cannot read the interpreter's thread-state
TLS variable. Without countermeasures the same handlers ran ~20-30% slower
in the extension. Two things close most of that gap:

- `inline.h` holds copies of the hot helpers from the 3.15.3 sources
  (`_Py_Dealloc`, the fast path of `_Py_MergeZeroLocalRefcount`, compact int
  arithmetic, `PyLong_FromLong`, `_Py_NewReference`, float allocation, list
  item access, frame pop, calls into C functions) and a thread-state cache. Every copy keeps only the fast path
  and calls the exported function otherwise. Synchronize it together with
  the headers.
- `setup.py` builds the extension with profile-guided optimization, training
  it with `pgo_train.py`. GCC and Clang are supported; any failure falls back
  to a plain build, and `PREEMISE_PGO=0` disables it.

`benchmarks/evaluator.py` measures the remaining cost against the default
evaluator, one process per sample. Some processes run allocation-heavy loops
about twice as slowly with either evaluator, depending on where the heap
lands; compare medians over many processes, never single runs. The tail-calling dispatch of the official
builds was measured slower than computed gotos here, with and without PGO.
