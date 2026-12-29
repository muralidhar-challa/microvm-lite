#!/usr/bin/env bash
# Regenerate one patch from the CURRENT edited state of blink-src.
#
#   bash blink/regen-patch.sh blink-wasm        # or: pipe-semantics
#
# WHY THIS EXISTS: build.sh resets blink-src and re-applies the patches on every
# run, so direct edits to blink-src/blink/* are LOST on the next build unless
# captured in a patch first. The edits go into the patch named here; the other
# one is left as it is.
set -euo pipefail
DIR="$(cd "$(dirname "$0")/.." && pwd)"
P="$DIR/blink/patches"
NAME="${1:?name of the patch: blink-wasm or pipe-semantics}"
case "$NAME" in
  blink-wasm) OTHER=pipe-semantics ;;
  pipe-semantics) OTHER=blink-wasm ;;
  *) echo "no such patch: $NAME" >&2; exit 1 ;;
esac
cd "$DIR/blink-src"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
# Work in a scratch worktree, never in blink-src itself.
git worktree add -q --detach "$TMP/w" HEAD
(
  cd "$TMP/w"
  if [ "$NAME" = pipe-semantics ]; then   # made on top of blink-wasm
    git apply "$P/$OTHER.patch"
    git add -A
  fi
  cp "$DIR"/blink-src/blink/*.[ch] blink/
  if [ "$NAME" = blink-wasm ]; then
    git apply -R "$P/$OTHER.patch"
  fi
  git diff -- blink
) > "$TMP/new.patch"
git worktree remove --force "$TMP/w"
[ -s "$TMP/new.patch" ] || { echo "the new patch is empty" >&2; exit 1; }
cp "$TMP/new.patch" "$P/$NAME.patch"
echo "regenerated $NAME.patch ($(wc -l < "$P/$NAME.patch") lines)"
