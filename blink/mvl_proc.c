#include "mvl_proc.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "blink/assert.h"
#include "blink/endian.h"
#include "blink/errno.h"
#include "blink/macros.h"
#include "blink/signal.h"
#include "blink/syscall.h"
#include "blink/timespec.h"
#include "blink/vfs.h"
#include "mvl_dispatch.h"

// ---- pipes ----------------------------------------------------------------

// Same as linux. A writer that is this far ahead waits for its reader, which
// is what keeps `yes | head` and friends from filling memory.
#define kPipeSize 65536
// Once this much was read, it's worth moving what's left to the front.
#define kPipeTrim (1024 * 1024)

struct MvlPipeRef *MvlPipeNew(int rfd, int wfd) {
  struct MvlPipeRef *ref;
  if (!(ref = (struct MvlPipeRef *)calloc(1, sizeof(*ref)))) return 0;
  ref->readers = 1;
  ref->writers = 1;
  ref->rfd = fcntl(rfd, F_DUPFD_CLOEXEC, kMinBlinkFd);
  ref->wfd = fcntl(wfd, F_DUPFD_CLOEXEC, kMinBlinkFd);
  if (ref->rfd == -1 || ref->wfd == -1) {
    if (ref->rfd != -1) close(ref->rfd);
    if (ref->wfd != -1) close(ref->wfd);
    free(ref);
    return 0;
  }
  return ref;
}

void MvlPipeHold(struct Fd *fd) {
  if (!fd->pipe_ref) return;
  ++*(fd->pipe_is_write ? &fd->pipe_ref->writers : &fd->pipe_ref->readers);
}

void MvlPipeDrop(struct Fd *fd) {
  struct MvlPipeRef *ref;
  if (!(ref = fd->pipe_ref)) return;
  fd->pipe_ref = 0;
  --*(fd->pipe_is_write ? &ref->writers : &ref->readers);
  if (!ref->readers && !ref->writers) {
    close(ref->rfd);
    close(ref->wfd);
    free(ref);
  }
}

void MvlPipeSetNonblock(struct Fd *fd, bool nonblock) {
  if (!fd->pipe_ref) return;
  if (fd->pipe_is_write) {
    fd->pipe_ref->wnonblock = nonblock;
  } else {
    fd->pipe_ref->rnonblock = nonblock;
  }
}

static off_t MvlPipePending(struct MvlPipeRef *ref) {
  return lseek(ref->wfd, 0, SEEK_CUR) - lseek(ref->rfd, 0, SEEK_CUR);
}

void MvlPipeTrim(struct MvlPipeRef *ref) {
  char *rest = 0;
  off_t at = lseek(ref->rfd, 0, SEEK_CUR);
  off_t left = lseek(ref->wfd, 0, SEEK_CUR) - at;
  if (at < (left ? kPipeTrim : kPipeSize)) return;
  if (left) {
    if (!(rest = (char *)malloc(left))) return;
    if (pread(ref->rfd, rest, left, at) != left) {
      free(rest);
      return;
    }
  }
  if (!ftruncate(ref->wfd, 0)) {
    lseek(ref->rfd, 0, SEEK_SET);
    lseek(ref->wfd, 0, SEEK_SET);
    if (left) unassert(write(ref->wfd, rest, left) == left);
  }
  free(rest);
}

int MvlPipeWait(struct Machine *m, int fildes) {
  struct Fd *fd;
  bool waited = false;
  struct MvlPipeRef *ref;
  for (;;) {
    // look it up each time, since another thread could close it meanwhile
    if (!(fd = GetFd(&m->system->fds, fildes)) || !(ref = fd->pipe_ref)) {
      return ebadf();
    }
    if (fd->pipe_is_write) {
      if (!ref->readers) {
        errno = EPIPE;
        return -1;
      }
      if (MvlPipePending(ref) < kPipeSize) return 1;
      if (ref->wnonblock) return eagain();
    } else {
      if (MvlPipePending(ref) > 0) return 1;
      if (!ref->writers) return 0;
      if (ref->rnonblock) return eagain();
    }
    if (CheckInterrupt(m, true)) return eintr();
    if (!MvlSchedWait(&waited, GetMaxTime(), true)) {
      // Every process is waiting for another one. That would hang for good on
      // a real system, so let this one go on instead: a reader sees the end of
      // the file, and a writer writes more than would normally fit.
      return fd->pipe_is_write;
    }
  }
}

