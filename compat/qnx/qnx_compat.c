/* SPDX-License-Identifier: Apache-2.0 */
/*
 * QNX 8.0 compatibility shim for unmodified Linux SocketCAN applications.
 *
 * QNX 8.0 has SocketCAN sockets (io-sock) but none of Linux's event APIs. This file provides the
 * small subset that CANopenLinux uses, built only on POSIX calls that QNX has:
 *
 *   epoll_create/epoll_ctl/epoll_wait  a registration table per epoll fd; epoll_wait() is poll().
 *                                      Level-triggered; EPOLLONESHOT is supported, EPOLLET is not.
 *   eventfd                            a datagram socket connected to itself: write() queues an
 *                                      8-byte datagram. When epoll_wait() reports the eventfd it
 *                                      collapses all queued datagrams into one, so the next read()
 *                                      consumes every pending wake-up as a Linux eventfd read does.
 *                                      The counter value is not summed (an event loop only needs
 *                                      the wake-up).
 *   timerfd_create/timerfd_settime     the same self-connected socket; epoll_wait() wakes at the
 *                                      next deadline and queues one 8-byte expiry count.
 *                                      A timerfd only fires while some thread is in epoll_wait() on
 *                                      an epoll set that contains it (true for CANopenLinux).
 *   setsockopt                         SO_RXQ_OVFL and SO_TIMESTAMPING (Linux-only) are accepted and
 *                                      ignored, with one notice on stderr. A zero-length CAN_RAW_FILTER
 *                                      ("receive nothing" on Linux) is refused by io-sock, so it is
 *                                      replaced by one filter that no frame can match. All else
 *                                      passes through unchanged.
 *
 * Original work, written from the POSIX and Linux man-page API descriptions. No Linux kernel or
 * glibc source was used.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <time.h>
#include <unistd.h>

#include "include/sys/epoll.h"
#include "include/sys/timerfd.h"
#include "include/sys/eventfd.h"
#include "include/asm/socket.h"
#include <hw/socketcan.h>

#undef setsockopt   /* this file is force-included too; the wrapper must call the real one */

#define MAXFD 256     /* fds above this are refused with EMFILE */
#define MAXREG 32     /* registrations per epoll set */

struct reg { int fd; int armed; struct epoll_event ev; };
struct epset { int used; int n; unsigned rot; struct reg r[MAXREG]; };
struct tfd { int used; int64_t deadline_ns; int64_t interval_ns; };   /* deadline 0 = disarmed */
static unsigned char g_efd[256];   /* 1 = fd is an eventfd */

static struct epset g_ep[MAXFD];
static struct tfd g_tfd[MAXFD];
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}
static int64_t ts_ns(const struct timespec *t) { return (int64_t)t->tv_sec * 1000000000LL + t->tv_nsec; }
static void ns_ts(int64_t ns, struct timespec *t) { t->tv_sec = ns / 1000000000LL; t->tv_nsec = ns % 1000000000LL; }

/* A datagram socket connected to itself. AF_UNIX in $QNXC_SOCKDIR (default /tmp) first, then UDP
 * on 127.0.0.1 if no writable directory exists. */
static int selfsock(int nonblock) {
    static unsigned seq;
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd >= 0) {
        struct sockaddr_un a;
        const char *dir = getenv("QNXC_SOCKDIR");
        memset(&a, 0, sizeof a);
        a.sun_family = AF_UNIX;
        pthread_mutex_lock(&g_lock);
        unsigned s = ++seq;
        pthread_mutex_unlock(&g_lock);
        snprintf(a.sun_path, sizeof a.sun_path, "%s/.qnxc-%d-%u", dir ? dir : "/tmp", (int)getpid(), s);
        unlink(a.sun_path);
        if (bind(fd, (struct sockaddr *)&a, sizeof a) == 0 && connect(fd, (struct sockaddr *)&a, sizeof a) == 0) {
            unlink(a.sun_path);   /* the connected socket keeps working after the name is gone */
            goto ok;
        }
        unlink(a.sun_path);
        close(fd);
    }
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    {
        struct sockaddr_in a;
        socklen_t l = sizeof a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(fd, (struct sockaddr *)&a, sizeof a) != 0 || getsockname(fd, (struct sockaddr *)&a, &l) != 0 ||
            connect(fd, (struct sockaddr *)&a, sizeof a) != 0) {
            int e = errno; close(fd); errno = e; return -1;
        }
    }
