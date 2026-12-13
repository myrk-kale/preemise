/* Cooperative blocking calls for logical threads.
 *
 * Preemption happens at checkpoints of the evaluator, so a task blocked in
 * the kernel would hold its worker. The extension rewrites the GOT entries
 * that loaded objects (the interpreter, stdlib extension modules, third
 * party extensions and their libraries) use to reach blocking libc
 * functions. Outside a logical thread every wrapper is a plain call. Inside
 * one, a call that would block parks the task until the descriptor is ready
 * and the worker runs other tasks meanwhile. Calls that cannot wait for
 * readiness (regular files, name resolution, waitpid, fsync) run on a
 * helper thread while the task is parked. Writes to regular files and to
 * stdout/stderr stay direct; see file_read.
 *
 * A parked task keeps its C stack in greenlet storage, and other tasks
 * reuse that memory, so work handed to a helper thread never points into
 * it. Calls that bypass libc, or block on native locks, are not covered.
 */
#define _GNU_SOURCE
#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include "iohook.h"

static PyObject *park_callback;

void iohook_set_park(PyObject *callable)
{
    Py_XINCREF(callable);
    Py_XSETREF(park_callback, callable);
}

#ifndef __linux__

int iohook_install(void)
{
    return 0;
}

#else

#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <link.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Fortified entry points, declared by glibc only under _FORTIFY_SOURCE. */
extern ssize_t __read_chk(int, void *, size_t, size_t);
extern ssize_t __pread64_chk(int, void *, size_t, off_t, size_t);
extern ssize_t __recv_chk(int, void *, size_t, size_t, int);
extern ssize_t __recvfrom_chk(int, void *, size_t, size_t, int, struct sockaddr *,
                              socklen_t *);
extern int __poll_chk(struct pollfd *, nfds_t, int, size_t);

/* ------------------------------------------------------------------ */
/* Parking                                                             */

static double seconds_left(const struct timespec *end)
{
    if (!end)
        return -1;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    double left = (double)(end->tv_sec - now.tv_sec) + (end->tv_nsec - now.tv_nsec) / 1e9;
    return left > 0 ? left : 0;
}

static struct timespec *deadline_after(struct timespec *end, double seconds)
{
    if (seconds < 0)
        return NULL;
    clock_gettime(CLOCK_MONOTONIC, end);
    double whole = (double)(time_t)seconds;
    end->tv_sec += (time_t)seconds;
    end->tv_nsec += (long)((seconds - whole) * 1e9);
    if (end->tv_nsec >= 1000000000) {
        end->tv_sec++;
        end->tv_nsec -= 1000000000;
    }
    return end;
}

static uint32_t epoll_events(short events)
{
    uint32_t out = 0;
    if (events & POLLIN)
        out |= EPOLLIN;
    if (events & POLLOUT)
        out |= EPOLLOUT;
    if (events & POLLPRI)
        out |= EPOLLPRI;
    if (events & POLLRDHUP)
        out |= EPOLLRDHUP;
    return out;
}

static bool active(void)
{
    return preemise_io_tstate() != NULL;
}

/* Parks the current task until one of fds is ready or timeout seconds pass
   (negative: no timeout). Returns 1 when woken by readiness, 0 on timeout
   and -1 when the task cannot park here; the caller then blocks for real. */
static int park(const struct pollfd *fds, nfds_t count, double timeout)
{
    PyThreadState *ts = preemise_io_tstate();
    if (!ts || !park_callback)
        return -1;
    int saved_errno = errno;
    int ep = -1;
    if (count) {
        ep = epoll_create1(EPOLL_CLOEXEC);
        if (ep < 0) {
            errno = saved_errno;
            return -1;
        }
        for (nfds_t i = 0; i < count; i++) {
            if (fds[i].fd < 0)
                continue;
            struct epoll_event ev = {.events = epoll_events(fds[i].events)};
            if (epoll_ctl(ep, EPOLL_CTL_ADD, fds[i].fd, &ev) == 0 || errno == EEXIST)
                continue;
            /* EPERM: regular files and directories are always ready. */
            int ready = errno == EPERM;
            close(ep);
            errno = saved_errno;
            return ready ? 1 : -1;
        }
    }
    PyThreadState *attached = PyThreadState_GetUnchecked();
    uintptr_t sections = 0;
    if (attached) {
        if (attached != ts || ts->critical_section) {
            if (ep >= 0)
                close(ep);
            errno = saved_errno;
            return -1;
        }
    }
    else {
        /* The caller detached around the call, which suspended its critical
           sections. Keep them out of the thread state that other tasks on
           this worker share while this one is parked, as for a thread that
           waits outside the interpreter, and hand them back afterwards. */
        sections = ts->critical_section;
        ts->critical_section = 0;
        PyEval_RestoreThread(ts);
    }
    PyObject *exc = PyErr_GetRaisedException();
    PyObject *res = PyObject_CallFunction(park_callback, "id", ep, timeout);
    int result = -1;
    if (res) {
        result = PyLong_AsInt(res);
        Py_DECREF(res);
    }
    if (PyErr_Occurred()) {
        PyErr_WriteUnraisable(park_callback);
        result = -1;
    }
    PyErr_SetRaisedException(exc);
    if (!attached) {
        PyEval_SaveThread();
        ts->critical_section = sections;
    }
    if (ep >= 0)
        close(ep);
    errno = saved_errno;
    return result;
}

/* Waits for fd without holding the worker. False means the task cannot
   park and the caller must perform the blocking call itself. */
