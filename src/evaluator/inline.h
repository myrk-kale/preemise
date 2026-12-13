/* Runtime helpers adapted from CPython 3.15.3: Objects/object.c,
 * Objects/longobject.c, Objects/floatobject.c, Python/ceval.c,
 * Python/frame.c and Python/pystate.c.
 * Copyright Python Software Foundation. See LICENSE.cpython.
 *
 * The official executable is built with LTO and PGO, so these helpers are
 * inlined into its opcode handlers. Called from the extension they stay
 * cross-module calls, which made the evaluator ~20% slower on CPU-bound
 * code. Each copy keeps the fast path and calls the exported function for
 * anything rare, so behaviour stays the one of the host interpreter.
 *
 * Include after the CPython headers and before generated_cases.c.h. eval.c
 * renames _Py_Dealloc and _Py_MergeZeroLocalRefcount before <Python.h>, so
 * the inline Py_DECREF of the headers reaches the copies below too. */
#ifndef PREEMISE_INLINE_H
#define PREEMISE_INLINE_H

#include "pycore_freelist.h"

#undef _Py_Dealloc
#undef _Py_MergeZeroLocalRefcount
#undef _PyThreadState_GetCurrent
#undef _Py_NewReference
PyAPI_FUNC(void) _Py_Dealloc(PyObject *);
PyAPI_FUNC(void) _Py_NewReference(PyObject *);
#ifdef Py_GIL_DISABLED
PyAPI_FUNC(void) _Py_MergeZeroLocalRefcount(PyObject *);
#endif
PyAPI_FUNC(PyThreadState *) _PyThreadState_GetCurrent(void);

/* The executable reads its thread state from a TLS variable it does not
   export, so _PyThreadState_GET() is a call in extensions; freelists and
   deallocation use it on every allocation. preemise_eval keeps the thread
   state of the running evaluator here. A worker keeps one thread state and
   greenlets never change threads, so the value is this thread's state, or
   NULL before the first evaluation, which takes the exported path. */
#ifdef __ELF__
/* Initial-exec avoids a TLS descriptor call on each access; one pointer
   fits in the static TLS surplus the loader keeps for dlopen. */
#  define PREEMISE_TLS _Thread_local __attribute__((tls_model("initial-exec")))
#else
#  define PREEMISE_TLS _Thread_local
#endif
static PREEMISE_TLS PyThreadState *preemise_tstate;

PyThreadState *
preemise_current_tstate(void)
{
    PyThreadState *ts = preemise_tstate;
    return ts ? ts : _PyThreadState_GetCurrent();
}

/* Objects/object.c: _Py_Dealloc, release build. */
void
preemise_dealloc(PyObject *op)
{
    PyTypeObject *type = Py_TYPE(op);
    unsigned long gc_flag = type->tp_flags & Py_TPFLAGS_HAVE_GC;
    destructor dealloc = type->tp_dealloc;
    PyThreadState *tstate = _PyThreadState_GET();
    intptr_t margin = _Py_RecursionLimit_GetMargin(tstate);
    if (margin < 2 && gc_flag) {
        _PyTrash_thread_deposit_object(tstate, op);
        return;
    }
#ifdef Py_TRACE_REFS
    _Py_Dealloc(op);
#else
    _PyReftracerTrack(op, PyRefTracer_DESTROY);
    (*dealloc)(op);
#endif
}

#ifdef Py_GIL_DISABLED
/* Objects/object.c: fast path of _Py_MergeZeroLocalRefcount. The exported
   function reloads the shared count and handles the merge. */
void
preemise_merge_zero_local_refcount(PyObject *op)
{
    Py_ssize_t shared = _Py_atomic_load_ssize_acquire(&op->ob_ref_shared);
    if (shared == 0) {
        preemise_dealloc(op);
        return;
    }
    _Py_MergeZeroLocalRefcount(op);
}
#endif

/* Objects/object.c: _Py_NewReference, release build. Freelist pops call
   it for every recycled int and float. */
void
preemise_new_reference(PyObject *op)
{
#ifdef Py_TRACE_REFS
    _Py_NewReference(op);
#else
#  ifndef Py_GIL_DISABLED
    op->ob_refcnt_full = 1;
#  else
    op->ob_flags = 0;
    op->ob_mutex = (PyMutex){ 0 };
    op->ob_tid = _Py_ThreadId();
    op->ob_gc_bits = 0;
    op->ob_ref_local = 1;
    op->ob_ref_shared = 0;
#  endif
    _PyReftracerTrack(op, PyRefTracer_CREATE);
#endif
}

static inline int
preemise_is_medium_int(stwodigits x)
{
    twodigits x_plus_mask = ((twodigits)x) + PyLong_MASK;
    return x_plus_mask < ((twodigits)PyLong_MASK) + PyLong_BASE;
}

