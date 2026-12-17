#!/bin/bash
# Runs scripts/census.pl on a new synthetic folder and compares it with counts taken another way.
# On macOS it also checks the parts that need system tools: attributes, file system type, volume-wide count.
set -uo pipefail
cd "$(dirname "$0")/.." || exit 1
work=$(mktemp -d "${TMPDIR:-/tmp}/census-test.XXXXXX") || exit 1
trap 'chmod 700 "$work/in/SECRETlocked" 2>/dev/null; rm -rf "$work"' EXIT
in=$work/in; failed=0
mkdir -p "$in/SECRETdir/sub" "$in/SECRETlocked" "$in/Library/Mobile Documents/SECRETcloud" "$work/outside" || exit 1
for i in $(seq 1 300); do : > "$in/SECRETdir/SECRET$i"; done
: > "$in/SECRET"$'\n'"newline"; : > "$in/SECRETlocked/unseen"; : > "$in/Library/Mobile Documents/SECRETcloud/unseen"
ln "$in/SECRETdir/SECRET1" "$in/SECRETdir/sub/two" && ln "$in/SECRETdir/SECRET1" "$in/three" &&
  ln "$in/SECRETdir/SECRET2" "$work/outside/other" && ln -s /nowhere "$in/SECRETlink" && mkfifo "$in/pipe" || exit 1

mac=; [ "$(uname -s)" = Darwin ] && mac=1
if [ $mac ]; then
  for f in SECRETdir/SECRET1 SECRETdir/SECRET5 "SECRET"$'\n'"newline" "Library/Mobile Documents/SECRETcloud/unseen"; do
    xattr -w probe.census value "$in/$f" || exit 1
  done
fi
ids() { find "$in" \( -path '*/Mobile Documents/*' -o -path '*/SECRETlocked/*' \) -prune -o -exec "$@" {} +; }
if [ $mac ]; then ids=$(ids stat -f %i); else ids=$(ids stat -c %i); fi
ids=$(sort -n <<< "$ids")
chmod 000 "$in/SECRETlocked"
/usr/bin/perl scripts/census.pl "$in" > "$work/out" 2> "$work/err"; code=$?
cat "$work/out"; echo

value() { sed -n "s/^$1  *//p" "$work/out" | sed -n "${2:-1}p"; }
is() { if [ "$2" = "$3" ]; then echo "ok    $1: $2"; else echo "FAIL  $1: got '$2', expected '$3'"; failed=1; fi; }
is "exit code" $code 0
is "nothing on standard error" "$(wc -c < "$work/err" | tr -d ' ')" 0
is "lines that show a name or path" "$(grep -c -e SECRET -e "$work" "$work/out")" 0
is "files" "$(value files)" 301
is "folders" "$(value folders)" 6
is "links and others" "$(value 'links and others')" 2
is "without access" "$(value 'folders or entries without access')" 1
is "cloud folders" "$(value 'cloud folders, skipped')" 1
is "lowest ID" "$(value lowest)" "$(head -1 <<< "$ids")"
is "highest ID" "$(value highest)" "$(tail -1 <<< "$ids")"
is "files with several names" "$(value files 2 | cut -d' ' -f1)" 2
is "their names below the folder" "$(value 'their names below the folder')" 4
is "their names on the volume" "$(value 'their names anywhere on the volume')" 5
is "with a name outside" "$(value 'files with a name outside the folder')" 1
if [ $mac ]; then
  expected=0                                           # macOS may add attributes of its own, so ask file by file
  while IFS= read -r -d '' f; do [ -n "$(xattr "$f")" ] && expected=$((expected + 1)); done \
    < <(find "$in" \( -name 'Mobile Documents' -o -name SECRETlocked \) -prune -o -type f -print0)
  is "at least the 5 names we marked" "$([ $expected -ge 5 ] && echo yes)" yes
  is "file names with an attribute" "$(value 'file names with any attribute' | cut -d' ' -f1)" $expected
  is "file system" "$(value 'file system')" apfs
  is "volume-wide count is a number" "$(value 'file IDs in use on the whole volume' | grep -cE '^[0-9]+$')" 1
  is "macOS version" "$(value macOS)" "$(sw_vers -productVersion) $(uname -m)"
else
  is "attributes" "$(value 'file names with any attribute')" "not counted"
fi
exit $failed
