// Emscripten has none, and nothing here uses it.
#define PER_LINUX32 8
static inline int personality(unsigned long persona) {
  return -1;
}
