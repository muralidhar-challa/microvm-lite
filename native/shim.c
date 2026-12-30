// What a C program needs to run as WebAssembly inside of the VM: Emscripten's
// libc on top of the guest's system calls, instead of a browser. The program
// is a process like any other, see blink/mvl_native.h.
//
// The kernel interface is linux's x86-64 one: its numbers, its structs, and
// addresses in guest memory. Emscripten's errno values and structs are its own,
// so those get translated.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wasi/api.h>

#define IMPORT(name) __attribute__((import_module("vm"), import_name(#name)))
#define QUIET        __attribute__((no_sanitize("coverage")))

// Guest addresses don't fit an int here, and a double holds them exactly.
typedef double guest;
IMPORT(sys) double vm_sys(int, guest, guest, guest, guest, guest, guest, guest);
IMPORT(tick) void vm_tick(void);
IMPORT(sp) guest vm_sp(void);
IMPORT(put) int vm_put(guest, const void *, size_t);
IMPORT(get) int vm_get(void *, guest, size_t);

enum {
  kRead, kWrite, kOpen, kClose, kStat, kFstat, kLstat, kPoll, kLseek, kMmap,
  kMunmap = 11, kSigaction = 13, kIoctl = 16, kAccess = 21, kDup = 32,
  kNanosleep = 35, kGetpid = 39, kSocket = 41, kConnect, kSendto = 44,
  kRecvfrom, kShutdown = 48, kGetsockname = 51, kGetpeername,
  kSetsockopt = 54, kGetsockopt, kFork = 57, kWait4 = 61, kKill, kFcntl = 72,
  kFsync = 74, kTruncate = 76, kFtruncate, kGetcwd = 79, kChdir, kUmask = 95,
  kGetuid = 102, kGetgid = 104, kGeteuid = 107, kGetegid, kGetppid = 110,
  kGetdents = 217, kClockGettime = 228, kExitGroup = 231, kOpenat = 257,
  kMkdirat, kFchownat = 260, kNewfstatat = 262, kUnlinkat, kRenameat, kLinkat,
  kSymlinkat, kReadlinkat, kFchmodat, kFaccessat, kUtimensat = 280, kDup3 = 292,
  kPipe2, kGetrandom = 318,
};

// ---- calling the kernel ----------------------------------------------------

static const unsigned char kErrno[] = {
    [1] = EPERM,        [2] = ENOENT,   [3] = ESRCH,         [4] = EINTR,
    [5] = EIO,          [6] = ENXIO,    [7] = E2BIG,         [8] = ENOEXEC,
    [9] = EBADF,        [10] = ECHILD,  [11] = EAGAIN,       [12] = ENOMEM,
    [13] = EACCES,      [14] = EFAULT,  [16] = EBUSY,        [17] = EEXIST,
    [18] = EXDEV,       [19] = ENODEV,  [20] = ENOTDIR,      [21] = EISDIR,
    [22] = EINVAL,      [23] = ENFILE,  [24] = EMFILE,       [25] = ENOTTY,
    [26] = ETXTBSY,     [27] = EFBIG,   [28] = ENOSPC,       [29] = ESPIPE,
    [30] = EROFS,       [31] = EMLINK,  [32] = EPIPE,        [33] = EDOM,
    [34] = ERANGE,      [35] = EDEADLK, [36] = ENAMETOOLONG, [38] = ENOSYS,
    [39] = ENOTEMPTY,   [40] = ELOOP,   [75] = EOVERFLOW,    [95] = EOPNOTSUPP,
};

static double Sys(int nr, guest a, guest b, guest c, guest d, guest e) {
  double rc = vm_sys(nr, a, b, c, d, e, 0, 0);
  if (rc < 0 && rc >= -4095) {
    int err = -(int)rc;
    return -(err < (int)sizeof(kErrno) && kErrno[err] ? kErrno[err] : EINVAL);
  }
  return rc;
}
#define Sys0(nr)             ((int)Sys(nr, 0, 0, 0, 0, 0))
#define Sys1(nr, a)          ((int)Sys(nr, a, 0, 0, 0, 0))
#define Sys2(nr, a, b)       ((int)Sys(nr, a, b, 0, 0, 0))
#define Sys3(nr, a, b, c)    ((int)Sys(nr, a, b, c, 0, 0))
#define Sys4(nr, a, b, c, d) ((int)Sys(nr, a, b, c, d, 0))