static bool await_fd(int fd, short events)
{
    struct pollfd p = {.fd = fd, .events = events};
    return park(&p, 1, -1) >= 0;
}

static bool nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    return flags >= 0 && (flags & O_NONBLOCK);
}

static bool would_block(void)
{
    return errno == EAGAIN || errno == EWOULDBLOCK;
}

/* ------------------------------------------------------------------ */
/* Helper threads                                                      */

typedef enum {
    J_READ, J_WRITE, J_FSYNC, J_FDATASYNC, J_WAIT4, J_WAITID,
    J_GETADDRINFO, J_GETNAMEINFO, J_GETHOSTBYNAME,
} JobKind;

typedef struct Job {
    struct Job *next;
    JobKind kind;
    int done_fd;
    long ret;
    int err;
    int fd;
    char *data;
    size_t size;
    off_t offset;
    pid_t pid;
    int options;
    int status;
    idtype_t idtype;
    id_t id;
    siginfo_t info;
    struct rusage usage;
    char *node, *service;
    struct addrinfo hints;
    bool has_hints;
    struct addrinfo *result;
    struct sockaddr_storage addr;
    socklen_t addrlen;
    char *host, *serv;
    socklen_t hostlen, servlen;
    int flags;
    void *pointer;
} Job;

static pthread_mutex_t pool_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pool_ready = PTHREAD_COND_INITIALIZER;
static Job *pool_head, *pool_tail;
static int pool_threads, pool_idle;
#define POOL_MAX 32

static void run_job(Job *j)
{
    errno = 0;
    switch (j->kind) {
    case J_READ:
        j->ret = j->offset < 0 ? read(j->fd, j->data, j->size)
                               : pread(j->fd, j->data, j->size, j->offset);
        break;
    case J_WRITE:
        j->ret = j->offset < 0 ? write(j->fd, j->data, j->size)
                               : pwrite(j->fd, j->data, j->size, j->offset);
        break;
    case J_FSYNC:
        j->ret = fsync(j->fd);
        break;
    case J_FDATASYNC:
        j->ret = fdatasync(j->fd);
        break;
    case J_WAIT4:
        j->ret = wait4(j->pid, &j->status, j->options, &j->usage);
        break;
    case J_WAITID:
        j->ret = waitid(j->idtype, j->id, &j->info, j->options);
        break;
    case J_GETADDRINFO:
        j->ret = getaddrinfo(j->node, j->service, j->has_hints ? &j->hints : NULL,
                             &j->result);
        break;
    case J_GETNAMEINFO:
        j->ret = getnameinfo((struct sockaddr *)&j->addr, j->addrlen, j->host,
                             j->hostlen, j->serv, j->servlen, j->flags);
        break;
    case J_GETHOSTBYNAME:
        j->pointer = gethostbyname(j->node);
        j->ret = h_errno;
        break;
    }
    j->err = errno;
}

static void *pool_main(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&pool_lock);
    for (;;) {
        while (!pool_head) {
            pool_idle++;
            pthread_cond_wait(&pool_ready, &pool_lock);
            pool_idle--;
        }
        Job *j = pool_head;
        pool_head = j->next;
        if (!pool_head)
            pool_tail = NULL;
        pthread_mutex_unlock(&pool_lock);
        run_job(j);
        uint64_t one = 1;
        while (write(j->done_fd, &one, sizeof one) < 0 && errno == EINTR)
            ;
        pthread_mutex_lock(&pool_lock);
    }
    return NULL;
}

static bool submit(Job *j)
{
    bool ok = true;
    pthread_mutex_lock(&pool_lock);
    if (!pool_idle && pool_threads < POOL_MAX) {
        /* Helpers never take signals meant for the interpreter. */
        sigset_t all, old;
        sigfillset(&all);
        pthread_sigmask(SIG_SETMASK, &all, &old);
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_t thread;
        if (pthread_create(&thread, &attr, pool_main, NULL) == 0)
            pool_threads++;
        pthread_attr_destroy(&attr);
        pthread_sigmask(SIG_SETMASK, &old, NULL);
    }
    if (pool_threads) {
        j->next = NULL;
        if (pool_tail)
            pool_tail->next = j;
        else
            pool_head = j;
        pool_tail = j;
        pthread_cond_signal(&pool_ready);
    }
    else
        ok = false;
    pthread_mutex_unlock(&pool_lock);
    return ok;
}

/* Runs j on a helper thread while the task is parked, or inline when that
   is not possible. Sets errno from the call. */
static void offload(Job *j)
{
    j->done_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (j->done_fd < 0 || !submit(j)) {
        if (j->done_fd >= 0)
            close(j->done_fd);
        run_job(j);
        errno = j->err;
        return;
    }
    struct pollfd p = {.fd = j->done_fd, .events = POLLIN};
    for (;;) {
        int r = park(&p, 1, -1);
        if (r == 1)
            break;
        if (r < 0) {
            while (poll(&p, 1, -1) < 0 && errno == EINTR)
                ;
            break;
        }
    }
    uint64_t value;
    while (read(j->done_fd, &value, sizeof value) < 0 && errno == EINTR)
        ;
    close(j->done_fd);
    errno = j->err;
}

static Job *new_job(JobKind kind)
{
    Job *j = calloc(1, sizeof *j);
    if (j)
        j->kind = kind;
    return j;
}

static void free_job(Job *j)
{
    int err = errno;
    free(j->data);
    free(j->node);
    free(j->service);
    free(j->host);
    free(j->serv);
    free(j);
    errno = err;
}

