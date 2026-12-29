#include "mvl_dispatch.h"
#include "mvl_sched.h"

#include <signal.h>
#include <stdlib.h>
#include <time.h>

#include "blink/assert.h"
#include "blink/timespec.h"
#include "mvl_proc.h"

#if defined(MVL_NATIVE_DEBUG)
static void MvlHostSleep(unsigned ms) {
  struct timespec ts = {ms / 1000, ms % 1000 * 1000000};
  nanosleep(&ts, 0);
}
#else
#include <emscripten.h>
#define MvlHostSleep(ms) emscripten_sleep(ms)
#endif

#define MVL_THREAD_STACK_SIZE (256 * 1024)
// How often a busy guest looks at the clock, in ticks (see MvlSchedTick).
#define MVL_CLOCK_PERIOD 8
// How often a busy guest lets the host's event loop run. This is what makes a
// command that never sleeps stoppable from the outside.
#define MVL_BREATHE_MS 250
// The longest single sleep while every fiber waits, for the same reason.
#define MVL_NAP_MS 50

struct MvlThread {
  struct Machine *m;
  struct Machine *running;  // what g_machine was when it last swapped away:
                            // m, or the nested machine of an exec'd program.
  struct timespec deadline;  // valid only inside MvlSchedWait
  SchedCtx ctx;
  char *stack;  // host fiber stack (NOT the guest's own stack); malloc'd.
  bool done;
  struct MvlThread *next;  // circular ring; g_mvl_current is our position in it.
  void (*custom_entry)(struct Machine *);  // 0 => use MvlThreadEntry.
  // A posix_spawn child runs on its parent's System until it execs, but fd
  // tables live on the System, and the child has its own. So the child's table
  // is put in place only while the child runs. See MvlSchedEnterFds.
  bool independent_fds;
  struct Dll *fds_list;   // the child's table, while it isn't running
  struct Dll *outer_fds;  // the parent's table, while the child is running
  bool nested;  // the child exec'd: it runs a machine with its own System now
};

bool g_mvl_sched_active;
static struct MvlThread *g_mvl_current;
static struct MvlThread g_mvl_main;  // the implicit foreground thread
static bool g_mvl_main_ready;
static int g_mvl_ring_size;
static unsigned g_mvl_ticks;
static struct timespec g_mvl_breathed;
static volatile bool g_mvl_stop;
// How many fibers in a row looked at what they wait for and still can't go on.
// Once that's all of them, nothing can change until time passes.
static int g_mvl_idle;
// Exited fibers. A fiber can't free the stack it is standing on, so whoever
// runs next does it (MvlSchedReapDead).
static struct MvlThread *g_mvl_dead;

// Lazily captures the calling machine as the ring's first member the first
// time a thread is ever spawned in this command — no separate call needed
// from blink.c's bootstrap, keeping this module's footprint additive.
static void MvlSchedEnsureMain(void) {
  if (g_mvl_main_ready) return;
  g_mvl_main.m = g_machine;
  g_mvl_main.running = g_machine;
  g_mvl_main.done = false;
  g_mvl_main.stack = 0;
  g_mvl_main.independent_fds = false;
  g_mvl_main.next = &g_mvl_main;
  SchedInitCurrentContext(&g_mvl_main.ctx);
  g_mvl_current = &g_mvl_main;
  g_mvl_main_ready = true;
  g_mvl_ring_size = 1;
}

// The head of an fd list moves on every open, close and dup, so it's read back
// each time the child stops running rather than remembered from the start.
static void MvlSchedEnterFds(struct MvlThread *t) {
  if (!t->independent_fds) return;
  t->outer_fds = t->m->system->fds.list;
  t->m->system->fds.list = t->fds_list;
}

static void MvlSchedLeaveFds(struct MvlThread *t) {
  if (!t->independent_fds) return;
  t->fds_list = t->m->system->fds.list;
  t->m->system->fds.list = t->outer_fds;
}

