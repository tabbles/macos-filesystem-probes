#!/usr/bin/env python3
"""Turns results.jsonl into Markdown. usage: summarize.py RESULTS [VOLUME...]
Exits 1 on a failed case, on unequal benchmark inventories, or if a required case did not run on a VOLUME."""
import json
import sys
from collections import Counter, defaultdict
from statistics import median

rows = [json.loads(line) for line in open(sys.argv[1], encoding="utf-8")]
bad = [r for r in rows if r["status"] == "fail"]
print("## Results\n\n" + ", ".join(f"{n} {s}" for s, n in sorted(Counter(r["status"] for r in rows).items())) + "\n")
for r in bad:
    print(f"- **FAIL** {r['volume']} `{r['case']}` `{json.dumps(r['detail'])}`")


def table(title, head, body):
    if body:
        print(f"\n### {title}\n\n| " + " | ".join(head) + " |\n|" + "---|" * len(head))
        for line in body:
            print("| " + " | ".join(str(x) for x in line) + " |")


def details(case):
    return [(r["volume"], r["status"], r["detail"]) for r in rows if r["case"] == case]


# A case that never ran says nothing. That is missing evidence, not missing history.
RUNNING = ["consecutive-batches", "withheld", "after-subtree-rescan", "after-full-rescan", "after-restore", "replacement-same-path", "restore-scope"]
REFERENCE = ["capability", "birth-change-keeps-identity", "check-and-write-share-descriptor", "replaced-before-issue", "replaced-after-issue", "stale-result-after-reconcile",
             "clone-with-same-birth", "old-epoch", "other-volume", "rename-accepted", "refuses-unqualified", "model-full-collision"]
UNSEEN = ["C.unseen.native-event", "C.unseen.sweep", "C.unseen.bounded-sweep", "C.unseen.unreadable-folder"]
CASES = (["C.former." + c for c in RUNNING] + ["A.reference." + c for c in REFERENCE] + UNSEEN +
         ["C.recovery.dropped-scope", "C.fallback.full-scan", "C.fallback.control-baseline", "C.fallback.negative-control", "C.catchup.live", "C.catchup.fallback"])
HISTORY = ["C.scan.parity", "C.replay.recover", "C.catchup.replay"]
missing = []
for volume in sys.argv[2:]:
    have = {r["case"] for r in rows if r["volume"] == volume}
    offered = any(r["case"] == "C.history.available" and r["status"] == "observed" and r["volume"] == volume for r in rows)
    need = UNSEEN if volume.startswith("bench") else CASES + HISTORY * offered
    if volume == "browse" and "host" in sys.argv[2:]:
        need = need + ["C.replay.volume-replaced"]
    missing += [(volume, case) for case in need if case not in have]
    real = [r for r in rows if r["volume"] == volume and r["case"] == "C.fallback.full-scan" and not r["detail"]["injected"]]
    if not volume.startswith("bench") and not offered and not real:
        missing.append((volume, "C.fallback.full-scan without injection"))
for volume, case in missing:
    print(f"- **MISSING EVIDENCE** {volume} `{case}` did not run")
if len(sys.argv) > 2 and not missing:
    print("Every required case ran on: " + ", ".join(sys.argv[2:]))

keys = ["scope", "events", "entries_read", "full_entries", "after_history_done", "drop_flags", "reconcile_ms", "full_ms", "differences", "differences_naive", "differences_with_recheck", "rechecked", "recheck_ms"]
table("Checkpoint replay", ["volume", "case", "group", "result"] + keys,
      [[r["volume"], r["case"].split(".")[-1], r["detail"]["group"], r["status"]] + [r["detail"][k] for k in keys]
       for r in rows if r["case"] in ("C.replay.recover", "C.replay.negative-late-cursor")])
