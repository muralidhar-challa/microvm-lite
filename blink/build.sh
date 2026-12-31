#!/usr/bin/env bash
# Build blink WASM + dash + toybox from scratch.
# Run from repo root: bash blink/build.sh
# Requires: emcc (Emscripten), x86_64-linux-musl-gcc, gsed,
#           autoconf/automake (for dash)

set -e

export PATH="/opt/homebrew/bin:$PATH"
REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BLINK_DIR="$REPO_ROOT/blink"
SRC_DIR="$REPO_ROOT/blink-src"
OUT_DIR="$REPO_ROOT/blink-wasm"
# Pinned: the patches in blink/patches/ are made against this upstream
# commit. Moving the pin means checking that they still apply.
BLINK_COMMIT="5d4016be77e8b9284dbf0e73e46b07d3a0484624"

# ── 1. Clone blink source ────────────────────────────────────────────────────
if [ ! -d "$SRC_DIR/.git" ]; then
  echo "[1/6] Cloning blink..."
  git clone https://github.com/jart/blink "$SRC_DIR"
else
  echo "[1/6] blink source already present, skipping clone"
fi

# ── 2. Apply patches ─────────────────────────────────────────────────────────
# blink-wasm.patch carries every C change this project needs on top of stock
# blink: the M2 process model (vfork/execve/wait4 in syscall.c), the M3 HTTP
# bridge (virtual sockets), a real guest-memory snapshot/restore around every
# Fork() (true fork isolation without host COW — fixes a crash on any pipe or
# $() whose child never execve()s and corrupts the parent's shared memory),
# an EmSaveFds/EmRestoreFds fix (fd table save/restore at every fork nesting
# level, not just the outermost), a getdents() fix (real directory listing
# only requires the fd to BE a directory, not that O_DIRECTORY was passed to
# open() — toybox's ls opens plain O_RDONLY and was silently seeing 0 entries),
# and em_reset_children() (clears blink's own child-status table between
# top-level commands in this long-lived worker — see stubs.c's
# em_reset_getopt comment for why blink's C globals need this at all).
#
# pipe-semantics.patch: pipes are temp files here, so lseek() worked on them and
# fstat() called them regular files. Programs that probe for a pipe (tail) then
# read nothing. With it, lseek() fails with ESPIPE and fstat() reports a FIFO.
#
# processes.patch: what a kernel does between processes. Waiting really waits
# (it used to give up after a number of tries, and a reader that gave up saw
# the end of the file), signals reach other processes, a pipe without a reader
# ends its writer, each process has its own file table and its own children,
# and the host can stop a command. The code is in mvl_proc.c and mvl_dispatch.c.
#
# speed.patch: a main loop that remembers decoded instructions for the whole
# program (it was 512 bytes' worth), and keeps system calls out of the hot part.
#
# process-state.patch: each process has its own directory and umask, which used to
# be shared by all of them, and can open /dev/fd/N.
#
# fixes.patch: bsf and bsr leave their register alone for zero, which compilers
# count on. And no page locks: only one thing runs at a time here, so waiting for
# one to be released never ended.
#
# event-loops.patch: what programs built around an event loop need (Rust's tokio,
# for one): threads that really sleep in futex(), epoll, eventfd, socketpair and
# waitid. The code is in mvl_event.c and mvl_proc.c.
#
# native.patch: runs a program's WebAssembly copy, if it has one, in the place of
# the x86 one. See mvl_native.h.
#
# out-of-memory.patch: a program that asks for more than there is gets told so,
# while the emulator still has memory for itself. And the heap of a program never
# grows over what mmap() gave it, which made big programs lose data.
#
# patches/series lists them in order. regen-patch.sh writes them.
echo "[2/6] Applying patches..."
cd "$SRC_DIR"
git cat-file -e "$BLINK_COMMIT^{commit}" 2>/dev/null || git fetch -q origin
git checkout -q -f --detach "$BLINK_COMMIT"
for p in $(cat "$BLINK_DIR/patches/series"); do
  git apply "$BLINK_DIR/patches/$p.patch"
done

# ── 3. Copy our shell template and build config ──────────────────────────────
echo "[3/6] Copying custom files..."
cp "$BLINK_DIR/shell.html" "$SRC_DIR/blink/blink-shell.html"

