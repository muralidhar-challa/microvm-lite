#include "mvl_event.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "blink/endian.h"
#include "blink/errno.h"
#include "blink/linux.h"
#include "blink/signal.h"
#include "blink/syscall.h"
#include "blink/timespec.h"
#include "mvl_dispatch.h"
#include "mvl_proc.h"

#define EFD_SEMAPHORE_ 1

struct MvlWatch {
  int fildes;
  const void *what;  // the thing behind `fildes`, since numbers get reused
  u32 events;
  u64 data;
  u32 told;      // the events that were reported last
  u64 activity;  // and how things stood then
};

struct MvlEvent {
  int refs;
  bool epoll;
  bool nonblock;
  // eventfd
  bool semaphore;
  u64 count;
  u64 activity;
  // epoll
  int n, c;
  struct MvlWatch *p;
};

void MvlEventHold(struct Fd *fd) {
  if (fd->event) ++fd->event->refs;
}

void MvlEventDrop(struct Fd *fd) {
  struct MvlEvent *e;
  if (!(e = fd->event)) return;
  fd->event = 0;
  if (--e->refs) return;
  free(e->p);
  free(e);
}

void MvlEventSetNonblock(struct Fd *fd, bool nonblock) {
  if (fd->event) fd->event->nonblock = nonblock;
}

// Makes a descriptor for `e`. The host side is only there to own the number.
static int MvlEventOpen(struct Machine *m, struct MvlEvent *e, i32 flags) {
  struct Fd *fd;
  int fildes, oflags = O_RDWR;
  if (flags & O_CLOEXEC_LINUX) oflags |= O_CLOEXEC;
  if (flags & O_NDELAY_LINUX) oflags |= O_NDELAY;
  if ((fildes = open("/dev/null", O_RDWR)) == -1) {
    free(e);
    return emfile();
  }
  LOCK(&m->system->fds.lock);
  fd = AddHostFd(&m->system->fds, fildes, oflags);
  e->refs = 1;
  e->nonblock = !!(flags & O_NDELAY_LINUX);
  fd->event = e;
  UNLOCK(&m->system->fds.lock);
  return fd->fildes;
}

// ---- eventfd ---------------------------------------------------------------

int SysEventfd2(struct Machine *m, u32 count, i32 flags) {
  struct MvlEvent *e;
  if (flags & ~(O_CLOEXEC_LINUX | O_NDELAY_LINUX | EFD_SEMAPHORE_)) {
    return einval();
  }
  if (!(e = (struct MvlEvent *)calloc(1, sizeof(*e)))) return enomem();
  e->count = count;
  e->semaphore = !!(flags & EFD_SEMAPHORE_);
  return MvlEventOpen(m, e, flags);
}

int SysEventfd(struct Machine *m, u32 count) {
  return SysEventfd2(m, count, 0);
}

static struct MvlEvent *MvlGetEvent(struct Machine *m, int fildes) {
  struct Fd *fd;
  if (!(fd = GetFd(&m->system->fds, fildes))) return 0;
  if (!fd->event) einval();
  return fd->event;
}

i64 MvlEventRead(struct Machine *m, int fildes, i64 addr, u64 size) {
  u8 buf[8];
  u64 got;
  bool waited = false;
  struct MvlEvent *e;
  if (size < 8) return einval();
  for (;;) {
    if (!(e = MvlGetEvent(m, fildes))) return -1;
    if (e->epoll) return einval();
    if (e->count) break;
    if (e->nonblock) return eagain();
    if (CheckInterrupt(m, true)) return eintr();
    MvlSchedWait(&waited, GetMaxTime(), false);
  }
  got = e->semaphore ? 1 : e->count;
  Write64(buf, got);
  if (CopyToUserWrite(m, addr, buf, 8) == -1) return -1;
  e->count -= got;
  return 8;
}

i64 MvlEventWrite(struct Machine *m, int fildes, i64 addr, u64 size) {
  u8 buf[8];
  u64 add;
  bool waited = false;
  struct MvlEvent *e;
  if (size < 8) return einval();
  if (CopyFromUserRead(m, buf, addr, 8) == -1) return -1;
  if ((add = Read64(buf)) == -1) return einval();
  for (;;) {
    if (!(e = MvlGetEvent(m, fildes))) return -1;
    if (e->epoll) return einval();
    if (add < -e->count - 1 || !e->count) break;  // the most it holds is -2
    if (e->nonblock) return eagain();
    if (CheckInterrupt(m, true)) return eintr();
    MvlSchedWait(&waited, GetMaxTime(), false);
  }
  e->count += add;
  ++e->activity;
  return 8;
}

// ---- epoll -----------------------------------------------------------------

static const void *MvlWhat(struct Fd *fd) {
  if (fd->pipe_ref) return fd->pipe_ref;
  if (fd->event) return fd->event;
  return fd;
}