/* ------------------------------------------------------------------ */
/* Regular files                                                       */

/* Devices whose filesystem rejects RWF_NOWAIT (overlayfs, among others). */
static _Atomic dev_t no_nowait[16];

static bool nowait_supported(dev_t dev)
{
    for (int i = 0; i < 16; i++)
        if (atomic_load_explicit(&no_nowait[i], memory_order_relaxed) == dev && dev)
            return false;
    return true;
}

static void mark_no_nowait(dev_t dev)
{
    static atomic_uint next;
    atomic_store_explicit(&no_nowait[atomic_fetch_add(&next, 1) % 16], dev,
                          memory_order_relaxed);
}

/* Reads a regular file without holding the worker on disk I/O: data in
   the page cache is copied directly when the filesystem supports
   RWF_NOWAIT, everything else is read on a helper thread.

   Writes to regular files stay direct. They copy into the page cache, and
   parking inside them would let another task on the worker re-enter the
   buffered file object that issued the write (sys.stdout redirected to a
   file, for one), which raises "reentrant call". */
static ssize_t file_read(int fd, const struct iovec *iov, int iovcnt, off_t offset, dev_t dev)
{
    if (nowait_supported(dev)) {
        ssize_t r = preadv2(fd, iov, iovcnt, offset, RWF_NOWAIT);
        if (r >= 0)
            return r;
        if (errno == EOPNOTSUPP || errno == ENOSYS || errno == EINVAL)
            mark_no_nowait(dev);
        else if (errno != EAGAIN)
            return r;
    }
    size_t total = 0;
    for (int i = 0; i < iovcnt; i++)
        total += iov[i].iov_len;
    Job *j = new_job(J_READ);
    if (!j || !(j->data = malloc(total ? total : 1))) {
        free(j);
        return offset < 0 ? readv(fd, iov, iovcnt) : preadv(fd, iov, iovcnt, offset);
    }
    j->fd = fd;
    j->size = total;
    j->offset = offset;
    offload(j);
    ssize_t r = j->ret;
    size_t got = r > 0 ? (size_t)r : 0, at = 0;
    for (int i = 0; i < iovcnt && at < got; i++) {
        size_t part = iov[i].iov_len < got - at ? iov[i].iov_len : got - at;
        memcpy(iov[i].iov_base, j->data + at, part);
        at += part;
    }
    free_job(j);
    return r;
}

/* ------------------------------------------------------------------ */
/* Read and write                                                      */

typedef enum { K_OTHER, K_FILE, K_SOCKET } Kind;

static Kind kind_of(int fd, dev_t *dev)
{
    struct stat st;
    if (fstat(fd, &st) < 0)
        return K_OTHER;
    *dev = st.st_dev;
    if (S_ISREG(st.st_mode) || S_ISBLK(st.st_mode))
        return K_FILE;
    if (S_ISSOCK(st.st_mode))
        return K_SOCKET;
    return K_OTHER;
}

static ssize_t socket_recvmsg(int fd, struct msghdr *msg, int flags);
static ssize_t socket_sendmsg(int fd, const struct msghdr *msg, int flags);

static ssize_t stream_readv(int fd, const struct iovec *iov, int iovcnt)
{
    dev_t dev = 0;
    switch (kind_of(fd, &dev)) {
    case K_FILE:
        return file_read(fd, iov, iovcnt, -1, dev);
    case K_SOCKET: {
        struct msghdr msg = {.msg_iov = (struct iovec *)iov, .msg_iovlen = iovcnt};
        return socket_recvmsg(fd, &msg, 0);
    }
    default:
        break;
    }
    if (nonblocking(fd))
        return readv(fd, iov, iovcnt);
    struct pollfd p = {.fd = fd, .events = POLLIN};
    while (poll(&p, 1, 0) == 0 && await_fd(fd, POLLIN))
        ;
    return readv(fd, iov, iovcnt);
}

static ssize_t stream_writev(int fd, const struct iovec *iov, int iovcnt)
{
    /* Standard streams are shared by every task; see file_read. */
    if (fd == STDOUT_FILENO || fd == STDERR_FILENO)
        return writev(fd, iov, iovcnt);
    dev_t dev = 0;
    switch (kind_of(fd, &dev)) {
    case K_FILE:
        return writev(fd, iov, iovcnt);
    case K_SOCKET: {
        struct msghdr msg = {.msg_iov = (struct iovec *)iov, .msg_iovlen = iovcnt};
        return socket_sendmsg(fd, &msg, 0);
    }
    default:
        break;
    }
    if (nonblocking(fd))
        return writev(fd, iov, iovcnt);
    size_t total = 0;
    for (int i = 0; i < iovcnt; i++)
        total += iov[i].iov_len;
    if (total > PIPE_BUF) {
        /* A larger blocking write to a pipe or terminal can wait for the
           reader after it starts, so it runs on a helper thread. */
        Job *j = new_job(J_WRITE);
        if (j && (j->data = malloc(total))) {
            size_t at = 0;
            for (int i = 0; i < iovcnt; i++) {
                memcpy(j->data + at, iov[i].iov_base, iov[i].iov_len);
                at += iov[i].iov_len;
            }
            j->fd = fd;
            j->size = total;
            j->offset = -1;
            offload(j);
            ssize_t r = j->ret;
            free_job(j);
            return r;
        }
        free(j);
        return writev(fd, iov, iovcnt);
    }
    /* A pipe that polls writable has room for PIPE_BUF bytes. */
    struct pollfd p = {.fd = fd, .events = POLLOUT};
    while (poll(&p, 1, 0) == 0 && await_fd(fd, POLLOUT))
        ;
    return writev(fd, iov, iovcnt);
}