# mvl_sched.c: cooperative scheduler context-switch primitives (Emscripten
# Fibers backend) — see SCHEDULER-DESIGN.md. mvl_sched_phase2_test.c: two
# Machines sharing one System, memory-shared across a fiber swap (Phase 2
# gate), exported as em_sched_phase2_test(). mvl_dispatch.c: the real
# round-robin scheduler (Phase 3) — a guest program's pthread_create() now
# gets genuine preemptive, shared-memory concurrency (SysSpawn/SysExit/
# SysFutexWait in blink-wasm.patch's syscall.c route through it; Actor()'s
# loop in machine.c calls MvlSchedTick every few thousand instructions).
# mvl_proc.c: pipes, exit statuses, signals, process groups and alarms.
# mvl_event.c: eventfd, epoll and futex.
# mvl_native.c and .js: programs that also exist as WebAssembly.
# ── 4. Build blink.js + blink.wasm ───────────────────────────────────────────
echo "[4/6] Building blink WASM..."
mkdir -p "$OUT_DIR"
cp "$BLINK_DIR/config.h" "$SRC_DIR/config.h"

# Asyncify lets the guest pause in the middle of C code, by adding code to every
# function that could be on the stack at that point. It can't see where a
# function pointer leads, so by default that is nearly all of them, including
# every x86 instruction, and they get about twice as slow.
# ASYNCIFY_IGNORE_INDIRECT says that nothing called through a pointer pauses.
# So whatever does pause has to be called directly, all the way down from
# Actor(). The two exceptions are Emscripten's own: invoke_* and dynCall_*, which
# setjmp() and new fibers go through.