int MvlPollFd(struct Fd *fd, struct pollfd *pfd) {
  int rc, fildes;
  struct MvlPipeRef *ref;
  if ((ref = fd->pipe_ref)) {
    pfd->revents = 0;
    if (fd->pipe_is_write) {
      if (!ref->readers) {
        pfd->revents |= POLLERR;
      } else if ((pfd->events & POLLOUT) && MvlPipePending(ref) < kPipeSize) {
        pfd->revents |= POLLOUT;
      }
    } else {
      if ((pfd->events & POLLIN) && MvlPipePending(ref) > 0) {
        pfd->revents |= POLLIN;
      }
      if (!ref->writers) pfd->revents |= POLLHUP;
    }
    return !!pfd->revents;
  }
  fildes = pfd->fd;
  pfd->fd = fd->realfd;
  rc = VfsPoll(pfd, 1, 0);
  pfd->fd = fildes;
  return rc;
}

// ---- memory ---------------------------------------------------------------

struct MvlSharedPage {
  struct MvlSharedPage *next;
  u64 page;
  int others;
};

static struct MvlSharedPage *g_shared[1024];

static struct MvlSharedPage **MvlFindPage(u64 page) {
  struct MvlSharedPage **p = &g_shared[(page >> 12) % ARRAYLEN(g_shared)];
  while (*p && (*p)->page != page) p = &(*p)->next;
  return p;
}

void MvlPageHold(u64 page) {
  struct MvlSharedPage **p = MvlFindPage(page);
  if (!*p) {
    unassert(*p = (struct MvlSharedPage *)calloc(1, sizeof(**p)));
    (*p)->page = page;
  }
  ++(*p)->others;
}

bool MvlPageDrop(u64 page) {
  struct MvlSharedPage *e, **p = MvlFindPage(page);
  if (!(e = *p)) return false;
  if (!--e->others) {
    *p = e->next;
    free(e);
  }
  return true;
}

// ---- processes ------------------------------------------------------------

struct MvlZombie {
  int pid;
  int ppid;
  int wstatus;
};

static struct {
  int n, c;
  struct MvlZombie *p;
} g_zombies;

// A posix_spawn child that hasn't exec'd yet shares its parent's System, and
// with that the pid in there. Its own is its thread id.
int MvlProcPid(struct Machine *m) {
  return m->em_vfork_child ? m->tid : m->system->pid;
}

int MvlProcPpid(struct Machine *m) {
  return m->em_ppid ? m->em_ppid : getppid();
}

struct MvlFind {
  int pid;
  int tid;
  struct System *system;
  struct Machine *found;
};

static bool MvlFindVisitor(struct Machine *m, bool is_thread, void *arg) {
  struct MvlFind *f = (struct MvlFind *)arg;
  if (f->tid ? m->tid != f->tid : is_thread) return false;
  if (f->pid && MvlProcPid(m) != f->pid) return false;
  if (f->system && (m->system != f->system || m->em_vfork_child)) return false;
  f->found = m;
  return true;
}

static struct Machine *MvlFindProcess(int pid) {
  struct MvlFind f = {.pid = pid};
  MvlSchedForEach(MvlFindVisitor, &f);
  return f.found;
}

static int MvlPgid(struct Machine *m) {
  return m->em_pgid ? m->em_pgid : getpid();
}

int MvlProcGetpgid(struct Machine *m, int pid) {
  if (pid && !(m = MvlFindProcess(pid))) return esrch();
  return MvlPgid(m);
}

