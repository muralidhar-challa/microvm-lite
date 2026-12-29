# Scheduler Design: shared-memory concurrency in blink

> **Status at a glance (last verified 2026-07-21).** This is a long,
> chronological design doc — phases were appended as they landed, so earlier
> sections describe decisions that later ones reversed. Superseded passages
> are annotated inline rather than deleted, because the reasoning is the
> useful part.
>
> | Phase | State |
> |---|---|
> | 0 — context-switch shim | DONE |
> | 1 — fiber PoC | DONE |
> | 2 — two Machines, one System | DONE |
> | 3 — `CLONE_THREAD` / guest pthreads | DONE |
> | 4 — fork/vfork background jobs | DONE; its memory-isolation gap closed by real `fork()` ([REAL-FORK.md](REAL-FORK.md)) |
> | 5 — wire the JS contract (`done:false` + pid) | NOT STARTED — blocked only on the `em_http_fetch` issue-then-poll conversion |
> | 6 — `kill` | DONE (December 2026): signals between processes, `vm.stop()`, memory of ended fibers freed. See `blink/mvl_proc.h` and `blink/mvl_dispatch.h` |
>
> **The title is now half-wrong.** Fork-style children no longer share
> memory — they get a private `System` each. Literal shared memory survives
> only for `CLONE_VM` thread-style spawns (guest `pthread_create`, musl's
> `posix_spawn`), which is correct for those.
>
> **Changed since (December 2026).** Nothing spins any more: a fiber that waits
> calls `MvlSchedWait`, and once all of them wait the process sleeps. Each
> process has its own fd table and children, so `g_mvl_canonical_fds`,
> `MvlSchedSetNestedFds` and `g_em_children` below are gone. The two hangs that
> were open here, orphaned pipe fds and two jobs with one `wait`, are fixed.

## Problem