static guest Map(size_t n, int prot) {
  return Sys(kMmap, 0, n, prot, 0x22 /* private, anonymous */, -1);
}

// Guest memory to pass things through: first the data, then two paths.
#define kData 65536
#define kPath 4096
static guest Room(void) {
  static guest room;
  if (!room) room = Map(kData + 2 * kPath, 3 /* read, write */);
  return room;
}

static guest PutPath(const char *path, int which) {
  size_t n = strlen(path) + 1;
  guest at = Room() + kData + which * kPath;
  if (n > kPath) return -1;
  vm_put(at, path, n);
  return at;
}
// Most calls have one.
#define PATH(p) \
  PutPath(p, 0); \
  if (strlen(p) >= kPath) return -ENAMETOOLONG

// Called from every function that isn't inlined (build.sh asks for that), so
// that a program can be stopped, and others get a turn, while it's computing.
QUIET void __sanitizer_cov_trace_pc(void) {
  static unsigned n;
  if (!(++n & 0xfff)) vm_tick();
}

void emscripten_notify_memory_growth(size_t memory) {}

// Where Asyncify keeps the stack of a program that waits.
QUIET __attribute__((export_name("vm_pause_buffer"))) void *PauseBuffer(void) {
  static char stack[8 * 1024 * 1024];  // costs nothing until it's used
  static void *data[2];
  data[0] = stack;
  data[1] = stack + sizeof(stack);
  return data;
}

// ---- arguments and environment ---------------------------------------------
// exec() has put them on the guest's stack: argc, argv[], 0, envp[], 0.

static guest Vector(int env) {
  int64_t argc;
  guest at = vm_sp();
  vm_get(&argc, at, 8);
  return at + 8 + (env ? (argc + 1) * 8 : 0);
}

static size_t GuestStrlen(guest at) {
  size_t n = 0;
  char buf[256];
  for (;;) {
    size_t i, k = 256 - (uint64_t)at % 256;
    vm_get(buf, at, k);
    for (i = 0; i < k; ++i) {
      if (!buf[i]) return n + i;
    }
    n += k;
    at += k;
  }
}

static __wasi_errno_t Sizes(int env, size_t *count, size_t *bytes) {
  uint64_t p;
  guest at = Vector(env);
  *count = *bytes = 0;
  for (; vm_get(&p, at, 8), p; at += 8) {
    ++*count;
    *bytes += GuestStrlen(p) + 1;
  }
  return 0;
}

static __wasi_errno_t Strings(int env, uint8_t **v, uint8_t *buf) {
  uint64_t p;
  guest at = Vector(env);
  for (; vm_get(&p, at, 8), p; at += 8) {
    size_t n = GuestStrlen(p) + 1;
    vm_get(buf, p, n);
    *v++ = buf;
    buf += n;
  }
  return 0;
}

__wasi_errno_t __wasi_args_sizes_get(size_t *count, size_t *bytes) {
  return Sizes(0, count, bytes);
}
__wasi_errno_t __wasi_args_get(uint8_t **v, uint8_t *buf) {
  return Strings(0, v, buf);
}
__wasi_errno_t __wasi_environ_sizes_get(size_t *count, size_t *bytes) {
  return Sizes(1, count, bytes);
}
__wasi_errno_t __wasi_environ_get(uint8_t **v, uint8_t *buf) {
  return Strings(1, v, buf);
}

_Noreturn void __wasi_proc_exit(__wasi_exitcode_t rc) {
  Sys1(kExitGroup, rc);
  __builtin_trap();
}

_Noreturn void abort(void) {
  Sys2(kKill, Sys0(kGetpid), SIGABRT);
  __builtin_trap();
}

// ---- files -----------------------------------------------------------------

int __syscall_fstat64(int fd, struct stat *st);

__wasi_errno_t __wasi_fd_read(__wasi_fd_t fd, const __wasi_iovec_t *iov, size_t iovlen,
                              size_t *got) {
  size_t i, n = 0, room = 0;
  int rc;
  for (i = 0; i < iovlen; ++i) room += iov[i].buf_len;
  if (room > kData) room = kData;
  if ((rc = Sys3(kRead, fd, Room(), room)) < 0) return -rc;
  for (i = 0; i < iovlen && n < (size_t)rc; ++i) {
    size_t k = iov[i].buf_len < rc - n ? iov[i].buf_len : rc - n;
    vm_get(iov[i].buf, Room() + n, k);
    n += k;
  }
  *got = rc;
  return 0;
}

