#!/usr/bin/env python3
"""
Randomized, sequential, /usr/bin/time -l benchmark comparing DiskWhere against
open-source disk usage tools on macOS (wall time, peak memory footprint, max
RSS, and reported physical bytes).

Usage:
  python3 scripts/bench_competitors.py \
      --diskwhere /Applications/DiskWhere.app/Contents/MacOS/diskwhere \
      --target homebrew:/opt/homebrew:7 \
      --target apfs-cloned-worktrees:$HOME/.codex/worktrees:5 \
      --out docs/benchmarks/competitors-v8-2026-12-22.jsonl
"""

import argparse
import json
import os
import platform
import random
import re
import shutil
import statistics
import subprocess
import sys
import time


RE_REAL = re.compile(r"^\s*([0-9.]+)\s+real\s+([0-9.]+)\s+user\s+([0-9.]+)\s+sys\s*$", re.M)
RE_MAXRSS = re.compile(r"^\s*([0-9]+)\s+maximum resident set size\s*$", re.M)
RE_FOOTPRINT = re.compile(r"^\s*([0-9]+)\s+peak memory footprint\s*$", re.M)


def cmd_output(args):
    try:
        p = subprocess.run(args, capture_output=True, text=True, timeout=10)
        out = (p.stdout or p.stderr or "").strip()
        return out.splitlines()[0] if out else ""
    except Exception:
        return ""


def parse_reported_bytes(tool, stdout_text):
    text = stdout_text.strip()
    if not text:
        return None
    if tool == "diskwhere-scan":
        m = re.search(r"Physical:\s*([0-9]+)\s*B", text)
        if m:
            return int(m.group(1))
        m = re.search(r'"alloc_bytes"\s*:\s*([0-9]+)', text)
        if m:
            return int(m.group(1))
    elif tool == "diskwhere-full":
        m = re.search(r'"alloc_bytes"\s*:\s*([0-9]+)', text)
        if m:
            return int(m.group(1))
    elif tool in ("dua-clones", "dua-raw"):
        lines = [ln.strip() for ln in text.splitlines() if ln.strip()]
        if lines:
            m = re.match(r"^([0-9]+)\s+b\s+", lines[-1])
            if m:
                return int(m.group(1))
    elif tool == "dust":
        lines = [ln.strip() for ln in text.splitlines() if ln.strip()]
        if lines:
            m = re.search(r"([0-9]+)B\s+", lines[-1])
            if m:
                return int(m.group(1))
    elif tool == "diskus":
        m = re.search(r"\(([0-9,]+)\s+bytes\)", text)
        if m:
            return int(m.group(1).replace(",", ""))
    elif tool == "du":
        m = re.match(r"^([0-9]+)\s+", text)
        if m:
            return int(m.group(1)) * 1024
    return None


def supports_no_cache(diskwhere_bin):
    try:
        p = subprocess.run([diskwhere_bin, "--help"], capture_output=True, text=True, timeout=10)
        return "--no-cache" in ((p.stdout or "") + (p.stderr or ""))
    except Exception:
        return False


def build_arms(diskwhere_bin, target_path, threads):
    arms = []
    no_cache = ["--no-cache"] if supports_no_cache(diskwhere_bin) else []
    arms.append(("diskwhere-scan", [diskwhere_bin, "--bench", "--threads", str(threads), target_path]))
    arms.append(("diskwhere-full", [diskwhere_bin, "--json", "-o", "-", "--threads", str(threads)] + no_cache + [target_path]))

    if shutil.which("dua"):
        arms.append(("dua-clones", ["dua", "--format", "bytes", "-t", str(threads), "--deduplicate-apfs-clones", "aggregate", target_path]))
        arms.append(("dua-raw", ["dua", "--format", "bytes", "-t", str(threads), "aggregate", target_path]))
    gdu_bin = shutil.which("gdu-go") or shutil.which("gdu")
    if gdu_bin:
        arms.append(("gdu", [gdu_bin, "-n", "-p", "-x", "-o", "/dev/null", target_path]))
    if shutil.which("dust"):
        arms.append(("dust", ["dust", "-x", "-d", "1", "-o", "b", target_path]))
    if shutil.which("diskus"):
        arms.append(("diskus", ["diskus", target_path]))
    if shutil.which("ncdu"):
        arms.append(("ncdu-bin", ["ncdu", "-x", "-O", "/dev/null", target_path]))
    if os.path.exists("/usr/bin/du"):
        arms.append(("du", ["/usr/bin/du", "-skx", target_path]))
    return arms


def run_timed(tool, argv):
    t0 = time.monotonic()
    p = subprocess.run(["/usr/bin/time", "-l"] + argv, capture_output=True, text=True)
    wall_py = time.monotonic() - t0
    err = p.stderr or ""
    m_real = RE_REAL.search(err)
    m_rss = RE_MAXRSS.search(err)
    m_fp = RE_FOOTPRINT.search(err)
    return {
        "tool": tool,
        "rc": p.returncode,
        "real_s": float(m_real.group(1)) if m_real else round(wall_py, 3),
        "wall_py_s": round(wall_py, 4),
        "user_s": float(m_real.group(2)) if m_real else None,
        "sys_s": float(m_real.group(3)) if m_real else None,
        "maxrss_bytes": int(m_rss.group(1)) if m_rss else None,
        "footprint_bytes": int(m_fp.group(1)) if m_fp else None,
        "reported_bytes": parse_reported_bytes(tool, p.stdout or ""),
    }