static inline PyLongObject *
preemise_long_alloc_medium(void)
{
    PyLongObject *v = (PyLongObject *)_Py_FREELIST_POP(PyLongObject, ints);
    if (v == NULL) {
        v = PyObject_Malloc(sizeof(PyLongObject));
        if (v == NULL)
            return NULL;
        _PyObject_Init((PyObject *)v, &PyLong_Type);
        _PyLong_InitTag(v);
    }
    return v;
}

static inline _PyStackRef
preemise_medium_from_stwodigits(stwodigits x)
{
    if (_PY_IS_SMALL_INT(x)) {
        return PyStackRef_FromPyObjectBorrow(
            (PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + (sdigit)x]);
    }
    if (!preemise_is_medium_int(x))
        return PyStackRef_NULL;
    PyLongObject *v = preemise_long_alloc_medium();
    if (v == NULL)
        return PyStackRef_NULL;
    digit abs_x = x < 0 ? (digit)(-x) : (digit)x;
    _PyLong_SetSignAndDigitCount(v, x < 0 ? -1 : 1, 1);
    v->long_value.ob_digit[0] = abs_x;
    return PyStackRef_FromPyObjectStealMortal((PyObject *)v);
}

#define PREEMISE_MEDIUM(x) ((stwodigits)_PyLong_CompactValue(x))

static inline _PyStackRef
preemise_compact_long_add(PyLongObject *a, PyLongObject *b)
{
    return preemise_medium_from_stwodigits(PREEMISE_MEDIUM(a) + PREEMISE_MEDIUM(b));
}

static inline _PyStackRef
preemise_compact_long_subtract(PyLongObject *a, PyLongObject *b)
{
    return preemise_medium_from_stwodigits(PREEMISE_MEDIUM(a) - PREEMISE_MEDIUM(b));
}

static inline _PyStackRef
preemise_compact_long_multiply(PyLongObject *a, PyLongObject *b)
{
    return preemise_medium_from_stwodigits(PREEMISE_MEDIUM(a) * PREEMISE_MEDIUM(b));
}

static inline PyObject *
preemise_long_from_long(long ival)
{
    if (_PY_IS_SMALL_INT(ival))
        return (PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + (sdigit)ival];
    if (-(long)PyLong_MASK <= ival && ival <= (long)PyLong_MASK) {
        PyLongObject *v = preemise_long_alloc_medium();
        if (v == NULL)
            return PyErr_NoMemory();
        digit abs_x = ival < 0 ? (digit)(-ival) : (digit)ival;
        _PyLong_SetSignAndDigitCount(v, ival < 0 ? -1 : 1, 1);
        v->long_value.ob_digit[0] = abs_x;
        return (PyObject *)v;
    }
    return PyLong_FromLong(ival);
}

static inline void
preemise_long_exact_dealloc(PyObject *self)
{
    if (_PyLong_IsSmallInt((PyLongObject *)self)) {
        _Py_SetImmortal(self);
        return;
    }
    if (_PyLong_IsCompact((PyLongObject *)self)) {
        _Py_FREELIST_FREE(ints, self, PyObject_Free);
        return;
    }
    PyObject_Free(self);
}

/* Objects/floatobject.c */
static inline PyObject *
preemise_float_from_double(double fval)
{
    PyFloatObject *op = _Py_FREELIST_POP(PyFloatObject, floats);
    if (op == NULL) {
        op = PyObject_Malloc(sizeof(PyFloatObject));
        if (!op)
            return PyErr_NoMemory();
        _PyObject_Init((PyObject *)op, &PyFloat_Type);
    }
    op->ob_fval = fval;
    return (PyObject *)op;
}

static inline void
preemise_float_exact_dealloc(PyObject *obj)
{
    _Py_FREELIST_FREE(floats, obj, PyObject_Free);
}

/* Python/ceval.c, Python/frame.c, Python/pystate.c: popping a thread-owned
   frame without a frame object inside the current stack chunk. Generator
   frames, frame objects and chunk boundaries take the exported path. */
static inline void
preemise_frame_clear_and_pop(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    PyObject **base = (PyObject **)frame;
    if (frame->owner != FRAME_OWNED_BY_THREAD || frame->frame_obj != NULL ||
        base == &tstate->datastack_chunk->data[0]) {
        _PyEval_FrameClearAndPop(tstate, frame);
        return;
    }
    _PyThreadState_UpdateLastProfiledFrame(tstate, frame, tstate->current_frame);
    _PyStackRef *sp = frame->stackpointer;
    _PyStackRef *locals = frame->localsplus;
    frame->stackpointer = locals;
    while (sp > locals) {
        sp--;
        PyStackRef_XCLOSE(*sp);
    }
    Py_CLEAR(frame->f_locals);
    PyStackRef_CLEAR(frame->f_funcobj);
    PyStackRef_CLEAR(frame->f_executable);
    tstate->datastack_top = base;
}

