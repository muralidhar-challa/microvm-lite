// What scripts written for GNU's tools expect of ours: grep -P, dates in words,
// column, join, tree, bc and so on (blink/toybox.patch). The answers are those of
// GNU's tools. Everything runs twice: as x86 programs, and with the WebAssembly
// ones.
//
//   bun test/tools.spec.mjs
//
// Exit code 0 = all assertions passed.
import { chromium } from "playwright";
import { spawn } from "child_process";
import { fileURLToPath } from "url";
import { dirname, resolve } from "path";

const ROOT = resolve(dirname(fileURLToPath(import.meta.url)), "..");
const PORT = 8781;
const server = spawn(process.env.PYTHON || "python3", ["-m", "http.server", String(PORT)], { cwd: ROOT, stdio: "ignore" });
const cleanup = () => { try { server.kill(); } catch {} };
process.on("exit", cleanup);

const SETUP = String.raw`rm -rf /tmp/g; mkdir -p /tmp/g; cd /tmp/g; export TZ=UTC0; printf 'id,name,qty\n1,pump,5\n2,valve,12\n3,pump,7\n' > a.csv; printf 'b\na\nc\na\n' > l.txt`;
const CASES = [
  ["printf 'one two\\nthree\\n' | head -n -1", "one two"],
  ["seq 10 | head -n -3 | tail -1", "7"],
  ["printf 'a\\nb\\nc' | head -n -1", "a\nb"],
  ["head -n -0 l.txt | wc -l", "4"],
  ["head -n -9 l.txt | wc -l", "0"],
  ["grep --color=never -v pump a.csv", "id,name,qty\n2,valve,12"],
  ["grep -oP '\\d+' a.csv | head -2", "1\n5"],
  ["grep -oP '(?<=,)\\d+$' a.csv", "5\n12\n7"],
  ["grep -P '^\\d,p' a.csv", "1,pump,5\n3,pump,7"],
  ["grep -cP 'pump|valve' a.csv", "3"],
  ["grep -oP 'name\\K,qty' a.csv", ",qty"],
  ["grep -nP '\\bvalve\\b' a.csv", "3:2,valve,12"],
  ["echo '{\"id\": 42, \"n\": \"x\"}' | grep -oP '\"id\":\\s*\\K\\d+'", "42"],
  ["grep -P 'a(' a.csv 2>/dev/null; echo $?", "2"],
  ["grep -vP 'pump' a.csv", "id,name,qty\n2,valve,12"],
  ["echo \"foobar foo\" | grep -owP 'foo'", "foo"],
  ["echo \"abc\" | grep -xP 'a|abc'", "abc"],
  ["sed 's/\\bpump\\b/X/' a.csv", "id,name,qty\n1,X,5\n2,valve,12\n3,X,7"],
  ["sed 's/.*/\\U&/' l.txt", "B\nA\nC\nA"],
  ["sed 's/pump/\\U&\\E-x/' a.csv | head -2", "id,name,qty\n1,PUMP-x,5"],
  ["echo \"Hello World\" | sed 's/\\(Hello\\) \\(World\\)/\\L\\2 \\U\\1/'", "world HELLO"],
  ["echo 'a\\Ub' | sed 's/a/\\\\U/'", "\\U\\Ub"],
  ["echo \"a.b.c\" | sed 's/\\./\\n/g'", "a\nb\nc"],
  ["echo aXbX | sed 's/x/-/Ig'", "a-b-"],
  ["echo \"one  two\" | sed -E 's/\\s+/ /g'", "one two"],
  ["echo abcd | sed 's/\\(b\\)\\(c\\)/\\2\\1/'", "acbd"],
  ["xargs -I{} echo \"<{}>\" < l.txt", "<b>\n<a>\n<c>\n<a>"],
  ["printf 'a b\\nc\\n' | xargs -I% echo \"%-%\"", "a b-a b\nc-c"],
  ["printf 'a b c d' | xargs -n2 echo", "a b\nc d"],
  ["printf 'a,b,c' | xargs -d, -n1 echo", "a\nb\nc"],
  ["printf 'a\\nb\\nc\\n' | xargs -L2 echo", "a b\nc"],
  ["printf '\"x y\" z\\n' | xargs -n1 echo", "x y\nz"],
  ["printf \"it\\\\\\\\'s ok\\n\" | xargs echo", "it's ok"],
  ["printf 'x\\0y z\\0' | xargs -0 -n1 echo", "x\ny z"],
  ["echo a b | xargs -t echo 2>&1", "echo a b\na b"],
  ["printf 'f1\\nf2\\n' | xargs -I F sh -c 'echo F; echo done F'", "f1\ndone f1\nf2\ndone f2"],
  ["printf '' | xargs echo hi", "hi"],
  ["printf '' | xargs -r echo hi", ""],
  ["printf 'a\\n\\n b \\n' | xargs -I{} echo \"[{}]\"", "[a]\n[b ]"],
  ["printf 'a b\\n' | xargs -d '\\n' -I{} echo \"[{}]\"", "[a b]"],
  ["date -u -d '2026-01-15 +1 day' +%F", "2026-01-16"],
  ["date -u -d '2026-01-31 +1 month' +%F", "2026-03-03"],
  ["date -u -d '2026-03-01 -1 day' +%F", "2026-02-28"],
  ["date -u -d '15 Jan 2026' +%F", "2026-01-15"],
  ["date -u -d 'January 15, 2026' +%F", "2026-01-15"],
  ["date -u -d 'Jan 15 2026 3:04 PM' '+%F %T'", "2026-01-15 15:04:00"],
  ["date -u -d '1/15/2026' +%F", "2026-01-15"],
  ["date -u -d '2026-01-15 10:30' +%s", "1768473000"],
  ["date -u -d '2026-01-15T10:30:00Z' +%s", "1768473000"],
  ["date -u -d '2026-01-15 10:30:00 +0530' +%s", "1768453200"],
  ["date -u -d '2026-01-15 10:30 +0530 + 2 hours' +%s", "1768460400"],
  ["date -u -d '@86400' +%F", "1970-01-02"],
  ["date -u -d '20260115' +%F", "2026-01-15"],
  ["date -u -d '2026-01-15 3 days ago' +%F", "2026-01-12"],
  ["date -u -d '2026-01-15 2 weeks ago 1 day' +%F", "2026-01-02"],
  ["date -u -d '2026-02-30' +%F 2>/dev/null; echo $?", "1"],
  ["date -u -d '2026-01-15 next month' +%F", "2026-02-15"],
  ["date -u -d '2026-01-15 last year' +%F", "2025-01-15"],
  ["date -u -d 'friday' +%u", "5"],
  ["[ $(date -u -d 'next friday' +%s) -gt $(date -u +%s) ] && echo y", "y"],
  ["[ $(date -u -d 'last monday' +%s) -lt $(date -u +%s) ] && echo y", "y"],
  ["date -u -d '2026-01-15 +90 minutes' '+%F %T'", "2026-01-15 01:30:00"],
  ["date -u -d '1 Mar 2026 - 1 day' +%F", "2026-02-28"],
  ["date -u -d '2024-02-29 +1 year' +%F", "2025-03-01"],
  ["date -u -d 'today' +%F | wc -c", "11"],
  ["column -t -s, a.csv", "id  name   qty\n1   pump   5\n2   valve  12\n3   pump   7"],
  ["printf 'a b ccc\\ndddd e f\\n' | column -t", "a     b  ccc\ndddd  e  f"],
  ["printf 'a,,c\\nd,e,f\\n' | column -t -s,", "a     c\nd  e  f"],
  ["printf 'a|b\\nccc|d\\n' | column -t -s'|' -o ' | '", "a   | b\nccc | d"],
  ["printf '1 a\\n2 b\\n4 d\\n' > j1; printf '1 x\\n3 y\\n4 z\\n' > j2; join j1 j2", "1 a x\n4 d z"],
  ["printf '1 a\\n2 b\\n4 d\\n' > j1; printf '1 x\\n3 y\\n4 z\\n' > j2; join -a1 j1 j2", "1 a x\n2 b\n4 d z"],
  ["printf '1 a\\n2 b\\n4 d\\n' > j1; printf '1 x\\n3 y\\n4 z\\n' > j2; join -a1 -a2 -e- -o 0,1.2,2.2 j1 j2", "1 a x\n2 b -\n3 - y\n4 d z"],
  ["printf '1 a\\n2 b\\n4 d\\n' > j1; printf '1 x\\n3 y\\n4 z\\n' > j2; join -v1 j1 j2", "2 b"],
  ["printf '1 a\\n2 b\\n4 d\\n' > j1; printf '1 x\\n3 y\\n4 z\\n' > j2; join -a1 -a2 -o auto -e NA j1 j2", "1 a x\n2 b NA\n3 NA y\n4 d z"],
  ["printf 'k 1\\nk 2\\n' > k1; printf 'k a\\nk b\\n' > k2; join k1 k2", "k 1 a\nk 1 b\nk 2 a\nk 2 b"],
  ["expr 3 + 4", "7"],
  ["expr 7 / 2", "3"],
  ["expr length hello", "5"],
  ["expr substr hello 2 3", "ell"],
  ["expr abc : 'a\\(.\\)c'", "b"],
  ["expr 5 '>' 3", "1"],
  ["expr 3 '*' '(' 2 + 1 ')'", "9"],
  ["expr 0; echo $?", "0\n1"],
  ["expr index hello lo", "3"],
  ["expr match hello 'h.*l'", "4"],
  ["expr length \"a b\" + 1", "4"],
  ["expr substr héllo 2 1", "é"],
  ["expr 10000000000 '>' 1", "1"],
  ["expr a = a", "1"],
  ["expr a '<' b", "1"],
  ["expr '' \\| x", "x"],
  ["date -u -d '2026-02-28 +1 day' +%F", "2026-03-01"],
  ["date -u -d 'mon' +%u", "1"],
  ["date -u -d 'Dec 25' +%m-%d", "12-25"],
  ["date -u -d '2026-01-15 noon' +%T 2>/dev/null; echo $?", "1"],
  ["echo '1.5+2.25' | bc", "3.75"],
  ["echo 'scale=2; 10/3' | bc", "3.33"],
  ["echo '2^100' | bc", "1267650600228229401496703205376"],
  ["echo 'ibase=16; FF' | bc", "255"],
  ["echo 'e(1)' | bc -l | cut -c1-8", "2.718281"],
  ["printf 'hello world 12345' | hexdump -C", "00000000  68 65 6c 6c 6f 20 77 6f  72 6c 64 20 31 32 33 34  |hello world 1234|\n00000010  35                                                |5|\n00000011"],
  ["head -c 64 /dev/zero | hexdump -C", "00000000  00 00 00 00 00 00 00 00  00 00 00 00 00 00 00 00  |................|\n*\n00000040"],
  ["printf abc | hexdump", "0000000 6261 0063\n0000003"],
  ["mkdir -p t/a t/b; echo > t/a/f; echo > t/.h; tree t", "t\n├── a\n│   └── f\n└── b\n\n2 directories, 1 file"],
  ["printf 'name,qty\\npump,5\\nlong valve,12\\n' | column -t -s, -R 2", "name        qty\npump          5\nlong valve   12"],
  ["seq 200000 | head -n -5 | tail -1", "199995"],
  ["seq 300000 | tail -n +2 | head -c -7 | tail -1", "299999"],
  ["seq 100000 | grep -cP '(?<!1)7$'", "9000"],
  ["echo aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaab | grep -P '(a+)+$'; echo $?", "grep: pattern takes too long to match\n2"],
  ["printf '1 a\\n' > x; printf '1 b\\n' > y; join x y; join -t, -o 2.1,1.1 x y", "1 a b"],
];

