#ifndef MVL_EVENT_H_
#define MVL_EVENT_H_
// eventfd(), epoll and futex, for programs built around an event loop (tokio, libuv).
// The host has neither, so both are kept here. __EMSCRIPTEN__-only.
#include <stdbool.h>
#include <time.h>

#include "blink/fds.h"
#include "blink/machine.h"
#include "blink/types.h"

struct MvlEvent;

void MvlEventHold(struct Fd *fd);
void MvlEventDrop(struct Fd *fd);
void MvlEventSetNonblock(struct Fd *fd, bool nonblock);

i64 MvlEventRead(struct Machine *m, int fildes, i64 addr, u64 size);
i64 MvlEventWrite(struct Machine *m, int fildes, i64 addr, u64 size);

// What poll() says about one of these. Returns POLLIN and POLLOUT bits.
int MvlEventPoll(struct Fd *fd);
// Changes each time something happens to it, for edge-triggered epoll.
u64 MvlEventActivity(struct Fd *fd);

int SysEventfd2(struct Machine *m, u32 count, i32 flags);
int SysEventfd(struct Machine *m, u32 count);
int EmSysEpollCreate(struct Machine *m, i32 size);
int EmSysEpollCreate1(struct Machine *m, i32 flags);
int EmSysEpollCtl(struct Machine *m, i32 epfd, i32 op, i32 fildes, i64 addr);
int EmSysEpollWait(struct Machine *m, i32 epfd, i64 addr, i32 max, i32 ms);
int EmSysEpollPwait(struct Machine *m, i32 epfd, i64 addr, i32 max, i32 ms,
                    i64 sigmask, u64 sigsetsize);

int MvlFutexWake(struct Machine *m, i64 uaddr, u32 count);
int EmSysFutex(struct Machine *m, i64 uaddr, i32 op, u32 val, i64 timeout,
               i64 uaddr2, u32 mask);

#endif /* MVL_EVENT_H_ */
