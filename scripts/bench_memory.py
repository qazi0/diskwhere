#!/usr/bin/env python3
"""Interleaved before/after memory benchmark of the full analysis (diskwhere --json).

Runs two binaries strictly one after the other under /usr/bin/time -l, in an ABBA
order, and appends every raw row to a JSONL file. The summary is computed from those
rows. Exits with an error if the scan totals differ, which is only meaningful for a
folder that nothing else writes to.

  scripts/bench_memory.py --before OLD --after NEW --pairs 3 --out FILE PATH
"""
import argparse
import json
import re
import statistics
import subprocess
import sys
import tempfile

EXACT = ("total_nodes", "total_files", "total_dirs", "alloc_bytes", "logical_bytes", "private_bytes",
         "recent_24h_bytes", "recent_7d_bytes", "recent_30d_bytes", "recent_90d_bytes")


def supports_no_cache(binary):
    try:
        p = subprocess.run([binary, "--help"], capture_output=True, text=True, timeout=10)
        return "--no-cache" in ((p.stdout or "") + (p.stderr or ""))
    except Exception:
        return False


def measure(arm, binary, path, extra_args):
    with tempfile.NamedTemporaryFile(suffix=".json") as out:
        err = subprocess.run(["/usr/bin/time", "-l", binary, "--json", "-o", out.name] + extra_args + [path],
                             check=True, capture_output=True, text=True).stderr
        with open(out.name, encoding="utf-8") as f:
            scan = json.load(f)["scan"]

    def value(pattern):
        match = re.search(pattern, err)
        if not match:
            raise ValueError(f"{arm} missing time measurement for {pattern}")
        return float(match.group(1))

    row = {"arm": arm, "path": path, "real_s": value(r"([\d.]+) real"), "sys_s": value(r"([\d.]+) sys"),
           "maxrss": int(value(r"(\d+)  maximum resident")), "footprint": int(value(r"(\d+)  peak memory"))}
    row.update({k: scan[k] for k in EXACT})
    return row


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--before", required=True)
    ap.add_argument("--after", required=True)
    ap.add_argument("--pairs", type=int, default=3)
    ap.add_argument("--out", required=True)
    ap.add_argument("path")
    a = ap.parse_args()

    arms = {"before": a.before, "after": a.after}
    extras = {arm: (["--no-cache"] if supports_no_cache(b) else []) for arm, b in arms.items()}
    rows = []
    with open(a.out, "a", encoding="utf-8") as log:
        for i in range(a.pairs):
            for arm in (("before", "after") if i % 2 == 0 else ("after", "before")):
                rows.append(measure(arm, arms[arm], a.path, extras[arm]))
                log.write(json.dumps(rows[-1]) + "\n")
    for arm in arms:
        mine = [r for r in rows if r["arm"] == arm]
        mid = {k: statistics.median(r[k] for r in mine) for k in ("real_s", "maxrss", "footprint", "total_nodes")}
        print(f"{arm:6s} n={len(mine)} real={mid['real_s']:.2f}s maxrss={mid['maxrss'] / 1048576:.1f} MiB "
              f"footprint={mid['footprint'] / 1048576:.1f} MiB ({mid['footprint'] / mid['total_nodes']:.1f} B/node)")
    moved = [k for k in EXACT if len({r[k] for r in rows}) != 1]
    if moved:
        print("totals differ between runs:", ", ".join(moved))
    return 1 if moved else 0


if __name__ == "__main__":
    sys.exit(main())