__wasi_errno_t __wasi_fd_write(__wasi_fd_t fd, const __wasi_ciovec_t *iov,
                               size_t iovlen, size_t *put) {
  size_t i, n = 0;
  int rc;
  for (i = 0; i < iovlen && n < kData; ++i) {
    size_t k = iov[i].buf_len < kData - n ? iov[i].buf_len : kData - n;
    vm_put(Room() + n, iov[i].buf, k);
    n += k;
  }
  if ((rc = Sys3(kWrite, fd, Room(), n)) < 0) return -rc;
  *put = rc;
  return 0;
}

__wasi_errno_t __wasi_fd_seek(__wasi_fd_t fd, __wasi_filedelta_t offset,
                              __wasi_whence_t whence, __wasi_filesize_t *at) {
  double rc = Sys(kLseek, fd, offset, whence, 0, 0);
  if (rc < 0) return -(int)rc;
  *at = rc;
  return 0;
}

__wasi_errno_t __wasi_fd_fdstat_get(__wasi_fd_t fd, __wasi_fdstat_t *st) {
  struct stat s;
  int rc = __syscall_fstat64(fd, &s);
  if (rc < 0) return -rc;
  memset(st, 0, sizeof(*st));
  st->fs_filetype = S_ISREG(s.st_mode)   ? __WASI_FILETYPE_REGULAR_FILE
                    : S_ISDIR(s.st_mode) ? __WASI_FILETYPE_DIRECTORY
                    : S_ISCHR(s.st_mode) ? __WASI_FILETYPE_CHARACTER_DEVICE
                                         : __WASI_FILETYPE_UNKNOWN;
  return 0;
}

__wasi_errno_t __wasi_fd_close(__wasi_fd_t fd) {
  return -Sys1(kClose, fd);
}
__wasi_errno_t __wasi_fd_sync(__wasi_fd_t fd) {
  return -Sys1(kFsync, fd);
}

int __syscall_openat(int dir, const char *path, int flags, ...) {
  va_list va;
  int mode = 0;
  guest p = PATH(path);
  if (flags & O_CREAT) {
    va_start(va, flags);
    mode = va_arg(va, int);
    va_end(va);
  }
  return Sys4(kOpenat, dir, p, flags & ~O_LARGEFILE, mode);
}

struct GuestStat {
  uint64_t dev, ino, nlink;
  uint32_t mode, uid, gid, pad;
  uint64_t rdev;
  int64_t size, blksize, blocks;
  int64_t atim[2], mtim[2], ctim[2];
  int64_t unused[3];
};

static int GetStat(int rc, struct stat *st) {
  struct GuestStat g;
  if (rc < 0) return rc;
  vm_get(&g, Room(), sizeof(g));
  memset(st, 0, sizeof(*st));
  st->st_dev = g.dev;
  st->st_ino = g.ino;
  st->st_nlink = g.nlink;
  st->st_mode = g.mode;
  st->st_uid = g.uid;
  st->st_gid = g.gid;
  st->st_rdev = g.rdev;
  st->st_size = g.size;
  st->st_blksize = g.blksize;
  st->st_blocks = g.blocks;
  st->st_atim = (struct timespec){g.atim[0], g.atim[1]};
  st->st_mtim = (struct timespec){g.mtim[0], g.mtim[1]};
  st->st_ctim = (struct timespec){g.ctim[0], g.ctim[1]};
  return 0;
}

int __syscall_fstat64(int fd, struct stat *st) {
  return GetStat(Sys2(kFstat, fd, Room()), st);
}
int __syscall_newfstatat(int dir, const char *path, struct stat *st, int flags) {
  guest p = PATH(path);
  return GetStat(Sys4(kNewfstatat, dir, p, Room(), flags), st);
}
int __syscall_stat64(const char *path, struct stat *st) {
  return __syscall_newfstatat(AT_FDCWD, path, st, 0);
}
int __syscall_lstat64(const char *path, struct stat *st) {
  return __syscall_newfstatat(AT_FDCWD, path, st, AT_SYMLINK_NOFOLLOW);
}

