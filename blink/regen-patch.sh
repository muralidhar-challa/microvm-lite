#!/usr/bin/env bash
# Regenerate one patch from the CURRENT edited state of blink-src.
#
#   bash blink/regen-patch.sh processes        # any name in patches/series
#
# WHY THIS EXISTS: build.sh resets blink-src and re-applies the patches on every
# run, so direct edits to blink-src/blink/* are LOST on the next build unless
# captured in a patch first. The edits go into the patch named here; the others
# are left as they are.
set -euo pipefail
DIR="$(cd "$(dirname "$0")/.." && pwd)"
P="$DIR/blink/patches"
NAME="${1:?name of the patch, one of: $(tr '\n' ' ' < "$P/series")}"
grep -qx "$NAME" "$P/series" || { echo "no such patch: $NAME" >&2; exit 1; }
BEFORE="$(awk -v n="$NAME" '$0 == n { exit } { print }' "$P/series")"
AFTER="$(awk -v n="$NAME" 'f { r = $0 "\n" r } $0 == n { f = 1 } END { printf "%s", r }' "$P/series")"   # last one first
cd "$DIR/blink-src"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
# Work in a scratch worktree, never in blink-src itself.
git worktree add -q --detach "$TMP/w" HEAD
(
  cd "$TMP/w"
  for p in $BEFORE; do git apply "$P/$p.patch"; done
  git add -A
  cp "$DIR"/blink-src/blink/*.[ch] blink/
  for p in $AFTER; do git apply -R "$P/$p.patch"; done
  git diff -- blink
) > "$TMP/new.patch"
git worktree remove --force "$TMP/w"
[ -s "$TMP/new.patch" ] || { echo "the new patch is empty" >&2; exit 1; }
cp "$TMP/new.patch" "$P/$NAME.patch"
echo "regenerated $NAME.patch ($(wc -l < "$P/$NAME.patch") lines)"
