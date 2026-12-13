#ifndef PREEMISE_IOHOOK_H
#define PREEMISE_IOHOOK_H

#include <Python.h>

/* Thread state of the logical thread running on this OS thread, or NULL
   outside a dispatch. Provided by _native.c. */
PyThreadState *preemise_io_tstate(void);

/* Rewrites the entries that loaded objects use to reach blocking libc
   functions. Idempotent; returns 0 or an errno value. No-op off Linux. */
int iohook_install(void);

/* Callable(fd, timeout) -> int used to park a task: fd is a descriptor to
   wait readable or -1, timeout is in seconds or negative for none. It
   returns 1 when ready, 0 on timeout and -1 when the task cannot park. */
void iohook_set_park(PyObject *callable);

#endif
