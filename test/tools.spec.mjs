// What scripts written for GNU's tools expect of ours: grep -P, dates in words,
// column, join, tree, bc, zip and so on (blink/toybox.patch). The answers are those of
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

// More options, with other files.
const SETUP2 = String.raw`rm -rf /tmp/g2; mkdir -p /tmp/g2/d; cd /tmp/g2; printf 'id,name,qty\n1,pump,5\n2,valve,12\n3,pump,7\n4,meter,3\n' > a.csv; printf 'b\na\nc\na\n' > l.txt; printf '{"a":[1,2,3],"b":{"c":"x"}}' > j.json; echo one > d/f1.txt; echo two > d/f2.log; printf 'id,name,qty\n1,pump,6\n2,valve,12\n4,meter,3\n5,new,1\n' > b.csv; seq 1 100 > n.txt; printf 'Error: x\nwarn: y\nerror: z\n' > log.txt; export TZ=UTC0`;
const MORE = [
  ["printf 'a 1.5\\nb 1.2\\nc 1.35\\n' | sort -k2n", "b 1.2\nc 1.35\na 1.5"],
  ["printf 'a,1.5\\nb,1.2\\nc,0.9\\n' | sort -t, -k2 -n", "c,0.9\nb,1.2\na,1.5"],
  ["printf 'a,1.5\\nb,1.2\\nc,0.9\\n' | sort -t, -k2,2nr", "a,1.5\nb,1.2\nc,0.9"],
  ["printf '1.5\\n1.2\\n1.2\\n' | sort -nu", "1.2\n1.5"],
  ["printf -- '-1.2\\n-1.5\\n-0.5\\n0.5\\n0\\n' | sort -n", "-1.5\n-1.2\n-0.5\n0\n0.5"],
  ["printf '10.5\\n10.25\\n9.75\\n' | sort -n", "9.75\n10.25\n10.5"],
  ["printf '0.015\\n0.0015\\n0.15\\n' | sort -n", "0.0015\n0.015\n0.15"],
  ["printf 'x 0.015\\ny 0.0015\\nz 0.15\\n' | sort -k2,2n", "y 0.0015\nx 0.015\nz 0.15"],
  ["printf 'x\\n3\\n\\n-2\\nabc\\n' | sort -n", "-2\n\nabc\nx\n3"],
  ["printf '12345678901234567890123\\n12345678901234567890122\\n5\\n' | sort -n", "5\n12345678901234567890122\n12345678901234567890123"],
  ["printf ' 5\\n3\\n+4\\n1e3\\n' | sort -n", "+4\n1e3\n3\n 5"],
  ["printf '2K\\n1M\\n500\\n3G\\n1.5K\\n10K\\n' | sort -h", "500\n1.5K\n2K\n10K\n1M\n3G"],
  ["printf 'a 2K\\nb 1M\\nc 1.5M\\n' | sort -k2,2hr", "c 1.5M\nb 1M\na 2K"],
  ["printf 'b\\na\\nB\\nA\\n' | sort -f", "A\na\nB\nb"],
  ["printf 'f 3\\nb 1\\nf 1\\n' | sort -k1,1 -k2,2nr", "b 1\nf 3\nf 1"],
  ["printf 'v1.10\\nv1.9\\nv1.2\\n' | sort -V", "v1.2\nv1.9\nv1.10"],
  ["printf 'Mar\\nJan\\nfeb\\n' | sort -M", "Jan\nfeb\nMar"],
  ["printf '3 a\\n1 b\\n2 c\\n' | sort --numeric-sort --reverse", "3 a\n2 c\n1 b"],
  ["printf 'a:3\\nb:1\\n' | sort --field-separator=: --key=2,2n", "b:1\na:3"],
  ["printf '1 b\\n1 a\\n' | sort -s -k1,1", "1 b\n1 a"],
  ["printf '1 b\\n1 a\\n' | sort -k1,1 -r", "1 b\n1 a"],
  ["printf '1 2\\n1 1\\n' | sort -k1,1nr -k2,2n", "1 1\n1 2"],
  ["printf 'a  b\\na c\\n' | sort -k2", "a  b\na c"],
  ["printf 'a  b\\na c\\n' | sort -k2b", "a  b\na c"],
  ["printf '3\\n1\\n' > o1; sort o1 -o o1; cat o1", "1\n3"],
  ["printf '1\\n3\\n' > o1; printf '2\\n4\\n' > o2; sort -m o1 o2", "1\n2\n3\n4"],
  ["printf 'a\\nb\\nc\\n' | sort -R | sort", "a\nb\nc"],
  ["printf 'b 1\\na 1\\nc 0\\n' | sort -k2,2n -u", "c 0\nb 1"],
  ["diff a.csv b.csv; echo $?", "2c2\n< 1,pump,5\n---\n> 1,pump,6\n4d3\n< 3,pump,7\n5a5\n> 5,new,1\n1"],
  ["diff b.csv a.csv", "2c2\n< 1,pump,6\n---\n> 1,pump,5\n3a4\n> 3,pump,7\n5d5\n< 5,new,1"],
  ["diff -u a.csv b.csv | tail -n +3", "@@ -1,5 +1,5 @@\n id,name,qty\n-1,pump,5\n+1,pump,6\n 2,valve,12\n-3,pump,7\n 4,meter,3\n+5,new,1"],
  ["diff a.csv a.csv; echo $?", "0"],
  ["diff l.txt /dev/null", "1,4d0\n< b\n< a\n< c\n< a"],
  ["diff /dev/null l.txt", "0a1,4\n> b\n> a\n> c\n> a"],
  ["diff -q a.csv b.csv", "Files a.csv and b.csv differ"],
  ["printf 'a\\nb' > e1; printf 'a\\nc\\n' > e2; diff e1 e2", "2c2\n< b\n\\ No newline at end of file\n---\n> c"],
  ["printf '1\\n2\\n3\\n4\\n5\\n6\\n7\\n8\\n9\\n' > s1; printf '0\\n1\\n2\\n4\\n5\\nX\\n7\\n8\\n9\\n10\\n' > s2; diff s1 s2", "0a1\n> 0\n3d3\n< 3\n6c6\n< 6\n---\n> X\n9a10\n> 10"],
  ["printf '1\\n2\\n3\\n4\\n' > s1; printf '0\\n1\\n2\\n4\\n5\\n' > s2; diff -U1 s1 s2 | tail -n +3; diff -T s1 s2", "@@ -1,4 +1,5 @@\n+0\n 1\n 2\n-3\n 4\n+5\n0a1\n>\t0\n3d3\n<\t3\n4a5\n>\t5"],
  ["mkdir -p p q; echo 1 > p/f; echo 2 > q/f; echo z > p/only; diff -r p q; echo $?", "diff -r p/f q/f\n1c1\n< 1\n---\n> 2\nOnly in p: only\n1"],
  ["mkdir -p p q; echo 1 > p/f; echo 2 > q/f; diff -r p q | grep -c '^diff'", "1"],
  ["numfmt --to=si 1500 12345678 999999 9999 999 0 1000 999500; numfmt --to=si -- -1500", "1.5K\n13M\n1.0M\n10K\n999\n0\n1.0K\n1.0M\n-1.5K"],
  ["numfmt --to=iec 1500 1023 1024 1048576 10000000 1099511627776", "1.5K\n1023\n1.0K\n1.0M\n9.6M\n1.0T"],
  ["numfmt --to=iec-i 1500 2048 --suffix=B", "1.5KiB\n2.0KiB"],
  ["numfmt --from=si 1.5K 2M 3; numfmt --from=iec 1K 1.5M; numfmt --from=auto 1K 1Ki; numfmt --from=iec-i 2Ki", "1500\n2000000\n3\n1024\n1572864\n1000\n1024\n2048"],
  ["echo \"a 1500 b\" | numfmt --field 2 --to=si", "a 1.5K b"],
  ["echo \"a    1500 b\" | numfmt --field 2 --to=si", "a    1.5K b"],
  ["printf 'n,size\\nx,2048\\ny,5000000\\n' | numfmt -d, --field=2 --to=iec --header", "n,size\nx,2.0K\ny,4.8M"],
  ["numfmt --format=%.2f 3.14159; numfmt --to=si --format='%.3f' 1234567; numfmt --format='[%10.1f]' 12.34; numfmt --format='%-8f|' 12; numfmt --format='%08.2f' 12.5", "3.15\n1.235M\n[      12.4]\n12      |\n00012.50"],
  ["numfmt --round=down --to=si 1999; numfmt --round=nearest --to=si 1249 1250; numfmt --round=up --to=si 1201", "1.9K\n1.2K\n1.3K\n1.3K"],
  ["numfmt --invalid=ignore abc 5 --to=si; echo $?", "abc\n5\n0"],
  ["numfmt --invalid=warn abc 1000 --to=si 2>/dev/null; echo $?", "abc\n1.0K\n0"],
  ["numfmt --padding=10 5; numfmt --padding=-10 5 | cat -A; numfmt --suffix=B 5; numfmt --to-unit=1000 12345; numfmt --from-unit=512 4", "         5\n5         $\n5B\n13\n2048"],
  ["numfmt --field=1,3 --to=si 1000\\ 2000\\ 3000; numfmt --field=- --to=si '1000 2000'", "1.0K 2000 3.0K\n1.0K 2.0K"],
  ["echo 'plain ascii' | iconv -f UTF-8 -t ASCII", "plain ascii"],
  ["echo 'café' | iconv -f UTF-8 -t ISO-8859-1 | od -An -tx1", " 63 61 66 e9 0a"],
  ["echo 'café' | iconv -f UTF-8 -t ASCII 2>/dev/null; echo \"rc $?\"", "cafrc 1"],
  ["echo 'a≥b' | iconv -c -f UTF-8 -t ASCII", "ab"],
  ["echo 'hé' | iconv -t UTF-16LE | od -An -tx1", " 68 00 e9 00 0a 00"],
  ["printf 'a\\n\\n\\nb\\tc\\n' | cat -A; printf 'a\\n\\n\\nb\\tc\\n' | cat -n; printf 'a\\n\\n\\nb\\n' | cat -b; printf 'a\\n\\n\\n\\nb\\n' | cat -s; cat -n a.csv l.txt; cat -ns l.txt", "a$\n$\n$\nb^Ic$\n     1\ta\n     2\t\n     3\t\n     4\tb\tc\n     1\ta\n\n\n     2\tb\na\n\nb\n     1\tid,name,qty\n     2\t1,pump,5\n     3\t2,valve,12\n     4\t3,pump,7\n     5\t4,meter,3\n     6\tb\n     7\ta\n     8\tc\n     9\ta\n     1\tb\n     2\ta\n     3\tc\n     4\ta"],
  ["printf 'é\\001\\200\\n' | cat -v; printf 'a\\tb\\n' | cat -T; printf 'a\\tb\\n' | cat -E; printf 'a\\tb\\n' | cat -e; printf 'a\\tb\\n' | cat -t", "M-CM-)^AM-^@\na^Ib\na\tb$\na\tb$\na^Ib"],
  ["printf 'a:1\\nb:2\\nc:3\\n' | cut -d: -f2 --complement; printf 'abcdef\\n' | cut -c2-3 --complement; printf 'a:b:c:d\\n' | cut -d: -f1,3 --complement; printf 'a b\\0c d\\0' | cut -z -d' ' -f2 | od -c | head -1", "a\nb\nc\nadef\nb:d\n0000000   b  \\0   d  \\0"],
  ["printf 'a,b,c\\n' | cut --delimiter=, --fields=2,3 --output-delimiter=-", "b-c"],
  ["printf 'a\\nb\\n' > c1; printf 'b\\nc\\n' > c2; comm --total c1 c2; comm --output-delimiter=, c1 c2; comm -12 c1 c2; comm -3 --total c1 c2", "a\n\t\tb\n\tc\n1\t1\t1\ttotal\na\n,,b\n,c\nb\na\n\tc\n1\t1\t1\ttotal"],
  ["printf 'a\\0b\\0' > z1; paste -z z1 z1 | od -c | head -2", "0000000   a  \\t   a  \\0   b  \\t   b  \\0\n0000010"],
  ["printf 'a\\na\\nb\\nc\\nc\\n' | uniq -D; printf 'a\\na\\nb\\nc\\nc\\n' | uniq --group; printf 'a\\na\\nb\\n' | uniq --count; printf 'a\\nA\\nb\\n' | uniq -i -D", "a\na\nc\nc\na\na\n\nb\n\nc\nc\n      2 a\n      1 b\na\nA"],
  ["printf 'a\\nb\\n\\nc\\n' | nl -i 5 -v 10; printf 'a\\nb\\n' | nl -ba -w3 -s': '", "    10\ta\n    15\tb\n       \n    20\tc\n  1: a\n  2: b"],
  ["seq 25 > s25; split -l 10 -d s25 pt_; ls pt_*; split -l 10 -d --additional-suffix=.csv s25 q_; ls q_*; cat q_02.csv | head -2; split -n 3 -x s25 h_; ls h_*; split --lines=20 --verbose s25 v_", "pt_00\npt_01\npt_02\nq_00.csv\nq_01.csv\nq_02.csv\n21\n22\nh_00\nh_01\nh_02\ncreating file 'v_aa'\ncreating file 'v_ab'"],
  ["stat --printf='%s %n\\n' a.csv; stat --printf='%s\\t%F' l.txt; stat -c %s a.csv", "51 a.csv\n8\tregular file51"],
  ["mkdir -p lx; touch lx/a.txt lx/b.log lx/c~ lx/v1.10 lx/v1.9 lx/.h; ls -I '*.log' lx; ls -B lx; ls -v lx; ls -Q lx; ls --hide='v*' lx; ls -A --hide='v*' lx; ls --ignore='*.txt' --all lx", "a.txt\nc~\nv1.10\nv1.9\na.txt\nb.log\nv1.10\nv1.9\na.txt\nb.log\nc~\nv1.9\nv1.10\n\"a.txt\"\n\"b.log\"\n\"c~\"\n\"v1.10\"\n\"v1.9\"\na.txt\nb.log\nc~\n.h\na.txt\nb.log\nc~\nv1.10\nv1.9\n.\n..\n.h\nb.log\nc~\nv1.10\nv1.9"],
  ["date -u -d '2026-01-15 10:30' -R; date -u -d '2026-01-15 10:30' --rfc-3339=seconds; date -u -d '2026-01-15' --rfc-3339=date; date --utc --date='2026-01-15' +%F", "Thu, 15 Jan 2026 10:30:00 +0000\n2026-01-15 10:30:00+00:00\n2026-01-15\n2026-01-15"],
  ["mkdir -p dd/x; head -c 5000 /dev/zero > dd/x/f; du -b --exclude='f' dd | wc -l; du --apparent-size -b dd/x/f; du --max-depth=0 -h dd | cut -f2; du -0 dd/x/f | od -c | tail -2 | head -1 | wc -l", "2\n5000\tdd/x/f\ndd\n1"],
  ["mktemp -u --suffix=.csv | grep -c '\\.csv$'; f=$(mktemp ./aXXXX.txt); ls $f | wc -c; mktemp -d --suffix=x | grep -c 'x$'; mktemp -p . -u abXXXX | wc -c", "1\n12\n1\n9"],
  ["echo hi | tee -p o9; basename -z a/b | od -c | head -1; basename --suffix=.txt a/b.txt; env -C / pwd; env -S 'echo a b'; readlink -s nofile; echo $?", "hi\n0000000   b  \\0\nb\n/\na b\n1"],
  ["truncate -r a.csv t9; stat -c %s t9; truncate --size=5 t9; stat -c %s t9", "51\n5"],
  ["printf 'a\\tb\\n\\tc\\n' | expand -i | cat -A; printf 'a\\tb\\n' | expand --tabs=4", "a^Ib$\n        c$\na   b"],
  ["grep --ignore-case --line-number PUMP a.csv; grep --invert-match --count pump a.csv; grep -G 'p\\(u\\)mp' a.csv | head -1; grep --max-count=1 --only-matching pump a.csv; grep --regexp=valve a.csv; grep --after-context=1 name a.csv", "2:1,pump,5\n4:3,pump,7\n3\n1,pump,5\npump\n2,valve,12\nid,name,qty\n1,pump,5"],
  ["sed --quiet --expression='1p' a.csv; sed --in-place 's/a/A/' l.txt; cat l.txt; sed -u 's/A/b/' l.txt; sed --regexp-extended 's/(b)/<\\1>/' l.txt | head -1", "id,name,qty\nb\nA\nc\nA\nb\nb\nc\nb\n<b>"],
  ["whoami; id -un; id -u", "root\nroot\n0"],
  ["df / >/dev/null; echo $?", "0"],
  ["seq 20000 > n; gzip -k n; [ $(wc -c < n.gz) -lt 50000 ] && echo small; zcat n.gz | cmp - n && echo same", "small\nsame"],
  ["mkdir -p z/s; seq 500 > z/a; echo b > z/s/b; zip -rq o.zip z; rm -r z; unzip -q o.zip; tail -1 z/a; cat z/s/b; unzip -Z1 o.zip | sort", "500\nb\nz/\nz/a\nz/s/\nz/s/b"],
  ["echo 1 > a1; zip -q o.zip a1; echo 2 > a1; zip -q o.zip a1; unzip -p o.zip a1; unzip o.zip; echo $?; unzip -tq o.zip", "2\nArchive:  o.zip\nunzip: a1 is there already: -o replaces it, -n keeps it\n1\nNo errors detected in compressed data of o.zip."],
  ["printf 'café – “q” ≥ 5 €\\n' | iconv -f UTF-8 -t ASCII//TRANSLIT", "cafe - \"q\" >= 5 EUR"],
  ["shuf -i 1-10 | sort -n | tr '\\n' ' '; shuf -i 1-100 -n 5 | wc -l; printf 'x\\n' | shuf -r -n 3", "1 2 3 4 5 6 7 8 9 10 5\nx\nx\nx"],
  ["f=$(mktemp ./aXXXX.txt); echo ${#f}; mktemp -u --suffix=.csv | grep -c '\\.csv$'", "11\n1"],
  ["seq 50000 | sed 's/.*/& &.5/' | sort -k2,2nr | head -1", "50000 50000.5"],
];
const ALL = [...CASES.map((c) => [SETUP, ...c]), ...MORE.map((c) => [SETUP2, ...c])];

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
    const native = n < 3, cases = ALL.filter((_, i) => i % 3 === n % 3);
    let ok = 0;
    for (const [setup, cmd, want] of cases) {
      const got = (await page.evaluate((c) => window.vm.execute(c, 30000).catch((e) => "ERR " + e.message), setup + "\n" + cmd)).trimEnd();
      if (got === want) ok++;
      else { failures++; console.log(`  ✗ ${native ? "wasm" : "x86"}: ${cmd}  — want ${JSON.stringify(want)}, got ${JSON.stringify(got).slice(0, 200)}`); }
    }
    console.log(`  ✓ ${ok} of ${cases.length} as ${native ? "WebAssembly" : "x86"}`);
  }));
} catch (e) { failures++; console.log("[fatal]", (e && e.message) || e); }
finally { await browser.close(); cleanup(); }
console.log(failures === 0 ? "\nALL PASSED" : `\n${failures} FAILED`);
process.exit(failures === 0 ? 0 : 1);
