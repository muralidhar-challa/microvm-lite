// Several programs at once: waiting for each other, signals, and stopping a
// command from outside. Expected output is what the same commands print on
// linux.
//
//   bun test/processes.spec.mjs
//
// Exit code 0 = all assertions passed.
import { chromium } from "playwright";
import { spawn } from "child_process";
import { fileURLToPath } from "url";
import { dirname, resolve } from "path";

const ROOT = resolve(dirname(fileURLToPath(import.meta.url)), "..");
const PORT = 8776;
const PAGES = 4;       // cases are independent, so they share a few pages
const LIMIT = 25000;   // a command that takes longer than this hangs
const server = spawn(process.env.PYTHON || "python3", ["-m", "http.server", String(PORT)], { cwd: ROOT, stdio: "ignore" });
const cleanup = () => { try { server.kill(); } catch {} };
process.on("exit", cleanup);

const CASES = [
  // waiting
  ["wait for two jobs", "sleep 0.2 & (sleep 0.1; echo a) & wait; echo c", "a\nc"],
  ["jobs finish in their own time", "(sleep 0.3; echo b) & (sleep 0.1; echo a) & wait; echo c", "a\nb\nc"],
  ["jobs start in order", "(echo a) & (echo b) & wait; echo c", "a\nb\nc"],
  ["wait gives each job's own status", "(exit 4) & p=$!; (exit 6) & q=$!; wait $q; echo $?; wait $p; echo $?", "6\n4"],
  ["a subshell waits for its own jobs only", "(sleep 0.1; exit 4) & p=$!; (sleep 0.05; (sleep 0.01; exit 9)) & wait $p; echo $?", "4"],
  ["wait inside $()", "x=$(sleep 0.2 & wait; echo in); echo $x", "in"],
  ["a job doesn't hold up the command", "sleep 9 & echo z", "z"],
  // pipes
  ["a reader waits for a slow writer", "echo a | (sleep 0.2; cat) | (cat; echo b)", "a\nb"],
  ["many pipelines in a loop", "for i in 1 2 3 4 5 6 7 8 9 10; do echo $i | cat; done | tail -1", "10"],
  ["the reader leaves an endless writer", "yes | head -2", "y\ny"],
  ["... which is the shell itself", "while :; do echo x; done | head -1", "x"],
  ["... after a while", "yes | (sleep 0.5; head -1)", "y"],
  ["more than a pipe holds", "yes | head -100000 | wc -l", "100000"],
  ["head of a long list", "seq 1 200000 | head -1", "1"],
  ["reading without input", "cat; echo e", "e"],
  // Each program has its own numbers for what's open, and gets the lowest free
  ["a pipeline in the background", "echo 1 | cat & wait", "1"],
  ["... with errors", "(echo a; cat /tmp/none; echo b) 2>&1 | cat & wait", "a\ncat: /tmp/none: No such file or directory\nb"],
  ["... of three programs, twice", "seq 3 | sort -r | head -1 & (seq 5 | tail -1) & wait", "3\n5"],
  ["... in a loop", "for i in 1 2 3; do (sleep 0.0$i; echo $i) | cat & done; wait", "1\n2\n3"],
  ["a background job's input is empty", "echo no | (cat & wait); echo e", "e"],
  ["files opened in a subshell", "exec 5> /tmp/f5; (exec 6> /tmp/f6; echo a >&5; echo b >&6; exec 5>&-; echo c >&6); echo d >&5; cat /tmp/f5 /tmp/f6", "a\nd\nb\nc"],
  ["a closed number stays closed", "(exec 7> /tmp/f7; sleep 0.2) & exec 7> /tmp/f8; exec 7>&-; (echo x >&7) 2>/dev/null; echo $?; wait; cat /tmp/f7 /tmp/f8", "2"],
  ["a subshell reads a directory", "mkdir -p /tmp/dir/a /tmp/dir/b; (cd /tmp/dir; ls | sort -r; find . -type d | wc -l) | cat & wait", "b\na\n3"],
  // many programs
  ["150 programs at once", "for i in $(seq 150); do sleep 0.2 & done; wait; echo $?", "0"],
  ["scripts in scripts, 60 deep", "echo 'if [ $1 = 0 ]; then echo end; else sh /tmp/deep $(($1 - 1)); fi; exit $(($1 % 7))' > /tmp/deep; sh /tmp/deep 60; echo $?", "end\n4"],
  ["a script that keeps starting itself", "echo 'sh /tmp/self' > /tmp/self; sh /tmp/self; echo $?; echo on | cat", "/tmp/self: 1: Cannot fork\n2\non"],
  ["a function that keeps forking", "f() { (f); }; f; echo $?; echo on | cat", "/bin/sh: 1: Cannot fork\n2\non"],
  // signals
  ["kill a job", "sleep 30 & kill $!; wait $! 2>/dev/null; echo $?", "143"],
  ["kill -9 a job", "sleep 30 & kill -9 $!; wait $! 2>/dev/null; echo $?", "137"],
  ["kill a job that only computes", "(while :; do :; done) & kill $!; wait $! 2>/dev/null; echo $?", "143"],
  ["a job handles the signal", "(trap 'echo t; exit 3' TERM; while :; do sleep 0.05; done) & sleep 0.2; kill $!; wait $!; echo $?", "t\n3"],
  ["the shell handles its own", "trap 'echo got' TERM; kill -TERM $$; echo after", "got\nafter"],
  ["an ignored signal stays ignored after exec", "(trap '' TERM; sh -c 'kill $$; echo kept')", "kept"],
  ["no such process", "kill -0 99999 2>/dev/null; echo $?", "1"],
  ["timeout ends a sleeper", "timeout 1 sleep 20; echo $?", "124"],
  ["timeout ends a program that only computes", "timeout 1 sh -c 'while :; do :; done'; echo $?", "124"],
  ["timeout passes the status on", "timeout 5 sh -c 'exit 7'; echo $?", "7"],
  ["timeout -s KILL", "timeout -s KILL 1 sleep 9; echo $?", "137"],
  // what belongs to one program only
  ["cd in a subshell", "mkdir -p /tmp/w/a; cd /tmp/w; (cd a; /bin/pwd); /bin/pwd", "/tmp/w/a\n/tmp/w"],
  ["cd in a job", "cd /tmp; (cd /; sleep 0.2) & sleep 0.1; /bin/pwd; wait", "/tmp"],
  ["umask in a subshell", "umask 077; (umask 0); touch /tmp/u; stat -c %a /tmp/u", "600"],
  ["/dev/fd", "echo hi > /tmp/fd; cat /dev/fd/3 3< /tmp/fd; echo there | cat /dev/stdin", "hi\nthere"],
  // what a mistake looks like
  ["a syntax error is reported", "if true; then echo x", '/bin/sh: 1: Syntax error: end of file unexpected (expecting "fi")'],
  ["/dev/zero", "head -c 3 /dev/zero | od -An -tx1", " 00 00 00"],
  ["new files have the usual permissions", "touch /tmp/perm; stat -c %a /tmp/perm", "644"],
  // memory of forked programs
  ["a fork sees data its parent never touched", "timeout 1 yes > /tmp/yes; echo $?; head -1 /tmp/yes; rm /tmp/yes", "124\ny"],
  ["a program outlives its parent", "sh -c '(sleep 0.3; echo late; /bin/echo later) & echo x'; sleep 1; echo end", "x\nlate\nlater\nend"],
];