ok:
    if (fd >= MAXFD) { close(fd); errno = EMFILE; return -1; }
    g_efd[fd] = 0;
    if (nonblock) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    return fd;
}

/* ---- epoll ---- */
int epoll_create1(int flags) {
    (void)flags;
    int fd = open("/dev/null", O_RDONLY);    /* a real descriptor, so close() and fd reuse work */
    if (fd < 0) return -1;
    if (fd >= MAXFD) { close(fd); errno = EMFILE; return -1; }
    pthread_mutex_lock(&g_lock);
    memset(&g_ep[fd], 0, sizeof g_ep[fd]);
    g_ep[fd].used = 1;
    pthread_mutex_unlock(&g_lock);
    return fd;
}
int epoll_create(int size) {
    if (size <= 0) { errno = EINVAL; return -1; }
    return epoll_create1(0);
}

int epoll_ctl(int epfd, int op, int fd, struct epoll_event *ev) {
    int rc = 0, i;
    if (epfd < 0 || epfd >= MAXFD || fd < 0) { errno = EBADF; return -1; }
    pthread_mutex_lock(&g_lock);
    struct epset *s = &g_ep[epfd];
    if (!s->used) { pthread_mutex_unlock(&g_lock); errno = EBADF; return -1; }
    for (i = 0; i < s->n && s->r[i].fd != fd; i++) {}
    switch (op) {
    case EPOLL_CTL_ADD:
        if (i < s->n) { errno = EEXIST; rc = -1; }
        else if (s->n == MAXREG) { errno = ENOSPC; rc = -1; }
        else if (!ev) { errno = EFAULT; rc = -1; }
        else { s->r[s->n].fd = fd; s->r[s->n].armed = 1; s->r[s->n].ev = *ev; s->n++; }
        break;
    case EPOLL_CTL_MOD:
        if (i == s->n) { errno = ENOENT; rc = -1; }
        else if (!ev) { errno = EFAULT; rc = -1; }
        else { s->r[i].ev = *ev; s->r[i].armed = 1; }
        break;
    case EPOLL_CTL_DEL:
        if (i == s->n) { errno = ENOENT; rc = -1; }
        else { s->r[i] = s->r[s->n - 1]; s->n--; }
        break;
    default: errno = EINVAL; rc = -1;
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

/* Queue one expiry datagram for every armed timerfd in the set whose deadline has passed.
 * Returns the time (ns) until the next deadline, or -1 if none is armed. */
static int64_t fire_timers(const struct reg *r, int n) {
    int64_t now = now_ns(), next = -1;
    for (int i = 0; i < n; i++) {
        int fd = r[i].fd;
        uint64_t exp = 0;
        if (fd >= MAXFD) continue;
        pthread_mutex_lock(&g_lock);
        struct tfd *t = &g_tfd[fd];
        if (t->used && t->deadline_ns) {
            if (now >= t->deadline_ns) {
                if (t->interval_ns) {
                    int64_t k = (now - t->deadline_ns) / t->interval_ns + 1;
                    exp = (uint64_t)k;
                    t->deadline_ns += k * t->interval_ns;
                } else {
                    exp = 1;
                    t->deadline_ns = 0;
                }
            }
            if (t->deadline_ns) {
                int64_t d = t->deadline_ns - now;
                if (d < 0) d = 0;
                if (next < 0 || d < next) next = d;
            }
        }
        pthread_mutex_unlock(&g_lock);
        if (exp) {
            struct pollfd p = { fd, POLLIN, 0 };
            if (poll(&p, 1, 0) == 0)          /* one pending expiry is enough to wake the reader */
                (void)send(fd, &exp, sizeof exp, 0);
        }
    }
    return next;
}

static void disarm(int epfd, int fd) {
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_ep[epfd].n; i++)
        if (g_ep[epfd].r[i].fd == fd) g_ep[epfd].r[i].armed = 0;
    pthread_mutex_unlock(&g_lock);
}

/* Linux eventfd: one read() takes all pending wake-ups. Here each write() is a datagram, so
 * drain the queue and leave exactly one for the reader. Without this, a writer that wakes the loop
 * faster than it reads (one datagram per epoll_wait) fills the socket and write() fails ENOBUFS. */
static void collapse(int fd) {
    uint64_t v; int k = 0, type = 0;
    socklen_t l = sizeof type;
    /* close() is not wrapped, so the fd number may now belong to another socket: only touch a
     * datagram socket (CAN_RAW sockets are SOCK_RAW) */
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &l) != 0 || type != SOCK_DGRAM) { g_efd[fd] = 0; return; }
    while (recv(fd, &v, sizeof v, MSG_DONTWAIT) == (ssize_t)sizeof v) k++;
    if (k) { v = 1; (void)send(fd, &v, sizeof v, MSG_DONTWAIT); }
}

