// Programs that also exist as WebAssembly (native/). They have to behave like
// the x86 ones in every way but speed: waiting, being stopped, and what they
// print. So everything runs with and without them, and is compared.
//
//   bun test/native.spec.mjs
//
// Exit code 0 = all assertions passed.
import { chromium } from "playwright";
import { spawn } from "child_process";
import { fileURLToPath } from "url";
import { dirname, resolve } from "path";

const ROOT = resolve(dirname(fileURLToPath(import.meta.url)), "..");
const PORT = 8778;
const server = spawn(process.env.PYTHON || "python3", ["-m", "http.server", String(PORT)], { cwd: ROOT, stdio: "ignore" });
const cleanup = () => { try { server.kill(); } catch {} };
process.on("exit", cleanup);

const SETUP = `rm -rf /tmp/n; mkdir -p /tmp/n; cd /tmp/n; printf 'id,name,qty\\n1,pump,5\\n2,valve,12\\n3,pump,7\\n' > a.csv; printf 'b\\na\\nc\\na\\n' > l; seq 1 100 > n\n`;
const SAME = [
  "sort l; sort -u l; sort -rn n | head -3; sort -t, -k2,2 -k3,3nr a.csv; sort -o m l; cat m", "uniq -c l; sort l | uniq -d",
  "cut -d, -f1,3 a.csv; cut -c2-4 a.csv", "echo hello | tr a-z A-Z; tr -d '\\n' < l; echo aab | tr -s a", "wc n l; wc -c < n; echo é | wc -m",
  "grep -n pump a.csv; grep -vc pump a.csv; grep -oE '[0-9]+' a.csv; grep -q zz a.csv; echo $?; grep x nofile; echo $?",
  "sed -n 2p a.csv; sed 's/pump/X/g' a.csv; sed -E 's/([a-z]+),([0-9]+)/\\2-\\1/' a.csv; sed -i 's/pump/P/' a.csv; cat a.csv; ls",
  "seq 3; seq -w 8 11; seq 1 0.5 2; seq 5 -2 1", "paste l l; paste -sd+ l; nl l; tac l; rev a.csv", "sort l > s; comm l s; cmp l s; diff -q l s; echo $?; diff -u l s | tail -n +3",
  "od -c l; xxd l; echo 6869 | xxd -r -p; base64 a.csv | base64 -d; md5sum l; sha256sum l; cksum l; factor 360", "gzip -c n | gunzip | md5sum; gzip n; ls; zcat n.gz | tail -1",
  "head -c 5 n; tail -2 n; tail -n +99 n; head -1 l a.csv; cat -n l; cat - < l", "fold -w3 a.csv; echo 'a b c d' | fmt -w 4; printf 'a\\tb\\n' | expand",
  "(sleep 0.2; echo late) | sort; (echo 1; sleep 0.1; echo 0) | sort -n", "yes | head -100000 | wc -l; seq 1 200000 | tail -1", "sort nofile; echo $?; sort --what; echo $?",
  "mkdir d; cd d; echo here > f; (cd /; cat etc/hosts | wc -l); cat f", "cat l 3>&1 >&2 2>&3 | sort; cat nofile 2>&1 | sort", "umask 077; sort -o p l; stat -c %a p",
  "for i in 1 2 3; do echo $i | sort; done; x=$(echo z | sort); echo $x", "sort < /dev/null; echo end | sort | sort | sort | sort",
];
const ENDS = ["yes | sort | tail -1", "yes | grep zzz", "seq 1 inf | md5sum", "sleep 60 | sort", "sort < /dev/zero"];

let failures = 0;
const check = (name, ok, got) => {
  if (ok) console.log(`  ✓ ${name}`);
  else { failures++; console.log(`  ✗ ${name}  — got ${JSON.stringify(got).slice(0, 600)}`); }
};
await new Promise((r) => setTimeout(r, 1000));
const browser = await chromium.launch(process.env.CHROME_PATH ? { executablePath: process.env.CHROME_PATH } : {});
async function boot(native) {
  const page = await (await browser.newContext()).newPage();
  page.on("console", (m) => { if (/native/.test(m.text())) check("no complaints", false, m.text()); });
  await page.route("**/dist/manifest.json", async (route) => {
    const m = await (await route.fetch()).json();
    if (!native) for (const f of m.bundles.base.files) delete f.native;
    await route.fulfill({ json: m });
  });
  const loaded = native && page.waitForResponse((r) => r.url().endsWith("toybox.wasm"));
  await page.goto(`http://localhost:${PORT}/test/contract.html`);
  await page.waitForFunction(() => window.__startVM !== undefined, { timeout: 15000 });
  await page.evaluate((n) => window.__startVM({ baseEtag: "native" + n, cdnBase: "/dist", workerUrl: "/src/vm-worker.js", vmRoutes: { "never.vm": "/" } }), native);
  await page.waitForFunction(() => window.vm && window.vm.isReady === true, { timeout: 45000 });
  await loaded;
  await page.waitForTimeout(1000);
  return page;
}
const run = (page, c, t = 20000) => page.evaluate(([c, t]) => window.vm.execute(c, t).catch((e) => "ERR " + e.message), [c, t]);
try {
  const [x86, wasm] = await Promise.all([boot(false), boot(true)]);
  const all = (page) => SAME.reduce(async (p, c) => [...await p, await run(page, SETUP + c)], []);
  const [want, got] = await Promise.all([all(x86), all(wasm)]);
  SAME.forEach((c, i) => check(c.slice(0, 60), got[i] === want[i] && !/fault/.test(got[i]), { got: got[i], want: want[i] }));

  // Otherwise the above would pass without any of it being used.
  const time = async (page) => { const t = Date.now(); await run(page, "seq 1 20000 | sort -rn | md5sum"); return Date.now() - t; };
  const [slow, fast] = [await time(x86), await time(wasm)];
  check(`they are used (${slow} ms → ${fast} ms)`, fast * 3 < slow, [slow, fast]);

  for (const c of ENDS) {
    const r = await wasm.evaluate(async (c) => {
      const r = window.vm.execute("echo go; " + c, 60000);
      await new Promise((ok) => setTimeout(ok, 700));
      const t = performance.now();
      await window.vm.stop();
      return [await r, performance.now() - t < 1500, await window.vm.execute("echo fine | sort")];
    }, c);
    check(`stop: ${c}`, r[0] === "go\n[stopped]" && r[1] && r[2] === "fine", r);
  }
  check("timeout", await run(wasm, "timeout 1 sort < /dev/zero; echo $?") === "124");
  check("kill", await run(wasm, "sort < /dev/zero & sleep 0.2; kill $!; wait $! 2>/dev/null; echo $?") === "143");
  const many = await wasm.evaluate(async () => {
    let bad = 0; const at = [];
    for (let k = 0; k < 3; k++) {
      for (let i = 0; i < 60; i++) if (await window.vm.execute("seq 1 50 | sort -n | grep 5 | wc -l") !== "6") bad++;
      at.push((await window.vm._stat()).heapBytes / 1048576);
    }
    return [bad, at];
  });
  check(`180 pipelines, ${many[1].map(Math.round).join(", ")} MB`, many[0] === 0 && many[1][2] - many[1][1] < 32, many);
} catch (e) { failures++; console.log("[fatal]", (e && e.message) || e); }
finally { await browser.close(); cleanup(); }
console.log(failures === 0 ? "\nALL PASSED" : `\n${failures} FAILED`);
process.exit(failures === 0 ? 0 : 1);
