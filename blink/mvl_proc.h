#ifndef MVL_PROC_H_
#define MVL_PROC_H_
// What a kernel does between processes, for guests that all live in one host
// process: pipes, exit statuses, signals, process groups and alarms. The
// scheduler in mvl_dispatch.c decides who runs; this decides what they see.
// __EMSCRIPTEN__-only, like the scheduler.
#include <poll.h>
#include <stdbool.h>
#include <sys/time.h>
#include <time.h>

#include "blink/fds.h"
#include "blink/linux.h"
#include "blink/machine.h"

// ---- pipes ----------------------------------------------------------------
// A pipe is an unlinked temp file with two file descriptions, one to append
// and one to read. This is what the two ends share.
struct MvlPipeRef {
  int readers;  // open read ends, in all processes. 0 = writing is pointless
  int writers;  // open write ends, in all processes. 0 = no more data
  int rfd;      // our own duplicates, which share the ends' file offsets
  int wfd;
  bool rnonblock;
  bool wnonblock;
  int size;      // how much it holds before a writer has to wait
  u64 activity;  // goes up when data moves, for edge-triggered epoll
};

struct MvlPipeRef *MvlPipeNew(int rfd, int wfd);
void MvlPipeHold(struct Fd *fd);  // fd is one more reference to its end
void MvlPipeDrop(struct Fd *fd);  // fd is about to go away
void MvlPipeSetNonblock(struct Fd *fd, bool nonblock);

// Waits until `fildes`, one end of a pipe, can be read from or written to.
// Returns 1 if it can, 0 for end of file, or -1 w/ errno (EPIPE, EAGAIN,
// EINTR).
int MvlPipeWait(struct Machine *m, int fildes, bool writing);

// Call after reading. Gives back the memory of data that was read already.
void MvlPipeTrim(struct MvlPipeRef *ref);

// fcntl(F_SETPIPE_SZ), or with 0 F_GETPIPE_SZ.
int MvlPipeSize(struct Fd *fd, int size);

// Call after writing.
void MvlPipeWrote(struct Fd *fd);

// Two connected descriptors, made of a pipe for each direction.
int MvlSocketpair(struct Machine *m, i32 family, i32 type, i32 protocol,
                  i64 addr);

// Changes each time something happens to `fd`, for edge-triggered epoll.
u64 MvlFdActivity(struct Fd *fd);

// poll() for one descriptor, pipe or not. Never blocks. Returns 0 or 1.
int MvlPollFd(struct Fd *fd, struct pollfd *pfd);

// ---- memory ---------------------------------------------------------------
// A forked process shares the pages neither side can write to. These count the
// users of such a page beyond the first.

// The emulator can't handle being out of memory itself, so what's left goes to
// it. A program's requests fail first, then its pages, then its page tables.
#define MVL_KEEP_MAPS (64 << 20)
#define MVL_KEEP_PAGES (32 << 20)
#define MVL_KEEP_TABLES (16 << 20)
// Are there `bytes` left, and `keep` more?
bool MvlMemoryFor(u64 bytes, size_t keep);
// Is there memory for one more program that takes `bytes`? Some is kept back
// for those that run already, because one that runs out dies on the spot, and
// may take the whole command along.
bool MvlRoomFor(size_t bytes);
// Can `m` fork()? There's a limit like linux has with `ulimit -u`, so that a
// script that keeps starting itself fails, and not the machine.
bool MvlProcMayStart(struct Machine *m);
void MvlPageHold(u64 page);
bool MvlPageDrop(u64 page);  // true if someone else still uses it

// ---- processes ------------------------------------------------------------
// Set in an exit code to say a signal did it: kMvlSignaled | sig.
#define kMvlSignaled 0x40000000

int MvlProcPid(struct Machine *m);
int MvlProcPpid(struct Machine *m);
int MvlProcGetpgid(struct Machine *m, int pid);
int MvlProcSetpgid(struct Machine *m, int pid, int pgid);

// `m`, a forked process, is done. Keeps the status for its parent, tells the
// parent (SIGCHLD), and lets go of the process's own children.
void MvlProcExited(struct Machine *m, int rc);

// A thread that isn't its process's first one called exit_group().
void MvlProcExitFromThread(struct Machine *m, int rc);

// wait4(): returns pid, 0 if WNOHANG and none is done yet, or -1 w/ errno.
int MvlProcWait(struct Machine *m, int pid, bool nohang, int *wstatus);
int EmSysWaitid(struct Machine *m, i32 type, i32 id, i64 info, i32 options,
                i64 rusage);

int MvlProcKill(struct Machine *m, int pid, int sig);
int MvlProcTkill(struct Machine *m, int tid, int sig);
void MvlProcSignal(struct Machine *m, int sig);

// ---- directory and umask --------------------------------------------------
// The host has one of each, so they're put in place when a process runs.
void MvlProcEnter(struct System *s);
void MvlProcInherit(struct System *child, struct System *parent);
int MvlProcMoved(struct Machine *m);  // after a chdir(). Returns 0

// ---- time -----------------------------------------------------------------
int MvlProcSetAlarm(struct Machine *m, const struct itimerval *neu,
                    struct itimerval *old);
struct timespec MvlProcNextAlarm(void);
void MvlProcFireAlarms(struct timespec now);

// Sleeps until `deadline`. Returns 0, or -1 w/ EINTR.
int MvlProcSleep(struct Machine *m, struct timespec deadline);

// ---- cleanup ---------------------------------------------------------------
// Frees a process that was still around when its command ended.
void MvlProcDiscard(struct Machine *m, struct Machine *running,
                    bool independent_fds, struct Dll *fds_list);
void MvlProcReset(void);

#endif /* MVL_PROC_H_ */