for case, title in (("C.replay.history", "No usable history"), ("C.fallback.full-scan", "Full scan without history, against the independent oracle"), ("C.catchup.replay", "Replay: where reading could stop"),
                    ("C.catchup.live", "Live stream across a scan"), ("C.former.consecutive-batches", "Two batches on one running index"), ("C.former.withheld", "Same, last removal withheld"),
                    ("C.former.after-subtree-rescan", "Same, after a subtree rescan"), ("C.former.after-full-rescan", "Same, after a full rescan"), ("C.former.after-restore", "Same, after a restored checkpoint"),
                    ("C.recovery.dropped-scope", "Dropped events"), ("C.unseen.native-event", "Second name lost before the first scan"), ("C.unseen.bounded-sweep", "Bounded sweep")):
    found = [x for x in details(case) if "missing" not in x[2] or case == "C.replay.history"]
    if found:
        head = list(found[0][2])
        table(title, ["volume", "result"] + head, [[v, s] + [d.get(k, "") for k in head] for v, s, d in found])
sweeps = defaultdict(list)
for v, _, d in details("C.unseen.sweep"):
    sweeps[v, d["tree"], d["way"]].append(d)
table("Finding a row nobody reported", ["volume", "way", "repeats", "rows", "folders", "entries read", "folders listed", "xattr reads", "median ms", "range", "stale row removed", "folder right", "tag right", "differences"],
      [[v, way, len(ds), ds[0]["rows"], ds[0]["folders"], ds[0]["entries_read"], ds[0]["dirs_read"], ds[0]["xattr_reads"], f"{median(d['ms'] for d in ds):.2f}",
        f"{min(d['ms'] for d in ds):.2f}-{max(d['ms'] for d in ds):.2f}", ds[0]["stale_row_removed"], ds[0]["parent_right"], ds[0]["tag_right"], ds[0]["differences"]]
       for (v, _, way), ds in sweeps.items()])
table("Bulk attributes", ["volume", "attribute", "result", "files", "dirs", "other", "agree/compared"],
      [[v, d["attribute"], s if not d["errno"] else f"errno {d['errno']}", d["valid_files"], d["valid_dirs"], d["valid_other"], f"{d['agree']}/{d['compared']}"]
       for v, s, d in details("D.matrix") if v == "ci"])

table("Deleting a file's last name", ["volume", "sequence", "round", "file stream: file", "file stream: parent", "directory stream: parent"],
      [[v] + list(d.values()) for v, _, d in details("C.events.last-link")])
runs, prints = defaultdict(list), defaultdict(set)
for v, _, d in details("D.bench"):
    runs[v, d["cache"], d["mode"]].append(d)
    prints[v, "files"].add((d["files"], d["dirs"]))
    prints[v, "names"].add(d["fp_names"])
    for k in ("fp_meta", "fp_id", "fp_tags"):
        if int(d[k], 16):
            prints[v, k].add(d[k])
body = []
for (v, cache, mode), ds in runs.items():
    ms = [d["ms"] for d in ds]
    d = ds[0]
    body.append([v, cache, mode, len(ds), f"{median(ms):.2f}", f"{min(ms):.2f}-{max(ms):.2f}", d["files"], d["tagged"],
                 d["fstatat"], d["bulk_calls"], d["xattr_reads"], f"{median(x['peak_rss'] for x in ds) / 1048576:.1f}"])
table("Acquisition", ["corpus", "cache", "mode", "runs", "median ms", "range", "files", "tagged", "fstatat", "bulk", "xattr reads", "peak MiB"], body)
unequal = [k for k, s in prints.items() if len(s) != 1]
for k in unequal:
    print(f"\n- **FAIL** inventories differ between modes: {k}")
if prints and not unequal:
    print("\nAll modes of each corpus produced identical inventories.")
for case in ("E.ids.distribution", "E.layout.sparse-pages", "E.layout.dense-rows"):
    found = details(case)
    if found:
        head = list(found[0][2])
        table(case, ["corpus"] + head, [[v] + [d[k] for k in head] for v, _, d in found])
sys.exit(1 if bad or unequal or missing else 0)
