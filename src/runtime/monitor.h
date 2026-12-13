#ifndef PREEMISE_MONITOR_H
#define PREEMISE_MONITOR_H

#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <time.h>

#ifdef __APPLE__
#include <mach/mach.h>
typedef mach_port_t WorkerClock;
#else
typedef clockid_t WorkerClock;
#endif

/* Stable for the lifetime of the worker, including suspended frames. */
typedef struct {
    atomic_bool contended;
    atomic_bool requested;
    /* Times a contended worker sat in a call that used no CPU for
       STALL_NS: a block that the I/O layer does not cover. */
    atomic_uint stalls;
} WorkerFlags;

typedef struct Budget {
    WorkerClock clock;
    int64_t start_ns;
    int64_t deadline;
    WorkerFlags *flags;
    struct Budget *next;
    /* Monitor-owned progress tracking. */
    int64_t seen_cpu;
    int64_t seen_wall;
    bool stalled;
} Budget;

int monitor_start(void);
void monitor_stop(void);
void monitor_wake(void);
int budget_begin(Budget *budget, int quantum_us);
int64_t budget_end(Budget *budget);

#endif