const STOPS = [
  ["a command that only computes", "echo x; while :; do :; done"],
  ["a sleeping command", "echo x; sleep 60"],
  ["a pipeline", "echo x; yes | cat > /dev/null"],
  ["a program waiting for an HTTP answer", "echo x; wget -O - http://never.vm/never"],
];

let failures = 0;
const check = (name, got, want) => {
  if (got === want) console.log(`  ✓ ${name}`);
  else { failures++; console.log(`  ✗ ${name}  — want ${JSON.stringify(want)}, got ${JSON.stringify(got).slice(0, 200)}`); }
};
const browser = await chromium.launch(process.env.CHROME_PATH ? { executablePath: process.env.CHROME_PATH } : {});
async function boot() {
  const page = await (await browser.newContext()).newPage();
  await page.goto(`http://localhost:${PORT}/test/contract.html`);
  await page.waitForFunction(() => window.__startVM !== undefined, { timeout: 15000 });
  await page.evaluate(() => window.__startVM({ baseEtag: "processes", cdnBase: "/dist", workerUrl: "/src/vm-worker.js", vmRoutes: { "never.vm": "/" } }));
  await page.waitForFunction(() => window.vm && window.vm.isReady === true, { timeout: 45000 });
  return page;
}
try {
  for (let i = 0; i < 40; i++) {
    try { if ((await fetch(`http://localhost:${PORT}/test/contract.html`)).ok) break; } catch { /* not up yet */ }
    await new Promise((r) => setTimeout(r, 250));
  }
  const pages = await Promise.all(Array.from({ length: PAGES }, boot));
  const queue = [...CASES];
  await Promise.all(pages.map(async (page) => {
    for (let c; (c = queue.shift());) {
      check(c[0], (await page.evaluate(([cmd, t]) => window.vm.execute(cmd, t).catch((e) => "ERR " + e.message), [c[1], LIMIT])).trimEnd(), c[2]);
    }
  }));

  const [page, soak] = pages;
  await page.evaluate(() => window.vm.execute("echo keep > $HOME/k; echo keep > /tmp/k"));
  await page.evaluate(() => window.registerVmEndpoint("/never", () => new Promise(() => {})));
  for (const [name, cmd] of STOPS) {
    const r = await page.evaluate(async (c) => {
      const run = window.vm.run(c, 60000);
      await new Promise((r) => setTimeout(r, 500));
      const t = performance.now();
      const was = await window.vm.stop();
      return { was, ms: performance.now() - t, output: (await run).output };
    }, cmd);
    check(`stop() ends ${name}`, r.was && r.ms < 2000 ? r.output : r, "x\n[stopped]");
  }
  check("the time limit ends a command", await page.evaluate(() => window.vm.execute("echo x; while :; do :; done", 1000)), "x\n[stopped: it ran longer than 1s]");
  check("files are still there", await page.evaluate(() => window.vm.execute("cat $HOME/k /tmp/k")), "keep\nkeep");
  check("stop() with nothing running", await page.evaluate(() => window.vm.stop()), false);

  const mb = async () => (await page.evaluate(() => window.vm._stat())).heapBytes / 1048576;
  const mb0 = await mb();
  await page.evaluate(() => window.vm.execute("for i in $(seq 60); do sleep 0.3 & done; wait"));
  const grew = (await mb()) - mb0;
  check(`60 programs at once take ${Math.round(grew)} MB`, grew < 150, true);

  // Nothing may stay open. There are only so many descriptors per session.
  const openFiles = () => page.workers()[0].evaluate(() => FS.streams.filter(Boolean).length);
  const run20 = () => page.evaluate(async () => {
    for (let i = 0; i < 20; i++) await window.vm.execute("seq 1 50 | sort | head -2 | cat > /dev/null; exec 5< /etc/hosts; x=$(echo a | cat); sleep 9 | cat & true");
  });
  await run20();
  const open1 = await openFiles();
  await run20();
  check("commands leave no files open", (await openFiles()) - open1, 0);

  // Programs that ended, or were left behind, must give their memory back.
  const heap = await soak.evaluate(async () => {
    const at = [];
    for (let k = 0; k < 3; k++) {
      for (let i = 0; i < 8; i++) await window.vm.execute("for i in 1 2 3 4 5 6 7 8 9 10; do echo $i | cat | cat > /dev/null; done; sleep 9 & (sleep 9) & true");
      at.push((await window.vm._stat()).heapBytes / 1048576);
    }
    return at;
  });
  check(`memory settles (${heap.map(Math.round).join(", ")} MB)`, heap[2] - heap[0] < 32, true);
} catch (e) { failures++; console.log("[fatal]", (e && e.message) || e); }
finally { await browser.close(); cleanup(); }
console.log(failures === 0 ? "\nALL PASSED" : `\n${failures} FAILED`);
process.exit(failures === 0 ? 0 : 1);