static u32 MvlWatchReady(struct Fd *fd, u32 events) {
  u32 got = 0;
  struct pollfd pfd = {.fd = fd->fildes};
  if (events & EPOLLIN_LINUX) pfd.events |= POLLIN;
  if (events & EPOLLPRI_LINUX) pfd.events |= POLLPRI;
  if (events & EPOLLOUT_LINUX) pfd.events |= POLLOUT;
  if (MvlPollFd(fd, &pfd) <= 0) return 0;
  if (pfd.revents & POLLIN) got |= EPOLLIN_LINUX;
  if (pfd.revents & POLLPRI) got |= EPOLLPRI_LINUX;
  if (pfd.revents & POLLOUT) got |= EPOLLOUT_LINUX;
  if (pfd.revents & (POLLERR | POLLNVAL)) got |= EPOLLERR_LINUX;
  if (pfd.revents & POLLHUP) got |= EPOLLHUP_LINUX;
  return got;
}

// Puts what's ready into `out`, unless that's null. Returns how many.
static int MvlEpollCollect(struct Machine *m, struct MvlEvent *e,
                           struct epoll_event_linux *out, int max) {
  int i, n = 0;
  u32 got;
  u64 activity;
  struct Fd *fd;
  struct MvlWatch *w;
  for (i = 0; i < e->n && n < max; ++i) {
    w = e->p + i;
    if (!w->events) continue;  // EPOLLONESHOT, and it had its shot
    if (!(fd = GetFd(&m->system->fds, w->fildes)) || MvlWhat(fd) != w->what) {
      continue;  // closed
    }
    activity = MvlFdActivity(fd);
    got = MvlWatchReady(fd, w->events);
    if (!got || ((w->events & EPOLLET_LINUX) && got == w->told &&
                 activity == w->activity)) {
      if (!got && out) w->told = 0;
      continue;
    }
    if (out) {
      w->told = got;
      w->activity = activity;
      Write32(out[n].events, got);
      Write64(out[n].data, w->data);
      if (w->events & EPOLLONESHOT_LINUX) w->events = 0;
    }
    ++n;
  }
  return n;
}

int MvlEventPoll(struct Fd *fd) {
  struct MvlEvent *e = fd->event;
  if (e->epoll) return 0;  // an epoll inside of an epoll isn't supported
  return (e->count ? POLLIN : 0) | POLLOUT;
}

u64 MvlEventActivity(struct Fd *fd) {
  return fd->event->activity;
}

int EmSysEpollCreate1(struct Machine *m, i32 flags) {
  struct MvlEvent *e;
  if (flags & ~EPOLL_CLOEXEC_LINUX) return einval();
  if (!(e = (struct MvlEvent *)calloc(1, sizeof(*e)))) return enomem();
  e->epoll = true;
  return MvlEventOpen(m, e, flags);
}

int EmSysEpollCreate(struct Machine *m, i32 size) {
  return size > 0 ? EmSysEpollCreate1(m, 0) : einval();
}

static struct MvlEvent *MvlGetEpoll(struct Machine *m, int epfd) {
  struct MvlEvent *e;
  if (!(e = MvlGetEvent(m, epfd))) return 0;
  if (e->epoll) return e;
  einval();
  return 0;
}

int EmSysEpollCtl(struct Machine *m, i32 epfd, i32 op, i32 fildes, i64 addr) {
  int i;
  struct Fd *fd;
  struct MvlEvent *e;
  struct MvlWatch *w = 0;
  struct epoll_event_linux ev;
  if (!(e = MvlGetEpoll(m, epfd))) return -1;
  if (!(fd = GetFd(&m->system->fds, fildes))) return -1;
  if (fd->event == e) return einval();
  if (op != EPOLL_CTL_DEL_LINUX &&
      CopyFromUserRead(m, &ev, addr, sizeof(ev)) == -1) {
    return -1;
  }
  for (i = 0; i < e->n; ++i) {
    if (e->p[i].fildes == fildes) w = e->p + i;
  }
  if (w && w->what != MvlWhat(fd)) {  // left over from a closed descriptor
    *w = e->p[--e->n];
    w = 0;
  }
  switch (op) {
    case EPOLL_CTL_ADD_LINUX:
      if (w) {
        errno = EEXIST;
        return -1;
      }
      if (e->n == e->c) {
        void *p;
        int c = e->c ? e->c * 2 : 8;
        if (!(p = realloc(e->p, c * sizeof(*e->p)))) return enomem();
        e->p = (struct MvlWatch *)p;
        e->c = c;
      }
      w = e->p + e->n++;
      break;
    case EPOLL_CTL_MOD_LINUX:
      if (!w) return enoent();
      break;
    case EPOLL_CTL_DEL_LINUX:
      if (!w) return enoent();
      *w = e->p[--e->n];
      return 0;
    default:
      return einval();
  }
  memset(w, 0, sizeof(*w));
  w->fildes = fildes;
  w->what = MvlWhat(fd);
  // these two are always reported, asked for or not
  w->events = Read32(ev.events) | EPOLLERR_LINUX | EPOLLHUP_LINUX;
  w->data = Read64(ev.data);
  return 0;
}

