#!/usr/bin/env python3
"""Interleaved before/after scanner benchmark.

Runs two diskwhere binaries strictly one after the other (AB, BA, AB, ...) on
each path, after one discarded warm-up run per binary, and appends every raw
result to a JSONL file. The summary is computed from those rows. Exits with an
error if the two binaries disagree on any byte or entry count.

  scripts/bench_scan.py --before OLD --after NEW --runs 8 --out FILE PATH...
"""
import argparse
import json
import os
import statistics
import subprocess
import sys
import time

EXACT = ("alloc_bytes", "logical_bytes", "private_bytes", "files_scanned", "dirs_scanned",
         "nodes_stored", "hardlinks_deduped", "clones_deduped")


def scan(binary, path, extra):
    cmd = [binary, "scan", path, "--bench", "--json", "--no-snapshot"] + extra
    out = subprocess.run(cmd, check=True, capture_output=True, text=True).stdout
    return json.loads(out)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--before", required=True)
    ap.add_argument("--after", required=True)
    ap.add_argument("--runs", type=int, default=8)
    ap.add_argument("--threads", type=int, default=0, help="0 keeps each binary's own default")
    ap.add_argument("--out", required=True)
    ap.add_argument("paths", nargs="+")
    a = ap.parse_args()

    extra = ["--threads", str(a.threads)] if a.threads else []
    arms = {"before": a.before, "after": a.after}
    failed = False
    with open(a.out, "a", encoding="utf-8") as log:
        for path in a.paths:
            rows = {"before": [], "after": []}
            for arm in arms:
                scan(arms[arm], path, extra)
            for i in range(a.runs):
                for arm in (("before", "after") if i % 2 == 0 else ("after", "before")):
                    r = scan(arms[arm], path, extra)
                    r.update(arm=arm, run=i, path=path, epoch=int(time.time()),
                             load1=round(os.getloadavg()[0], 2))
                    rows[arm].append(r)
                    log.write(json.dumps(r) + "\n")
            for key in EXACT:
                seen = {r[key] for arm in rows for r in rows[arm]}
                if len(seen) != 1:
                    print(f"MISMATCH {path} {key}: {sorted(seen)}")
                    failed = True
            med = {}
            print(path)
            for arm in rows:
                t = [r["elapsed_seconds"] for r in rows[arm]]
                med[arm] = statistics.median(t)
                print(f"  {arm:6s} n={len(t)} threads={rows[arm][0]['threads']} "
                      f"median={med[arm]:.3f}s min={min(t):.3f}s max={max(t):.3f}s")
            print(f"  median time {100.0 * (med['after'] / med['before'] - 1.0):+.1f}%, "
                  f"alloc_bytes={rows['after'][0]['alloc_bytes']}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