int epoll_wait(int epfd, struct epoll_event *events, int maxevents, int timeout_ms) {
    struct reg r[MAXREG];
    struct pollfd p[MAXREG];
    int n, i, got;
    if (epfd < 0 || epfd >= MAXFD || maxevents <= 0 || !events) { errno = EINVAL; return -1; }
    int64_t end = timeout_ms >= 0 ? now_ns() + (int64_t)timeout_ms * 1000000LL : -1;
    for (;;) {
        pthread_mutex_lock(&g_lock);
        if (!g_ep[epfd].used) { pthread_mutex_unlock(&g_lock); errno = EBADF; return -1; }
        n = g_ep[epfd].n;
        memcpy(r, g_ep[epfd].r, sizeof r[0] * (size_t)n);
        unsigned rot = g_ep[epfd].rot++;   /* rotate the scan start so one busy fd cannot starve others */
        pthread_mutex_unlock(&g_lock);

        int64_t next = fire_timers(r, n);
        int64_t wait_ns = next;
        if (end >= 0) {
            int64_t left = end - now_ns();
            if (left < 0) left = 0;
            if (wait_ns < 0 || left < wait_ns) wait_ns = left;
        }
        int tmo = wait_ns < 0 ? -1 : (int)((wait_ns + 999999) / 1000000);
        for (i = 0; i < n; i++) {
            p[i].fd = r[i].fd;
            p[i].events = (short)(((r[i].ev.events & EPOLLIN) ? POLLIN : 0) |
                                  ((r[i].ev.events & EPOLLPRI) ? POLLPRI : 0) |
                                  ((r[i].ev.events & EPOLLOUT) ? POLLOUT : 0));
            if (!r[i].armed) p[i].events = 0;   /* one-shot fd already reported: poll() ignores it */
            p[i].revents = 0;
        }
        int rc = poll(p, (nfds_t)n, tmo);
        if (rc < 0) return -1;                /* errno from poll(), e.g. EINTR */
        got = 0;
        for (int k = 0; k < n && got < maxevents; k++) {
            i = (int)((rot + (unsigned)k) % (unsigned)n);
            if (!p[i].revents) continue;
            uint32_t e = 0;
            if (p[i].revents & POLLIN) e |= EPOLLIN;
            if (p[i].revents & POLLPRI) e |= EPOLLPRI;
            if (p[i].revents & POLLOUT) e |= EPOLLOUT;
            if (p[i].revents & POLLERR) e |= EPOLLERR;
            if (p[i].revents & (POLLHUP | POLLNVAL)) e |= EPOLLHUP;
            events[got].events = e;
            events[got].data = r[i].ev.data;
            got++;
            if (r[i].ev.events & EPOLLONESHOT) disarm(epfd, r[i].fd);
            if ((e & EPOLLIN) && r[i].fd < MAXFD && g_efd[r[i].fd]) collapse(r[i].fd);
        }
        if (got) return got;
        if (end >= 0 && now_ns() >= end) return 0;
        /* woke only for a timer deadline: loop, which queues the expiry and polls again */
    }
}