/* Objects/listobject.c: item access. Lists that another thread may resize
   without sharing, and racing writers, take the exported locked path. */
#ifdef Py_GIL_DISABLED
typedef struct {
    Py_ssize_t allocated;
    PyObject *ob_item[];
} preemise_list_array;

static inline Py_ssize_t
preemise_list_capacity(PyObject **items)
{
    preemise_list_array *array = _Py_CONTAINER_OF(items, preemise_list_array, ob_item);
    return array->allocated;
}
#endif

static inline PyObject *
preemise_list_get_item_ref(PyListObject *op, Py_ssize_t i)
{
#ifdef Py_GIL_DISABLED
    if (!_Py_IsOwnedByCurrentThread((PyObject *)op) && !_PyObject_GC_IS_SHARED(op))
        return _PyList_GetItemRef(op, i);
    if ((size_t)i >= (size_t)PyList_GET_SIZE(op))
        return NULL;
    PyObject **ob_item = _Py_atomic_load_ptr(&op->ob_item);
    if (ob_item == NULL || (size_t)i >= (size_t)preemise_list_capacity(ob_item))
        return NULL;
    PyObject *item = _Py_TryXGetRef(&ob_item[i]);
    return item ? item : _PyList_GetItemRef(op, i);
#else
    if ((size_t)i >= (size_t)Py_SIZE(op))
        return NULL;
    return Py_NewRef(PyList_GET_ITEM(op, i));
#endif
}

#ifdef Py_GIL_DISABLED
static inline int
preemise_list_get_item_ref_nolock(PyListObject *list, Py_ssize_t i, _PyStackRef *result)
{
    if ((size_t)i >= (size_t)PyList_GET_SIZE(list))
        return 0;
    PyObject **ob_item = _Py_atomic_load_ptr(&list->ob_item);
    if (ob_item == NULL || (size_t)i >= (size_t)preemise_list_capacity(ob_item))
        return 0;
    PyObject *obj = _Py_atomic_load_ptr(&ob_item[i]);
    if (obj == NULL || !_Py_TryIncrefCompareStackRef(&ob_item[i], obj, result))
        return -1;
    return 1;
}
#  define _PyList_GetItemRefNoLock preemise_list_get_item_ref_nolock
#endif

/* Python/ceval.c: argument arrays and calls into C functions. */
static inline PyObject **
preemise_object_array_from_stackrefs(_PyStackRef *input, Py_ssize_t nargs, PyObject **scratch)
{
    PyObject **result;
    if (nargs > MAX_STACKREF_SCRATCH) {
        result = PyMem_Malloc((nargs + 1) * sizeof(PyObject *));
        if (result == NULL) {
            PyErr_NoMemory();
            return NULL;
        }
    }
    else {
        result = scratch;
    }
    result++;
    result[0] = NULL;
    for (int i = 0; i < nargs; i++)
        result[i] = PyStackRef_AsPyObjectBorrow(input[i]);
    return result;
}

static inline void
preemise_object_array_free(PyObject **array, PyObject **scratch)
{
    if (array != scratch)
        PyMem_Free(array);
}

