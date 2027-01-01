#!/usr/bin/env python3
"""Scanner behaviour when folders change, opens are interrupted or reads fail (macOS).

  scripts/ci_faults.py path/to/diskwhere
"""
import json
import os
import subprocess
import sys
import tempfile
import time

BINARY = os.path.abspath(sys.argv[1])
HERE = os.path.dirname(os.path.abspath(__file__))
TAG = "Signature: 8a477f597d28d172789f06886806bc55\n"
TAG_FLAG = 1 << 11


def write(path, data):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)


def scan(root, cache, env=None):
    args = ["--cache-dir", cache] if cache else ["--no-cache"]
    out = subprocess.run([BINARY, "scan", root, "--json", "--no-snapshot", *args],
                         env=dict(os.environ, **(env or {})), capture_output=True, text=True, check=True)
    return json.loads(out.stdout)


def totals(doc):
    s = doc["scan"]
    return ([s[k] for k in ("alloc_bytes", "logical_bytes", "private_bytes", "total_files", "total_dirs")],
            sorted((e["name"], e["flags"], e["logical_bytes"]) for e in doc["top_entries"]))


def check(work, lib, fault, name, keeps_cache, within=None):
    case = os.path.join(work, fault)
    root, cache = os.path.join(case, "scan"), os.path.join(case, "cache")
    write(os.path.join(root, "tagged", "CACHEDIR.TAG"), TAG.encode())
    write(os.path.join(root, "changing", "deep", "payload"), b"x" * 65536)
    os.makedirs(cache)
    env = {"DYLD_INSERT_LIBRARIES": lib, "DW_FAULT": fault, "DW_FAULT_NAME": name,
           "DW_FAULT_ASIDE": os.path.join(case, "aside")}
    start = time.monotonic()
    first = scan(root, cache, env)
    took = time.monotonic() - start
    saved = any(f.endswith(".dwcache") for f in os.listdir(cache))
    assert saved == keeps_cache, f"{fault}: cache saved {saved}, expected {keeps_cache}"
    if within is not None:
        assert took < within, f"{fault}: took {took:.1f} s"
    tags = [e for e in first["top_entries"] if e["name"] == "tagged" and e["flags"] & TAG_FLAG]
    assert tags, f"{fault}: CACHEDIR.TAG was missed"
    if fault in ("interrupt", "stall"):
        assert totals(first) == totals(scan(root, None)), f"{fault}: the faulted scan lost data"
    assert totals(scan(root, cache)) == totals(scan(root, None)), f"{fault}: the next scan is stale"
    print(f"  {fault}: OK ({took:.2f} s)")


def main():
    with tempfile.TemporaryDirectory(prefix="dw-faults-") as work:
        work = os.path.realpath(work)
        lib = os.path.join(work, "fault.dylib")
        subprocess.run(["cc", "-std=c17", "-Wall", "-Wextra", "-Werror", "-dynamiclib", "-o", lib,
                        os.path.join(HERE, "fault_inject.c")], check=True)
        check(work, lib, "interrupt", "CACHEDIR.TAG", True)
        check(work, lib, "vanish", "changing", True)
        check(work, lib, "file", "changing", True)
        check(work, lib, "link", "changing", True)
        check(work, lib, "io", "changing", False)
        if "--stall" in sys.argv:
            check(work, lib, "stall", "changing", True, within=2.5)


if __name__ == "__main__":
    main()