static ssize_t hook_read(int fd, void *buf, size_t n)
{
    if (!active())
        return read(fd, buf, n);
    struct iovec v = {buf, n};
    return stream_readv(fd, &v, 1);
}

static ssize_t hook_read_chk(int fd, void *buf, size_t n, size_t buflen)
{
    if (n > buflen)
        return __read_chk(fd, buf, n, buflen);
    return hook_read(fd, buf, n);
}

static ssize_t hook_write(int fd, const void *buf, size_t n)
{
    if (!active())
        return write(fd, buf, n);
    struct iovec v = {(void *)buf, n};
    return stream_writev(fd, &v, 1);
}

static ssize_t hook_readv(int fd, const struct iovec *iov, int iovcnt)
{
    return active() ? stream_readv(fd, iov, iovcnt) : readv(fd, iov, iovcnt);
}

static ssize_t hook_writev(int fd, const struct iovec *iov, int iovcnt)
{
    return active() ? stream_writev(fd, iov, iovcnt) : writev(fd, iov, iovcnt);
}

static ssize_t hook_pread(int fd, void *buf, size_t n, off_t offset)
{
    dev_t dev = 0;
    if (!active() || kind_of(fd, &dev) != K_FILE)
        return pread(fd, buf, n, offset);
    struct iovec v = {buf, n};
    return file_read(fd, &v, 1, offset, dev);
}

static ssize_t hook_pread_chk(int fd, void *buf, size_t n, off_t offset, size_t buflen)
{
    if (n > buflen)
        return __pread64_chk(fd, buf, n, offset, buflen);
    return hook_pread(fd, buf, n, offset);
}

/* ------------------------------------------------------------------ */
/* Sockets                                                             */

/* Retries a socket operation with MSG_DONTWAIT, parking while it would
   block. A nonblocking socket keeps its EAGAIN. */
#define SOCKET_LOOP(call_dontwait, call_blocking, events)                  \
    for (;;) {                                                             \
        ssize_t r_ = (call_dontwait);                                      \
        if (r_ >= 0 || !would_block() || nonblocking(fd))                  \
            return r_;                                                     \
        if (!await_fd(fd, events))                                         \
            return (call_blocking);                                        \
    }

static ssize_t socket_recvmsg(int fd, struct msghdr *msg, int flags)
{
    SOCKET_LOOP(recvmsg(fd, msg, flags | MSG_DONTWAIT), recvmsg(fd, msg, flags), POLLIN)
}

static ssize_t socket_sendmsg(int fd, const struct msghdr *msg, int flags)
{
    SOCKET_LOOP(sendmsg(fd, msg, flags | MSG_DONTWAIT), sendmsg(fd, msg, flags), POLLOUT)
}

static ssize_t hook_recv(int fd, void *buf, size_t n, int flags)
{
    if (!active() || (flags & MSG_DONTWAIT))
        return recv(fd, buf, n, flags);
    SOCKET_LOOP(recv(fd, buf, n, flags | MSG_DONTWAIT), recv(fd, buf, n, flags), POLLIN)
}

static ssize_t hook_recv_chk(int fd, void *buf, size_t n, size_t buflen, int flags)
{
    if (n > buflen)
        return __recv_chk(fd, buf, n, buflen, flags);
    return hook_recv(fd, buf, n, flags);
}

static ssize_t hook_recvfrom(int fd, void *buf, size_t n, int flags,
                             struct sockaddr *addr, socklen_t *len)
{
    if (!active() || (flags & MSG_DONTWAIT))
        return recvfrom(fd, buf, n, flags, addr, len);
    SOCKET_LOOP(recvfrom(fd, buf, n, flags | MSG_DONTWAIT, addr, len),
                recvfrom(fd, buf, n, flags, addr, len), POLLIN)
}

static ssize_t hook_recvfrom_chk(int fd, void *buf, size_t n, size_t buflen, int flags,
                                 struct sockaddr *addr, socklen_t *len)
{
    if (n > buflen)
        return __recvfrom_chk(fd, buf, n, buflen, flags, addr, len);
    return hook_recvfrom(fd, buf, n, flags, addr, len);
}

static ssize_t hook_recvmsg(int fd, struct msghdr *msg, int flags)
{
    if (!active() || (flags & MSG_DONTWAIT))
        return recvmsg(fd, msg, flags);
    return socket_recvmsg(fd, msg, flags);
}

static ssize_t hook_send(int fd, const void *buf, size_t n, int flags)
{
    if (!active() || (flags & MSG_DONTWAIT))
        return send(fd, buf, n, flags);
    SOCKET_LOOP(send(fd, buf, n, flags | MSG_DONTWAIT), send(fd, buf, n, flags), POLLOUT)
}

static ssize_t hook_sendto(int fd, const void *buf, size_t n, int flags,
                           const struct sockaddr *addr, socklen_t len)
{
    if (!active() || (flags & MSG_DONTWAIT))
        return sendto(fd, buf, n, flags, addr, len);
    SOCKET_LOOP(sendto(fd, buf, n, flags | MSG_DONTWAIT, addr, len),
                sendto(fd, buf, n, flags, addr, len), POLLOUT)
}