int EmSysEpollPwait(struct Machine *m, i32 epfd, i64 addr, i32 max, i32 ms,
                    i64 sigmask, u64 sigsetsize) {
  int rc;
  u8 mask[8];
  u64 oldmask = 0;
  bool waited = false;
  struct MvlEvent *e;
  struct timespec deadline;
  struct epoll_event_linux *out;
  if (max <= 0) return einval();
  if (max > 1024) max = 1024;
  if (sigmask) {
    if (sigsetsize != 8) return einval();
    if (CopyFromUserRead(m, mask, sigmask, 8) == -1) return -1;
  }
  if (!IsValidMemory(m, addr, max * sizeof(*out), PROT_WRITE)) return efault();
  if (!(out = (struct epoll_event_linux *)AddToFreeList(
            m, malloc(max * sizeof(*out))))) {
    return enomem();
  }
  deadline = ms < 0 ? GetMaxTime() : AddTime(GetTime(), FromMilliseconds(ms));
  if (sigmask) {
    oldmask = m->sigmask;
    m->sigmask = Read64(mask);
  }
  for (;;) {
    if (!(e = MvlGetEpoll(m, epfd))) {
      rc = -1;
      break;
    }
    if ((rc = MvlEpollCollect(m, e, out, max))) break;
    if (CheckInterrupt(m, false)) {
      rc = eintr();
      break;
    }
    if (ms >= 0 && CompareTime(GetTime(), deadline) >= 0) break;
    MvlSchedWait(&waited, deadline, false);
  }
  if (sigmask) m->sigmask = oldmask;
  if (rc > 0 && CopyToUserWrite(m, addr, out, rc * sizeof(*out)) == -1) {
    rc = -1;
  }
  return rc;
}

int EmSysEpollWait(struct Machine *m, i32 epfd, i64 addr, i32 max, i32 ms) {
  return EmSysEpollPwait(m, epfd, addr, max, ms, 0, 0);
}

// ---- futex -----------------------------------------------------------------
// Who waits on what is kept in the Machine, so that nothing is left behind
// when a thread goes away while it's waiting.

struct MvlFutexWaker {
  const void *word;
  u32 left;
  int woken;
};

static bool MvlFutexVisitor(struct Machine *m, bool is_thread, void *arg) {
  struct MvlFutexWaker *w = (struct MvlFutexWaker *)arg;
  if (m->em_futex != w->word) return false;
  m->em_futex = 0;
  ++w->woken;
  return !--w->left;
}

int MvlFutexWake(struct Machine *m, i64 uaddr, u32 count) {
  struct MvlFutexWaker w = {.left = count};
  if (!count || !(w.word = LookupAddress(m, uaddr))) return 0;
  MvlSchedForEach(MvlFutexVisitor, &w);
  return w.woken;
}

static int MvlFutexWait(struct Machine *m, i64 uaddr, u32 expect,
                        struct timespec deadline) {
  u8 *word;
  bool waited = false;
  if (!(word = LookupAddress(m, uaddr))) return efault();
  if (Read32(word) != expect) return eagain();
  m->em_futex = word;
  for (;;) {
    if (!m->em_futex) return 0;
    if (m->killed || CheckInterrupt(m, true)) {
      m->em_futex = 0;
      return eintr();
    }
    if (CompareTime(GetTime(), deadline) >= 0) {
      m->em_futex = 0;
      errno = ETIMEDOUT;
      return -1;
    }
    MvlSchedWait(&waited, deadline, false);
  }
}

int EmSysFutex(struct Machine *m, i64 uaddr, i32 op, u32 val, i64 timeout,
               i64 uaddr2, u32 mask) {
  bool realtime = !!(op & FUTEX_CLOCK_REALTIME_LINUX);
  struct timespec ts, deadline = GetMaxTime();
  const struct timespec_linux *gts;
  op &= ~(FUTEX_PRIVATE_FLAG_LINUX | FUTEX_CLOCK_REALTIME_LINUX);
  if (uaddr & 3) return einval();
  if (op == FUTEX_WAKE_LINUX) return MvlFutexWake(m, uaddr, val);
  if (op != FUTEX_WAIT_LINUX && op != FUTEX_WAIT_BITSET_LINUX) return enosys();
  if (op == FUTEX_WAIT_BITSET_LINUX && mask != 0xffffffff) return enosys();
  if (timeout) {
    if (!(gts = (const struct timespec_linux *)SchlepR(m, timeout,
                                                       sizeof(*gts)))) {
      return -1;
    }
    ts.tv_sec = Read64(gts->sec);
    ts.tv_nsec = Read64(gts->nsec);
    if (ts.tv_sec < 0 || (u64)ts.tv_nsec >= 1000000000) return einval();
    if (op == FUTEX_WAIT_LINUX) {
      deadline = AddTime(GetTime(), ts);  // how long
    } else if (realtime) {
      deadline = ts;  // until when
    } else {
      struct timespec now = GetMonotonic();
      deadline = GetTime();
      if (CompareTime(ts, now) > 0) {
        deadline = AddTime(deadline, SubtractTime(ts, now));
      }
    }
  }
  return MvlFutexWait(m, uaddr, val, deadline);
}