int __syscall_ioctl(int fd, int op, ...) {
  va_list va;
  void *arg;
  int rc, n = op == TIOCGWINSZ ? 8 : op == FIONREAD ? 4 : op == TCGETS ? 36 : 0;
  va_start(va, op);
  arg = va_arg(va, void *);
  va_end(va);
  if (op == FIONBIO) {
    vm_put(Room(), arg, 4);
    return Sys3(kIoctl, fd, op, Room());
  }
  if (!n) return -ENOTTY;
  if ((rc = Sys3(kIoctl, fd, op, Room())) >= 0) vm_get(arg, Room(), n);
  return rc;
}

int __syscall_fcntl64(int fd, int cmd, ...) {
  va_list va;
  int arg;
  va_start(va, cmd);
  arg = va_arg(va, int);
  va_end(va);
  if (cmd == F_GETLK || cmd == F_SETLK || cmd == F_SETLKW) return 0;
  return Sys3(kFcntl, fd, cmd, arg);
}

int __syscall_getdents64(int fd, struct dirent *ents, size_t n) {
  // 64-bit ino_t and off_t on both sides, so the entries look the same
  int rc = Sys3(kGetdents, fd, Room(), n < kData ? n : kData);
  if (rc > 0) vm_get(ents, Room(), rc);
  return rc;
}

int __syscall_getcwd(char *buf, size_t n) {
  int rc = Sys2(kGetcwd, Room(), n < kData ? n : kData);
  if (rc > 0) vm_get(buf, Room(), rc);
  return rc;
}

int __syscall_readlinkat(int dir, const char *path, char *buf, size_t n) {
  guest p = PATH(path);
  int rc = Sys4(kReadlinkat, dir, p, Room(), n < kData ? n : kData);
  if (rc > 0) vm_get(buf, Room(), rc);
  return rc;
}

int __syscall_chdir(const char *path) {
  guest p = PATH(path);
  return Sys1(kChdir, p);
}
int __syscall_faccessat(int dir, const char *path, int mode, int flags) {
  guest p = PATH(path);
  return Sys3(kFaccessat, dir, p, mode);
}
int __syscall_unlinkat(int dir, const char *path, int flags) {
  guest p = PATH(path);
  return Sys3(kUnlinkat, dir, p, flags);
}
int __syscall_mkdirat(int dir, const char *path, mode_t mode) {
  guest p = PATH(path);
  return Sys3(kMkdirat, dir, p, mode);
}
int __syscall_renameat(int fromdir, const char *from, int todir,
                       const char *to) {
  guest p = PATH(from);
  guest q = PutPath(to, 1);
  return Sys4(kRenameat, fromdir, p, todir, q);
}
int __syscall_fchmodat2(int dir, const char *path, mode_t mode, int flags) {
  guest p = PATH(path);
  return Sys3(kFchmodat, dir, p, mode);
}
int __syscall_chmod(const char *path, mode_t mode) {
  return __syscall_fchmodat2(AT_FDCWD, path, mode, 0);
}
int __syscall_fchmod(int fd, mode_t mode) {
  return Sys2(91, fd, mode);
}
int __syscall_fchown32(int fd, uid_t user, gid_t group) {
  return Sys3(93, fd, user, group);
}
int __syscall_fchownat(int dir, const char *path, uid_t user, gid_t group,
                       int flags) {
  guest p = PATH(path);
  return (int)Sys(kFchownat, dir, p, user, group, flags);
}
int __syscall_symlinkat(const char *to, int dir, const char *path) {
  guest p = PATH(to);
  guest q = PutPath(path, 1);
  return Sys3(kSymlinkat, p, dir, q);
}
int __syscall_linkat(int fromdir, const char *from, int todir, const char *to,
                     int flags) {
  guest p = PATH(from);
  guest q = PutPath(to, 1);
  return (int)Sys(kLinkat, fromdir, p, todir, q, flags);
}
int __syscall_ftruncate64(int fd, off_t size) {
  return Sys2(kFtruncate, fd, size);
}
int __syscall_utimensat(int dir, const char *path, const struct timespec *t,
                        int flags) {
  int64_t g[4];
  guest p = 0;
  if (path) p = PutPath(path, 0);
  if (t) {
    g[0] = t[0].tv_sec, g[1] = t[0].tv_nsec;
    g[2] = t[1].tv_sec, g[3] = t[1].tv_nsec;
    vm_put(Room(), g, sizeof(g));
  }
  return Sys4(kUtimensat, dir, p, t ? Room() : 0, flags);
}
int __syscall_dup(int fd) {
  return Sys1(kDup, fd);
}
int __syscall_dup3(int fd, int as, int flags) {
  return Sys3(kDup3, fd, as, flags);
}
int __syscall_pipe2(int *fds, int flags) {
  int rc = Sys2(kPipe2, Room(), flags);
  if (!rc) vm_get(fds, Room(), 8);
  return rc;
}
int __syscall_poll(struct pollfd *fds, nfds_t n, int timeout) {
  int rc;
  if (n * sizeof(*fds) > kData) return -EINVAL;
  vm_put(Room(), fds, n * sizeof(*fds));
  rc = Sys3(kPoll, Room(), n, timeout);
  if (rc >= 0) vm_get(fds, Room(), n * sizeof(*fds));
  return rc;
}