static ssize_t hook_sendmsg(int fd, const struct msghdr *msg, int flags)
{
    if (!active() || (flags & MSG_DONTWAIT))
        return sendmsg(fd, msg, flags);
    return socket_sendmsg(fd, msg, flags);
}

static int hook_connect(int fd, const struct sockaddr *addr, socklen_t len)
{
    int flags;
    if (!active() || (flags = fcntl(fd, F_GETFL)) < 0 || (flags & O_NONBLOCK))
        return connect(fd, addr, len);
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
        return connect(fd, addr, len);
    int r = connect(fd, addr, len);
    if (r < 0 && errno == EINPROGRESS) {
        struct pollfd p = {.fd = fd, .events = POLLOUT};
        if (!await_fd(fd, POLLOUT))
            while (poll(&p, 1, -1) < 0 && errno == EINTR)
                ;
        int error = 0;
        socklen_t size = sizeof error;
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size);
        r = error ? -1 : 0;
        errno = error;
    }
    int err = errno;
    fcntl(fd, F_SETFL, flags);
    errno = err;
    return r;
}

static int wait_accept(int fd)
{
    if (nonblocking(fd))
        return 0;
    struct pollfd p = {.fd = fd, .events = POLLIN};
    while (poll(&p, 1, 0) == 0 && await_fd(fd, POLLIN))
        ;
    return 0;
}

static int hook_accept(int fd, struct sockaddr *addr, socklen_t *len)
{
    if (active())
        wait_accept(fd);
    return accept(fd, addr, len);
}

static int hook_accept4(int fd, struct sockaddr *addr, socklen_t *len, int flags)
{
    if (active())
        wait_accept(fd);
    return accept4(fd, addr, len, flags);
}

/* ------------------------------------------------------------------ */
/* Multiplexing and sleeping                                           */

static int wait_poll(struct pollfd *fds, nfds_t n, double timeout)
{
    struct timespec end_storage;
    struct timespec *end = deadline_after(&end_storage, timeout);
    for (;;) {
        int r = poll(fds, n, 0);
        if (r != 0)
            return r;
        double left = seconds_left(end);
        if (end && left <= 0)
            return 0;
        if (park(fds, n, left) < 0) {
            left = seconds_left(end);
            return poll(fds, n, end ? (int)(left * 1000) : -1);
        }
    }
}

static int hook_poll(struct pollfd *fds, nfds_t n, int timeout)
{
    if (!active() || timeout == 0)
        return poll(fds, n, timeout);
    return wait_poll(fds, n, timeout < 0 ? -1 : timeout / 1000.0);
}

static int hook_poll_chk(struct pollfd *fds, nfds_t n, int timeout, size_t fdslen)
{
    if (fdslen / sizeof *fds < n)
        return __poll_chk(fds, n, timeout, fdslen);
    return hook_poll(fds, n, timeout);
}

static int hook_ppoll(struct pollfd *fds, nfds_t n, const struct timespec *timeout,
                      const sigset_t *mask)
{
    if (!active() || (timeout && !timeout->tv_sec && !timeout->tv_nsec))
        return ppoll(fds, n, timeout, mask);
    return wait_poll(fds, n, timeout ? timeout->tv_sec + timeout->tv_nsec / 1e9 : -1);
}

static int wait_select(int nfds, fd_set *r, fd_set *w, fd_set *e, double timeout)
{
    fd_set in[3];
    fd_set *sets[3] = {r, w, e};
    short events[3] = {POLLIN, POLLOUT, POLLPRI};
    struct pollfd *fds = calloc(nfds > 0 ? (size_t)nfds * 3 : 1, sizeof *fds);
    if (!fds)
        return -2;
    nfds_t count = 0;
    for (int s = 0; s < 3; s++) {
        if (!sets[s])
            continue;
        in[s] = *sets[s];
        for (int fd = 0; fd < nfds; fd++)
            if (FD_ISSET(fd, sets[s]))
                fds[count++] = (struct pollfd){.fd = fd, .events = events[s]};
    }
    struct timespec end_storage;
    struct timespec *end = deadline_after(&end_storage, timeout);
    int result;
    for (;;) {
        for (int s = 0; s < 3; s++)
            if (sets[s])
                *sets[s] = in[s];
        struct timeval zero = {0, 0};
        result = select(nfds, r, w, e, &zero);
        if (result != 0)
            break;
        double left = seconds_left(end);
        if (end && left <= 0)
            break;
        if (park(fds, count, left) < 0) {
            result = -2;
            break;
        }
    }
    if (result == -2)
        for (int s = 0; s < 3; s++)
            if (sets[s])
                *sets[s] = in[s];
    free(fds);
    return result;
}

static int hook_select(int nfds, fd_set *r, fd_set *w, fd_set *e, struct timeval *timeout)
{
    if (!active() || (timeout && !timeout->tv_sec && !timeout->tv_usec))
        return select(nfds, r, w, e, timeout);
    double seconds = timeout ? timeout->tv_sec + timeout->tv_usec / 1e6 : -1;
    struct timespec end_storage;
    struct timespec *end = deadline_after(&end_storage, seconds);
    int result = wait_select(nfds, r, w, e, seconds);
    if (result != -2)
        return result;
    double left = seconds_left(end);
    struct timeval rest = {(time_t)left, (suseconds_t)((left - (time_t)left) * 1e6)};
    return select(nfds, r, w, e, end ? &rest : NULL);
}