void MvlSchedEndFds(bool nested) {
  struct MvlThread *t = g_mvl_current;
  MvlSchedLeaveFds(t);
  t->independent_fds = false;
  t->nested = nested;
}

static void MvlSchedReapDead(void) {
  struct MvlThread *t;
  while ((t = g_mvl_dead)) {
    g_mvl_dead = t->next;
    free(t->stack);
    free(t);
  }
}

static void MvlThreadEntry(void *arg) {
  struct MvlThread *t = (struct MvlThread *)arg;
  int rc;
  g_machine = t->m;
  if (!(rc = sigsetjmp(t->m->onhalt, 1))) {
    t->m->canhalt = true;
    unassert(!pthread_sigmask(SIG_SETMASK, &t->m->spawn_sigmask, 0));
    // Runs "forever" — Actor() only returns via siglongjmp. Yields
    // periodically through MvlSchedTick (called from Actor()'s loop)
    // until HaltMachine(t->m, kMachineExitTrap) is called from THIS
    // thread's own SysExit (syscall.c's __EMSCRIPTEN__ branch), which
    // siglongjmps straight back here.
    Actor(t->m);
  }
  // A fatal signal ends the whole process, not just this thread. By the time
  // we get here SysExitGroup already told the process's main fiber to exit.
  (void)rc;
  MvlSchedThreadExitAndYield();
}

// SchedMakeContext's fiber entry always receives the MvlThread WRAPPER as
// its void* arg (set below), never the Machine* directly — MvlThreadEntry
// already knows this (it unwraps t->m itself). A custom entry (Fork()'s
// EmForkChildEntry) is written against the simpler (struct Machine *)
// contract documented in mvl_dispatch.h, so this trampoline does the same
// unwrap on its behalf before calling it — got this backwards once already
// (a caller-supplied entry cast `arg` straight to `struct Machine *`,
// which is actually `t`; t->m, the real Machine*, happens to sit at t's
// own offset 0, so the misread silently "succeeded" as a plausible-looking
// but wrong pointer instead of crashing immediately, which is what made it
// hard to spot).
static void MvlCustomEntryTrampoline(void *arg) {
  struct MvlThread *t = (struct MvlThread *)arg;
  t->custom_entry(t->m);
}

static int MvlSchedSpawnInternal(struct Machine *m2,
                                 void (*custom_entry)(struct Machine *),
                                 bool independent_fds, struct Dll *fds_list) {
  struct MvlThread *t, *last;
  MvlSchedEnsureMain();
  MvlSchedReapDead();
  if (!(t = (struct MvlThread *)calloc(1, sizeof(*t)))) return -1;
  if (!(t->stack = (char *)malloc(MVL_THREAD_STACK_SIZE))) {
    free(t);
    return -1;
  }
  t->m = m2;
  t->running = m2;
  t->done = false;
  t->custom_entry = custom_entry;
  t->independent_fds = independent_fds;
  t->fds_list = fds_list;
  SchedMakeContext(&t->ctx,
                   custom_entry ? MvlCustomEntryTrampoline : MvlThreadEntry,
                   t->stack, MVL_THREAD_STACK_SIZE, &g_mvl_main.ctx, t);
  // Last in line, so that jobs start in the order they were asked for.
  for (last = g_mvl_current; last->next != g_mvl_current;) last = last->next;
  last->next = t;
  t->next = g_mvl_current;
  g_mvl_ring_size++;
  g_mvl_sched_active = true;
  return 0;
}

int MvlSchedSpawnThread(struct Machine *m2) {
  return MvlSchedSpawnInternal(m2, 0, false, 0);
}

int MvlSchedSpawnWithEntry(struct Machine *m2, void (*entry)(struct Machine *m),
                           struct Dll *fds_list) {
  return MvlSchedSpawnInternal(m2, entry, true, fds_list);
}

// Real fork(): the child owns its System, and with it its fd table
// (REAL-FORK.md).
int MvlSchedSpawnOwnSystem(struct Machine *m2,
                           void (*entry)(struct Machine *m)) {
  return MvlSchedSpawnInternal(m2, entry, false, 0);
}

