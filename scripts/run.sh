#!/bin/bash
# Runs the cases on disposable APFS disk images. Only images created here are detached.
#   PARTS="cases bench" VOLUMES="ci cs browse host" TIERS="1000 10000" REPEATS=5 scripts/run.sh
# Keep the machine idle during the bench part: everything here runs one step at a time.
set -uo pipefail
cd "$(dirname "$0")/.." || exit 1
parts=${PARTS:-cases bench}; volumes=${VOLUMES:-ci cs browse host}; tiers=${TIERS:-1000}; repeats=${REPEATS:-5}; status=0
mkdir -p results; : > results/results.jsonl
scripts/environment.sh --declarations > results/environment.txt || exit 1
cat results/environment.txt
make -s test native || exit 1
work=$(mktemp -d "${TMPDIR:-/tmp}/apfs-probe.XXXXXX") || exit 1
work=$(cd "$work" && pwd -P)

mounted() { mount | grep -qF " on $work/mnt-$1 "; }
attach() {                                              # hidden images get no FSEvents history, visible ones do
  local hide=-nobrowse; case $1 in cs|browse) hide=;; esac
  hdiutil attach -quiet $hide -owners on -mountpoint "$work/mnt-$1" "$work/$1.sparseimage" && mounted "$1"
}
create() {                                              # label, format, size
  mkdir "$work/mnt-$1" && hdiutil create -quiet -size "$3" -type SPARSE -fs "$2" -volname "probe-$1" "$work/$1" && attach "$1"
}
detach() {
  local i
  for i in 1 2 3 4 5 6 7 8 9 10; do hdiutil detach -quiet "$work/mnt-$1" 2>/dev/null && return 0; mounted "$1" || return 0; sleep 1; done
  echo "could not detach $1" >&2; return 1
}
cleanup() {
  local m
  for m in "$work"/mnt-*; do
    [ -d "$m" ] || continue
    m=${m##*/mnt-}; mounted "$m" && { detach "$m" || hdiutil detach -force "$work/mnt-$m"; }
  done
  mount | grep -qF " on $work/" || rm -rf "$work"
}
trap cleanup EXIT
run() {                                                 # label, command, args
  local label=$1 command=$2 code; shift 2
  build/probe "$label" "$command" "$work/mnt-$label" "$@" >> results/results.jsonl; code=$?
  [ $code = 0 ] || { echo "FAILED ($code): $label $command $*"; status=1; }
}
need() { "$@" || { echo "harness setup failed: $*" >&2; exit 1; }; }

cases() {
  local v group policy
  for v in $volumes; do
    policy=insensitive
    echo "== $v"
    case $v in
      ci|browse) need create $v APFS 2g;;
      cs) policy=sensitive; need create cs "Case-sensitive APFS" 2g;;
      host) need mkdir "$work/mnt-host";;               # a plain folder on this Mac's own volume
      *) echo "unknown volume $v" >&2; exit 2;;
    esac
    case $v in ci|cs) run $v identity $policy; run $v xattr; run $v matrix;; esac
    run $v reference; run $v events; run $v former before; run $v fixture
    run $v fallback-control; run $v resident "$work/$v.resident"; run $v unseen tree "$repeats"; run $v catchup
    for group in none ordinary rename parent hardlink former-link short-link burst revoke restore mmap; do
      run $v checkpoint "$work/$v.state"; run $v mutate $group; run $v replay "$work/$v.state" $group
      run $v replay "$work/$v.state" $group injected-no-history     # the full scan must work, history or not
    done
    run $v checkpoint "$work/$v.state"; run $v replay "$work/$v.state" during-replay during
    run $v replay "$work/$v.state" during-replay injected-timeout
    run $v checkpoint "$work/$v.race" race
    run $v replay "$work/$v.race" changed-during-checkpoint; run $v replay "$work/$v.race" changed-during-checkpoint late
    [ $v = host ] && continue
    run $v remount-save "$work/$v.id"; run $v checkpoint "$work/$v.state"; run $v mutate remount
    need detach $v; need attach $v
    run $v mutate reattached; run $v replay "$work/$v.state" remount; run $v remount-check "$work/$v.id"; run $v former after
  done
  if [[ " $volumes " = *" browse "* && " $volumes " = *" host "* ]]; then run browse replay "$work/host.state" replaced; fi
  for v in $volumes; do [ $v = host ] || detach $v; done
}
bench() {
  local n b mode r
  local modes="readdir-names bulk-names readdir-stat bulk-meta bulk-id readdir-stat-tags bulk-id-tags bulk-id-flag-tags bulk-id-flag-tags-fd"
  for n in $tiers; do
    b=bench$n; echo "== $n files"
    need create "$b" APFS 8g
    run "$b" corpus "$n"; run "$b" ids fresh
    for mode in readdir-stat bulk-id readdir-stat-tags bulk-id-flag-tags; do
      need detach "$b"; need attach "$b"; run "$b" bench $mode after-remount
    done
    for ((r = 0; r < repeats; r++)); do
      for mode in $modes; do run "$b" bench "$mode" warm; done
      modes="${modes#* } ${modes%% *}"                 # rotate the order between repeats
    done
    run "$b" unseen corpus "$repeats"
    run "$b" churn; run "$b" ids churned; detach "$b"
  done
}
for part in $parts; do
  case $part in cases) cases;; bench) bench;; *) echo "unknown part $part" >&2; exit 2;; esac
done
ran=
for part in $parts; do
  if [ $part = cases ]; then ran="$ran $volumes"; else for n in $tiers; do ran="$ran bench$n"; done; fi
done
python3 scripts/summarize.py results/results.jsonl $ran > results/summary.md || status=1
[ $status = 0 ] && echo "all assertions passed" || echo "some assertions FAILED"
exit $status
