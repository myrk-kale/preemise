#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include <stdbool.h>
#ifdef __linux__
#include <sys/epoll.h>
#endif
#include "../runtime/monitor.h"
#include "../runtime/iohook.h"
#include "../evaluator/eval.h"

typedef struct {
    Budget budget;
    PyObject *suspend;
    PyObject *locked;
    PyThreadState *tstate;
    bool switching;
} Dispatch;

static _Thread_local Dispatch *current;
static bool installed;

PyThreadState *preemise_io_tstate(void)
{
    Dispatch *d = current;
    return d && !d->switching ? d->tstate : NULL;
}

atomic_bool *preemise_request_flag(void)
{
    return current ? &current->budget.flags->requested : NULL;
}

int preemise_checkpoint(PyThreadState *ts, bool loop)
{
    Dispatch *d = current;
    if (!d || d->switching)
        return 0;
    if (ts->tracing || ts->critical_section ||
        ts->recursion_headroom || ts->py_recursion_remaining < 10 || PyErr_Occurred())
        return 0;
    d->switching = true;
    PyObject *owned = PyObject_CallNoArgs(d->locked);
    if (!owned) {
        d->switching = false;
        return -1;
    }
    bool defer = owned != Py_False;
    Py_DECREF(owned);
    if (defer) {
        d->switching = false;
        return 0;
    }

    /* The suspended stack resumes in a different dispatch. */
    PyObject *suspend = Py_NewRef(d->suspend);
    PyObject *result = PyObject_CallOneArg(suspend, loop ? Py_True : Py_False);
    Py_DECREF(suspend);
    if (!result)
        return -1;
    Py_DECREF(result);
    return 0;
}

static PyObject *install(PyObject *self, PyObject *unused)
{
    PyInterpreterState *interp = PyInterpreterState_Get();
    if (installed || _PyInterpreterState_GetEvalFrameFunc(interp) != _PyEval_EvalFrameDefault) {
        PyErr_SetString(PyExc_RuntimeError, "another frame evaluator is installed");
        return NULL;
    }
    if (Py_IsFinalizing()) {
        PyErr_SetString(PyExc_RuntimeError, "cannot start during shutdown");
        return NULL;
    }
    int err = iohook_install();
    if (!err)
        err = monitor_start();
    if (err) {
        errno = err;
        return PyErr_SetFromErrno(PyExc_OSError);
    }
    _PyInterpreterState_SetEvalFrameFunc(interp, preemise_eval);
    _PyInterpreterState_SetEvalFrameAllowSpecialization(interp, 1);
    installed = true;
    Py_RETURN_NONE;
}

static PyObject *uninstall(PyObject *self, PyObject *unused)
{
    PyInterpreterState *interp = PyInterpreterState_Get();
    if (installed) {
        if (_PyInterpreterState_GetEvalFrameFunc(interp) == preemise_eval)
            _PyInterpreterState_SetEvalFrameFunc(interp, _PyEval_EvalFrameDefault);
        Py_BEGIN_ALLOW_THREADS
        monitor_stop();
        Py_END_ALLOW_THREADS
        installed = false;
    }
    Py_RETURN_NONE;
}

#define LOAD_NAME "preemise.load"

static void free_load(PyObject *capsule)
{
    PyMem_Free(PyCapsule_GetPointer(capsule, LOAD_NAME));
}

static PyObject *new_load(PyObject *self, PyObject *unused)
{
    WorkerFlags *flag = PyMem_Malloc(sizeof(*flag));
    if (!flag)
        return PyErr_NoMemory();
    atomic_init(&flag->contended, false);
    atomic_init(&flag->requested, false);
    atomic_init(&flag->stalls, 0);
    PyObject *result = PyCapsule_New(flag, LOAD_NAME, free_load);
    if (!result)
        PyMem_Free(flag);
    return result;
}

static PyObject *set_load(PyObject *self, PyObject *args)
{
    PyObject *capsule;
    int contended;
    if (!PyArg_ParseTuple(args, "Op", &capsule, &contended))
        return NULL;
    WorkerFlags *flag = PyCapsule_GetPointer(capsule, LOAD_NAME);
    if (!flag)
        return NULL;
    atomic_store_explicit(&flag->contended, contended, memory_order_relaxed);
    if (contended)
        monitor_wake();
    Py_RETURN_NONE;
}

