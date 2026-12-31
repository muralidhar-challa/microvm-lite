#!/usr/bin/env bash
# Builds toybox's filters as WebAssembly, from the source and configuration of
# the x86 build, which has to be done first.
#
#   bash native/build-toybox.sh TOYBOX_DIR OUT.wasm
#
# Only programs that read, compute and write. The rest gains nothing, and what
# starts other programs (xargs, find, timeout) can't work: there's no fork().
# Prints the names it has, for the manifest.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="$1"
OUT="$2"
NAMES="cat head tail sort uniq cut tr wc grep egrep fgrep sed seq paste nl tac rev
  comm cmp diff expand fold fmt od xxd base64 base32 md5sum sha1sum sha224sum
  sha256sum sha384sum sha512sum cksum crc32 strings iconv uudecode uuencode
  factor gzip gunzip zcat shuf tsort column join expr bc hexdump numfmt zip unzip"

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
cp -r "$SRC"/{toys,lib,generated,main.c,toys.h} "$TMP/"
cd "$TMP"

# Switch off all other commands: "#define CFG_LS 1" and "#define USE_LS(...) ..."
KEEP=" $(echo toybox $NAMES | tr a-z A-Z) "
for c in $(grep -oE '^USE_[A-Z0-9_]+\((NEW|OLD)TOY' generated/newtoys.h | sed -E 's/^USE_//; s/\(.*//' | sort -u); do
  case "$KEEP" in *" $c "*) ;; *) echo "s/^#define CFG_$c 1\$/#define CFG_$c 0/; s/^#define USE_$c(...) .*/#define USE_$c(...)/" ;; esac
done > off.sed
sed -i -f off.sed generated/config.h

# This one is called with an argument (_xexit() in lib/xwrap.c), which x86 doesn't
# mind and WebAssembly does.
sed -i 's/^static void tempfile_handler(void)$/static void tempfile_handler(int sig)/' lib/lib.c
grep -q '^static void tempfile_handler(int sig)$' lib/lib.c

ON="$(sed -n 's/^#define CFG_\([A-Z0-9_]*\) 1$/\1/p' generated/config.h | paste -sd'|')"
FILES="$(grep -lE "^USE_($ON)\((NEW|OLD)TOY\(" toys/*/*.c)"
bash "$HERE/build.sh" "$OUT" -w -I. -funsigned-char -I"$HERE/include" -include toybox.h main.c lib/*.c $FILES >&2
echo $NAMES