static int hook_pselect(int nfds, fd_set *r, fd_set *w, fd_set *e,
                        const struct timespec *timeout, const sigset_t *mask)
{
    if (!active() || (timeout && !timeout->tv_sec && !timeout->tv_nsec))
        return pselect(nfds, r, w, e, timeout, mask);
    double seconds = timeout ? timeout->tv_sec + timeout->tv_nsec / 1e9 : -1;
    int result = wait_select(nfds, r, w, e, seconds);
    return result != -2 ? result : pselect(nfds, r, w, e, timeout, mask);
}

static int wait_epoll(int ep, struct epoll_event *events, int max, double timeout)
{
    struct timespec end_storage;
    struct timespec *end = deadline_after(&end_storage, timeout);
    struct pollfd p = {.fd = ep, .events = POLLIN};
    for (;;) {
        int r = epoll_wait(ep, events, max, 0);
        if (r != 0)
            return r;
        double left = seconds_left(end);
        if (end && left <= 0)
            return 0;
        if (park(&p, 1, left) < 0) {
            left = seconds_left(end);
            return epoll_wait(ep, events, max, end ? (int)(left * 1000) : -1);
        }
    }
}

static int hook_epoll_wait(int ep, struct epoll_event *events, int max, int timeout)
{
    if (!active() || timeout == 0)
        return epoll_wait(ep, events, max, timeout);
    return wait_epoll(ep, events, max, timeout < 0 ? -1 : timeout / 1000.0);
}

static int hook_epoll_pwait(int ep, struct epoll_event *events, int max, int timeout,
                            const sigset_t *mask)
{
    if (!active() || timeout == 0)
        return epoll_pwait(ep, events, max, timeout, mask);
    return wait_epoll(ep, events, max, timeout < 0 ? -1 : timeout / 1000.0);
}

/* Sleeps by parking; false means the caller must sleep for real. */
static bool park_sleep(double seconds)
{
    struct timespec end_storage;
    struct timespec *end = deadline_after(&end_storage, seconds);
    for (;;) {
        double left = seconds_left(end);
        if (left <= 0)
            return true;
        if (park(NULL, 0, left) < 0)
            return false;
    }
}

static int hook_nanosleep(const struct timespec *req, struct timespec *rem)
{
    if (!active() || !req || req->tv_nsec < 0 || req->tv_nsec >= 1000000000)
        return nanosleep(req, rem);
    struct timespec copy = *req;
    if (park_sleep(copy.tv_sec + copy.tv_nsec / 1e9)) {
        if (rem)
            *rem = (struct timespec){0, 0};
        return 0;
    }
    return nanosleep(req, rem);
}

static int hook_clock_nanosleep(clockid_t clock, int flags, const struct timespec *req,
                                struct timespec *rem)
{
    if (!active() || !req || req->tv_nsec < 0 || req->tv_nsec >= 1000000000)
        return clock_nanosleep(clock, flags, req, rem);
    double seconds = req->tv_sec + req->tv_nsec / 1e9;
    if (flags & TIMER_ABSTIME) {
        struct timespec now;
        if (clock_gettime(clock, &now) < 0)
            return clock_nanosleep(clock, flags, req, rem);
        seconds -= now.tv_sec + now.tv_nsec / 1e9;
    }
    if (park_sleep(seconds)) {
        if (rem && !(flags & TIMER_ABSTIME))
            *rem = (struct timespec){0, 0};
        return 0;
    }
    return clock_nanosleep(clock, flags, req, rem);
}

static int hook_usleep(useconds_t usec)
{
    if (active() && park_sleep(usec / 1e6))
        return 0;
    return usleep(usec);
}

static unsigned int hook_sleep(unsigned int sec)
{
    if (active() && park_sleep(sec))
        return 0;
    return sleep(sec);
}

/* ------------------------------------------------------------------ */
/* Calls without readiness: helper threads                             */

static pid_t do_wait4(pid_t pid, int *status, int options, struct rusage *usage)
{
    Job *j = new_job(J_WAIT4);
    if (!j)
        return wait4(pid, status, options, usage);
    j->pid = pid;
    j->options = options;
    offload(j);
    pid_t r = (pid_t)j->ret;
    if (r > 0) {
        if (status)
            *status = j->status;
        if (usage)
            *usage = j->usage;
    }
    free_job(j);
    return r;
}

static pid_t hook_waitpid(pid_t pid, int *status, int options)
{
    if (!active() || (options & WNOHANG))
        return waitpid(pid, status, options);
    return do_wait4(pid, status, options, NULL);
}

static pid_t hook_wait4(pid_t pid, int *status, int options, struct rusage *usage)
{
    if (!active() || (options & WNOHANG))
        return wait4(pid, status, options, usage);
    return do_wait4(pid, status, options, usage);
}

static pid_t hook_wait(int *status)
{
    return active() ? do_wait4(-1, status, 0, NULL) : wait(status);
}

static int hook_waitid(idtype_t idtype, id_t id, siginfo_t *info, int options)
{
    if (!active() || (options & WNOHANG))
        return waitid(idtype, id, info, options);
    Job *j = new_job(J_WAITID);
    if (!j)
        return waitid(idtype, id, info, options);
    j->idtype = idtype;
    j->id = id;
    j->options = options;
    offload(j);
    int r = (int)j->ret;
    if (r == 0 && info)
        *info = j->info;
    free_job(j);
    return r;
}