int MvlProcSetpgid(struct Machine *m, int pid, int pgid) {
  if (pgid < 0) return einval();
  if (pid && !(m = MvlFindProcess(pid))) return esrch();
  m->em_pgid = pgid ? pgid : MvlProcPid(m);
  return 0;
}

static bool MvlOrphanVisitor(struct Machine *m, bool is_thread, void *arg) {
  if (m->em_ppid == *(int *)arg) m->em_ppid = 1;
  return false;
}

void MvlProcExited(struct Machine *m, int rc) {
  int i, j;
  int pid = m->tid;
  struct Machine *parent;
  struct sigaction_linux *hand;
  // its children have no one to wait for them now
  MvlSchedForEach(MvlOrphanVisitor, &pid);
  for (i = j = 0; i < g_zombies.n; ++i) {
    if (g_zombies.p[i].ppid != pid) g_zombies.p[j++] = g_zombies.p[i];
  }
  g_zombies.n = j;
  if (!(parent = MvlFindProcess(m->em_ppid))) return;
  hand = &parent->system->hands[SIGCHLD_LINUX - 1];
  if (Read64(hand->handler) == SIG_IGN_LINUX ||
      (Read64(hand->flags) & SA_NOCLDWAIT_LINUX)) {
    return;
  }
  if (g_zombies.n == g_zombies.c) {
    int c = g_zombies.c ? g_zombies.c * 2 : 16;
    struct MvlZombie *p =
        (struct MvlZombie *)realloc(g_zombies.p, c * sizeof(*p));
    if (!p) return;
    g_zombies.p = p;
    g_zombies.c = c;
  }
  g_zombies.p[g_zombies.n].pid = pid;
  g_zombies.p[g_zombies.n].ppid = m->em_ppid;
  g_zombies.p[g_zombies.n].wstatus =
      rc & kMvlSignaled ? rc & 127 : (rc & 255) << 8;
  ++g_zombies.n;
  if (Read64(hand->handler) != SIG_DFL_LINUX) {
    // DeliverSignal() reports these in siginfo_t
    parent->em_chld_pid = pid;
    parent->em_chld_code = rc & kMvlSignaled ? CLD_KILLED_LINUX  //
                                             : CLD_EXITED_LINUX;
    parent->em_chld_status = rc & (rc & kMvlSignaled ? 127 : 255);
    EnqueueSignal(parent, SIGCHLD_LINUX);
  }
}

void MvlProcExitFromThread(struct Machine *m, int rc) {
  struct MvlFind f = {.system = m->system};
  MvlSchedForEach(MvlFindVisitor, &f);
  if (!f.found) return;
  m->system->em_exiting = true;
  m->system->em_exitrc = rc;
  atomic_store_explicit(&f.found->attention, true, memory_order_release);
}

static bool MvlChildVisitor(struct Machine *m, bool is_thread, void *arg) {
  int *want = (int *)arg;  // {ppid, pid or 0}
  return !is_thread && m->em_ppid == want[0] &&
         (!want[1] || MvlProcPid(m) == want[1]);
}

int MvlProcWait(struct Machine *m, int pid, bool nohang, int *wstatus) {
  int i, found;
  bool waited = false;
  int want[2] = {MvlProcPid(m), MAX(pid, 0)};
  for (;;) {
    for (i = 0; i < g_zombies.n; ++i) {
      if (g_zombies.p[i].ppid == want[0] &&
          (!want[1] || g_zombies.p[i].pid == want[1])) {
        found = g_zombies.p[i].pid;
        *wstatus = g_zombies.p[i].wstatus;
        memmove(g_zombies.p + i, g_zombies.p + i + 1,
                (--g_zombies.n - i) * sizeof(*g_zombies.p));
        return found;
      }
    }
    if (!MvlSchedForEach(MvlChildVisitor, want)) return echild();
    if (nohang) return 0;
    if (CheckInterrupt(m, true)) return eintr();
    MvlSchedWait(&waited, GetMaxTime(), false);
  }
}

