// Included ahead of toybox's own source. It knows about linux and macOS, and
// this is close enough to linux. What Emscripten's libc lacks isn't used by the
// programs in build-toybox.sh, so it only has to compile.
#include <errno.h>
#include <sys/statfs.h>
#include <sys/types.h>
#include <sys/xattr.h>
#define __linux__ 1

static inline long NotHere(void) {
  errno = ENOSYS;
  return -1;
}
#define syscall(...)       NotHere()
#define getxattr(...)      NotHere()
#define lgetxattr(...)     NotHere()
#define fgetxattr(...)     NotHere()
#define listxattr(...)     NotHere()
#define llistxattr(...)    NotHere()
#define flistxattr(...)    NotHere()
#define setxattr(...)      NotHere()
#define lsetxattr(...)     NotHere()
#define fsetxattr(...)     NotHere()