static PyObject *stalls(PyObject *self, PyObject *capsule)
{
    WorkerFlags *flag = PyCapsule_GetPointer(capsule, LOAD_NAME);
    if (!flag)
        return NULL;
    return PyLong_FromUnsignedLong(atomic_load_explicit(&flag->stalls, memory_order_relaxed));
}

/* Ready descriptors of an epoll set, without waiting. The scheduler polls
   between slices while tasks are runnable; staying attached there avoids
   the GIL churn that starves threads waiting for it in the GIL build. */
static PyObject *ready_fds(PyObject *self, PyObject *arg)
{
#ifdef __linux__
    int ep = PyLong_AsInt(arg);
    if (ep == -1 && PyErr_Occurred())
        return NULL;
    struct epoll_event events[64];
    int count = epoll_wait(ep, events, 64, 0);
    if (count < 0) {
        if (errno != EINTR)
            return PyErr_SetFromErrno(PyExc_OSError);
        count = 0;
    }
    PyObject *result = PyList_New(count);
    if (!result)
        return NULL;
    for (int i = 0; i < count; i++) {
        PyObject *fd = PyLong_FromLong(events[i].data.fd);
        if (!fd) {
            Py_DECREF(result);
            return NULL;
        }
        PyList_SET_ITEM(result, i, fd);
    }
    return result;
#else
    PyErr_SetString(PyExc_NotImplementedError, "epoll is Linux only");
    return NULL;
#endif
}

static PyObject *dispatch(PyObject *self, PyObject *args)
{
    PyObject *run, *load;
    Dispatch d = {0};
    int quantum;
    if (!PyArg_ParseTuple(args, "OOOiO", &run, &d.suspend, &d.locked, &quantum, &load))
        return NULL;
    d.budget.flags = PyCapsule_GetPointer(load, LOAD_NAME);
    if (!d.budget.flags)
        return NULL;
    if (current || quantum <= 0 || !installed) {
        PyErr_SetString(PyExc_RuntimeError, "invalid or nested dispatch");
        return NULL;
    }
    int err = budget_begin(&d.budget, quantum);
    if (err) {
        errno = err;
        return PyErr_SetFromErrno(PyExc_OSError);
    }
    d.tstate = PyThreadState_Get();
    current = &d;
    PyObject *result = PyObject_CallNoArgs(run);
    current = NULL;
    int64_t elapsed = budget_end(&d.budget);
    if (!result)
        return NULL;
    return Py_BuildValue("(NL)", result, (long long)elapsed);
}

static PyObject *set_io_park(PyObject *self, PyObject *callable)
{
    if (!PyCallable_Check(callable)) {
        PyErr_SetString(PyExc_TypeError, "park must be callable");
        return NULL;
    }
    iohook_set_park(callable);
    Py_RETURN_NONE;
}

static PyMethodDef methods[] = {
    {"set_io_park", set_io_park, METH_O, NULL},
    {"stalls", stalls, METH_O, NULL},
    {"ready_fds", ready_fds, METH_O, NULL},
    {"new_load", new_load, METH_NOARGS, NULL},
    {"set_load", set_load, METH_VARARGS, NULL},
    {"install", install, METH_NOARGS, NULL},
    {"uninstall", uninstall, METH_NOARGS, NULL},
    {"dispatch", dispatch, METH_VARARGS, NULL},
    {NULL}
};

static PyModuleDef_Slot slots[] = {
    {Py_mod_multiple_interpreters, Py_MOD_MULTIPLE_INTERPRETERS_NOT_SUPPORTED},
    {Py_mod_gil, Py_MOD_GIL_NOT_USED},
    {0, NULL}
};

static struct PyModuleDef module = {
    PyModuleDef_HEAD_INIT, "_native", NULL, 0, methods, slots
};

PyMODINIT_FUNC PyInit__native(void)
{
    return PyModuleDef_Init(&module);
}
