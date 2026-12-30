#include "mvl_native.h"

#include <emscripten.h>

#include "blink/endian.h"
#include "blink/signal.h"
#include "blink/syscall.h"
#include "mvl_dispatch.h"
#include "mvl_proc.h"

// clang-format off
EM_JS(int, em_native_find, (const char *prog, const char *name), {
  return Native.find(UTF8ToString(prog), UTF8ToString(name));
});
// Listed in ASYNCIFY_IMPORTS: the program can be paused while it's in here.
// Returns 0 if it can't be started, and 1 if it crashed.
EM_JS(int, em_native_run, (int id), { return Native.run(id); });
EM_JS(void, em_native_reset, (void), { Native.reset(); });
// clang-format on

void MvlNativeFind(struct Machine *m, const char *prog, char **argv) {
  m->em_native = em_native_find(prog, argv[0] ? argv[0] : prog);
}

void MvlNativeRun(struct Machine *m) {
  int id = m->em_native;
  m->em_native = 0;
  if (em_native_run(id)) SysExitGroup(m, kMvlSignaled | SIGSEGV_LINUX);
}

void MvlNativeReset(void) {
  em_native_reset();
}

static void MvlNativeSignals(struct Machine *m) {
  while (m->attention) CheckForSignals(m);
}

// A system call, with linux's x86-64 numbers and guest addresses. `ip` is where
// a fork()ed child goes on, or 0.
EMSCRIPTEN_KEEPALIVE double em_native_sys(int nr, double a, double b, double c,
                                          double d, double e, double f,
                                          double ip) {
  struct Machine *m = g_machine;
  Put64(m->ax, nr);
  Put64(m->di, (i64)a);
  Put64(m->si, (i64)b);
  Put64(m->dx, (i64)c);
  Put64(m->r10, (i64)d);
  Put64(m->r8, (i64)e);
  Put64(m->r9, (i64)f);
  if (ip) m->ip = (i64)ip;
  OpSyscall(m, 0, 0, 0);
  MvlNativeSignals(m);
  return (double)(i64)Get64(m->ax);
}

// For a program that has been busy for a while.
EMSCRIPTEN_KEEPALIVE void em_native_tick(void) {
  struct Machine *m = g_machine;
  MvlSchedTick();
  MvlNativeSignals(m);
}

// Where a guest address is in our memory, good up to the end of its page.
EMSCRIPTEN_KEEPALIVE u8 *em_native_at(double addr) {
  return LookupAddress(g_machine, (i64)addr);
}

EMSCRIPTEN_KEEPALIVE double em_native_sp(void) {
  return (double)Get64(g_machine->sp);
}