static int sync_job(JobKind kind, int fd)
{
    Job *j = new_job(kind);
    if (!j)
        return kind == J_FSYNC ? fsync(fd) : fdatasync(fd);
    j->fd = fd;
    offload(j);
    int r = (int)j->ret;
    free_job(j);
    return r;
}

static int hook_fsync(int fd)
{
    return active() ? sync_job(J_FSYNC, fd) : fsync(fd);
}

static int hook_fdatasync(int fd)
{
    return active() ? sync_job(J_FDATASYNC, fd) : fdatasync(fd);
}

static int hook_getaddrinfo(const char *node, const char *service,
                            const struct addrinfo *hints, struct addrinfo **res)
{
    if (!active())
        return getaddrinfo(node, service, hints, res);
    Job *j = new_job(J_GETADDRINFO);
    if (!j || (node && !(j->node = strdup(node))) ||
        (service && !(j->service = strdup(service)))) {
        if (j)
            free_job(j);
        return getaddrinfo(node, service, hints, res);
    }
    if (hints) {
        j->hints = (struct addrinfo){.ai_flags = hints->ai_flags,
                                     .ai_family = hints->ai_family,
                                     .ai_socktype = hints->ai_socktype,
                                     .ai_protocol = hints->ai_protocol};
        j->has_hints = true;
    }
    offload(j);
    int r = (int)j->ret;
    *res = j->result;
    free_job(j);
    return r;
}

static int hook_getnameinfo(const struct sockaddr *addr, socklen_t addrlen, char *host,
                            socklen_t hostlen, char *serv, socklen_t servlen, int flags)
{
    if (!active() || addrlen > sizeof(struct sockaddr_storage))
        return getnameinfo(addr, addrlen, host, hostlen, serv, servlen, flags);
    Job *j = new_job(J_GETNAMEINFO);
    if (!j || (host && hostlen && !(j->host = malloc(hostlen))) ||
        (serv && servlen && !(j->serv = malloc(servlen)))) {
        if (j)
            free_job(j);
        return getnameinfo(addr, addrlen, host, hostlen, serv, servlen, flags);
    }
    memcpy(&j->addr, addr, addrlen);
    j->addrlen = addrlen;
    j->hostlen = j->host ? hostlen : 0;
    j->servlen = j->serv ? servlen : 0;
    j->flags = flags;
    offload(j);
    int r = (int)j->ret;
    if (r == 0) {
        if (j->host)
            memcpy(host, j->host, hostlen);
        if (j->serv)
            memcpy(serv, j->serv, servlen);
    }
    free_job(j);
    return r;
}

static struct hostent *hook_gethostbyname(const char *name)
{
    if (!active())
        return gethostbyname(name);
    Job *j = new_job(J_GETHOSTBYNAME);
    if (!j || !(j->node = strdup(name))) {
        if (j)
            free_job(j);
        return gethostbyname(name);
    }
    offload(j);
    struct hostent *r = j->pointer;
    h_errno = (int)j->ret;
    free_job(j);
    return r;
}

/* ------------------------------------------------------------------ */
/* GOT rewriting                                                       */

static void *hook_dlopen(const char *file, int mode);

typedef struct {
    const char *name;
    void *wrapper;
} Hook;

static Hook hooks[] = {
    {"__poll_chk", (void *)hook_poll_chk},
    {"__pread64_chk", (void *)hook_pread_chk},
    {"__pread_chk", (void *)hook_pread_chk},
    {"__read_chk", (void *)hook_read_chk},
    {"__recv_chk", (void *)hook_recv_chk},
    {"__recvfrom_chk", (void *)hook_recvfrom_chk},
    {"accept", (void *)hook_accept},
    {"accept4", (void *)hook_accept4},
    {"clock_nanosleep", (void *)hook_clock_nanosleep},
    {"connect", (void *)hook_connect},
    {"dlopen", (void *)hook_dlopen},
    {"epoll_pwait", (void *)hook_epoll_pwait},
    {"epoll_wait", (void *)hook_epoll_wait},
    {"fdatasync", (void *)hook_fdatasync},
    {"fsync", (void *)hook_fsync},
    {"getaddrinfo", (void *)hook_getaddrinfo},
    {"gethostbyname", (void *)hook_gethostbyname},
    {"getnameinfo", (void *)hook_getnameinfo},
    {"nanosleep", (void *)hook_nanosleep},
    {"poll", (void *)hook_poll},
    {"ppoll", (void *)hook_ppoll},
    {"pread", (void *)hook_pread},
    {"pread64", (void *)hook_pread},
    {"pselect", (void *)hook_pselect},
    {"read", (void *)hook_read},
    {"readv", (void *)hook_readv},
    {"recv", (void *)hook_recv},
    {"recvfrom", (void *)hook_recvfrom},
    {"recvmsg", (void *)hook_recvmsg},
    {"select", (void *)hook_select},
    {"send", (void *)hook_send},
    {"sendmsg", (void *)hook_sendmsg},
    {"sendto", (void *)hook_sendto},
    {"sleep", (void *)hook_sleep},
    {"usleep", (void *)hook_usleep},
    {"wait", (void *)hook_wait},
    {"wait4", (void *)hook_wait4},
    {"waitid", (void *)hook_waitid},
    {"waitpid", (void *)hook_waitpid},
    {"write", (void *)hook_write},
    {"writev", (void *)hook_writev},
};

static int compare_hook(const void *key, const void *item)
{
    return strcmp(key, ((const Hook *)item)->name);
}

static int order_hooks(const void *a, const void *b)
{
    return strcmp(((const Hook *)a)->name, ((const Hook *)b)->name);
}

