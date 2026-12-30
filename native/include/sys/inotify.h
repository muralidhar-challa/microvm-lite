// Emscripten has none. Only `tail -f` of a file uses it, which says so.
#include <errno.h>
#include <stdint.h>
#define IN_MODIFY 2
#define IN_CLOSE_WRITE 8
#define IN_CREATE 256
#define IN_DELETE 512
struct inotify_event {
  int wd;
  uint32_t mask, cookie, len;
  char name[];
};
static inline int inotify_init(void) {
  errno = ENOSYS;
  return -1;
}
static inline int inotify_init1(int flags) {
  return inotify_init();
}
static inline int inotify_add_watch(int fd, const char *path, uint32_t mask) {
  return inotify_init();
}
