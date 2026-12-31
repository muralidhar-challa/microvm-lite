// Maps, unmaps and grows memory at random, and checks that no two areas share a page.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#define N 40
static struct { uint32_t *p; size_t pages; uint32_t tag; } a[N];
static uint32_t seed, tags = 1; static char *brk0; static size_t heap; static uint32_t heaptag[4096];
static uint32_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 17; return seed ^= seed << 5; }
static size_t step(size_t n) { return n > 64 ? n / 16 : 1; }  // of a big area some pages are enough
static void fill(uint32_t *p, size_t n, uint32_t t) { for (size_t i = 0; i < n; i += step(n)) p[i * 1024] = t + i; p[(n - 1) * 1024] = t + n - 1; }
static int check(const char *w, uint32_t *p, size_t n, uint32_t t) {
  for (size_t i = 0; i < n; i += step(n)) if (p[i * 1024] != t + i) { printf("LOST %s page %zu of %zu at %p\n", w, i, n, (void *)(p + i * 1024)); return 1; }
  if (p[(n - 1) * 1024] != t + n - 1) { printf("LOST %s last page of %zu at %p\n", w, n, (void *)p); return 1; }
  return 0; }
int main(int c, char **v) {
  seed = atoi(v[1]) * 2654435761u | 1; int rounds = atoi(v[2]); int bad = 0, refused = 0;
  brk0 = (char *)syscall(SYS_brk, 0);
  for (int r = 0; r < rounds && !bad; ++r) {
    int i = rnd() % N; uint32_t k = rnd() % 100;
    if (k < 25) {  // the heap, one page at a time or a few
      size_t g = 1 + rnd() % 3; if (heap + g > 4096) continue;
      char *want = brk0 + (heap + g) * 4096;
      if ((char *)syscall(SYS_brk, want) != want) { ++refused; continue; }
      for (size_t j = 0; j < g; ++j) { heaptag[heap + j] = tags += 7; fill((uint32_t *)(brk0 + (heap + j) * 4096), 1, tags); } heap += g;
    } else if (a[i].p) {
      bad |= check("map", a[i].p, a[i].pages, a[i].tag);
      if (k < 45 && a[i].pages > 2) {  // only a part
        size_t cut = 1 + rnd() % (a[i].pages - 1); munmap(a[i].p + cut * 1024, (a[i].pages - cut) * 4096); a[i].pages = cut; a[i].tag = tags += 70000; fill(a[i].p, cut, a[i].tag);
      } else { munmap(a[i].p, a[i].pages * 4096); a[i].p = 0; }
    } else {
      size_t n = k < 60 ? 1 + rnd() % 8 : k < 90 ? 1 + rnd() % 900 : 1 + rnd() % 6000;
      void *hint = k % 7 == 0 ? (void *)(0x80000000ul + (uintptr_t)(rnd() % 40000) * 4096) : 0;
      uint32_t *p = mmap(hint, n * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      if (p == MAP_FAILED) { ++refused; continue; }
      if (p[0] || p[(n - 1) * 1024]) { printf("NOT ZERO new map at %p\n", (void *)p); bad = 1; }
      a[i].p = p; a[i].pages = n; a[i].tag = tags += 70000; fill(p, n, a[i].tag);
    }
    if (r % 50 == 0) { for (int j = 0; j < N; ++j) if (a[j].p) bad |= check("map", a[j].p, a[j].pages, a[j].tag); for (size_t j = 0; j < heap; ++j) bad |= check("heap", (uint32_t *)(brk0 + j * 4096), 1, heaptag[j]); }
    if (bad) printf("seed %s round %d heap %zu brk0 %p\n", v[1], r, heap, brk0);
  }
  printf("%s seed %s heap %zu refused %d\n", bad ? "FAIL" : "ok", v[1], heap, refused); return bad; }
