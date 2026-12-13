#ifndef PREEMISE_EVAL_H
#define PREEMISE_EVAL_H

#include <Python.h>
#include <stdatomic.h>
#include <stdbool.h>

PyObject *preemise_eval(PyThreadState *, struct _PyInterpreterFrame *, int);
atomic_bool *preemise_request_flag(void);
int preemise_checkpoint(PyThreadState *, bool);

#endif
