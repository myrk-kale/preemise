#include "monitor.h"
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
static pthread_t monitor;
static Budget *active;
static bool stopping;
static bool running;
static bool fork_registered;

#define STALL_NS 50000000

static int64_t wall_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static int64_t now(WorkerClock clock)
{
#ifdef __APPLE__
    thread_basic_info_data_t info;
    mach_msg_type_number_t size = THREAD_BASIC_INFO_COUNT;
    if (thread_info(clock, THREAD_BASIC_INFO, (thread_info_t)&info, &size) != KERN_SUCCESS) {
        errno = EIO;
        return -1;
    }
    return (int64_t)(info.user_time.seconds + info.system_time.seconds) * 1000000000
         + (info.user_time.microseconds + info.system_time.microseconds) * 1000;
#else
    struct timespec ts;
    if (clock_gettime(clock, &ts) < 0)
        return -1;
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
#endif
}

static void *watch(void *unused)
{
    const struct timespec interval = {.tv_nsec = 100000};
    pthread_mutex_lock(&lock);
    for (;;) {
        bool polling = false;
        if (stopping)
            break;
        for (Budget *b = active; b; b = b->next) {
            if (!atomic_load_explicit(&b->flags->contended, memory_order_relaxed))
                continue;
            if (atomic_load(&b->flags->requested))
                continue;
            polling = true;
            int64_t cpu = now(b->clock);
            int64_t wall = wall_ns();
            if (cpu != b->seen_cpu) {
                b->seen_cpu = cpu;
                b->seen_wall = wall;
                b->stalled = false;
            }
            else if (!b->stalled && wall - b->seen_wall >= STALL_NS) {
                b->stalled = true;
                atomic_fetch_add_explicit(&b->flags->stalls, 1, memory_order_relaxed);
            }
            if (cpu < b->deadline)
                continue;
            atomic_store(&b->flags->requested, true);
        }
        if (!polling) {
            pthread_cond_wait(&ready, &lock);
            continue;
        }
        pthread_mutex_unlock(&lock);
        nanosleep(&interval, NULL);
        pthread_mutex_lock(&lock);
    }
    pthread_mutex_unlock(&lock);
    return NULL;
}

/* The monitor thread does not exist in a forked child, and the parent's
   dispatch budgets belong to threads that do not exist either. The mutex
   may also have been held by the monitor at the time of the fork. */
static void after_fork_in_child(void)
{
    pthread_mutex_init(&lock, NULL);
    pthread_cond_init(&ready, NULL);
    active = NULL;
    running = false;
}

int monitor_start(void)
{
    if (!fork_registered) {
        int err = pthread_atfork(NULL, NULL, after_fork_in_child);
        if (err)
            return err;
        fork_registered = true;
    }
    stopping = false;
    int err = pthread_create(&monitor, NULL, watch, NULL);
    if (!err)
        running = true;
    return err;
}

void monitor_wake(void)
{
    pthread_mutex_lock(&lock);
    pthread_cond_signal(&ready);
    pthread_mutex_unlock(&lock);
}

void monitor_stop(void)
{
    if (!running)
        return;
    pthread_mutex_lock(&lock);
    stopping = true;
    pthread_cond_signal(&ready);
    pthread_mutex_unlock(&lock);
    pthread_join(monitor, NULL);
    running = false;
}

/* A budget lives on the dispatch stack. Removing it under the monitor
   lock prevents delayed requests from crossing a dispatch boundary. */
int budget_begin(Budget *b, int quantum_us)
{
#ifdef __APPLE__
    b->clock = pthread_mach_thread_np(pthread_self());
#else
    int err = pthread_getcpuclockid(pthread_self(), &b->clock);
    if (err)
        return err;
#endif
    b->start_ns = now(b->clock);
    if (b->start_ns < 0)
        return errno;
    b->deadline = b->start_ns + (int64_t)quantum_us * 1000;
    b->seen_cpu = b->start_ns;
    b->seen_wall = wall_ns();
    b->stalled = false;
    atomic_store(&b->flags->requested, false);
    pthread_mutex_lock(&lock);
    b->next = active;
    active = b;
    if (atomic_load_explicit(&b->flags->contended, memory_order_relaxed))
        pthread_cond_signal(&ready);
    pthread_mutex_unlock(&lock);
    return 0;
}

int64_t budget_end(Budget *b)
{
    int64_t elapsed = now(b->clock) - b->start_ns;
    pthread_mutex_lock(&lock);
    Budget **link = &active;
    while (*link != b)
        link = &(*link)->next;
    *link = b->next;
    pthread_mutex_unlock(&lock);
    return elapsed;
}