/* ---- eventfd ---- */
int eventfd(unsigned int initval, int flags) {
    int fd = selfsock(flags & EFD_NONBLOCK);
    if (fd >= 0) {
        int sz = 65536;
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof sz);
        (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof sz);
        g_efd[fd] = 1;
    }
    if (fd >= 0 && initval) { uint64_t v = initval; (void)send(fd, &v, sizeof v, 0); }
    return fd;
}

/* ---- timerfd ---- */
int timerfd_create(int clockid, int flags) {
    if (clockid != CLOCK_MONOTONIC) { errno = EINVAL; return -1; }
    int fd = selfsock(flags & TFD_NONBLOCK);
    if (fd < 0) return -1;
    pthread_mutex_lock(&g_lock);
    memset(&g_tfd[fd], 0, sizeof g_tfd[fd]);
    g_tfd[fd].used = 1;
    pthread_mutex_unlock(&g_lock);
    return fd;
}

int timerfd_settime(int fd, int flags, const struct itimerspec *nv, struct itimerspec *ov) {
    if (fd < 0 || fd >= MAXFD || !nv) { errno = EINVAL; return -1; }
    int64_t now = now_ns();
    pthread_mutex_lock(&g_lock);
    struct tfd *t = &g_tfd[fd];
    if (!t->used) { pthread_mutex_unlock(&g_lock); errno = EINVAL; return -1; }
    if (ov) {
        memset(ov, 0, sizeof *ov);
        if (t->deadline_ns) ns_ts(t->deadline_ns > now ? t->deadline_ns - now : 0, &ov->it_value);
        ns_ts(t->interval_ns, &ov->it_interval);
    }
    int64_t v = ts_ns(&nv->it_value);
    t->interval_ns = ts_ns(&nv->it_interval);
    t->deadline_ns = v == 0 ? 0 : (flags & TFD_TIMER_ABSTIME) ? v : now + v;
    if (t->deadline_ns == 0 && v != 0) t->deadline_ns = 1;
    pthread_mutex_unlock(&g_lock);
    /* re-arming discards an unread expiry, as on Linux */
    uint64_t junk;
    while (recv(fd, &junk, sizeof junk, MSG_DONTWAIT) > 0) {}
    return 0;
}

/* ---- setsockopt ---- */
int qnxc_setsockopt(int fd, int level, int name, const void *val, socklen_t len) {
    if (level == SOL_SOCKET && (name == SO_RXQ_OVFL || name == SO_TIMESTAMPING)) {
        static int told[2];
        int k = name == SO_RXQ_OVFL ? 0 : 1;
        if (!told[k]) {
            told[k] = 1;
            fprintf(stderr, "qnx_compat: %s is not supported by io-sock; ignored\n",
                    k ? "SO_TIMESTAMPING" : "SO_RXQ_OVFL");
        }
        return 0;
    }
    if (level == SOL_CAN_RAW && name == CAN_RAW_FILTER && len == 0) {
        static int told;
        struct can_filter dummy;
        if (setsockopt(fd, level, name, &dummy, 0) == 0) {          /* non-NULL pointer, length 0 */
            if (!(told & 1)) { told |= 1; fprintf(stderr, "qnx_compat: CAN_RAW_FILTER length 0 accepted with non-NULL pointer\n"); }
            return 0;
        }
        /* An SFF frame has EFF=0 and an id <= 0x7FF, an EFF frame has EFF=1: neither can equal
         * id 0x1FFFFFFF with EFF=0 under this mask. */
        struct can_filter none = { 0x1FFFFFFFU, CAN_EFF_FLAG | CAN_EFF_MASK };
        if (!(told & 2)) { told |= 2; fprintf(stderr, "qnx_compat: io-sock refuses an empty CAN_RAW_FILTER (errno %d); using a match-nothing filter\n", errno); }
        return setsockopt(fd, level, name, &none, sizeof none);
    }
    return setsockopt(fd, level, name, val, len);
}