// ---- signals --------------------------------------------------------------

void MvlProcSignal(struct Machine *m, int sig) {
  u64 bit = (u64)1 << (sig - 1);
  if (sig == SIGKILL_LINUX) {
    m->sigmask &= ~bit;
    m->signals |= bit;
    atomic_store_explicit(&m->attention, true, memory_order_release);
    return;
  }
  // There's no terminal and no job control that could ever continue it.
  if (sig == SIGSTOP_LINUX ||
      ((sig == SIGTSTP_LINUX || sig == SIGTTIN_LINUX || sig == SIGTTOU_LINUX) &&
       Read64(m->system->hands[sig - 1].handler) == SIG_DFL_LINUX)) {
    return;
  }
  EnqueueSignal(m, sig);
}

struct MvlKill {
  int pid;   // exact process
  int pgid;  // or everyone in this group
  int not;   // or everyone but this process
  int sig;
  int count;
};

static bool MvlKillVisitor(struct Machine *m, bool is_thread, void *arg) {
  struct MvlKill *k = (struct MvlKill *)arg;
  if (is_thread) return false;
  if (k->pid && MvlProcPid(m) != k->pid) return false;
  if (k->pgid && MvlPgid(m) != k->pgid) return false;
  if (k->not && MvlProcPid(m) == k->not) return false;
  ++k->count;
  if (k->sig) MvlProcSignal(m, k->sig);
  return false;
}

int MvlProcKill(struct Machine *m, int pid, int sig) {
  int i;
  struct MvlKill k = {.sig = sig};
  if (!(0 <= sig && sig <= 64)) return einval();
  if (pid > 0) {
    k.pid = pid;
  } else if (!pid) {
    k.pgid = MvlPgid(m);
  } else if (pid == -1) {
    k.not = MvlProcPid(m);
  } else {
    k.pgid = -(i64)pid;
  }
  MvlSchedForEach(MvlKillVisitor, &k);
  if (k.count) return 0;
  // one that is done, but wasn't waited for, still exists
  for (i = 0; i < g_zombies.n; ++i) {
    if (pid > 0 && g_zombies.p[i].pid == pid) return 0;
  }
  return esrch();
}

int MvlProcTkill(struct Machine *m, int tid, int sig) {
  struct MvlFind f = {.tid = tid};
  if (tid < 1 || !(0 <= sig && sig <= 64)) return einval();
  if (m->tid == tid) {
    f.found = m;
  } else {
    MvlSchedForEach(MvlFindVisitor, &f);
  }
  if (!f.found) return esrch();
  if (sig) MvlProcSignal(f.found, sig);
  return 0;
}

// ---- directory and umask --------------------------------------------------

static char *g_startcwd;  // of the command
static char *g_cwd;       // what the host is set to right now
static int g_umask = -1;

void MvlProcEnter(struct System *s) {
  const char *want = s->em_cwd ? s->em_cwd : g_startcwd;
  if (want && (!g_cwd || strcmp(want, g_cwd))) {
    // It may be gone by now. On linux you'd still be in there, and find
    // nothing; here you stay where the last process was.
    if (!chdir(want)) {
      free(g_cwd);
      g_cwd = strdup(want);
    }
  }
  if (s->em_umask != g_umask) umask(g_umask = s->em_umask);
}

void MvlProcInherit(struct System *child, struct System *parent) {
  free(child->em_cwd);
  child->em_cwd = parent->em_cwd ? strdup(parent->em_cwd) : 0;
  child->em_umask = parent->em_umask;
}

int MvlProcMoved(struct Machine *m) {
  free(g_cwd);
  g_cwd = getcwd(0, 0);
  free(m->system->em_cwd);
  m->system->em_cwd = g_cwd ? strdup(g_cwd) : 0;
  return 0;
}

