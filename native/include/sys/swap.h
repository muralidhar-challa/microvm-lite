// Emscripten has none, and nothing here uses it.
static inline int swapon(const char *path, int flags) {
  return -1;
}
static inline int swapoff(const char *path) {
  return -1;
}