mode_t umask(mode_t mask) {
  return Sys1(kUmask, mask);
}
uid_t __syscall_getuid32(void) { return Sys0(kGetuid); }
gid_t __syscall_getgid32(void) { return Sys0(kGetgid); }
uid_t __syscall_geteuid32(void) { return Sys0(kGeteuid); }
gid_t __syscall_getegid32(void) { return Sys0(kGetegid); }
pid_t getpid(void) { return Sys0(kGetpid); }
pid_t getppid(void) { return Sys0(kGetppid); }

// ---- network ---------------------------------------------------------------
// Addresses look the same on both sides.

int __syscall_socket(int domain, int type, int protocol, int x, int y, int z) {
  return Sys3(kSocket, domain, type, protocol);
}
int __syscall_connect(int fd, const struct sockaddr *addr, socklen_t n, int x,
                      int y, int z) {
  vm_put(Room(), addr, n);
  return Sys3(kConnect, fd, Room(), n);
}
int __syscall_shutdown(int fd, int how, int x, int y, int z, int w) {
  return Sys2(kShutdown, fd, how);
}
int __syscall_sendto(int fd, const void *buf, size_t n, int flags,
                     const struct sockaddr *addr, socklen_t alen) {
  if (addr) return -EOPNOTSUPP;
  if (n > kData) n = kData;
  vm_put(Room(), buf, n);
  return (int)Sys(kSendto, fd, Room(), n, flags, 0);
}
int __syscall_recvfrom(int fd, void *buf, size_t n, int flags,
                       struct sockaddr *addr, socklen_t *alen) {
  int rc = (int)Sys(kRecvfrom, fd, Room(), n < kData ? n : kData, flags, 0);
  if (rc > 0) vm_get(buf, Room(), rc);
  if (alen) *alen = 0;
  return rc;
}
static int SocketName(int nr, int fd, struct sockaddr *addr, socklen_t *n) {
  int rc;
  vm_put(Room(), n, sizeof(*n));
  if ((rc = Sys3(nr, fd, Room() + 16, Room())) < 0) return rc;
  vm_get(addr, Room() + 16, *n);
  vm_get(n, Room(), sizeof(*n));
  return rc;
}
int __syscall_getsockname(int fd, struct sockaddr *addr, socklen_t *n, int x,
                          int y, int z) {
  return SocketName(kGetsockname, fd, addr, n);
}
int __syscall_getpeername(int fd, struct sockaddr *addr, socklen_t *n, int x,
                          int y, int z) {
  return SocketName(kGetpeername, fd, addr, n);
}
int __syscall_setsockopt(int fd, int level, int name, const void *val,
                         socklen_t n, int x) {
  vm_put(Room(), val, n);
  return (int)Sys(kSetsockopt, fd, level, name, Room(), n);
}
int __syscall_getsockopt(int fd, int level, int name, void *val, socklen_t *n,
                         int x) {
  int rc;
  vm_put(Room(), n, sizeof(*n));
  if ((rc = (int)Sys(kGetsockopt, fd, level, name, Room() + 16, Room())) < 0) {
    return rc;
  }
  vm_get(val, Room() + 16, *n);
  vm_get(n, Room(), sizeof(*n));
  return rc;
}