#define PREEMISE_ARGS(ARGS, COUNT, NAME) \
    PyObject *NAME##_temp[MAX_STACKREF_SCRATCH + 1]; \
    PyObject **NAME = preemise_object_array_from_stackrefs(ARGS, COUNT, NAME##_temp)
#define PREEMISE_ARGS_FREE(NAME) preemise_object_array_free(NAME - 1, NAME##_temp)

static inline PyObject *
preemise_call_method_descriptor_fast(_PyStackRef callable, PyCFunctionFast cfunc,
                                     PyObject *self, _PyStackRef *arguments, int total_args)
{
    PREEMISE_ARGS(arguments, total_args, args_o);
    if (args_o == NULL)
        return NULL;
    PyObject *res = cfunc(self, args_o + 1, total_args - 1);
    PREEMISE_ARGS_FREE(args_o);
    return res;
}

static inline PyObject *
preemise_call_method_descriptor_fast_kw(_PyStackRef callable, PyCFunctionFastWithKeywords cfunc,
                                        PyObject *self, _PyStackRef *arguments, int total_args)
{
    PREEMISE_ARGS(arguments, total_args, args_o);
    if (args_o == NULL)
        return NULL;
    PyObject *res = cfunc(self, args_o + 1, total_args - 1, NULL);
    PREEMISE_ARGS_FREE(args_o);
    return res;
}

static inline PyObject *
preemise_builtin_call_fast(_PyStackRef callable, _PyStackRef *arguments, int total_args)
{
    PREEMISE_ARGS(arguments, total_args, args_o);
    if (args_o == NULL)
        return NULL;
    PyObject *callable_o = PyStackRef_AsPyObjectBorrow(callable);
    PyCFunction cfunc = PyCFunction_GET_FUNCTION(callable_o);
    PyObject *res = _PyCFunctionFast_CAST(cfunc)(PyCFunction_GET_SELF(callable_o),
                                                 args_o, total_args);
    PREEMISE_ARGS_FREE(args_o);
    return res;
}

static inline PyObject *
preemise_builtin_call_fast_kw(_PyStackRef callable, _PyStackRef *arguments, int total_args)
{
    PREEMISE_ARGS(arguments, total_args, args_o);
    if (args_o == NULL)
        return NULL;
    PyObject *callable_o = PyStackRef_AsPyObjectBorrow(callable);
    PyCFunctionFastWithKeywords cfunc =
        _PyCFunctionFastWithKeywords_CAST(PyCFunction_GET_FUNCTION(callable_o));
    PyObject *res = cfunc(PyCFunction_GET_SELF(callable_o), args_o, total_args, NULL);
    PREEMISE_ARGS_FREE(args_o);
    return res;
}

static inline PyObject *
preemise_call_builtin_class(_PyStackRef callable, _PyStackRef *arguments, int total_args)
{
    PREEMISE_ARGS(arguments, total_args, args_o);
    if (args_o == NULL)
        return NULL;
    PyTypeObject *tp = (PyTypeObject *)PyStackRef_AsPyObjectBorrow(callable);
    PyObject *res = tp->tp_vectorcall((PyObject *)tp, args_o,
                                      total_args | PY_VECTORCALL_ARGUMENTS_OFFSET, NULL);
    PREEMISE_ARGS_FREE(args_o);
    return res;
}

static inline PyObject *
preemise_vectorcall_steal(_PyStackRef callable, _PyStackRef *arguments, int total_args,
                          _PyStackRef kwnames)
{
    PyObject *res;
    PREEMISE_ARGS(arguments, total_args, args_o);
    if (args_o == NULL) {
        res = NULL;
        goto cleanup;
    }
    PyObject *callable_o = PyStackRef_AsPyObjectBorrow(callable);
    PyObject *kwnames_o = PyStackRef_AsPyObjectBorrow(kwnames);
    int positional_args = total_args;
    if (kwnames_o != NULL)
        positional_args -= (int)PyTuple_GET_SIZE(kwnames_o);
    res = PyObject_Vectorcall(callable_o, args_o,
                              positional_args | PY_VECTORCALL_ARGUMENTS_OFFSET, kwnames_o);
    PREEMISE_ARGS_FREE(args_o);
cleanup:
    PyStackRef_XCLOSE(kwnames);
    /* arguments points into the GC-visible stack: clear before closing. */
    for (int i = total_args - 1; i >= 0; i--) {
        _PyStackRef tmp = arguments[i];
        arguments[i] = PyStackRef_NULL;
        PyStackRef_CLOSE(tmp);
    }
    PyStackRef_CLOSE(callable);
    return res;
}

#define _PyList_GetItemRef preemise_list_get_item_ref
#define _PyObjectArray_FromStackRefArray preemise_object_array_from_stackrefs
#define _PyObjectArray_Free preemise_object_array_free
#define _PyCallMethodDescriptorFast_StackRef preemise_call_method_descriptor_fast
#define _PyCallMethodDescriptorFastWithKeywords_StackRef preemise_call_method_descriptor_fast_kw
#define _Py_BuiltinCallFast_StackRef preemise_builtin_call_fast
#define _Py_BuiltinCallFastWithKeywords_StackRef preemise_builtin_call_fast_kw
#define _Py_CallBuiltinClass_StackRef preemise_call_builtin_class
#define _Py_VectorCall_StackRefSteal preemise_vectorcall_steal
#define PyLong_FromLong preemise_long_from_long
#define _PyCompactLong_Add preemise_compact_long_add
#define _PyCompactLong_Subtract preemise_compact_long_subtract
#define _PyCompactLong_Multiply preemise_compact_long_multiply
#define _PyLong_ExactDealloc preemise_long_exact_dealloc
#define PyFloat_FromDouble preemise_float_from_double
#define _PyFloat_ExactDealloc preemise_float_exact_dealloc
#define _PyEval_FrameClearAndPop preemise_frame_clear_and_pop

#endif
