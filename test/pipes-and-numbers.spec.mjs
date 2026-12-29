// Two things guest programs rely on, checked with the reference tools:
//
//   pipes    they are temp files inside the emulator, but must not look like
//            files: tail probes stdin with lseek() and reads nothing if it works
//   numbers  musl's printf uses x87 long doubles, so a wrong x87 or SSE result
//            shows up as 1.09999 instead of 1.1
//
//   bun test/pipes-and-numbers.spec.mjs
//
// Exit code 0 = all assertions passed.
import { chromium } from "playwright";
import { spawn } from "child_process";
import { fileURLToPath } from "url";
import { dirname, resolve } from "path";

const ROOT = resolve(dirname(fileURLToPath(import.meta.url)), "..");
const PORT = 8775;
const server = spawn(process.env.PYTHON || "python3", ["-m", "http.server", String(PORT)], { cwd: ROOT, stdio: "ignore" });
const cleanup = () => { try { server.kill(); } catch {} };
process.on("exit", cleanup);

const CASES = [
  ["sort | tail", "printf '3\\n1\\n2\\n' | sort | tail -1", "3"],
  ["sed | tail", "printf '1\\n2\\n3\\n' | sed 's/1/9/' | tail -1", "3"],
  ["sort FILE | tail", "printf '3\\n1\\n2\\n' > /tmp/t; sort /tmp/t | tail -1", "3"],
  ["tail -c from a pipe", "echo abcdef | cat | tail -c 3", "ef"],
  ["tail of more than one buffer", "seq 1 5000 | tail -2", "4999\n5000"],
  ["tail FILE", "tail -2 /tmp/t", "1\n2"],
  ["head closes the pipe early", "seq 1 5000 | head -2", "1\n2"],
  ["seq with a fraction", "seq 0.1 0.1 0.5", "0.1\n0.2\n0.3\n0.4\n0.5"],
  ["printf %g", "printf '%g %g %g\\n' 1.1 0.05 1234.5678", "1.1 0.05 1234.57"],
  ["printf rounds correctly", "printf '%.1f %.2f\\n' 98.65 0.7", "98.7 0.70"],
  ["awk decimals", "awk 'BEGIN{print 1.1, 0.1+0.2, 1234.5678}'", "1.1 0.3 1234.57"],
  ["tr", "echo Hello | tr a-z A-Z", "HELLO"],
  ["diff", "printf 'a\\n' > /tmp/a; printf 'b\\n' > /tmp/b; diff -q /tmp/a /tmp/b", "Files /tmp/a and /tmp/b differ"],
  ["gzip | gunzip", "echo packed | gzip | gunzip", "packed"],
];

let failures = 0;
const browser = await chromium.launch(process.env.CHROME_PATH ? { executablePath: process.env.CHROME_PATH } : {});
try {
  for (let i = 0; i < 40; i++) {
    try { if ((await fetch(`http://localhost:${PORT}/test/contract.html`)).ok) break; } catch { /* not up yet */ }
    await new Promise((r) => setTimeout(r, 250));
  }
  const page = await browser.newPage();
  await page.goto(`http://localhost:${PORT}/test/contract.html`);
  await page.waitForFunction(() => window.__startVM !== undefined, { timeout: 15000 });
  await page.evaluate(() => window.__startVM({ baseEtag: "pipes-numbers", cdnBase: "/dist", workerUrl: "/src/vm-worker.js" }));
  await page.waitForFunction(() => window.vm && window.vm.isReady === true, { timeout: 45000 });
  for (const [name, cmd, want] of CASES) {
    const got = (await page.evaluate((c) => window.vm.execute(c, 20000).catch((e) => "ERR " + e.message), cmd)).trimEnd();
    if (got === want) console.log(`  ✓ ${name}`);
    else { failures++; console.log(`  ✗ ${name}  — want ${JSON.stringify(want)}, got ${JSON.stringify(got).slice(0, 200)}`); }
  }
} catch (e) { failures++; console.log("[fatal]", (e && e.message) || e); }
finally { await browser.close(); cleanup(); }
console.log(failures === 0 ? "\nALL PASSED" : `\n${failures} FAILED`);
process.exit(failures === 0 ? 0 : 1);
