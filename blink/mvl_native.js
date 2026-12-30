// The JavaScript in between the engine and programs that also exist as
// WebAssembly (mvl_native.c, native/shim.c). Part of blink.js.
//
// Both sides are built with Asyncify, and a program waits by pausing both: first
// the engine's code inside of its system call, then the program itself, then the
// engine's code that called it. Going on happens in the opposite order.
var Native = {
  modules: {},   // path of the x86 program → { module, names? }
  running: {},
  lastId: 0,

  // `names`: the only ones to use it for, when one file has many programs.
  add: function (path, module, names) {
    Native.modules[path] = { module: module, names: names ? new Set(names) : null };
  },

  find: function (prog, name) {
    var path;
    try { path = FS.lookupPath(prog, { follow: true }).path; } catch (e) { return 0; }
    var n = Native.modules[path];
    if (!n || (n.names && !n.names.has(name.slice(name.lastIndexOf("/") + 1)))) return 0;
    Native.running[++Native.lastId] = { module: n.module };
    return Native.lastId;
  },

  // Copies between the program's memory and the guest's, page by page.
  copy: function (p, ptr, addr, n, toGuest) {
    while (n > 0) {
      var k = Math.min(n, 4096 - addr % 4096), at = _em_native_at(addr);
      if (!at) return 0;
      var mine = new Uint8Array(p.x.memory.buffer, ptr, k);
      if (toGuest) HEAPU8.set(mine, at);
      else mine.set(HEAPU8.subarray(at, at + k));
      ptr += k; addr += k; n -= k;
    }
    return 1;
  },

  start: function (p) {
    var pausable = function (f) {
      return function () {
        if (p.x.asyncify_get_state() === 2) p.x.asyncify_stop_rewind();
        var r = f.apply(null, arguments);
        if (Asyncify.state === Asyncify.State.Unwinding) { p.x.asyncify_start_unwind(p.data); return 0; }
        return r;
      };
    };
    var tick = pausable(_em_native_tick), next = 0;
    p.x = new WebAssembly.Instance(p.module, { vm: {
      sys: pausable(_em_native_sys),
      // Called very often. A turn takes at least a few milliseconds.
      tick: function () {
        var now = performance.now();
        if (now < next && p.x.asyncify_get_state() !== 2) return;
        tick();
        next = performance.now() + 5;
      },
      sp: function () { return _em_native_sp(); },
      put: function (addr, ptr, n) { return Native.copy(p, ptr >>> 0, addr, n, true); },
      get: function (ptr, addr, n) { return Native.copy(p, ptr >>> 0, addr, n, false); },
    } }).exports;
    p.data = p.x.vm_pause_buffer();
  },

  run: function (id) {
    var p = Native.running[id];
    if (p.x) p.x.asyncify_start_rewind(p.data);
    else try { Native.start(p); } catch (e) { err("native: " + e); return 0; }
    try {
      p.x._start();
    } catch (e) {
      // How it normally ends: exit_group() leaves with a longjmp().
      delete Native.running[id];
      if (!(e instanceof WebAssembly.RuntimeError || e instanceof RangeError)) throw e;
      err("native: " + (e.stack || e));
      return 1;
    }
    if (Asyncify.state === Asyncify.State.Unwinding) p.x.asyncify_stop_unwind();
    return 1;
  },

  reset: function () { Native.running = {}; },
};
Module["Native"] = Native;