static pthread_mutex_t patch_lock = PTHREAD_MUTEX_INITIALIZER;
static const char *self_name;
static long page_size;

static bool skipped(const char *name)
{
    static const char *const system[] = {
        "/libc.so", "/ld-linux", "/ld-musl", "/libpthread.so", "/libdl.so",
        "linux-vdso", "linux-gate",
    };
    for (size_t i = 0; i < sizeof system / sizeof *system; i++)
        if (strstr(name, system[i]))
            return true;
    return false;
}

static void write_slot(void **slot, void *value, uintptr_t relro_start, uintptr_t relro_end)
{
    uintptr_t at = (uintptr_t)slot;
    uintptr_t page = at & ~(uintptr_t)(page_size - 1);
    bool relro = at >= relro_start && at < relro_end;
    if (relro && mprotect((void *)page, (size_t)page_size, PROT_READ | PROT_WRITE) < 0)
        return;
    __atomic_store_n(slot, value, __ATOMIC_RELEASE);
    if (relro)
        mprotect((void *)page, (size_t)page_size, PROT_READ);
}

static void patch_relocs(uintptr_t base, const ElfW(Rela) *rel, size_t size,
                         const ElfW(Sym) *symtab, const char *strtab,
                         uintptr_t relro_start, uintptr_t relro_end)
{
    for (size_t i = 0; i < size / sizeof *rel; i++) {
        unsigned long type = ELF64_R_TYPE(rel[i].r_info);
#if defined(__aarch64__)
        if (type != R_AARCH64_JUMP_SLOT && type != R_AARCH64_GLOB_DAT)
            continue;
#elif defined(__x86_64__)
        if (type != R_X86_64_JUMP_SLOT && type != R_X86_64_GLOB_DAT)
            continue;
#else
        (void)type;
        return;
#endif
        size_t sym = ELF64_R_SYM(rel[i].r_info);
        if (!sym)
            continue;
        const char *name = strtab + symtab[sym].st_name;
        Hook *hook = bsearch(name, hooks, sizeof hooks / sizeof *hooks, sizeof *hooks,
                             compare_hook);
        if (!hook || !hook->wrapper)
            continue;
        void **slot = (void **)(base + rel[i].r_offset);
        if (*slot != hook->wrapper)
            write_slot(slot, hook->wrapper, relro_start, relro_end);
    }
}

static int patch_object(struct dl_phdr_info *info, size_t size, void *data)
{
    (void)size;
    (void)data;
    uintptr_t base = info->dlpi_addr;
    if (skipped(info->dlpi_name) || (self_name && !strcmp(info->dlpi_name, self_name)))
        return 0;
    const ElfW(Dyn) *dyn = NULL;
    uintptr_t relro_start = 0, relro_end = 0;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type == PT_DYNAMIC)
            dyn = (const ElfW(Dyn) *)(base + ph->p_vaddr);
        else if (ph->p_type == PT_GNU_RELRO) {
            relro_start = base + ph->p_vaddr;
            relro_end = relro_start + ph->p_memsz;
        }
    }
    if (!dyn)
        return 0;
    const ElfW(Sym) *symtab = NULL;
    const char *strtab = NULL;
    const ElfW(Rela) *jmprel = NULL, *rela = NULL;
    size_t jmpsize = 0, relasize = 0;
    long pltrel = DT_RELA;
#define ADDR(v) ((v) < base ? (v) + base : (v))
    for (const ElfW(Dyn) *d = dyn; d->d_tag != DT_NULL; d++) {
        switch (d->d_tag) {
        case DT_SYMTAB: symtab = (const ElfW(Sym) *)ADDR(d->d_un.d_ptr); break;
        case DT_STRTAB: strtab = (const char *)ADDR(d->d_un.d_ptr); break;
        case DT_JMPREL: jmprel = (const ElfW(Rela) *)ADDR(d->d_un.d_ptr); break;
        case DT_PLTRELSZ: jmpsize = d->d_un.d_val; break;
        case DT_RELA: rela = (const ElfW(Rela) *)ADDR(d->d_un.d_ptr); break;
        case DT_RELASZ: relasize = d->d_un.d_val; break;
        case DT_PLTREL: pltrel = (long)d->d_un.d_val; break;
        }
    }
#undef ADDR
    if (!symtab || !strtab)
        return 0;
    if (jmprel && pltrel == DT_RELA)
        patch_relocs(base, jmprel, jmpsize, symtab, strtab, relro_start, relro_end);
    if (rela)
        patch_relocs(base, rela, relasize, symtab, strtab, relro_start, relro_end);
    return 0;
}

static void patch_all(void)
{
    pthread_mutex_lock(&patch_lock);
    dl_iterate_phdr(patch_object, NULL);
    pthread_mutex_unlock(&patch_lock);
}

static void *hook_dlopen(const char *file, int mode)
{
    void *handle = dlopen(file, mode);
    if (handle)
        patch_all();
    return handle;
}

int iohook_install(void)
{
    static bool installed;
    if (installed)
        return 0;
    Dl_info self;
    if (!dladdr((void *)iohook_install, &self) || !self.dli_fname)
        return ENOENT;
    /* This object calls libc directly and must keep its own entries. */
    self_name = self.dli_fname;
    page_size = sysconf(_SC_PAGESIZE);
    qsort(hooks, sizeof hooks / sizeof *hooks, sizeof *hooks, order_hooks);
    patch_all();
    installed = true;
    return 0;
}

#endif