bool MvlSchedForEach(MvlSchedVisitor *visit, void *arg) {
  struct MvlThread *t, *next;
  MvlSchedEnsureMain();
  g_mvl_current->running = g_machine;
  t = g_mvl_current;
  do {
    next = t->next;
    if (visit(t->running, t != &g_mvl_main && !t->custom_entry, arg)) {
      return true;
    }
    t = next;
  } while (t != g_mvl_current);
  return false;
}

bool MvlSchedIsThread(void) {
  return g_mvl_current && g_mvl_current != &g_mvl_main &&
         !g_mvl_current->custom_entry;
}

bool MvlSchedIsBeforeExec(int tid) {
  struct MvlThread *t;
  if (!(t = g_mvl_current)) return false;
  do {
    if (t != &g_mvl_main && t->m->tid == tid) return !t->nested;
    t = t->next;
  } while (t != g_mvl_current);
  return false;
}

void MvlSchedDropThreads(struct System *sys) {
  struct MvlThread *t, *p;
  if (!g_mvl_current) return;
  for (p = g_mvl_current; (t = p->next) != g_mvl_current;) {
    if (t != &g_mvl_main && !t->custom_entry && t->m->system == sys) {
      p->next = t->next;
      g_mvl_ring_size--;
      FreeMachine(t->m);
      t->next = g_mvl_dead;
      g_mvl_dead = t;
    } else {
      p = t;
    }
  }
  g_mvl_sched_active = g_mvl_ring_size > 1;
}

// Shared by MvlSchedTick and MvlSchedWait: swap out to the next
// ring member and, on resume, restore g_machine — the hazard Phase 2 proved
// under lldb (whoever ran meanwhile leaves it pointing at THEIR Machine) —
// — and hand over the fd table (MvlSchedEnterFds).
//
// Restore whatever g_machine WAS at the moment of yield, not unconditionally
// `me->m`. Phase 4 found the difference the hard way: SysExecve's vfork-
// child branch (syscall.c) temporarily points g_machine at a SECOND, nested
// Machine (a throwaway System for the exec'd program) while it runs a
// nested RunMachineUntilExit — a real Actor() loop, so this yield hook
// fires inside it too. Resetting to `me->m` there clobbers the nested
// call's own g_machine expectation with the OUTER forked-child Machine,
// corrupting page-table lookups the instant the nested loop resumes
// (confirmed: two concurrently-scheduled forks, each mid-execve, corrupting
// each other this way — single-fork cases never exercise the nested case,
// which is why this passed every earlier, simpler gate).
static void MvlSchedSwapToNext(void) {
  struct MvlThread *me = g_mvl_current, *next = me->next;
  struct Machine *saved = g_machine;
  me->running = saved;
  MvlSchedLeaveFds(me);
  g_mvl_current = next;
  MvlSchedEnterFds(next);
  SchedSwap(&me->ctx, &next->ctx);
  g_machine = saved;
  g_mvl_current = me;
  MvlSchedReapDead();
}

// Lets the host's event loop run, for at least `ms`.
static void MvlSchedNap(unsigned ms) {
  struct Machine *saved = g_machine;
  MvlHostSleep(ms);
  g_machine = saved;
  g_mvl_breathed = GetTime();
}

static bool MvlSchedStopVisitor(struct Machine *m, bool is_thread, void *arg) {
  if (!is_thread) MvlProcSignal(m, SIGKILL_LINUX);
  return false;
}

// Asked to stop from the outside: every process gets a signal it can't refuse.
void MvlSchedCheckStop(void) {
  if (!g_mvl_stop) return;
  g_mvl_stop = false;
  MvlSchedForEach(MvlSchedStopVisitor, 0);
}

