#ifndef MVL_DISPATCH_H_
#define MVL_DISPATCH_H_
// Real CLONE_THREAD support (SCHEDULER-DESIGN.md, Phase 3): a minimal
// round-robin scheduler giving spawned guest pthreads genuine preemptive,
// shared-memory concurrency with whatever spawned them, via the
// mvl_sched.c fiber primitives. __EMSCRIPTEN__-only; never linked into a
// non-wasm build. Deliberately does NOT touch `struct Machine` — thread
// bookkeeping lives entirely in `struct MvlThread`, a wrapper this module
// owns, to keep the change surface additive and isolated.
#include "blink/machine.h"

// True iff there's more than the one (implicit "main") thread alive right
// now. Checked on EVERY guest instruction from Actor()'s hot loop, so it
// must stay a plain global bool read — no locking, no function call — for
// the overwhelmingly common case (no thread ever spawned this command) to
// cost as close to nothing as possible.
extern bool g_mvl_sched_active;

// Called from Actor()'s loop every kMvlTickPeriod instructions. Gives the next
// fiber a turn, and every so often checks timers and lets the host's event
// loop run, so that a command that only computes can still be stopped.
#define kMvlTickPeriod 4096
void MvlSchedTick(void);

// Blocks the calling fiber until something may have changed. The caller looks
// at what it waits for in a loop, and calls this each time it isn't there yet:
//
//     bool waited = false;
//     while (!Ready()) {
//       if (CheckInterrupt(m, true)) return eintr();
//       if (!MvlSchedWait(&waited, GetMaxTime(), false)) ...
//     }
//
// While any other fiber can run, it gets the turn. Once every fiber is waiting,
// the process really sleeps until the first `deadline` (GetMaxTime() for none)
// instead of spinning. If there's no deadline at all then nothing inside can
// ever wake anyone. A caller that passed `breakable` gets false in that case,
// and should give up; everyone else keeps sleeping until stopped from outside.
bool MvlSchedWait(bool *waited, struct timespec deadline, bool breakable);

// Ends the running command from the outside, as SIGKILL would. Safe to call
// from the host's event loop, it only leaves a note for the next tick.
void MvlSchedStop(void);

// Acts on that note. The scheduler does so by itself, but code that waited for
// the host in some other way can, too, before it returns to the guest.
void MvlSchedCheckStop(void);

// SysSpawn's __EMSCRIPTEN__ implementation calls this once `m2` (a fresh
// Machine sharing `m`'s System, already fully set up by NewMachine +
// SysSpawn's normal validation/flag handling) is ready to start running
// concurrently. Lazily captures the CALLING machine as the scheduler's
// "main" thread on first use (SchedInitCurrentContext) — no separate init
// call needed from blink.c's bootstrap. Returns 0 on success, -1 on
// allocation failure (caller should treat like pthread_create failing).
int MvlSchedSpawnThread(struct Machine *m2);

// SysExit's __EMSCRIPTEN__ implementation calls this (after ClearChildTid
// and HaltMachine(m, kMachineExitTrap) have unwound back into this
// thread's driver loop) to mark it done and permanently remove it from the
// round-robin ring. Never returns to the caller — swaps away immediately.
_Noreturn void MvlSchedThreadExitAndYield(void);

// Real fork/vfork-backed background jobs (SCHEDULER-DESIGN.md, Phase 4):
// like MvlSchedSpawnThread, but the fiber's entry point is CALLER-supplied
// instead of hardcoded. Fork()'s __EMSCRIPTEN__ path (syscall.c) uses this
// because completing a fork child needs syscall.c-private bookkeeping
// (MvlProcExited) this module deliberately doesn't know
// about — unlike a spawned thread, which is reaped via ctid/futex, a
// fork-style child is reaped via wait4(). `entry` receives `m2` directly
// (NOT the internal MvlThread wrapper other fibers are launched with — this
// module handles that unwrap internally) and must eventually call
// MvlSchedThreadExitAndYield() itself once done (same contract the
// hardcoded thread entry point follows internally).
//
// `fds_list` is the fd table of a child that still shares its parent's System
// (posix_spawn). Tables live on the System, so the scheduler puts the child's
// in place whenever the child runs, and the parent's back when it doesn't. A
// child from a real fork() has its own System, and needs none of that.
int MvlSchedSpawnOwnSystem(struct Machine *m2, void (*entry)(struct Machine *m));

int MvlSchedSpawnWithEntry(struct Machine *m2, void (*entry)(struct Machine *m),
                           struct Dll *fds_list);

// Calls `visit` with the machine each fiber is running right now (for an
// exec'd posix_spawn child that's the nested one), and whether the fiber is a
// thread of some process rather than a process itself. Stops when it returns
// true, and returns whether it did.
typedef bool MvlSchedVisitor(struct Machine *m, bool is_thread, void *arg);
bool MvlSchedForEach(MvlSchedVisitor *visit, void *arg);

// True iff the calling fiber is a thread, not its process's first fiber.
bool MvlSchedIsThread(void);

// True while the vfork-style child `tid` still borrows its parent's memory,
// i.e. it neither exec'd nor exited yet.
bool MvlSchedIsBeforeExec(int tid);

// Ends the threads of a process whose first fiber is exiting.
void MvlSchedDropThreads(struct System *sys);

// main() is re-invoked many times per module instance in the wasm build
// (see stubs.c's em_reset_getopt comment for the general pattern) — this
// module's globals must not survive between top-level commands. Called
// from em_reset_children() alongside its existing resets.
void MvlSchedReset(void);

// The calling fiber, a posix_spawn child, is done with the fd table it was
// spawned with: it either exec'd (`nested`), which moved the table to the new
// program's own System, or it exited and closed everything in it. Puts the
// parent's table back.
void MvlSchedEndFds(bool nested);

#endif /* MVL_DISPATCH_H_ */