def collect_meta(diskwhere_bin, threads, seed):
    return {
        "record": "meta",
        "timestamp_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "seed": seed,
        "threads": threads,
        "os": platform.platform(),
        "macos_version": cmd_output(["sw_vers", "-productVersion"]),
        "macos_build": cmd_output(["sw_vers", "-buildVersion"]),
        "cpu_brand": cmd_output(["sysctl", "-n", "machdep.cpu.brand_string"]),
        "hw_model": cmd_output(["sysctl", "-n", "hw.model"]),
        "hw_ncpu": cmd_output(["sysctl", "-n", "hw.ncpu"]),
        "versions": {
            "diskwhere": cmd_output([diskwhere_bin, "--version"]),
            "dua": cmd_output(["dua", "--version"]),
            "gdu": cmd_output([shutil.which("gdu-go") or "gdu", "--version"]),
            "dust": cmd_output(["dust", "--version"]),
            "diskus": cmd_output(["diskus", "--version"]),
            "ncdu": cmd_output(["ncdu", "--version"]),
        },
    }


def validate_samples(tool, rows):
    for row in rows:
        if row["rc"] != 0:
            raise ValueError(f"{tool} failed with exit code {row['rc']}")
        for field in ("maxrss_bytes", "footprint_bytes"):
            if not row.get(field) or row[field] < 0:
                raise ValueError(f"{tool} missing {field} in round {row['round']}")
    totals = {row["reported_bytes"] for row in rows}
    if len(totals) != 1:
        raise ValueError(f"{tool} inconsistent reported bytes across rounds: {totals}")
    if totals == {None} and tool in ("diskwhere-full", "du", "dua-raw", "dua-clones"):
        raise ValueError(f"{tool} missing reported bytes")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--diskwhere", required=True)
    ap.add_argument("--target", action="append", required=True, help="label:path:rounds")
    ap.add_argument("--threads", type=int, default=16)
    ap.add_argument("--seed", type=int, default=20261222)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()

    if not 1 <= args.threads <= 64:
        ap.error("--threads must be between 1 and 64")
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    rng = random.Random(args.seed)

    meta = collect_meta(args.diskwhere, args.threads, args.seed)
    rows = []

    with open(args.out, "w", encoding="utf-8") as fh:
        fh.write(json.dumps(meta) + "\n")
        fh.flush()

        for spec in args.target:
            label, path, rounds_s = spec.split(":", 2)
            rounds = int(rounds_s)
            if rounds < 1:
                ap.error("rounds must be positive")
            arms = build_arms(args.diskwhere, path, args.threads)

            # Untimed warmup pass to populate filesystem dentry/inode cache uniformly
            sys.stderr.write(f"[warmup] {label} ({len(arms)} tools)...\n")
            sys.stderr.flush()
            subprocess.run([args.diskwhere, "--bench", "--threads", str(args.threads), path],
                           stdout=subprocess.DEVNULL, check=True)

            for r in range(1, rounds + 1):
                order = list(arms)
                rng.shuffle(order)
                for tool, argv in order:
                    res = run_timed(tool, argv)
                    res["record"] = "run"
                    res["target"] = label
                    res["round"] = r
                    rows.append(res)
                    fh.write(json.dumps(res) + "\n")
                    fh.flush()
                    validate_samples(tool, [res])
                    fp_mb = res["footprint_bytes"] / (1024 * 1024)
                    sys.stderr.write(
                        f"  [{label} r{r}/{rounds}] {tool:15s} rc={res['rc']} "
                        f"wall={res['wall_py_s']:.3f}s fp={fp_mb:.1f}MiB bytes={res['reported_bytes']}\n"
                    )
                    sys.stderr.flush()

    # Print summary table from collected raw rows
    print("\n=== Summary (Medians) ===")
    by_target = {}
    for row in rows:
        by_target.setdefault(row["target"], {}).setdefault(row["tool"], []).append(row)

    for label, tools in by_target.items():
        print(f"\nTarget: {label}")
        print(f"{'Tool':16s} {'n':>3s} {'MedWall':>8s} {'MinWall':>8s} {'MaxWall':>8s} {'MedFP_MiB':>10s} {'MedRSS_MiB':>11s} {'Bytes':>16s}")
        items = []
        for tool, trows in tools.items():
            validate_samples(tool, trows)
            med_w = statistics.median(x["wall_py_s"] for x in trows)
            min_w = min(x["wall_py_s"] for x in trows)
            max_w = max(x["wall_py_s"] for x in trows)
            med_fp = statistics.median(x["footprint_bytes"] for x in trows) / (1024 * 1024)
            med_rss = statistics.median(x["maxrss_bytes"] for x in trows) / (1024 * 1024)
            bvals = [x["reported_bytes"] for x in trows if x["reported_bytes"] is not None]
            bstr = str(bvals[0]) if bvals else "-"
            items.append((med_w, tool, len(trows), min_w, max_w, med_fp, med_rss, bstr))
        items.sort()
        for med_w, tool, n, min_w, max_w, med_fp, med_rss, bstr in items:
            print(f"{tool:16s} {n:3d} {med_w:7.3f}s {min_w:7.3f}s {max_w:7.3f}s {med_fp:9.1f}  {med_rss:10.1f}  {bstr:>16s}")


if __name__ == "__main__":
    main()