// ---- time -----------------------------------------------------------------

static bool MvlIsZeroTime(struct timespec ts) {
  return !ts.tv_sec && !ts.tv_nsec;
}

static struct timeval MvlToTimeval(struct timespec ts) {
  struct timeval tv = {ts.tv_sec, ts.tv_nsec / 1000};
  return tv;
}

static struct timespec MvlFromTimeval(struct timeval tv) {
  struct timespec ts = {tv.tv_sec, tv.tv_usec * 1000};
  return ts;
}

int MvlProcSetAlarm(struct Machine *m, const struct itimerval *neu,
                    struct itimerval *old) {
  struct System *s = m->system;
  struct timespec now = GetTime();
  if (old) {
    memset(old, 0, sizeof(*old));
    if (!MvlIsZeroTime(s->em_alarm)) {
      old->it_interval = MvlToTimeval(s->em_alarm_interval);
      old->it_value.tv_usec = 1;  // due already, but not yet delivered
      if (CompareTime(now, s->em_alarm) < 0) {
        old->it_value = MvlToTimeval(SubtractTime(s->em_alarm, now));
      }
    }
  }
  if (neu) {
    s->em_alarm_interval = MvlFromTimeval(neu->it_interval);
    s->em_alarm = MvlFromTimeval(neu->it_value);
    if (!MvlIsZeroTime(s->em_alarm)) {
      s->em_alarm = AddTime(now, s->em_alarm);
    }
  }
  return 0;
}

static bool MvlNextAlarmVisitor(struct Machine *m, bool is_thread, void *arg) {
  struct timespec *next = (struct timespec *)arg;
  if (!MvlIsZeroTime(m->system->em_alarm) &&
      CompareTime(m->system->em_alarm, *next) < 0) {
    *next = m->system->em_alarm;
  }
  return false;
}

struct timespec MvlProcNextAlarm(void) {
  struct timespec next = GetMaxTime();
  MvlSchedForEach(MvlNextAlarmVisitor, &next);
  return next;
}

static bool MvlFireAlarmVisitor(struct Machine *m, bool is_thread, void *arg) {
  struct System *s = m->system;
  struct timespec now = *(struct timespec *)arg;
  if (is_thread || m->em_vfork_child || MvlIsZeroTime(s->em_alarm) ||
      CompareTime(now, s->em_alarm) < 0) {
    return false;
  }
  s->em_alarm = MvlIsZeroTime(s->em_alarm_interval)
                    ? s->em_alarm_interval
                    : AddTime(now, s->em_alarm_interval);
  EnqueueSignal(m, SIGALRM_LINUX);
  return false;
}

void MvlProcFireAlarms(struct timespec now) {
  MvlSchedForEach(MvlFireAlarmVisitor, &now);
}

int MvlProcSleep(struct Machine *m, struct timespec deadline) {
  bool waited = false;
  while (CompareTime(GetTime(), deadline) < 0) {
    if (CheckInterrupt(m, false)) return eintr();
    MvlSchedWait(&waited, deadline, false);
  }
  return 0;
}

// ---- cleanup ---------------------------------------------------------------

void MvlProcDiscard(struct Machine *m, struct Machine *running,
                    bool independent_fds, struct Dll *fds_list) {
  struct Dll *outer;
  if (running != m) {
    EmCloseAllFds(running->system);
    FreeMachine(running);
  } else if (independent_fds) {
    outer = m->system->fds.list;
    m->system->fds.list = fds_list;
    EmCloseAllFds(m->system);
    m->system->fds.list = outer;
  } else if (m->em_own_system) {
    EmCloseAllFds(m->system);
  }
  FreeMachine(m);
}

void MvlProcReset(void) {
  free(g_startcwd);
  free(g_cwd);
  g_startcwd = getcwd(0, 0);
  g_cwd = g_startcwd ? strdup(g_startcwd) : 0;
  umask(g_umask = 022);
  g_zombies.n = 0;
}