// Numbers and /etc/hosts, which is all the guest has.
int getaddrinfo(const char *host, const char *service,
                const struct addrinfo *hints, struct addrinfo **res) {
  struct Result {
    struct addrinfo ai;
    struct sockaddr_in sin;
  } *r;
  FILE *f;
  char line[512], *word, *save;
  struct in_addr addr = {htonl(INADDR_LOOPBACK)};
  bool found = !host || inet_pton(AF_INET, host, &addr) == 1;
  if (hints && hints->ai_family == AF_INET6) return EAI_NONAME;
  if (!found && (f = fopen("/etc/hosts", "re"))) {
    while (!found && fgets(line, sizeof(line), f)) {
      line[strcspn(line, "#\n")] = 0;
      if (!(word = strtok_r(line, " \t", &save))) continue;
      if (inet_pton(AF_INET, word, &addr) != 1) continue;
      while ((word = strtok_r(0, " \t", &save))) {
        if (!strcasecmp(word, host)) found = true;
      }
    }
    fclose(f);
  }
  if (!found) return EAI_NONAME;
  if (!(r = calloc(1, sizeof(*r)))) return EAI_MEMORY;
  r->sin.sin_family = AF_INET;
  r->sin.sin_addr = addr;
  r->sin.sin_port = htons(service ? atoi(service) : 0);
  r->ai.ai_family = AF_INET;
  r->ai.ai_socktype =
      hints && hints->ai_socktype ? hints->ai_socktype : SOCK_STREAM;
  r->ai.ai_protocol = hints ? hints->ai_protocol : 0;
  r->ai.ai_addr = (struct sockaddr *)&r->sin;
  r->ai.ai_addrlen = sizeof(r->sin);
  *res = &r->ai;
  return 0;
}
void freeaddrinfo(struct addrinfo *ai) {
  free(ai);
}

// ---- time and randomness ---------------------------------------------------

__wasi_errno_t __wasi_clock_time_get(__wasi_clockid_t id,
                                     __wasi_timestamp_t precision,
                                     __wasi_timestamp_t *t) {
  int64_t g[2];
  int rc = Sys2(kClockGettime, id, Room());
  if (rc < 0) return -rc;
  vm_get(g, Room(), sizeof(g));
  *t = g[0] * 1000000000ull + g[1];
  return 0;
}
__wasi_errno_t __wasi_clock_res_get(__wasi_clockid_t id,
                                    __wasi_timestamp_t *t) {
  *t = 1000000;
  return 0;
}
double emscripten_date_now(void) {
  __wasi_timestamp_t t;
  __wasi_clock_time_get(0, 0, &t);
  return t / 1e6;
}
double emscripten_get_now(void) {
  __wasi_timestamp_t t;
  __wasi_clock_time_get(1, 0, &t);
  return t / 1e6;
}
int nanosleep(const struct timespec *req, struct timespec *rem) {
  int rc;
  int64_t g[2] = {req->tv_sec, req->tv_nsec};
  vm_put(Room(), g, sizeof(g));
  if ((rc = Sys2(kNanosleep, Room(), Room() + 16)) < 0) {
    errno = -rc;
    return -1;
  }
  return 0;
}
int usleep(unsigned us) {
  struct timespec t = {us / 1000000, us % 1000000 * 1000};
  return nanosleep(&t, 0);
}
unsigned sleep(unsigned s) {
  struct timespec t = {s, 0};
  return nanosleep(&t, 0) ? s : 0;
}
__wasi_errno_t __wasi_random_get(uint8_t *buf, size_t n) {
  while (n) {
    int rc = Sys3(kGetrandom, Room(), n < kData ? n : kData, 0);
    if (rc < 0) return -rc;
    vm_get(buf, Room(), rc);
    buf += rc;
    n -= rc;
  }
  return 0;
}

// ---- signals and processes -------------------------------------------------

// Nothing can call back into the program, so a handler is taken for the
// default. Ignoring one works.
sighandler_t signal(int sig, sighandler_t handler) {
  uint64_t g[4] = {handler == SIG_IGN};
  vm_put(Room(), g, sizeof(g));
  return Sys4(kSigaction, sig, Room(), 0, 8) < 0 ? SIG_ERR : SIG_DFL;
}
int __syscall_sigaction(int sig, const struct sigaction *sa,
                        struct sigaction *old, int n) {
  if (old) memset(old, 0, sizeof(*old));
  if (sa) signal(sig, sa->sa_handler);
  return 0;
}
int kill(pid_t pid, int sig) {
  int rc = Sys2(kKill, pid, sig);
  if (rc < 0) errno = -rc;
  return rc < 0 ? -1 : 0;
}

