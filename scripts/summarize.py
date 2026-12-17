#!/usr/bin/env python3
"""Turns results.jsonl into Markdown. Exits 1 on a failed case or unequal benchmark inventories."""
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


keys = ["admitted", "history_done", "scope", "events", "entries_read", "full_entries", "after_history_done", "drop_flags", "reconcile_ms", "full_ms", "differences", "differences_path_local", "differences_naive", "differences_with_suspects", "suspects", "suspect_ms"]
table("Checkpoint replay", ["volume", "case", "group", "result"] + keys,
      [[r["volume"], r["case"].split(".")[-1], r["detail"]["group"], r["status"]] + [r["detail"][k] for k in keys]
       for r in rows if r["case"].startswith("C.replay")])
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
sys.exit(1 if bad or unequal else 0)
