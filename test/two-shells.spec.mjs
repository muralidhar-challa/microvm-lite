// A bundle with `shell: true` holds a second shell, for commands that use bash's
// own syntax. The reference build has no bash, so this puts another copy of dash
// there: what's tested is which of the two gets the command.
//
//   bun test/two-shells.spec.mjs
//
// Exit code 0 = all assertions passed.
import { chromium } from "playwright";
import { spawn } from "child_process";
import { fileURLToPath } from "url";
import { dirname, resolve } from "path";

const ROOT = resolve(dirname(fileURLToPath(import.meta.url)), "..");
const PORT = 8777;
const server = spawn(process.env.PYTHON || "python3", ["-m", "http.server", String(PORT)], { cwd: ROOT, stdio: "ignore" });
const cleanup = () => { try { server.kill(); } catch {} };
process.on("exit", cleanup);

// The command line ends up in the shell's own arguments, so `: ` in front makes
// it harmless and $0 says who got it.
const SH = [
  "ls | sort | head -2", "x=1; echo ${x:-2} ${x%a} ${#x} $((x+1))", "for i in 1 2; do echo $i; done", "[ a = b ] || echo no",
  "awk '{a[$1]+=$2} END{for(k in a) print k, a[k]}'", "jq -c '[.a|group_by(.b)[]|{c:.[0].d}]'", 'echo "a{1,3} == b"', "echo 'x=(1 2) [[ a ]]'",
  "echo time to source the function", "cat > /tmp/f <<EOF\n{\"a\": 1, \"b\": 2}\nEOF", "cmd > /dev/null 2>&1 &", "find . -name '*.txt' -exec cat {} +",
];
const BASH = [
  "[[ a == b ]]", "((x=1))", "for ((i=0;i<3;i++)); do :; done", "a=(1 2)", "a+=(3)", "echo ${a[1]}", "echo ${x^^}", "echo ${x:1:2}", "echo ${x/a/b}",
  "echo {1..3}", "cp f.{txt,bak}", "cat <<< x", "diff <(a) <(b)", "a |& b", "a &> f", "echo $'a\\tb'", "echo -e a", "declare -A m", "source f",
  "echo $((i++))", "echo $((2**8))", "set -o pipefail; a | b", "echo ${PIPESTATUS[0]}", "mapfile -t l < f", "if [[ a ]]; then b; fi", "x=$(( 1 )); y+=2",
  "printf '%q' a", "read -ra p", "[ a == b ]", "function f { :; }", "let x=1",
];

let failures = 0;
const check = (name, got, want) => {
  if (got === want) console.log(`  ✓ ${name}`);
  else { failures++; console.log(`  ✗ ${name}  — got ${JSON.stringify(got)}, want ${JSON.stringify(want)}`); }
};
await new Promise((r) => setTimeout(r, 1000));
const browser = await chromium.launch(process.env.CHROME_PATH ? { executablePath: process.env.CHROME_PATH } : {});
try {
  const page = await browser.newPage();
  await page.route("**/dist/manifest.json", async (route) => {
    const m = await (await route.fetch()).json();
    const dash = m.bundles.base.files.find((f) => f.dest === "/bin/dash");
    dash.applets = ["sh"];
    m.bundles.bash = { tier: "lazy", shell: true, files: [{ ...dash, dest: "/bin/bash", applets: undefined }] };
    await route.fulfill({ json: m });
  });
  await page.goto(`http://localhost:${PORT}/test/contract.html`);
  await page.evaluate(async () => {
    const { startVM } = await import("/dist/vm-host.js");
    startVM({ cdnBase: "/dist", workerUrl: "/dist/vm-worker.js", baseEtag: "two-shells" });
  });
  await page.waitForFunction(() => window.vm && window.vm.isReady === true, null, { timeout: 60000 });
  const shell = (c) => page.evaluate((c) => window.vm.execute("echo $0; exit\n" + c), c);
  for (const c of SH) check(`sh: ${c}`, await shell(c), "/bin/sh");
  for (const c of BASH) check(`bash: ${c}`, await shell(c), "/bin/bash");
  check("a script can name it", await page.evaluate(() => window.vm.execute("printf '#!/bin/bash\\necho $1\\n' > /tmp/s; chmod +x /tmp/s; /tmp/s ok")), "ok");
} catch (e) { failures++; console.log("[fatal]", (e && e.message) || e); }
finally { await browser.close(); cleanup(); }
console.log(failures === 0 ? "\nALL PASSED" : `\n${failures} FAILED`);
process.exit(failures === 0 ? 0 : 1);