void MvlSchedTick(void) {
  struct timespec now;
  g_mvl_idle = 0;
  if (!(++g_mvl_ticks % MVL_CLOCK_PERIOD)) {
    now = GetTime();
    MvlProcFireAlarms(now);
    if (CompareTime(SubtractTime(now, g_mvl_breathed),
                    FromMilliseconds(MVL_BREATHE_MS)) >= 0) {
      MvlSchedNap(0);
    }
    MvlSchedCheckStop();
  }
  if (g_mvl_ring_size > 1) MvlSchedSwapToNext();
}

static struct timespec MvlSchedNextDeadline(void) {
  struct MvlThread *t = g_mvl_current;
  struct timespec next = MvlProcNextAlarm();
  do {
    if (CompareTime(t->deadline, next) < 0) next = t->deadline;
    t = t->next;
  } while (t != g_mvl_current);
  return next;
}

bool MvlSchedWait(bool *waited, struct timespec deadline, bool breakable) {
  struct timespec now, next, left, nap;
  MvlSchedEnsureMain();
  if (!*waited) {
    // We ran since the others last looked, so they have to look again.
    *waited = true;
    g_mvl_idle = 0;
  }
  g_mvl_current->deadline = deadline;
  if (++g_mvl_idle >= g_mvl_ring_size) {
    next = MvlSchedNextDeadline();
    if (breakable && !CompareTime(next, GetMaxTime())) {
      g_mvl_idle = 0;
      return false;
    }
    now = GetTime();
    if (CompareTime(now, next) < 0) {
      left = SubtractTime(next, now);
      nap = FromMilliseconds(MVL_NAP_MS);
      if (CompareTime(left, nap) > 0) left = nap;
      // Everyone but a breakable waiter goes around once more before it's
      // called a deadlock, so only a full extra round without one sleeps.
      if (CompareTime(next, GetMaxTime()) ||
          g_mvl_idle >= g_mvl_ring_size * 2) {
        MvlSchedNap((left.tv_nsec + 999999) / 1000000);
        g_mvl_idle = 0;
      }
      now = GetTime();
    } else {
      g_mvl_idle = 0;
    }
    MvlProcFireAlarms(now);
    MvlSchedCheckStop();
  }
  if (g_mvl_ring_size > 1) MvlSchedSwapToNext();
  return true;
}

_Noreturn void MvlSchedThreadExitAndYield(void) {
  struct MvlThread *me = g_mvl_current, *p;
  me->done = true;
  for (p = me->next; p->next != me; p = p->next) {
  }
  if (p == me) {
    // Only reachable if `me` was alone in the ring — can't happen: this
    // path only runs for spawned threads (SysExit's __EMSCRIPTEN__ branch)
    // and fork children (EmForkChildEntry, syscall.c), and spawning always
    // leaves the main thread in the ring too.
    abort();
  }
  p->next = me->next;
  g_mvl_current = p;
  g_mvl_ring_size--;
  g_mvl_idle = 0;
  g_mvl_sched_active = g_mvl_ring_size > 1;
  MvlSchedEnterFds(p);
  me->next = g_mvl_dead;
  g_mvl_dead = me;
  SchedSwap(&me->ctx, &p->ctx);
  // Never resumed: `me` is unlinked, nothing will swap to it again.
  for (;;) {
  }
}

void MvlSchedStop(void) {
  g_mvl_stop = true;
}

void MvlSchedReset(void) {
  struct MvlThread *t, *next;
  // Whatever the last command left in the background ends here, along with the
  // files, pipes and memory it held.
  if (g_mvl_main_ready) {
    g_mvl_current = 0;  // nothing below may look at the ring again
    for (t = g_mvl_main.next; t != &g_mvl_main; t = next) {
      next = t->next;
      MvlProcDiscard(t->m, t->running, t->independent_fds, t->fds_list);
      free(t->stack);
      free(t);
    }
  }
  MvlSchedReapDead();
  g_mvl_sched_active = false;
  g_mvl_current = 0;
  g_mvl_main_ready = false;
  g_mvl_ring_size = 0;
  g_mvl_ticks = 0;
  g_mvl_idle = 0;
  g_mvl_stop = false;
  g_mvl_breathed = GetTime();
}