pid_t waitpid(pid_t pid, int *status, int options) {
  int rc;
  while ((rc = Sys4(kWait4, pid, Room(), options, 0)) == -EINTR) {
  }
  if (rc < 0) {
    errno = -rc;
    return -1;
  }
  if (status) vm_get(status, Room(), 4);
  return rc;
}

// There's no fork() for WebAssembly, but the guest has one. The child goes on in
// a few guest instructions, which make the system calls listed in a table.
static pid_t Spawn(const char *command, int from, int to) {
  static const unsigned char kCode[] = {
      0x48, 0x8b, 0x03,        // again: mov (%rbx),%rax
      0x48, 0x8b, 0x7b, 0x08,  //        mov 8(%rbx),%rdi
      0x48, 0x8b, 0x73, 0x10,  //        mov 16(%rbx),%rsi
      0x48, 0x8b, 0x53, 0x18,  //        mov 24(%rbx),%rdx
      0x48, 0x83, 0xc3, 0x20,  //        add $32,%rbx
      0x0f, 0x05,              //        syscall
      0xeb, 0xe9,              //        jmp again
  };
  struct {
    unsigned char load[2];  // movabs $table,%rbx
    unsigned char table[8];
    unsigned char code[sizeof(kCode)];
    char sh[8], dash_c[3];
    _Alignas(8) uint64_t argv[4];
    int64_t calls[4][4];
  } g = {{0x48, 0xbb}};
  size_t n = strlen(command) + 1;
  guest at = Map(sizeof(g) + n, 7 /* read, write, execute */);
  uint64_t table = at + offsetof(typeof(g), calls);
  int k = 0;
  pid_t pid;
  if (at < 0) return at;
  memcpy(g.table, &table, 8);
  memcpy(g.code, kCode, sizeof(kCode));
  strcpy(g.sh, "/bin/sh");
  strcpy(g.dash_c, "-c");
  g.argv[0] = at + offsetof(typeof(g), sh);
  g.argv[1] = at + offsetof(typeof(g), dash_c);
  g.argv[2] = at + sizeof(g);
  if (from != -1) {
    g.calls[k][0] = 33;  // dup2
    g.calls[k][1] = from;
    g.calls[k++][2] = to;
  }
  g.calls[k][0] = 59;  // execve
  g.calls[k][1] = g.argv[0];
  g.calls[k][2] = at + offsetof(typeof(g), argv);
  g.calls[k++][3] = Vector(1);
  g.calls[k][0] = 60;  // exit
  g.calls[k][1] = 127;
  vm_put(at, &g, sizeof(g));
  vm_put(at + sizeof(g), command, n);
  pid = vm_sys(kFork, 0, 0, 0, 0, 0, 0, at);
  Sys2(kMunmap, at, sizeof(g) + n);
  return pid;
}

int system(const char *command) {
  int status;
  pid_t pid;
  if (!command) return 1;
  if ((pid = Spawn(command, -1, -1)) < 0) return -1;
  return waitpid(pid, &status, 0) < 0 ? -1 : status;
}

static struct Popen {
  struct Popen *next;
  FILE *f;
  pid_t pid;
} *g_popen;

FILE *popen(const char *command, const char *mode) {
  int fds[2];
  bool reads = *mode == 'r';
  struct Popen *p;
  if (!(p = malloc(sizeof(*p)))) return 0;
  if (pipe2(fds, O_CLOEXEC)) {
    free(p);
    return 0;
  }
  p->pid = Spawn(command, fds[reads], reads);
  close(fds[reads]);
  if (p->pid < 0 || !(p->f = fdopen(fds[!reads], reads ? "r" : "w"))) {
    close(fds[!reads]);
    free(p);
    return 0;
  }
  p->next = g_popen;
  g_popen = p;
  return p->f;
}

int pclose(FILE *f) {
  int status = -1;
  struct Popen *p, **at = &g_popen;
  while (*at && (*at)->f != f) at = &(*at)->next;
  fclose(f);
  if (!(p = *at)) return -1;
  *at = p->next;
  waitpid(p->pid, &status, 0);
  free(p);
  return status;
}
