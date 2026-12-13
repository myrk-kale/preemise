/* Frame entry and dispatch adapted from CPython 3.15.3, Python/ceval.c.
 * Copyright Python Software Foundation. See LICENSE.cpython. */
#define Py_BUILD_CORE_MODULE
/* Route inline functions of the headers to the copies in inline.h. */
#define _Py_Dealloc preemise_dealloc
#define _Py_MergeZeroLocalRefcount preemise_merge_zero_local_refcount
#define _Py_NewReference preemise_new_reference
#define _PyThreadState_GetCurrent preemise_current_tstate
#include <Python.h>

#if PY_VERSION_HEX != 0x030f03f0
#  error "This opcode table requires CPython 3.15.3"
#endif
#if defined(Py_DEBUG) || defined(Py_STATS) || defined(_Py_TIER2)
#  error "Preemise requires a release build with the tier-one evaluator"
#endif

/* The extension uses a single C activation per eval entry, independently
   of the dispatch convention used to compile the host Python binary. The
   tail-calling variant was measured slower here, with and without PGO. */
#undef _Py_TAIL_CALL_INTERP
#define _Py_TAIL_CALL_INTERP 0
#include "cpython/ceval.h"
#include "cpython/ceval_macros.h"
#include "inline.h"
#include "eval.h"

/* Python calls may stay in this loop when we own the hook. A different
   evaluator installed while a task is suspended must still see its calls. */
#undef IS_PEP523_HOOKED
#define IS_PEP523_HOOKED(ts) ((ts)->interp->eval_frame != preemise_eval)

static inline int periodic(PyThreadState *ts, _PyInterpreterFrame *after_call,
                           const atomic_bool *requested, int opcode)
{
    int err = after_call ? check_periodics_at_end(ts, after_call)
                         : check_periodics(ts);
    if (err || !atomic_load_explicit(requested, memory_order_relaxed))
        return err;
    if (after_call && after_call->instr_ptr[-1].op.code == LOAD_SPECIAL)
        return 0;
    bool loop = opcode == JUMP_BACKWARD || opcode == JUMP_BACKWARD_NO_JIT ||
                opcode == JUMP_BACKWARD_JIT || opcode == INSTRUMENTED_JUMP_BACKWARD;
    return preemise_checkpoint(ts, loop);
}

/* The generated handlers publish their stack pointer before these calls
   and reload it after returning. Both operations are essential across a switch. */
#define check_periodics(ts) periodic(ts, NULL, requested, opcode)
#define check_periodics_at_end(ts, f) periodic(ts, f, requested, opcode)

static const _Py_CODEUNIT _Py_INTERPRETER_TRAMPOLINE_INSTRUCTIONS[] = {
    { .op.code = NOP },
    { .op.code = INTERPRETER_EXIT },
    { .op.code = NOP },
    { .op.code = INTERPRETER_EXIT },
    { .op.code = RESUME, .op.arg = RESUME_OPARG_DEPTH1_MASK | RESUME_AT_FUNC_START },
    { .op.code = CACHE }
};

static Py_NO_INLINE PyObject *
run_frame(PyThreadState *tstate, _PyInterpreterFrame *frame, int throwflag,
          const atomic_bool *requested)
{
    check_invalid_reentrancy();
#if USE_COMPUTED_GOTOS
#  include "cpython/opcode_targets.h"
    void **opcode_targets = opcode_targets_table;
#else
    uint8_t tracing_mode = 0;
    uint8_t dispatch_code;
#endif
    uint8_t opcode;
    int oparg;
    _PyEntryFrame entry;
    _Py_CODEUNIT *next_instr;
    _PyStackRef *stack_pointer;

    if (_Py_EnterRecursiveCallTstate(tstate, "")) {
        _PyEval_FrameClearAndPop(tstate, frame);
        return NULL;
    }
    entry.stack[0] = PyStackRef_NULL;
    entry.frame.f_executable = PyStackRef_None;
    entry.frame.instr_ptr = (_Py_CODEUNIT *)_Py_INTERPRETER_TRAMPOLINE_INSTRUCTIONS + 1;
    entry.frame.stackpointer = entry.stack;
    entry.frame.owner = FRAME_OWNED_BY_INTERPRETER;
    entry.frame.visited = 0;
    entry.frame.return_offset = 0;
    entry.frame.previous = tstate->current_frame;
    entry.frame.localsplus[0] = PyStackRef_NULL;
    frame->previous = &entry.frame;
    tstate->current_frame = frame;

    if (throwflag) {
        if (_Py_EnterRecursivePy(tstate))
            goto early_exit;
#ifdef Py_GIL_DISABLED
        if (frame->tlbc_index != ((_PyThreadStateImpl *)tstate)->tlbc_index) {
            _Py_CODEUNIT *code = _PyEval_GetExecutableCode(tstate, _PyFrame_GetCode(frame));
            if (code == NULL)
                goto early_exit;
            ptrdiff_t offset = frame->instr_ptr - _PyFrame_GetBytecode(frame);
            frame->tlbc_index = ((_PyThreadStateImpl *)tstate)->tlbc_index;
            frame->instr_ptr = code + offset;
        }
#endif
        _Py_Instrument(_PyFrame_GetCode(frame), tstate->interp);
        next_instr = frame->instr_ptr;
        monitor_throw(tstate, frame, next_instr);
        stack_pointer = _PyFrame_GetStackPointer(frame);
        goto error;
    }
    goto start_frame;
#include "cpython/generated_cases.c.h"

early_exit:
    _Py_LeaveRecursiveCallPy(tstate);
    tstate->current_frame = frame->previous;
    _PyEval_FrameClearAndPop(tstate, frame);
    tstate->current_frame = entry.frame.previous;
    return NULL;
}

PyObject *
preemise_eval(PyThreadState *ts, _PyInterpreterFrame *frame, int throwflag)
{
    const atomic_bool *requested = preemise_request_flag();
    if (!requested)
        return _PyEval_EvalFrameDefault(ts, frame, throwflag);
    /* Never reset to NULL on return: a suspended frame of this worker may
       resume after this call returns and needs the value. A nested
       evaluation under another thread state restores the outer one. */
    PyThreadState *outer = preemise_tstate;
    preemise_tstate = ts;
    PyObject *result = run_frame(ts, frame, throwflag, requested);
    if (outer)
        preemise_tstate = outer;
    return result;
}