microvm-lite's guest process model (`Fork()` in `blink-src/blink/syscall.c`,
`__EMSCRIPTEN__`-only) is **run-to-completion**: a forked child always runs
all the way to exit or execve before `Fork()` returns control to the parent.
There is no preemption point, so `window.vm.run()` can never report
`done:false` the way the v86-backed predecessor (this contract's oracle)
does for a command that's still running after its timeout — v86 launches every
command backgrounded (`sh script.sh & wait $!`) and, on timeout, detaches
from the wait while the job keeps running in the guest; a later
`readFile(output_file)` sees the eventually-complete output, and the real
pid lets a caller `kill` it later. `vm-host.js`'s pidfile-readback code
(`vm-host.js:283`, `if (!r.done && r.output_file && r.pid == null)`) is
already written and currently dead, waiting for `done:false` to ever happen.

A prior session fixed the last known correctness bug in the current
run-to-completion model (a stale `m->system->exited` flag silently killing
the whole process on a second independent fork — found via a native,
`lldb`-debuggable build of blink with `__EMSCRIPTEN__` forced). This doc
specifies the next step: a genuine cooperative scheduler.

### Product priority (2026-07 update)

Ranked by what the product actually suffers from, to keep the remaining
phases pointed at value:

1. **Background jobs (`done:false` + pid + later readFile + kill)** — the
   upstream backend intermittently takes 24s-10min on query execution
   (HAR-confirmed). Today a slow query blocks the whole VM (all other calls
   serialize behind it — see the `runExecQueued` note under "Near-term
   wins") and a host-side timeout loses the handle to work that is still
   running. This is the phase output that changes user experience, and it
   is the yardstick for Phase 5's design.
2. **True persistent interactive shell** — partly superseded since this doc
   was first written: the shipped emulated session (vm-worker
   `runShellCapture` session wrapper — exported WORKDIR/SESSION_ID plus
   env/cwd replay via `/tmp/.sess_<sid>.{env,cwd}`) already covers env+cwd
   persistence for the host app. A live shell still adds shell
   functions/aliases/unexported vars, `$?` continuity, and honest terminal
   interactivity — a post-Phase-6 consumer (a persistent `sh` as a
   long-lived scheduled job fed via its stdin fd), no longer a driver.
3. **Guest `pthread_create`** — already delivered (Phase 3 DONE below).

Also load-bearing: **this design requires the interpreter.** Preemption
comes from `Actor()`'s per-instruction checkpoint (instruction count as
BEAM-style reduction count — a guest busy-loop with zero syscalls still
yields on budget, no guest cooperation needed, because cooperation lives a
layer below the guest). A wasm JIT backend, if ever built, would run
translated blocks between checkpoints and break preemption — any future
JIT work must be scheduler-aware, and the scheduler comes first.

## Architecture decision: literal shared memory

The scheduler gives a scheduled job **literal shared memory** with whatever
spawned it — not an independent address space. This is explicitly the same
model as real `pthread_create`/`CLONE_THREAD` (shared heap/globals, own
stack, live writes visible to both sides indefinitely), used as the single
general mechanism for **both**:

- real guest threading (a guest program calling `pthread_create` — currently
  unsupported, compiled out by `config.h`'s `DISABLE_THREADS`), and
- shell `&` / `window.vm.run()` timeout-backgrounding (dash's `cmd &`, which
  always uses `fork()`/`vfork()` at the syscall level, never
  `clone(CLONE_THREAD)` — a POSIX requirement, not a blink limitation, since
  only a separate process can later `exec()` a different program).

One scheduler, two spawn flavors sharing the same fiber-multiplexing
mechanism — they differ only in what gets duplicated at spawn time (fd table:
shared for threads, independently-copied for fork-style children — matching
real Linux `clone()` flag semantics) and how they're reaped (thread-join vs.
`wait4`). Neither flavor gets memory isolation: the existing
`EmSaveMem`/`EmRestoreMem` snapshot-restore trick stays scoped to the
**existing synchronous fast path only** (ordinary sequential commands that
never need to background) — it doesn't extend to scheduled jobs, and doesn't
need to, since scheduled jobs are meant to share memory, not have it undone.

> **Superseded (2026-07-20).** This decision held through Phase 4 and then
> failed on contact with real workloads — see Phase 4's findings. Fork-style
> children now get a private `System` (private memory *and* fds); only
> `CLONE_VM` thread-style spawns still share. `EmSaveMem`/`EmRestoreMem`/
> `EmSaveFds`/`EmRestoreFds` and the whole snapshot-restore era were deleted
> outright in eb24a61. Everything below that describes them is history, not
> the current code: see [REAL-FORK.md](REAL-FORK.md).

This is real, novel C-level work on a component that has already proven
subtle and bug-prone even in its simpler form. The plan is phased so each
step is independently buildable and testable — via the native
`MVL_NATIVE_DEBUG` + `lldb` harness proved out in the prior session, plus the
existing `test/contract.spec.mjs`/`test/stress.spec.mjs` playwright suites —
before the next step depends on it.

## Grounding (verified in source)

- `Actor()` (`machine.c` ~2233-2249) is the per-instruction interpreter loop:
  `for (g_machine=mm, m=mm;;) { if (!attention) ExecuteInstruction(m); else
  CheckForSignals(m); }` — the only safe, existing per-instruction checkpoint
  to hook a scheduler yield into. Because yields only happen between fully
  completed guest instructions (never mid-instruction), cooperative
  interleaving over literally-shared memory is safe by construction — no
  guest instruction can observe a torn write from another job, even though
  there's no real hardware memory-ordering/barrier machinery involved.
- `RunMachineUntilExit(m)` (`machine.c` ~2280) — `sigsetjmp(m->onhalt,1)` +
  `Actor(m)`; reused as-is as each scheduled job's fiber body.
- **`SysSpawn`/`OnSpawn` (`syscall.c` ~1259-1274) is the reference
  implementation to adapt, not just a structural analogy.** Native blink's
  guest `clone(CLONE_THREAD|CLONE_VM|...)` already does exactly what's
  wanted here: `NewMachine(m->system, m)` — note `m->system`, the *same*
  System, not `NewSystem()` — creates a new `Machine` sharing the parent's
  page tables/heap/fds, gets its own register file and its own stack region
  (from the guest's explicit `stack` argument, the same mechanism `Fork()`
  already uses for musl's `posix_spawn`), then `pthread_create(&thread, &attr,
  OnSpawn, m2)` runs it concurrently. `OnSpawn` is `sigsetjmp` + `Blink(m)`.
  The scheduler's job-creation path for thread spawns is this function with
  `pthread_create` replaced by fiber creation. Currently unreachable because
  `config.h`'s `DISABLE_THREADS` compiles out `HAVE_THREADS`
  (`thread.h:4-5`: `#ifndef DISABLE_THREADS #define HAVE_THREADS`), so
  `SysSpawn` is never registered in the syscall table — a later phase
  re-enables registration under `__EMSCRIPTEN__` specifically, routed to the
  fiber scheduler instead of real pthreads.
- `Fork()` (`syscall.c` ~895) — *as of this doc's writing*, the
  run-to-completion path stays exactly as-is (including
  `EmSaveFds`/`EmSaveMem`/`EmRestoreFds`/`EmRestoreMem`) as
  the fast synchronous path for ordinary sequential commands. **No longer
  true:** Phase 4 replaced that path for every fork, and real fork()
  (f969ada) then split `Fork()` into `EmForkPrivate` (plain fork → private
  `System`) vs. the shared-`System` `CLONE_VM` branch; the `Em*Mem`/`Em*Fds`
  helpers are deleted. A fork/vfork
  that the JS side decides to background takes a **different** path: like
  `SysSpawn`, `NewMachine(m->system, m)` (shared memory), but with an
  **independently-copied fd table** (`EmSaveFds`-style duplication, reused
  for its dup-and-swap mechanics — but kept, not restored, for the job's
  whole lifetime, matching real `fork()`'s independent-but-initially-
  identical fd table semantics) and reaped via `wait4`/`g_em_children`
  rather than thread-join. If it calls `execve()`, `SysExecve`'s existing
  vfork-child branch already creates a genuinely separate `Machine`+`System`
  at that point (`m2 = NewMachine(NewSystem(...))`) — unchanged, and it's
  what ends the shared-memory window for the common case (`long_task.sh &`
  execs almost immediately).
- `g_em_children[EM_MAX_CHILDREN]` (`syscall.c` ~529) — existing
  exit-status stash for `wait4`; the scheduler changes the invariant around
  it (`wait4` on a not-yet-finished child must genuinely block/yield, not
  just fail to find a stashed status — currently `SysWait4` calls `echild()`
  when nothing's stashed).
- `struct Machine::killed`/`attention` (`machine.h` ~427, `CheckForSignals`
  in `machine.c`) — native blink's existing "interrupt this machine"
  mechanism; reused for `kill(pid)`.
- Feasibility: plain `-s ASYNCIFY` is single-continuation (one global
  unwind/rewind buffer) and cannot interleave two independent
  partially-executed stacks. Emscripten's **Fibers API**
  (`emscripten_fiber_init`/`emscripten_fiber_swap`) is built on top of
  Asyncify specifically for this and needs no extra build flag beyond the
  existing `-sASYNCIFY`. Known hazard: `g_machine` is `_Thread_local`
  (`machine.c:60`) and does **not** follow a fiber swap on the one real
  thread — the scheduler must manually reassign `g_machine` on every resume.

## Blocking calls: the yield-and-recheck pattern, and `em_http_fetch`

Every green-thread runtime converts blocking operations into yield-and-poll
(Go's netpoller, BEAM's ports, asyncio's loop) — under this scheduler a
blocking host call stalls the ONE real OS thread every fiber shares, so
nothing else can run and nothing exists to wake the blocker. Two instances
of exactly this bug were already found and fixed with the same pattern
(cooperatively yield via the scheduler, recheck the condition, repeat):
`SysFutexWait` (Phase 3) and `SysNanosleep` (Phase 4), both gated on
`g_mvl_sched_active` so the never-scheduled path stays byte-identical.

**`em_http_fetch` is the third — and it is the flagship use case, not an
edge case.** An earlier draft of this doc listed "a Machine mid-
`em_http_fetch` being fiber-swapped" as out of scope. That exclusion cannot
survive contact with the goal: a slow upstream query — the very thing
`{done:false, pid}` exists to background — spends nearly ALL of its time
inside the fetch. A fiber suspended in a plain Asyncify await cannot also
be fiber-swapped (the await unwinds to the JS event loop, not to a swap
point). Resolution, same shape as the futex/nanosleep fixes:

- For scheduled jobs (`g_mvl_sched_active`), `em_http_fetch` becomes
  **issue-then-poll**: post the proxy_request to JS, then loop
  `{ check per-request completion flag; MvlSchedYieldOnce(); }` until the
  JS side marks the response ready (the existing proxy timeout → 504
  synthesis stays, made configurable — see Near-term wins). No Asyncify
  await on this path at all, so the fiber is always swappable.
- The non-scheduled fast path keeps the existing Asyncify-await
  implementation unchanged.
- JS side: `proxy_response` handling stores the response and sets the flag
  instead of resolving an await — a small, mechanical change in
  `vm-worker.js`.

This is a **prerequisite for Phase 5**, alongside the Phase 4
memory-isolation gap: without it, backgrounding detaches from exactly the
jobs that never yield.

## Near-term wins independent of the remaining phases (do these regardless)

- **Proxy 30s cap vs. legitimately slow queries.** `emHttpFetch` in
  `src/vm-worker.js` synthesizes a 504 after a hard-coded 30 000 ms, but
  some queries legitimately run 1-2 min (a guest CLI's own
  per-attempt timeout defaults to 240s, and the backend hangs up to
  10 min). On microvm-lite ANY query >30s currently dies at the proxy
  regardless of client settings. Make the cap configurable from the init
  message with a default comfortably above 240s.
- **"Started"-message stepping stone (optional).** The worker posts
  `{type:"started", id, output_file, pid}` as soon as the capture file is
  chosen; on host-side `_call` timeout, `vm.run` resolves
  `{done:false, output_file, pid}` instead of rejecting. Result stays
  retrievable after a timeout TODAY, with the honest limitation that later
  commands still queue behind the running one until it finishes. ~80% of
  the background-jobs UX for ~5% of the effort; Phase 5 replaces its
  internals, not its contract.
- **Context: `runExecQueued` (vm-worker, commit 9f531b8).** All guest
  executions now serialize through one promise chain — the correctness
  stopgap for the single-continuation world (two concurrent `em_main`
  calls corrupted Asyncify and wedged the worker permanently, observed
  live). Phase 5's tick loop subsumes and retires it.

## Phased implementation

Each phase gate must pass (native `lldb` harness where noted, else
`bun test/contract.spec.mjs` / `test/stress.spec.mjs`) before starting the
next. New scheduler code lives in `blink/mvl_sched.c` + `blink/mvl_sched.h`
(planned as `sched.*`; renamed for the header-shadowing reason in Phase 0),
added to the emcc source list in `blink/build.sh` alongside a `ucontext`-based
shim for the native debug build (Emscripten fibers don't exist natively).

**Phase 0 — context-switch shim, no behavior change. DONE.**
`SchedMakeContext`/`SchedSwap` behind a thin abstraction in
`blink/mvl_sched.c`+`mvl_sched.h` (named `mvl_sched.*`, not `sched.*` — a
plain `sched.h` shadows the system `<sched.h>` that `throw.c`'s
`sched_yield()` needs, since `blink/` is on the include path): `ucontext`/
`swapcontext` under `MVL_NATIVE_DEBUG`, `emscripten_fiber_*` under
`__EMSCRIPTEN__`. Gate: `SchedSelftest()` swaps between two `ucontext`
contexts sharing a plain global (not per-context) counter — proving the
shared-memory model at the most trivial level — verified under `lldb` on the
native harness (`test/native-sched-selftest.sh --lldb`): breakpoints inside
the shared body show alternating `who='A'`/`who='B'` on the same OS thread.

**Phase 1 — fiber PoC in total isolation (no Machine, no shell). DONE.**
`em_fiber_selftest()`/`em_fiber_selftest_log()` (same `SchedSelftest()` body,
now exercised through the real `__EMSCRIPTEN__` backend) exported and driven
by `test/fiber-selftest.spec.mjs` — a live-browser playwright test, not just
a C-side self-check. Validated `emscripten_fiber_init`/`emscripten_fiber_swap`
actually work under this project's exact emcc/Asyncify flags — the single
biggest open unknown — and it does, but only after fixing two real bugs the
naive port from `ucontext` doesn't warn you about:

- **A context that's only ever a *target* (never created via
  `SchedMakeContext`) must still be explicitly initialized.** `ucontext`'s
  `swapcontext(&from->uc, &to->uc)` populates `from` unconditionally, so a
  zeroed `ucontext_t` "just works" as a future swap target. Emscripten
  Fibers don't: `emscripten_fiber_t`'s `finishContextSwitch` distinguishes
  "fresh entry point" from "resume" via a `stack_base`/`stack_max` pair that,
  on a never-initialized struct, reads as `0`/`0` — swapping into it sets
  the wasm stack limits to `[0,0]` and the very next stack operation traps
  `unreachable`. Fixed by adding `SchedInitCurrentContext(ctx)`
  (`emscripten_fiber_init_from_current_context` / a harmless `getcontext`),
  which MUST be called on any context — typically the scheduler's own "main"
  context — that a fiber swaps back into but that was never itself created
  via `SchedMakeContext`.
- **The entry function's actual wasm-level type must be `void(void*)`,
  exactly — casting a C function pointer does not change it.** A
  `void(void)` function cast to `void(*)(void*)` and handed to
  `emscripten_fiber_init` traps with "function signature mismatch" the
  moment Fibers calls it through the wasm function table via a typed
  `dynCall_vi` — wasm enforces function-table call signatures at the type
  level, unlike native ABIs where an unused extra argument is silently
  ignored. Fixed by making `SchedMakeContext`'s `entry` genuinely take a
  `void *arg` everywhere (both backends), which also meant giving the
  `ucontext` backend its own per-context entry/arg storage and a shared
  trampoline (`makecontext`'s varargs are int-sized and can't portably carry
  a pointer on LP64) rather than passing the pointer through `makecontext`
  directly.

`ASYNCIFY_STACK_SIZE` was NOT the issue, despite Emscripten's own error
message suggesting it — a red herring worth remembering before chasing it
again in a later phase.

Gate: `bun test/fiber-selftest.spec.mjs` — live Chromium, real
`dist/blink.js`/`blink.wasm`, asserts the exact interleaved log string
(`"ABABABABABABABABABAB"`) and reruns the whole thing a second time in the
SAME module instance to confirm no leftover Asyncify state corrupts a later
run (the real scheduler will call this repeatedly in one long-lived worker).
`contract.spec.mjs` (17/17) and `dist-smoke.spec.mjs` regression-checked
after wiring `mvl_sched.c` into the real `blink/build.sh` — zero behavior
change, cold boot still ~76-96ms.

**Phase 2 — two trivial Machines sharing one System, no dash. DONE.**
`blink/mvl_sched_phase2_test.c`'s `MvlSchedPhase2Test()` (exported as
`em_sched_phase2_test()` for the wasm side) creates two `Machine`s via
`NewMachine(system, parent)` (mirroring `SysSpawn` directly — `m2 =
NewMachine(sys, m1)` shares `sys`, `memcpy`s `m1`'s register state) — no
guest ELF/shell involved. Each writes a byte to a *shared* guest memory page
(via `CopyToUser`/`CopyFromUser`, not separate files) across a fiber swap,
and a third read (from the original, never-fibered context, after both
fiber bodies finish) sees BOTH writes — proving literal shared-memory
visibility, not just mid-flight cross-visibility.

Two real things this surfaced, beyond the `g_machine` hazard it was
explicitly designed to catch:

- **Standing up a `Machine`/`System` pair outside blink's normal ELF-load
  bootstrap needs one explicit step the loader normally hides.**
  `ReserveVirtual` walks page tables starting from `system->cr3`, which is
  ordinarily allocated by `loader.c:782` (`m->system->cr3 =
  AllocatePageTable(m->system)`) as part of loading a guest binary. Skip the
  loader (as Phase 2 does — no ELF, no shell) and `cr3` stays `0`, so the
  very first `ReserveVirtual` call trips `unassert(s->real)` inside
  `GetPageAddress` — `s->real` is a *real-mode* (16-bit) memory region, only
  ever allocated when `NewSystem`'s mode is `XED_MODE_REAL`; our test
  correctly uses `XED_MACHINE_MODE_LONG` (64-bit), so `s->real` is
  legitimately null, and the actual bug is the missing `AllocatePageTable`
  call, not a bad assert. Fixed by calling it explicitly right after
  `NewSystem`, mirroring what `loader.c` does. Found via native `lldb`
  (`unassert` compiles to a real trap under `-DNDEBUG`... except this
  harness doesn't set that for asserts specifically — `unassert` always
  fires — so the backtrace pointed straight at `GetPageAddress` →
  `ReserveVirtual` → `main`).
- **Native linking of the full blink source tree (needed here, unlike
  Phase 0/1's self-contained `mvl_sched.c`) pulls in symbols that are
  reachable at native-link time but not at real wasm-build time.**
  `FastCall`/`FastCallAbs`/`FastLeave`/`Jitter` (JIT-only, `stack.c` calls
  them unconditionally even though `DISABLE_JIT` makes them unreachable at
  runtime — a known issue from the earlier debugging session) plus a NEW
  one: `FixXnuSignal` (`xnu.c`, deliberately excluded from the file list),
  referenced unconditionally by `blink.c`'s `OnFatalSystemSignal` — this
  reference is normally dead code under emcc (which never defines
  `__APPLE__`), so the real wasm build never hits it; native clang on macOS
  does. Fixed with trivial stubs in
  `blink/native-debug/native-stubs.c` (link-only, never part of the wasm
  build). Also needed `-D_DARWIN_C_SOURCE` alongside `-D_XOPEN_SOURCE=600`
  — the latter alone hides `AT_FDCWD`/`O_CLOEXEC`/`openat`/`MAP_ANONYMOUS`
  on macOS's headers.

Gate: `test/native-phase2-selftest.sh` (native `lldb` — confirmed via actual
breakpoint inspection that `g_machine == g_m2` immediately after resuming
into `Body1`, i.e. still stale from `Body2`, exactly the hazard the design
calls out, before the next line corrects it) + `bun
test/phase2-selftest.spec.mjs` (live Chromium, real `dist/blink.js`, passed
on the first try — no new wasm-specific bugs this time, unlike Phase 1).
`contract.spec.mjs`/`dist-smoke.spec.mjs` regression-checked after wiring
`mvl_sched_phase2_test.c` into `blink/build.sh` — zero behavior change, cold
boot ~86ms.

**Phase 3 — real `CLONE_THREAD` support (re-enable `SysSpawn`). DONE.**
`SysSpawn` now compiles and works under `__EMSCRIPTEN__` too (was
`#ifdef HAVE_THREADS`-only, still compiled out by `DISABLE_THREADS` for
non-wasm native builds — that's unchanged). This was the first phase to
touch existing blink files rather than only add new ones, and to require a
genuine round-robin scheduler (new `blink/mvl_dispatch.c`+`.h`) rather than
Phase 0-2's point-to-point fiber swapping — a guest program's
`pthread_create()` now gets real preemptive, shared-memory concurrency with
whatever spawned it, not just correct-looking output.

**Design**: `struct MvlThread` (a wrapper this module owns — deliberately
does NOT add fields to `struct Machine`, keeping the change additive) holds
a `Machine*`, a `SchedCtx` fiber, a host fiber stack, and a `next` pointer
forming a circular ring. `Actor()`'s per-instruction loop (`machine.c`)
gets one new line: `if (g_mvl_sched_active) MvlSchedMaybeYield();` — a
single global bool read when nothing's ever been spawned (the
overwhelming common case), a counter-increment-and-compare
(`MVL_YIELD_PERIOD` = 4096 instructions) once something has. `SysSpawn`'s
`__EMSCRIPTEN__` branch (`syscall.c`) keeps ALL of its existing flag
validation and `NewMachine(m->system, m)` call unchanged — only the very
last step (`pthread_create(OnSpawn, m2)`) is swapped for
`MvlSchedSpawnThread(m2)`, which lazily captures the calling machine as the
ring's "main" member on first use (`SchedInitCurrentContext`, no separate
init call needed from `blink.c`'s bootstrap) and splices `m2` in as a new
ring member. `SysExit`'s `__EMSCRIPTEN__` branch mirrors the
`HAVE_THREADS` branch's *intent* (a non-orphan thread exits without
killing the process) but not its mechanism: there's no real pthread to
`pthread_exit()` out of, so it calls `ClearChildTid` (fires the
`FUTEX_WAKE` a waiting `pthread_join()` needs — unchanged, reused as-is)
then `HaltMachine(m, kMachineExitTrap)`, which `siglongjmp`s straight back
into that thread's own driver loop (`MvlThreadEntry`), which marks it done
and permanently unlinks it from the ring. `m` is deliberately never freed
— real cleanup is Phase 6's job; this leaks, doesn't corrupt.

**A load-bearing bug found by just thinking through the model, confirmed
before it could bite**: `SysFutexWait`'s existing implementation calls
`pthread_cond_timedwait()` on contention — correct for real
`HAVE_THREADS` (each guest thread is a real OS pthread; blocking one
doesn't block the others) but fatal under the fiber model, where every
"thread" shares the ONE real OS thread — blocking it would stall the
entire scheduler, not just the waiter, and nothing else exists to wake it.
Fixed with a parallel `__EMSCRIPTEN__`-gated, `g_mvl_sched_active`-gated
branch that cooperatively yields (`MvlSchedYieldOnce`, unconditional
single swap, vs. `MvlSchedMaybeYield`'s periodic check) and rechecks the
condition instead of blocking — same retry-loop contract, `tick` set to
real wall-clock time (not the polling-interval stepping the original path
uses) so the caller's own deadline check still fires correctly for timed
waits. This is exactly the class of bug `pthread_mutex_lock` contention
would have hit immediately in the guest test below.

**A second real bug, found empirically**: the guest test binary ran but
produced NO output at all (clean exit, no error) the first time. Root
cause: `blink.c`'s `Exec()` skips `AddStdFd` (registering guest fds 0-2)
under `#ifndef __EMSCRIPTEN__` — correct for the real wasm build
(Emscripten's own runtime wires up fds 0-2 automatically) but the native
`MVL_NATIVE_DEBUG` harness forces `__EMSCRIPTEN__` too (to exercise
blink's wasm-only code paths under `lldb`) and has no such runtime, so
`SysWrite` (`if (!fd) return -1;`) silently fails on every write to
stdout/stderr. This exact issue was hit and *reverted* in an earlier
session because a broader fix broke the real wasm build. Fixed narrowly
this time: `#if !defined(__EMSCRIPTEN__) || defined(MVL_NATIVE_DEBUG)`
instead of `#ifndef __EMSCRIPTEN__` — `MVL_NATIVE_DEBUG` is never defined
in the shipped wasm build, so this cannot reproduce that regression; it
only changes behavior for the native debug harness, which had no working
stdout at all before this.

**Gate, verified two ways, both green:**
- `test/native-phase3-pthread-selftest.sh` — a REAL guest binary
  (`blink/native-debug/pthread-counter-test.c`, cross-compiled with
  `x86_64-linux-musl-gcc`, unmodified musl `pthread_create`/
  `pthread_mutex_lock`/`pthread_join`) run through a native blink CLI
  build (blink.c's real `main()`, not a custom test driver) with the
  scheduler linked in: two threads incrementing a shared counter 20,000
  times each under a mutex, joined, checked — `PASS: counter=40000`.
  Passed on the first real attempt once the fd fix landed. **Critically,
  a mutex-protected counter test alone can't distinguish genuine
  concurrency from accidentally-correct sequential execution** — both
  produce the right final total. Verified the difference directly under
  `lldb`: a breakpoint on `MvlSchedSwapToNext`, hit repeatedly, shows
  `g_mvl_current` cycling through three distinct addresses (main, worker1,
  worker2) in a *repeating* round-robin — concrete proof of real,
  continuing preemption during the loop, not one thread running to
  completion before the next starts.
- `test/phase3-pthread-selftest.spec.mjs` — the SAME guest binary, but run
  through the actual production contract: `window.vm.writeFile(...,
  {mode: "0755"})` + `window.vm.execute(...)` against the real
  `dist/blink.js`, live Chromium, real Emscripten Fibers — passed on the
  first try. Reran twice more in the same long-lived worker instance (the
  scheduler's per-command reset, `MvlSchedReset`, wired into the existing
  `em_reset_children()` hook) and confirmed an ordinary non-threaded
  command still works correctly afterward. `contract.spec.mjs` (17/17),
  `dist-smoke.spec.mjs`, `fiber-selftest.spec.mjs`, and
  `phase2-selftest.spec.mjs` all still pass unchanged — zero regression on
  every earlier phase's gate and the original synchronous fast path, cold
  boot still ~100ms.

**Known gaps, deliberately deferred (not silently missed):**
- A thread hitting a fatal signal (SIGSEGV etc.) is treated the same as a
  clean exit by `MvlThreadEntry` — silently ends the fiber rather than
  propagating the signal properly.
- Per-fiber signal masks aren't preserved across swaps — `pthread_sigmask`
  affects the one real OS thread all fibers share, so one fiber's mask
  change is visible to all others. Doesn't matter for the current gate (no
  guest signal masking); would need real per-`MvlThread` mask save/restore
  in `MvlSchedSwapToNext` before this carries a guest workload that uses
  signals.
- No real memory cleanup on thread exit (`m`/the fiber stack both leak) —
  intentional, Phase 6's job.
- A spawned thread calling `exit_group()` (not `exit()`/returning from its
  function) still goes through the ordinary `SysExitGroup` path, untested
  against the scheduler.

**Phase 4 — fork/vfork-backed background jobs. DONE, with its central
limitation since retired.** As shipped (0b3b4bf, 2026-07-19) this phase
passed its literal gate with zero regression but left a real architectural
limitation — fork children shared the parent's address space with no
divergence — that made it unsafe for production background-job use. That
limitation was **fixed by real `fork()`** (f969ada, 2026-07-20 — private
`System` per fork child; see [REAL-FORK.md](REAL-FORK.md)), which is the
successor to this phase. The sections below are kept as the historical
record and are annotated where superseded; read them for the four bugs and
the reasoning, not for current status.

**What changed.** `Fork()`'s `__EMSCRIPTEN__` implementation was rewritten
to route through the scheduler instead of running synchronously to
completion: `m2 = NewMachine(m->system, m)` (same as Phase 3's `SysSpawn`
— shared memory), then `MvlSchedSpawnWithEntry(m2, EmForkChildEntry,
fds_list)` instead of the old `RunMachineUntilExit(m)` reusing the SAME
Machine for both parent and child. This is a bigger, riskier change than
Phases 0-3: it's the first phase to modify an EXISTING, heavily-used
function (`Fork()`) rather than only add new files, and it replaces the
`EmSaveMem`/`EmRestoreMem`/`EmSaveFds`/`EmRestoreFds`/`RunMachineUntilExit`
synchronous fast path for every fork/vfork call, not just backgrounded
ones — a deliberate unification (dash's own choice of whether to `wait()`
immediately, which it always does correctly, is what makes sequential
`cmd1; cmd2` behave identically to before while `cmd &` now genuinely
backgrounds).

**Four real bugs found and fixed** (each confirmed via native `lldb`, not
guessed):

1. **Shared-stack corruption.** A plain `fork()`/`vfork()` (no explicit
   `clone()` stack argument — the common case) left `m2->sp` equal to the
   parent's `sp`, via `NewMachine`'s memcpy. Correct for real `vfork()`
   (the parent is *suspended* until the child execve()s/exits — only one
   of them ever runs), wrong here: the child now runs *concurrently*, so
   both push/pop the identical stack addresses simultaneously. Confirmed
   via `lldb`: `FindPageTableEntry` crash-looping on garbage addresses
   within microseconds of the fork. Fixed by giving the child its own
   stack region (`ReserveVirtual`) and copying the parent's live stack
   bytes into it, relocating `sp` by the same offset.
2. **`ReserveVirtual(virt=0)` misuse.** Passing `virt=0` does NOT mean
   "auto-place" outside `HasLinearMapping()`'s branch — confirmed via
   `lldb` it returns the literal address 0, silently colliding with
   low/reserved memory. `SysMmap`'s own `addr=0` handling (`syscall.c`
   ~2108) shows the real pattern: resolve a free address via
   `FindVirtual()` first, then pass that to `ReserveVirtual()`.
3. **Argument-unwrapping bug.** `mvl_dispatch.c`'s spawn machinery always
   passes the internal `struct MvlThread` wrapper as the fiber's `void*`
   arg, never the `Machine*` directly — `MvlThreadEntry` (Phase 3) already
   knew this. The new caller-supplied entry (`EmForkChildEntry`) cast
   `arg` straight to `struct Machine*`, which was actually the wrapper;
   since the wrapper's `m` field and `Machine`'s `ip` field both sit at
   offset 0, the misread silently produced a plausible-looking pointer
   (the wrapper's own address, read as if it were `m->ip`) instead of
   crashing immediately — which is exactly why it took real `fprintf`
   tracing, not just `lldb` stepping, to spot. Fixed by making
   `MvlSchedSpawnWithEntry`'s contract genuinely pass `Machine*` to the
   caller's entry (an internal trampoline in `mvl_dispatch.c` does the
   real unwrap), and documented the exact failure mode so it doesn't
   recur.
4. **Blocking `nanosleep()`.** Same class of bug as the Phase 3 futex fix,
   different syscall: `SysNanosleep` calls real blocking `nanosleep()` for
   up to the full requested duration — fine when every guest thread is a
   real OS pthread, fatal when every fiber shares the one real OS thread a
   blocking call stalls entirely. Fixed with the same cooperative
   yield-and-recheck pattern, gated on `g_mvl_sched_active` so the
   untouched path is byte-identical when nothing's ever been scheduled.

**What's verified working**, both natively (`lldb`) and through the real
production contract in a live browser (`window.vm.execute` against the
actual `dist/blink.js`):
- The literal stated gate — `sh -c 'sleep 1 & wait'` — returns the correct
  exit code, confirmed with correct ~1s timing (not synchronously blocked).
- Sequential multi-fork commands (`cmd1; cmd2`) run correctly and produce
  correct output, matching pre-Phase-4 behavior exactly.
- `contract.spec.mjs` (17/17), `dist-smoke.spec.mjs`,
  `fiber-selftest.spec.mjs`, `phase2-selftest.spec.mjs`, and
  `phase3-pthread-selftest.spec.mjs` all pass unchanged — **zero
  regression** on every earlier phase's gate and the original synchronous
  fast path.

**The memory-isolation gap (STATUS: FIXED by real fork(), 2026-07-20 — see
[REAL-FORK.md](REAL-FORK.md); the diagnosis below is what motivated it).**
Confirmed with a controlled, repeatable experiment:
`toybox echo A & wait; echo EXIT:$?` on ONE line (dash reads the whole
line before executing any of it, so the child never runs concurrently
with a parent that's also doing memory-touching work) works correctly.
The exact same command split across TWO lines — forcing dash to read a
*second* script line from the script file while the backgrounded child
is still alive and scheduled — reliably crashes (`SIGSEGV`, the top-level
machine executing at a garbage `pc`). This is NOT one of the four bugs
above; it reproduces identically before and after fixing all four,
including after building genuine per-fiber fd table independence (a real
fix for a real, separate bug — see below) specifically to rule out fd
sharing as the cause.

The root cause is the scheduler's shared-memory design itself, chosen
deliberately back in Phase 0-3 and explicitly written into this doc's
"Explicitly out of scope for v1" section: fork-style children share
memory with **zero copy-on-write divergence**. That was a reasonable bet
when the accepted risk was "a backgrounded child's pre-execve writes
might leak to the parent" (rare, narrow window, usually resolved by a
near-immediate `execve()`). It's a much bigger problem now that it's
concretely observed as "the *parent's own* unrelated work (reading its
next script line into its own buffers) gets corrupted by a totally
unrelated concurrently-scheduled child touching the same unisolated
address space" — not a narrow edge case, but the ordinary shape of any
multi-line script that backgrounds something. Fixing this for real means
bringing back some form of memory isolation for fork children that's
compatible with genuine interleaving (both sides actively running, not
one suspended while the other mutates) — a materially harder problem than
`EmSaveMem`/`EmRestoreMem`'s snapshot/restore, which only works because
the old model was synchronous (never two sides truly concurrent). Scoping
that fix is real design work for a future session, not a bug to patch
blind.

**How it was resolved.** The scoping work happened the next day and the
answer was the third of the options listed below under "out of scope":
give every plain-`fork()` child its own `System` — private page tables,
private fd table — instead of any form of divergence-tracking on a shared
one. Read-only pages are aliased rather than copied (`PAGE_NOOWN`),
writable ones are eagerly copied; measured at ~4 ms and 32 KB per fork.
`CLONE_VM`-with-stack children (musl's `posix_spawn`, i.e. Rust's
`std::process::Command`) keep sharing a `System`, which is the correct
semantics for that flag, so the shared-memory machinery above is still
load-bearing for exactly that path. Full details, post-mortem, and gate
results: [REAL-FORK.md](REAL-FORK.md).

**A related, likely-connected symptom** (STATUS: ROOT-CAUSED AND FIXED,
2026-07-21 — see below), found while validating the gate through the real
VM contract: `window.vm.execute("sh -c 'sleep 1 & wait; echo EXIT:$?'")`
completes with the correct ~1s timing but returns **empty output** — the
inner shell's own stdout write appears not to reach the worker's capture
mechanism in this specific nested-shell-plus-backgrounding shape. The
speculation at the time ("very possibly fd-table capture plumbing
interacting with the new independent-fds mechanism") was correct.

### Root cause of the empty-output symptom AND a production crash (fixed)

This same bug reached production: a live UI trace showed `sqlite3 :memory:
< file.sql` (reading JSON via `readfile()`/`json_each`, inside the
host app's session-shell wrapper — export/mkdir/heredoc/redirect, the
same general shape as the gate's `sleep & wait` line) throwing
`RuntimeError: memory access out of bounds` in `blink.wasm` and
permanently wedging the VM (every later call timed out — this is what
motivated the worker-side crash-latch/auto-restart resilience work, still
correct and kept as defense-in-depth, but the underlying wasm bug is now
fixed at the source). Bisecting confirmed nondeterminism tied to fd-table
layout, not to the specific SQL or file size.

**Root cause, confirmed via native `lldb` (`EXC_BAD_ACCESS` at address
`0x8` inside `dll_splice_after`, called from `SysDup2`→`AddFd`→`ForkFd`):**
`mvl_dispatch.c`'s `g_mvl_canonical_fds` — the fd-list head shared by every
non-independent-fds fiber (main + thread-style) — was captured **once**,
the first time `MvlSchedEnsureMain()` ever ran, and never updated again.
But the head is not a stable pointer: `dll_make_first`/`dll_remove` (guest
open/close/dup) move it on essentially every syscall. The moment ANY
fiber's fd table changed after that first capture, `g_mvl_canonical_fds`
went stale; the next `MvlSchedInstallFds` reinstalled the stale head into
whichever fiber resumed, and a subsequent open/dup on top of it either (a)
silently missed fds opened since the snapshot — the "empty output" shape,
a write/lookup landing on the wrong or a defunct fd — or (b) spliced a
freed/foreign list node back into the live ring, corrupting it — the
production `EXC_BAD_ACCESS`/wasm-OOB crash shape. Two symptoms, one bug;
which one you hit depended on exactly which fds were touched in what order,
which is why it looked nondeterministic and layout-sensitive.

**Fix** (`mvl_dispatch.c`): a new `MvlSchedSaveFds(t)` re-captures the
*live* head (from `t`'s actual `fds.list`, not a remembered pointer) and is
called at **every** swap-away site — both `MvlSchedSwapToNext` (the
periodic/futex/nanosleep yield path) and `MvlSchedThreadExitAndYield` (the
exit path; a dying non-independent-fds fiber's final fd state must update
the canonical head too, or its closes resurrect on the next fiber's
resume). A second, related gap: `SysExecve`'s vfork-child branch
(`syscall.c`) runs the exec'd program in a **nested** `Machine`+`System` on
the same fiber — from that point the live ring genuinely lives on the
nested `System`, not the fiber's own `m->system`, so save/install must
follow it there. New `MvlSchedSetNestedFds(nested)` (called right before
`RunMachineUntilExit(m2)` with the nested System, and with `NULL` right
after — which also re-syncs the fiber's own fd view from the nested
System's final head) makes both functions look in the right place for the
whole nested run.

**Verification:** native `lldb` repro (the exact session-wrapper shell
shape from the production trace, run in a loop under `MVL_NATIVE_DEBUG`)
crashed reliably before the fix and is clean after — 0/6+ failures across
repeated runs, machine-pointer-tagged syscall tracing confirms the correct
fiber's writes land on the correct fd throughout. In the browser: the
production trace's exact failing command (`crash-bisect.mjs` variant F,
the synthetic session wrapper with no state-save trailer) went from a
reliable crash to a reliable pass; a tighter loop
(`crash-repro.mjs`, the two exact SQL queries from the live trace, 6
iterations) shows zero failures and the VM alive afterward.
`contract.spec.mjs` (28/28, including the pre-existing Phase-4 fork/session
cases), `dist-smoke.spec.mjs`, and `native-phase3-pthread-selftest.sh`
(thread-style scheduling, unaffected by this fix, still `PASS: counter=
40000`) all green — zero regression. The patch was regenerated into
`blink/patches/blink-wasm.patch` and verified to `git apply --check` clean
against a **fresh** clone of upstream blink (not dependent on the dirty
local `blink-src/` checkout), then the whole wasm pipeline was rebuilt
from that clean patch apply before any of the above verification ran.

**This does NOT close the memory-isolation gap below** — that's a
different resource (guest memory pages, not the fd-list head) and remains
open. It DOES mean the empty-output symptom recorded above, and the
specific production crash that motivated this investigation, are resolved.

**Also newly built** (a real, separately-useful fix, verified via the
one-line-vs-two-line experiment above to NOT be the memory-isolation
root cause, but load-bearing on its own): per-fiber fd table
independence. `struct Fds` lives on `struct System`, bundled with the
page tables that make shared memory work — there's no way to share
memory with a fork child but keep fds independent without either
splitting that struct (a much bigger change) or transparently swapping
`fds.list` in and out on every scheduler context switch, which is what
was built: `MvlSchedSpawnWithEntry` now takes a `fds_list` parameter (a
duplicate of the parent's fds at fork time, built by a new
`EmDupFdsForChild` helper mirroring `EmSaveFds`'s dup technique but
building a genuinely separate list instead of a save-for-later-restore
array), and `mvl_dispatch.c`'s swap path installs the right list — a
fork child's own, or the canonical shared one for the main/thread-style
fibers — on every swap, symmetric with the existing `g_machine`
save/restore. This is real, needed groundwork regardless of the memory
gap; it's just not sufficient by itself.

**A second, DISTINCT stdout-loss shape, found while verifying the fds fix
above — NOT fixed, NOT the same bug, sharpens the memory-isolation gap's
scope.** Native `lldb` repro of the production trace's exact `sqlite3`
invocation (the *real* `own_system`/private-fork path — plain `fork()`, no
`CLONE_VM`, the common case for dash's own children, distinct from the
`CLONE_VM`-with-stack path Phase 4's four bugs above are about) shows the
crash is gone, but the child's own query output never appears: syscall
tracing tagged with the owning `Machine*` shows the forked `sqlite3` fiber
opening its libraries and config file correctly, then simply never calling
`write()` on fd 1 at all before the outer shell resumes — not a failed
write, an absent one. `own_system` fibers are deliberately exempt from
`MvlSchedInstallFds`/`MvlSchedSaveFds` (`if (t->own_system) return;` — they
own a private `System` with its own real fd table, copied at fork time via
`EmDupFdsForChild`, so the canonical-head mechanism above doesn't apply to
them at all), which rules out the bug just fixed as the cause. Not yet
root-caused: candidates include the private fd table's copied `realfd`s
racing against the SAME real host fd namespace every fiber shares (`fds.h`:
"every fiber in this process still shares one real host fd namespace"), or
a `g_machine`/scheduling interaction specific to `own_system` fibers that
Phase 4's `g_machine`-nesting fix didn't cover. This is a second concrete,
reproducible instance of the memory/resource-isolation gap already scoped
below — evidence for that scoping work, not a new open item to track
separately.

**Follow-up (2026-07-21, still open — fd lifetime across forks, not
memory).** The memory half of the gap above is now closed by real fork().
The resource half is not, and it has sharpened into a specific open
investigation: a guest-CLI table-output hang was traced with a new `Poll()`
fd-list trace (`MVL_NATIVE_DEBUG` only, compiles out of the shipped build
— 31b9165) to a **real, indefinite `poll()` on two unnamed pipe fds**, not
the memory corruption originally suspected. That points at fds leaking
across forks — a write end that no longer has a live owner to close it —
which is the same family as the `own_system` stdout-loss shape above.
`FreeSystem`/`EmCloseAllFds` at child exit was supposed to make exactly
this class impossible, so the next step is to find which fds escape it.
The trace was left in place deliberately for whoever picks this up.

**Recommendation (updated 2026-07-21).** The memory-isolation blocker is
gone: fork children have private address spaces, `realfork-test.mjs` is
0/60, and the full suite is green (see [REAL-FORK.md](REAL-FORK.md)).
What remains before leaning on concurrent backgrounding in production is
**fd lifetime across forks** — the open `poll()`-hang investigation above,
plus the known guest-side hang when one dash backgrounds two jobs with `&`
and `wait`s on both at once (see
[CHILD-PID-COLLISION-BUG.md](CHILD-PID-COLLISION-BUG.md)). Verified-safe
shapes today: sequential non-backgrounded commands, pipelines, and a
single background job immediately followed by `wait`.

**Phase 5 — wire the JS contract. ONE HARD PREREQUISITE REMAINS.**
~~(a) the Phase 4 memory-isolation gap~~ — **DONE**, closed by real
`fork()` ([REAL-FORK.md](REAL-FORK.md), 2026-07-20). **(b) the
`em_http_fetch` issue-then-poll conversion** (see "Blocking calls" above —
without it, backgrounding cannot detach from exactly the fetch-bound jobs
that motivate the feature) is still outstanding and is now the gating item.
Also worth closing first, though not strictly blocking: the open fd-lifetime
investigation under Phase 4's follow-up.
`doExecute` (`vm-worker.js`) is wired to
a scheduler tick loop (`em_sched_run(budget_ms)` called repeatedly from a JS
`setTimeout(0)` loop, not one giant Asyncify-suspended call — keeps the
browser responsive and avoids nesting Asyncify unwinds inside a fiber swap);
on timeout it detaches exactly like the v86 host's Ctrl+C-the-wait behavior
and returns `{done:false, output_file, pid}` while the job keeps running.
This retires the interim `runExecQueued` serialization queue.
`doRun` stays on the legacy path for now. Gate: new `contract.spec.mjs` case
— a long-running command returns `done:false` with a real pid before it
finishes, a later `readFile(output_file)` eventually shows the completed
output, and a second concurrent `execute()` call returns `done:true`
normally while the first is still backgrounded.

**Phase 6 — kill.** `em_kill(pid, sig)` sets `Machine::killed`/`attention`
on the target job's `Machine`; `CheckForSignals` unwinds it via the existing
`HaltMachine`/`siglongjmp` path; the scheduler reaps it (frees the fiber
stack and, for fork-style jobs, its duplicated fd table; thread-style jobs
free only their own stack/registers since the System is shared and outlives
them) and stashes a `WIFSIGNALED` status for fork-style jobs. Exposed as the
guest `kill` applet (already in `vm-worker.js`'s `APPLETS` list) routed
through a real `SysKill`, and/or a dedicated `window.vm.kill(pid)` host API.
Gate: background a long `sleep`, kill its pid, confirm the wasm heap doesn't
grow per the existing `_stat()`/`stat` diagnostic message (`vm-worker.js`), a
follow-up status reports `WIFSIGNALED`, and a second concurrent job is
undisturbed.

Only after Phase 6 is green: migrate `doRun` off the legacy `callMainAsync`
path onto the scheduler too, and re-run the full regression suite.

## Explicitly out of scope for v1

- Genuine blocking pipe reads between two live jobs — keep the
  mkstemp/MEMFS-file-backed pipe (`SysPipe2`'s `__EMSCRIPTEN__` branch);
  reader still drains to EOF, no cross-job wake-on-writer-close.
- Fair scheduling — round-robin only, no priorities/nice. (Preemption of a
  busy loop with no syscalls mostly works for free from the instruction-count
  checkpoint, since there's no JIT — every instruction hits the counter.)
- ~~A Machine simultaneously mid-`em_http_fetch` (Asyncify) and being
  fiber-swapped/backgrounded~~ — REMOVED from this list: it is the flagship
  use case (backgrounding a fetch-bound upstream query) and is now a designed
  component — see "Blocking calls: the yield-and-recheck pattern, and
  `em_http_fetch`", a stated prerequisite for Phase 5.
- Full job control (SIGSTOP/SIGCONT, process groups, tty ownership,
  `fg`/`bg`) — only SIGTERM/SIGKILL-style `em_kill`.
- ~~Real per-page copy-on-write divergence for fork-style jobs~~ —
  **RESOLVED, not deferred.** The original bet ("share memory with no
  divergence; only revisit if a workload needs a child's writes invisible
  to its parent") was falsified by Phase 4: the observed failure was not
  leaked writes but the parent's own unrelated buffers being corrupted by a
  concurrently-scheduled child in ordinary multi-line scripts (repeatable
  SIGSEGV). The scoping task named here — "full CoW vs. targeted isolation
  vs. restricting concurrency to post-execve children" — was done on
  2026-07-20 and picked a fourth, simpler option: **a private `System` per
  plain-`fork()` child, eagerly copied**. Read-only pages are aliased, not
  copied, which is what keeps it cheap (~4 ms, 32 KB/fork). Page-fault-
  driven CoW is written up as Step 2 in [REAL-FORK.md](REAL-FORK.md) and
  remains unbuilt — deliberately, since Step 1's measured copy cost never
  showed up as a bottleneck. `CLONE_VM` children still share memory by
  design.

## Critical files

- `blink-src/blink/machine.c` — `Actor` yield hook, `RunMachineUntilExit`,
  `Blink`.
- `blink-src/blink/syscall.c` — `Fork`, `EmForkPrivate`/`EmForkChildEntry`
  (the real-fork path), `SysSpawn`/`OnSpawn` (the reference
  pattern to adapt), `SysExecve` vfork branch, `SysWait4`, `g_em_children`,
  `g_em_next_child_pid`.
- `blink-src/blink/machine.h` — `System::machines`, `Machine::killed`/
  `attention`.
- `blink-src/blink/config.h` — `DISABLE_THREADS` (a later phase conditionally
  re-enables `SysSpawn` registration under `__EMSCRIPTEN__` without fully
  removing this define, since the *real*-pthread path native blink uses for
  non-wasm builds stays disabled — only the wasm/fiber-routed path is new).
- `blink/stubs.c` — `em_main`/`em_last_exit`; new `em_sched_*` exports live
  here.
- `blink/build.sh` — emcc source list and `EXPORTED_FUNCTIONS` (Phase 5/6
  add `em_sched_run`/`em_kill` to the existing
  `_em_sched_phase2_test` etc.); the native `MVL_NATIVE_DEBUG` compile
  command (add the `ucontext` shim source).
- `src/vm-worker.js` — `doExecute`/`doRun`, `callMainAsync`, `runExecQueued`,
  message protocol (unchanged shape, changed internals only).
- `src/vm-host.js` — the already-written, currently-dead pidfile-readback
  block (`vm-host.js:283`, inside `vm.run`) that Phase 5 makes reachable.
- The scheduler itself: `blink/mvl_sched.c`/`.h` (context-switch primitives,
  Emscripten Fibers backend), `blink/mvl_dispatch.c`/`.h` (spawn/swap/fd-list
  machinery), `blink/mvl_sched_phase2_test.c` (the Phase 2 gate). These are
  the files the earlier drafts of this doc called `blink/sched.c`/`sched.h`.

## Verification

- Reuse the proven native-debug methodology: a native x86_64 debug build of
  blink with `-D__EMSCRIPTEN__ -DMVL_NATIVE_DEBUG` forced (real asserts, real
  `lldb` breakpoints/backtraces — production's `-DNDEBUG` silently swallows
  exactly the class of bug this codebase has repeatedly hit) as the primary
  gate for Phases 0-4.
- `bun test/contract.spec.mjs` and `test/stress.spec.mjs` (playwright) as the
  gate for Phases 5-6 and for regression-checking the untouched synchronous
  fast path at every phase.
- Full clean rebuild from a fresh `git checkout` before considering any
  phase's patch content final, proving the patch file reproduces the fix
  from scratch and isn't dependent on incidental local state.