let failures = 0;
const browser = await chromium.launch(process.env.CHROME_PATH ? { executablePath: process.env.CHROME_PATH } : {});
try {
  for (let i = 0; i < 40; i++) {
    try { if ((await fetch(`http://localhost:${PORT}/test/contract.html`)).ok) break; } catch { /* not up yet */ }
    await new Promise((r) => setTimeout(r, 250));
  }
  // Three pages for each, to be done sooner. They start one by one: Python's
  // server refuses connections when many come at once.
  const pages = [];
  for (let n = 0; n < 6; n++) {
    const page = await (await browser.newContext()).newPage();
    if (n >= 3) await page.route("**/*.wasm", (r) => (/\/bin\//.test(r.request().url()) ? r.abort() : r.continue()));
    await page.goto(`http://localhost:${PORT}/test/contract.html`);
    await page.waitForFunction(() => window.__startVM !== undefined, null, { timeout: 15000 });
    await page.evaluate(() => window.__startVM({ baseEtag: "tools", cdnBase: "/dist", workerUrl: "/src/vm-worker.js" }));
    await page.waitForFunction(() => window.vm && window.vm.isReady === true, null, { timeout: 45000 });
    pages.push(page);
  }
  await pages[2].waitForTimeout(2000); // for the WebAssembly programs to load
  await Promise.all(pages.map(async (page, n) => {
    const native = n < 3, cases = CASES.filter((_, i) => i % 3 === n % 3);
    let ok = 0;
    for (const [cmd, want] of cases) {
      const got = (await page.evaluate((c) => window.vm.execute(c, 30000).catch((e) => "ERR " + e.message), SETUP + "\n" + cmd)).trimEnd();
      if (got === want) ok++;
      else { failures++; console.log(`  ✗ ${native ? "wasm" : "x86"}: ${cmd}  — want ${JSON.stringify(want)}, got ${JSON.stringify(got).slice(0, 200)}`); }
    }
    console.log(`  ✓ ${ok} of ${cases.length} as ${native ? "WebAssembly" : "x86"}`);
  }));
} catch (e) { failures++; console.log("[fatal]", (e && e.message) || e); }
finally { await browser.close(); cleanup(); }
console.log(failures === 0 ? "\nALL PASSED" : `\n${failures} FAILED`);
process.exit(failures === 0 ? 0 : 1);