cd "$SRC_DIR"
emcc \
  $(ls blink/*.c | grep -vE 'blinkenlights|cga\.c|mda\.c|panel\.c|ppc\.c|xnu\.c|/jit\.c|jitflush\.c|magikarp|ancillary|sysinfo|statfs|cpucount|mkfifo|devfs|procfs|pty|ioctl|seekdir|memccpy|mkfifoat|wcwidth|vasprintf|oneoff') \
  "$BLINK_DIR/stubs.c" \
  "$BLINK_DIR/mvl_sched.c" \
  "$BLINK_DIR/mvl_sched_phase2_test.c" \
  "$BLINK_DIR/mvl_dispatch.c" \
  "$BLINK_DIR/mvl_proc.c" \
  "$BLINK_DIR/mvl_event.c" \
  "$BLINK_DIR/mvl_native.c" --post-js "$BLINK_DIR/mvl_native.js" \
  -I. -I"$BLINK_DIR" \
  -o "$OUT_DIR/blink.js" \
  -DNDEBUG \
  "-DBUILD_MODE=\"wasm\"" "-DBUILD_TOOLCHAIN=\"emcc\"" \
  "-DBLINK_COMMITS=\"0\"" "-DBLINK_GITSHA=\"$BLINK_COMMIT\"" \
  "-DBUILD_TIMESTAMP=\"now\"" "-DCONFIG_ARGUMENTS=\"\"" \
  -O3 -flto \
  -s ALLOW_MEMORY_GROWTH=1 \
  -s EXPORTED_RUNTIME_METHODS='["callMain","ccall","FS","TTY","ENV","HEAPU32","stringToNewUTF8","UTF8ToString"]' \
  -s EXPORTED_FUNCTIONS='["_main","_malloc","_free","_em_reset_getopt","_em_reset_children","_em_main","_em_last_exit","_em_stop","_em_fiber_selftest","_em_fiber_selftest_log","_em_sched_phase2_test","_em_native_sys","_em_native_tick","_em_native_at","_em_native_sp"]' \
  -s INVOKE_RUN=0 -s EXIT_RUNTIME=0 -s FORCE_FILESYSTEM=1 \
  -s ASYNCIFY -s ASYNCIFY_IGNORE_INDIRECT=1 \
  -s ASYNCIFY_IMPORTS='["emscripten_sleep","__asyncjs__em_http_fetch","invoke_*","em_native_run"]' \
  -s ASYNCIFY_ADD='["dynCall_*"]' \
  -s STACK_SIZE=33554432 \
  -sUSE_ZLIB=1

# ── 5. Build dash (BSD-3-Clause /bin/sh) ─────────────────────────────────────
echo "[5/6] Building dash..."
DASH_VER="0.5.12"
DASH_DIR="/tmp/dash-$DASH_VER"
if [ ! -d "$DASH_DIR" ]; then
  curl -L "https://git.kernel.org/pub/scm/utils/dash/dash.git/snapshot/dash-$DASH_VER.tar.gz" | tar xz -C /tmp
  cd "$DASH_DIR" && bash autogen.sh 2>/dev/null
fi
cd "$DASH_DIR"
# Page-aligned for blink's linear memory: -Wl,-z,common-page-size=65536,-z,max-page-size=65536
CC=x86_64-linux-musl-gcc CFLAGS="-O2" \
  LDFLAGS="-static -Wl,-z,common-page-size=65536,-z,max-page-size=65536" \
  ./configure --host=x86_64-linux-musl --enable-static 2>/dev/null
make -j"$(sysctl -n hw.logicalcpu 2>/dev/null || nproc)" \
  LDFLAGS="-static -Wl,-z,common-page-size=65536,-z,max-page-size=65536" 2>/dev/null
x86_64-linux-musl-strip src/dash
cp src/dash "$OUT_DIR/dash"

# ── 6. Build toybox (0BSD coreutils) ────────────────────────────────────────
echo "[6/6] Building toybox..."
TOYBOX_VER="0.8.14"
TOYBOX_DIR="/tmp/toybox-$TOYBOX_VER"
# Again when toybox.patch has changed since.
TOYBOX_STAMP="$(cksum < "$BLINK_DIR/toybox.patch")"
if [ "$(cat "$TOYBOX_DIR/patched" 2>/dev/null)" != "$TOYBOX_STAMP" ]; then
  rm -rf "$TOYBOX_DIR"
  curl -L "https://landley.net/toybox/downloads/toybox-$TOYBOX_VER.tar.gz" | tar xz -C /tmp
  # toybox.patch: Perl's regular expressions for grep -P, options that scripts
  # written for GNU's tools use, compression in gzip, sort -n for decimals, and
  # column, join, numfmt, tree, unzip and zip.
  patch -s -p1 -d "$TOYBOX_DIR" < "$BLINK_DIR/toybox.patch"
  echo "$TOYBOX_STAMP" > "$TOYBOX_DIR/patched"
fi
cd "$TOYBOX_DIR"
# toybox rewrites .config from its defaults when generated/Config.in is newer,
# which silently drops every applet that defaults to "n" (tr, diff, gzip, awk).
# So generate that file first, then put our config in place.
SED=gsed bash scripts/genconfig.sh
cp "$BLINK_DIR/toybox.config" .config
touch .config
# -idirafter: some enabled applets (rfkill, tunctl) pull real Linux uapi
# headers (linux/rfkill.h, linux/if_tun.h) that musl-gcc's own specs
# deliberately don't expose (avoiding glibc header contamination). Those
# headers are libc-agnostic — same content regardless of what libc built
# against them — so falling back to the host's copy after musl's own
# search path is correct, not a hack. Two dirs needed on Debian/Ubuntu:
# /usr/include (linux-libc-dev's linux/*.h) and the multiarch triplet dir
# (its asm/*.h — linux/types.h chains into asm/types.h, which Debian
# ships only under the triplet path, not plain /usr/include/asm). Both
# are harmless no-ops on macOS (no linux/ subdir under Xcode's SDK-less
# /usr/include).
CROSS_COMPILE=x86_64-linux-musl- SED=gsed LDFLAGS="-static" \
  CFLAGS="-idirafter /usr/include -idirafter /usr/include/x86_64-linux-gnu" \
  LDOPTIMIZE="-Wl,--gc-sections -Wl,--as-needed" \
  make -j"$(sysctl -n hw.logicalcpu 2>/dev/null || nproc)"
for a in TR DIFF GZIP AWK TAIL BC COLUMN EXPR HEXDUMP JOIN NUMFMT TREE UNZIP ZIP; do
  grep -q "^#define CFG_$a 1" generated/config.h || { echo "toybox was built without $a" >&2; exit 1; }
done
chmod 755 toybox
x86_64-linux-musl-strip toybox
cp toybox "$OUT_DIR/toybox"

# Its filters again, as WebAssembly.
bash "$REPO_ROOT/native/build-toybox.sh" "$TOYBOX_DIR" "$OUT_DIR/toybox.wasm" > "$OUT_DIR/toybox.names"

# ── Copy static assets ───────────────────────────────────────────────────────
cp "$BLINK_DIR"/assets/* "$OUT_DIR/"

# ── Generate blink.html from template ───────────────────────────────────────
python3 -c "
t = open('$SRC_DIR/blink/blink-shell.html').read()
open('$OUT_DIR/blink.html', 'w').write(t.replace('{{{ SCRIPT }}}', '<script src=\"blink.js\"></script>'))
print('blink.html generated')
"

echo ""
echo "Done! Serve with:"
echo "  cd $OUT_DIR && python3 -m http.server 8765"
echo "  open http://localhost:8765/blink.html"
