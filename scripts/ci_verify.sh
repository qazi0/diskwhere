#!/usr/bin/env bash
set -euo pipefail

# End-to-end integration verification for DiskWhere against real filesystems,
# real Git repositories, real SQLite snapshots, and optional headless GUI capture.
# Usage: scripts/ci_verify.sh <path-to-diskwhere-binary> [--gui]

if [[ $# -lt 1 ]]; then
    echo "Usage: $0 <diskwhere-binary> [--gui]" >&2
    exit 2
fi

BIN="$1"
CHECK_GUI=0
if [[ "${2:-}" == "--gui" ]]; then
    CHECK_GUI=1
fi

if [[ ! -x "${BIN}" ]]; then
    echo "Error: binary is not executable: ${BIN}" >&2
    exit 1
fi

PY="$(command -v python3 || command -v python)"
TMP_ROOT="$(mktemp -d "${TMPDIR:-/tmp}/dw-ci-verify.XXXXXX")"
cleanup() {
    rm -rf "${TMP_ROOT}"
}
trap cleanup EXIT

echo "==> 1. Version and help"
REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
EXPECTED_VER="$("${PY}" -c '
import re, sys
txt = open(sys.argv[1], "r", encoding="utf-8").read()
m = re.search(r"project\s*\(\s*diskwhere\b[^)]*\bVERSION\s+([0-9]+\.[0-9]+\.[0-9]+)", txt)
assert m, "Missing project VERSION in CMakeLists.txt"
print(m.group(1))
' "${REPO_ROOT}/CMakeLists.txt")"
GOT_VER="$("${BIN}" --version | tr -d '\r')"
if [[ "${GOT_VER}" != "DiskWhere ${EXPECTED_VER}" ]]; then
    echo "Error: expected version 'DiskWhere ${EXPECTED_VER}', got '${GOT_VER}'" >&2
    exit 1
fi
"${BIN}" --help | grep -q "Usage:"

echo "==> 2. Real filesystem scan, JSON totals, and ncdu round-trip"
SCAN_DIR="${TMP_ROOT}/scan_fixture"
mkdir -p "${SCAN_DIR}/alpha/sub" "${SCAN_DIR}/beta"
"${PY}" - "${SCAN_DIR}" <<'PY'
import os, sys
root = sys.argv[1]
with open(os.path.join(root, "alpha", "a.c"), "wb") as f:
    f.write(b"x" * 16384)
with open(os.path.join(root, "alpha", "sub", "b.png"), "wb") as f:
    f.write(b"\x89PNG" + b"y" * 32764)
with open(os.path.join(root, "beta", "c.txt"), "wb") as f:
    f.write(b"z" * 8192)
PY

JSON_OUT="${TMP_ROOT}/scan.json"
NCDU_OUT="${TMP_ROOT}/tree.ncdu.json"
IMP_JSON="${TMP_ROOT}/import.json"
"${BIN}" --json -o "${JSON_OUT}" --no-snapshot --no-cache "${SCAN_DIR}"
"${BIN}" export-ncdu "${SCAN_DIR}" -o "${NCDU_OUT}" --no-cache
"${BIN}" import-ncdu "${NCDU_OUT}" --json -o "${IMP_JSON}"

"${PY}" - "${JSON_OUT}" "${IMP_JSON}" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))["scan"]
i = json.load(open(sys.argv[2]))["scan"]
assert s["total_files"] == 3, s
assert s["total_dirs"] == 3, s
assert s["total_nodes"] == 7, s
assert s["logical_bytes"] == 16384 + 32768 + 8192, s
assert s["alloc_bytes"] > 0, s
assert i["total_files"] == s["total_files"], (i, s)
assert i["logical_bytes"] == s["logical_bytes"], (i, s)
assert i["alloc_bytes"] == s["alloc_bytes"], (i, s)
print(f"Scan + ncdu round-trip OK: {s['total_files']} files, {s['logical_bytes']} logical B, {s['alloc_bytes']} alloc B")
PY

echo "==> 3. Classifier safety: benign child symlink vs nested secret vs top-level symlink"
CLS_DIR="${TMP_ROOT}/cls_fixture"
mkdir -p "${CLS_DIR}/clean_pkg/node_modules/.bin" \
         "${CLS_DIR}/clean_pkg/node_modules/tool" \
         "${CLS_DIR}/secret_pkg/node_modules/inner" \
         "${CLS_DIR}/victim_data"
"${PY}" - "${CLS_DIR}" <<'PY'
import os, sys
root = sys.argv[1]
for rel, sz in [
    ("clean_pkg/package.json", 32),
    ("clean_pkg/node_modules/tool/cli.js", 2 * 1024 * 1024),
    ("secret_pkg/package.json", 32),
    ("secret_pkg/node_modules/inner/blob.bin", 2 * 1024 * 1024),
    ("secret_pkg/node_modules/inner/.env", 64),
    ("victim_data/important.bin", 2 * 1024 * 1024),
]:
    with open(os.path.join(root, rel), "wb") as f:
        f.write(b"a" * sz)
PY
if [[ "$(uname -s)" != MINGW* && "$(uname -s)" != MSYS* ]]; then
    ln -s ../tool/cli.js "${CLS_DIR}/clean_pkg/node_modules/.bin/tool"
    mkdir -p "${CLS_DIR}/link_pkg"
    printf '{}' > "${CLS_DIR}/link_pkg/package.json"
    ln -s ../victim_data "${CLS_DIR}/link_pkg/node_modules"
fi

CLS_JSON="${TMP_ROOT}/cls.json"
"${BIN}" --culprits --min-mb 1 --json -o "${CLS_JSON}" --no-snapshot --no-cache "${CLS_DIR}"
"${PY}" - "${CLS_JSON}" <<'PY'
import json, sys
data = json.load(open(sys.argv[1]))
culprits = (data.get("culprits") or {}).get("items", [])
paths = {c["path"]: c for c in culprits}
clean_hit = [p for p, c in paths.items() if p.endswith("clean_pkg/node_modules") or p.endswith("clean_pkg\\node_modules")]
secret_hit = [p for p, c in paths.items() if "secret_pkg" in p and c.get("safety_tier") == "Safe"]
link_hit = [p for p, c in paths.items() if "link_pkg" in p]
assert clean_hit, f"Expected clean_pkg/node_modules in culprits, got: {list(paths.keys())}"
assert paths[clean_hit[0]]["safety_tier"] == "Safe", paths[clean_hit[0]]
assert not secret_hit, f"secret_pkg must not be Safe: {secret_hit}"
assert not link_hit, f"top-level symlink node_modules must not be a culprit: {link_hit}"
print("Classifier safety checks OK")
PY

echo "==> 4. Git worktree safe-prune guard (clean merged vs ignored .env)"
WT_ROOT="${TMP_ROOT}/wt_fixture"
mkdir -p "${WT_ROOT}/repo"
git -C "${WT_ROOT}/repo" init -q -b main
git -C "${WT_ROOT}/repo" config user.name "CI Test"
git -C "${WT_ROOT}/repo" config user.email "ci@example.com"
printf '.env\n' > "${WT_ROOT}/repo/.gitignore"
printf 'hello\n' > "${WT_ROOT}/repo/README.txt"
git -C "${WT_ROOT}/repo" add .gitignore README.txt
git -C "${WT_ROOT}/repo" commit -q -m "init"
git -C "${WT_ROOT}/repo" worktree add -q -b merged-clean "${WT_ROOT}/wt_clean" main
git -C "${WT_ROOT}/repo" worktree add -q -b merged-secret "${WT_ROOT}/wt_secret" main
printf 'SECRET=1\n' > "${WT_ROOT}/wt_secret/.env"

WT_OUT="${TMP_ROOT}/wt.json"
"${BIN}" worktrees --json -o "${WT_OUT}" --no-snapshot --no-cache "${WT_ROOT}"
"${PY}" - "${WT_OUT}" <<'PY'
import json, sys
data = json.load(open(sys.argv[1]))
wts = (data.get("worktrees") or {}).get("items", [])
by_name = {}
for w in wts:
    p = w.get("worktree_path", "").replace("\\", "/")
    by_name[p.rsplit("/", 1)[-1]] = w
assert "wt_clean" in by_name and "wt_secret" in by_name, by_name
assert by_name["wt_secret"].get("has_ignored_secrets") is True, by_name["wt_secret"]
assert by_name["wt_secret"].get("status") != "safe_remove", by_name["wt_secret"]
print("Worktree ignored-secret guard OK")
PY

echo "==> 5. SQLite snapshot baseline, exact growth diff, and invalid DB exit code"
SNAP_DIR="${TMP_ROOT}/snap_fixture"
SNAP_DB="${TMP_ROOT}/snaps.sqlite3"
mkdir -p "${SNAP_DIR}/data"
"${PY}" - "${SNAP_DIR}/data/file.bin" 786432 <<'PY'
import sys
with open(sys.argv[1], "wb") as f:
    f.write(b"a" * int(sys.argv[2]))
PY
"${BIN}" scan --cli --save-snapshot --no-cache --snapshot-db "${SNAP_DB}" "${SNAP_DIR}" >/dev/null
"${PY}" - "${SNAP_DIR}/data/file.bin" 1310720 <<'PY'
import sys
with open(sys.argv[1], "wb") as f:
    f.write(b"b" * int(sys.argv[2]))
PY
DIFF_JSON="${TMP_ROOT}/diff.json"
"${BIN}" diff --json -o "${DIFF_JSON}" --no-cache --snapshot-db "${SNAP_DB}" "${SNAP_DIR}"
"${PY}" - "${DIFF_JSON}" <<'PY'
import json, sys
data = json.load(open(sys.argv[1]))
scan = data["scan"]
assert scan.get("has_growth_diff") is True, scan
# Check root delta equals exact +524288 B (1280 KiB - 768 KiB)
root_delta = data.get("growth_delta_bytes", scan.get("growth_delta_bytes"))
if root_delta is not None:
    assert root_delta == 524288, f"Expected +524288 B growth, got {root_delta}"
print("Snapshot diff OK")
PY

if "${BIN}" scan --cli --save-snapshot --no-cache --snapshot-db "${SNAP_DIR}" "${SNAP_DIR}" >/dev/null 2>&1; then
    echo "Error: expected nonzero exit code when --snapshot-db points to a directory" >&2
    exit 1
fi
if [[ "$(uname -s)" != MINGW* && "$(uname -s)" != MSYS* ]]; then
    if "${BIN}" scan --cli --save-snapshot --no-cache --snapshot-db "${SNAP_DB}/bad.sqlite3" "${SNAP_DIR}" >/dev/null 2>&1; then
        echo "Error: expected nonzero exit code on invalid snapshot DB path" >&2
        exit 1
    fi
fi
echo "Invalid snapshot DB nonzero exit OK"

if [[ "${CHECK_GUI}" == "1" ]]; then
    echo "==> 6. Headless GUI screenshot capture (Treemap, Rings, Layers, Low-Pitch Layers)"
    for view in treemap rings layers; do
        SHOT="${TMP_ROOT}/${view}.png"
        SDL_VIDEODRIVER=dummy "${BIN}" --view "${view}" --screenshot "${SHOT}" --no-snapshot --no-cache "${SCAN_DIR}" \
            || "${BIN}" --view "${view}" --screenshot "${SHOT}" --no-snapshot --no-cache "${SCAN_DIR}"
        if [[ ! -s "${SHOT}" ]]; then
            echo "Error: screenshot missing or empty for view=${view}" >&2
            exit 1
        fi
    done
    PERP_BMP="${TMP_ROOT}/layers_perp.bmp"
    LOW_BMP="${TMP_ROOT}/layers_low.bmp"
    SDL_VIDEODRIVER=dummy DISKWHERE_SCREENSHOT_CAMERA="-30,0.0,0.70,1.0" "${BIN}" --view layers --screenshot "${PERP_BMP}" --no-snapshot --no-cache "${SCAN_DIR}" \
        || DISKWHERE_SCREENSHOT_CAMERA="-30,0.0,0.70,1.0" "${BIN}" --view layers --screenshot "${PERP_BMP}" --no-snapshot --no-cache "${SCAN_DIR}"
    SDL_VIDEODRIVER=dummy DISKWHERE_SCREENSHOT_CAMERA="-30,8.5,0.70,1.0" "${BIN}" --view layers --screenshot "${LOW_BMP}" --no-snapshot --no-cache "${SCAN_DIR}" \
        || DISKWHERE_SCREENSHOT_CAMERA="-30,8.5,0.70,1.0" "${BIN}" --view layers --screenshot "${LOW_BMP}" --no-snapshot --no-cache "${SCAN_DIR}"
    "${PY}" - "${PERP_BMP}" "${LOW_BMP}" <<'PY'
import struct, sys

def load_bmp(path):
    raw = open(path, "rb").read()
    assert raw[:2] == b"BM" and len(raw) >= 54, f"Not a BMP: {path}"
    pix_off = struct.unpack_from("<I", raw, 10)[0]
    w, h_signed = struct.unpack_from("<ii", raw, 18)
    bpp = struct.unpack_from("<H", raw, 28)[0]
    assert bpp in (24, 32), f"Unexpected bpp={bpp}"
    h = abs(h_signed)
    top_down = h_signed < 0
    step = bpp // 8
    stride = ((w * step) + 3) & ~3
    return raw, pix_off, w, h, top_down, step, stride

def pixel_rgb(bmp, x, y):
    raw, pix_off, w, h, top_down, step, stride = bmp
    row = y if top_down else (h - 1 - y)
    off = pix_off + row * stride + x * step
    b, g, r = raw[off], raw[off + 1], raw[off + 2]
    return r, g, b

for label, path in [("0deg", sys.argv[1]), ("8.5deg", sys.argv[2])]:
    bmp = load_bmp(path)
    _, _, w, h, _, _, _ = bmp
    # Upper 3D platter region (Under 24 Hours + upper central spindle): must be rendered, not truncated.
    bright = 0
    for y in range(int(h * 0.12), int(h * 0.24), 2):
        for x in range(int(w * 0.52), int(w * 0.84), 2):
            r, g, b = pixel_rgb(bmp, x, y)
            if max(r, g, b) > 75:
                bright += 1
    assert bright >= 120, f"{label}: top platter / upper spindle appears missing (bright={bright})"
    # Inter-platter dark studio gap off-spindle must remain dark (no infinite-cylinder gray wash).
    gap_luma = []
    for y in range(int(h * 0.24), int(h * 0.30), 2):
        for x in range(int(w * 0.54), int(w * 0.62), 2):
            r, g, b = pixel_rgb(bmp, x, y)
            gap_luma.append((r + g + b) / 3.0)
    mean_gap = sum(gap_luma) / max(len(gap_luma), 1)
    assert mean_gap < 42.0, f"{label}: unexpected gray wash in inter-platter gap (mean_luma={mean_gap:.1f})"
print("Headless GUI screenshot and low-pitch Layers checks OK")
PY
fi

if [[ "$(uname -s)" == "Darwin" ]]; then
    echo "==> 7. macOS FSEvents incremental scan parity (26 scenarios)"
    INC_DIR="${TMP_ROOT}/inc_fixture"
    INC_CACHE="${TMP_ROOT}/inc_cache"
    mkdir -p "${INC_DIR}/a/deep" "${INC_DIR}/b" "${INC_DIR}/c" "${INC_DIR}/empty_clean" "${INC_DIR}/Foo" "${INC_DIR}/rep_dir" "${INC_CACHE}"
    "${PY}" - "${BIN}" "${INC_DIR}" "${INC_CACHE}" <<'PY'
import fcntl, json, os, shutil, struct, subprocess, sys, time

bin_path, root, cache_dir = sys.argv[1], sys.argv[2], sys.argv[3]
DW_FLAG_HIDDEN = 1 << 16
DW_HDR_SIZE = 256
DW_HDR_GEN_OFF = 208

def run_json(extra=None):
    cmd = [bin_path, "scan", root, "--json", "--cache-dir", cache_dir] + (extra or [])
    r = subprocess.run(cmd, capture_output=True, text=True, check=True)
    return json.loads(r.stdout)

def summary(j):
    s, v = j["scan"], j["volume"]
    return (s["alloc_bytes"], s["logical_bytes"], s["private_bytes"],
            s["total_files"], s["total_dirs"], v["clone_dedup_saved_bytes"], v["hardlink_dedup_saved_bytes"])

def top_by_name(j):
    return {c["name"]: c for c in j.get("top_entries", [])}

def single_cache_path():
    caches = [os.path.join(cache_dir, f) for f in os.listdir(cache_dir) if f.endswith(".dwcache")]
    assert len(caches) == 1, caches
    return caches[0]

def read_cache_gen(path):
    data = open(path, "rb").read(DW_HDR_SIZE)
    assert len(data) == DW_HDR_SIZE, len(data)
    return struct.unpack_from("<H", data, DW_HDR_GEN_OFF)[0]

def assert_parity(label, inc_j, expect_inc=None):
    full_j = run_json(["--no-cache"])
    assert summary(inc_j) == summary(full_j), (
        f"{label} mismatch:\n inc ={summary(inc_j)}\n full={summary(full_j)}\n"
        f" inc_scan={inc_j['scan']}\n full_scan={full_j['scan']}"
    )
    if expect_inc is True:
        assert inc_j["scan"]["was_incremental"] is True, f"{label}: expected incremental, got {inc_j['scan']}"
    elif expect_inc is False:
        assert inc_j["scan"]["was_incremental"] is False, f"{label}: expected full fallback, got {inc_j['scan']}"
    return full_j

def write_file(p, n, b=b"x"):
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "wb") as f:
        f.write(b * n)

# Conflicting cache flags must exit 2 regardless of order
for combo in (["--no-cache", "--full-scan"], ["--full-scan", "--no-cache"]):
    rc = subprocess.run([bin_path, "scan", root] + combo, capture_output=True).returncode
    assert rc == 2, f"Expected exit 2 for {combo}, got {rc}"

# 0) Static system directory verifies zero-dirty repeat under kFSEventStreamCreateFlagFullHistory
if os.path.isdir("/usr/share/misc"):
    static_cache = os.path.join(os.path.dirname(root), "static_cache")
    os.makedirs(static_cache, exist_ok=True)
    st1 = json.loads(subprocess.run([bin_path, "scan", "/usr/share/misc", "--json", "--cache-dir", static_cache],
                                    capture_output=True, text=True, check=True).stdout)
    st2 = json.loads(subprocess.run([bin_path, "scan", "/usr/share/misc", "--json", "--cache-dir", static_cache],
                                    capture_output=True, text=True, check=True).stdout)
    st_nc = json.loads(subprocess.run([bin_path, "scan", "/usr/share/misc", "--json", "--no-cache"],
                                      capture_output=True, text=True, check=True).stdout)
    assert st1["scan"]["was_incremental"] is False, st1["scan"]
    assert st2["scan"]["was_incremental"] is True, st2["scan"]
    assert st2["scan"]["cached_dirs_reused"] >= 1 and st2["scan"]["dirty_dirs_rescanned"] == 0, st2["scan"]
    assert summary(st2) == summary(st_nc), (summary(st2), summary(st_nc))

# Initial fixture
write_file(os.path.join(root, "a", "deep", "f1.bin"), 65536)
write_file(os.path.join(root, "a", "orig.bin"), 262144, b"o")
write_file(os.path.join(root, "a", "orig2.bin"), 524288, b"2")
write_file(os.path.join(root, "a", "orig3.bin"), 524288, b"3")
write_file(os.path.join(root, "b", "clone_src.bin"), 524288, b"c")
subprocess.run(["cp", "-c", os.path.join(root, "b", "clone_src.bin"), os.path.join(root, "c", "clone_dst.bin")], check=True)
write_file(os.path.join(root, "a", "hl1.bin"), 131072, b"h")
os.link(os.path.join(root, "a", "hl1.bin"), os.path.join(root, "c", "hl2.bin"))
write_file(os.path.join(root, "a", "hlgd1.bin"), 16384, b"d")
os.link(os.path.join(root, "a", "hlgd1.bin"), os.path.join(root, "b", "hlgd2.bin"))
write_file(os.path.join(root, "Foo", "inside.bin"), 32768, b"f")
write_file(os.path.join(root, "rep_dir", "old.bin"), 32768, b"r")

# 1) Cold scan populates cache at gen 0
cold = run_json()
assert_parity("cold", cold, expect_inc=False)
assert read_cache_gen(single_cache_path()) == 0

# 2) Repeat scan uses cache incrementally (empty_clean has no writes so it is always reused)
repeat = run_json()
assert_parity("repeat", repeat, expect_inc=True)
assert repeat["scan"]["cached_dirs_reused"] >= 1, repeat["scan"]

# 3) Deep create + delete clone primary + delete hardlink primary (must stay incremental)
write_file(os.path.join(root, "a", "deep", "f2.bin"), 98304, b"y")
os.unlink(os.path.join(root, "b", "clone_src.bin"))
os.unlink(os.path.join(root, "a", "hl1.bin"))
inc_mut = run_json()
assert_parity("mut_basic", inc_mut, expect_inc=True)
assert inc_mut["scan"]["dirty_dirs_rescanned"] >= 1, inc_mut["scan"]
assert inc_mut["scan"]["cached_dirs_reused"] >= 1, inc_mut["scan"]

# Confirm incremental stderr message in non-JSON mode
r_txt = subprocess.run([bin_path, "scan", root, "--cache-dir", cache_dir], capture_output=True, text=True, check=True)
assert "Incremental scan:" in r_txt.stderr, f"Expected incremental stderr note, got: {r_txt.stderr!r}"

# 4) Cross-directory new hardlink from ordinary file -> exact parity
os.link(os.path.join(root, "a", "orig.bin"), os.path.join(root, "c", "orig_hl.bin"))
assert_parity("new_cross_dir_hardlink", run_json())

# 5) Grow existing hardlink through one link -> exact parity
with open(os.path.join(root, "c", "orig_hl.bin"), "r+b") as f:
    f.seek(0, os.SEEK_END)
    f.write(b"g" * 524288)
assert_parity("hardlink_grow", run_json())

# 6) Hardlink grow followed by deleting the modified alias (P0-2) -> exact parity
with open(os.path.join(root, "b", "hlgd2.bin"), "r+b") as f:
    f.seek(0, os.SEEK_END)
    f.write(b"z" * 262144)
os.unlink(os.path.join(root, "b", "hlgd2.bin"))
assert_parity("hardlink_grow_then_delete", run_json())

# 7) Two new full APFS clones of an ordinary file (P0-1) -> exact parity, no double count
subprocess.run(["cp", "-c", os.path.join(root, "a", "orig2.bin"), os.path.join(root, "b", "c2_1.bin")], check=True)
subprocess.run(["cp", "-c", os.path.join(root, "a", "orig2.bin"), os.path.join(root, "b", "c2_2.bin")], check=True)
assert_parity("two_new_clones_of_cached_file", run_json())

# 8) Ordinary file becoming partially shared via new diverged clone (P0-3) -> exact parity
subprocess.run(["cp", "-c", os.path.join(root, "a", "orig3.bin"), os.path.join(root, "b", "p_new.bin")], check=True)
with open(os.path.join(root, "b", "p_new.bin"), "r+b") as f:
    f.seek(0)
    f.write(b"q" * 131072)
assert_parity("new_partial_clone_of_cached_file", run_json())

# 9) Deleting one copy of a partial clone -> restores private_bytes & stays incremental
os.unlink(os.path.join(root, "b", "p_new.bin"))
assert_parity("partial_clone_del", run_json(), expect_inc=True)

# 10) Hardlinked APFS clone (C -> clone A -> hardlink B, then delete A) -> stays incremental
write_file(os.path.join(root, "c", "hcl_c.bin"), 524288, b"k")
subprocess.run(["cp", "-c", os.path.join(root, "c", "hcl_c.bin"), os.path.join(root, "a", "hcl_a.bin")], check=True)
os.link(os.path.join(root, "a", "hcl_a.bin"), os.path.join(root, "b", "hcl_b.bin"))
assert_parity("hardlinked_clone_seed", run_json())
os.unlink(os.path.join(root, "a", "hcl_a.bin"))
assert_parity("hardlinked_clone_del_a", run_json(), expect_inc=True)

# 11) Case-only directory rename (Foo -> foo): verify exact spelling & zero duplication
os.rename(os.path.join(root, "Foo"), os.path.join(root, "foo"))
case_j = run_json()
assert_parity("case_only_rename", case_j)
top_names = set(top_by_name(case_j).keys())
assert "foo" in top_names and "Foo" not in top_names, top_names

# 12) Replace cached directory with regular file of identical name
shutil.rmtree(os.path.join(root, "rep_dir"))
write_file(os.path.join(root, "rep_dir"), 16384, b"z")
assert_parity("dir_replaced_by_file", run_json())

# 13) Directory hidden flag update & restore: verify actual DW_FLAG_HIDDEN bit on node
subprocess.run(["chflags", "hidden", os.path.join(root, "b")], check=True)
hid_j = run_json()
assert_parity("dir_flag_change", hid_j)
assert (top_by_name(hid_j)["b"]["flags"] & DW_FLAG_HIDDEN) != 0, top_by_name(hid_j)["b"]
subprocess.run(["chflags", "nohidden", os.path.join(root, "b")], check=True)
nohid_j = run_json()
assert_parity("dir_flag_restore", nohid_j)
assert (top_by_name(nohid_j)["b"]["flags"] & DW_FLAG_HIDDEN) == 0, top_by_name(nohid_j)["b"]

# 14) Generation-16 compaction rollover: verify persisted header resets to gen 0
assert_parity("gen_baseline", run_json(["--full-scan"]), expect_inc=False)
assert read_cache_gen(single_cache_path()) == 0
saw_gen16 = False
saw_reset0 = False
for step in range(18):
    write_file(os.path.join(root, "a", "deep", "gen.bin"), 4096 + step * 4096, b"m")
    g = run_json()
    assert_parity(f"gen_{step}", g, expect_inc=True)
    cur_gen = read_cache_gen(single_cache_path())
    if cur_gen == 16:
        saw_gen16 = True
    elif saw_gen16 and cur_gen == 0:
        saw_reset0 = True
assert saw_gen16 and saw_reset0, f"Expected gen 16 -> 0 compaction rollover (saw_gen16={saw_gen16}, saw_reset0={saw_reset0})"
assert_parity("post_compaction_repeat", run_json(), expect_inc=True)

# 15) Corrupt header (offset 64 inside 256-byte header) -> explicit fallback -> recovered
cpath = single_cache_path()
with open(cpath, "r+b") as cf:
    cf.seek(64)
    cf.write(b"\xba\xad\xf0\x0d" * 4)
assert_parity("corrupt_header_fallback", run_json(), expect_inc=False)
assert_parity("corrupt_header_recovered", run_json(), expect_inc=True)

# 16) Corrupt LZ4 payload (offset 300 past 256-byte header) -> explicit fallback -> recovered
cpath = single_cache_path()
assert os.path.getsize(cpath) > 340, os.path.getsize(cpath)
with open(cpath, "r+b") as cf:
    cf.seek(300)
    cf.write(b"\xde\xad\xbe\xef" * 8)
assert_parity("corrupt_payload_fallback", run_json(), expect_inc=False)
assert_parity("corrupt_payload_recovered", run_json(), expect_inc=True)

# 17) Truncated frame (260 bytes: intact 256-byte header, truncated first frame) -> fallback -> recovered
with open(cpath, "r+b") as cf:
    cf.truncate(260)
assert_parity("truncated_payload_fallback", run_json(), expect_inc=False)
assert_parity("truncated_payload_recovered", run_json(), expect_inc=True)

# 18) Cache directory inside scanned root: strict artifact grammar preserves deceptive user files
in_root = os.path.join(os.path.dirname(root), "inc_cache_inside")
in_cache = os.path.join(in_root, "Library", "Application Support", "DiskWhere", "cache")
os.makedirs(os.path.join(in_root, "sub1"), exist_ok=True)
os.makedirs(os.path.join(in_root, "sub_empty"), exist_ok=True)
os.makedirs(in_cache, exist_ok=True)
write_file(os.path.join(in_root, "sub1", "keep.bin"), 65536, b"k")
def run_in(extra=None):
    cmd = [bin_path, "scan", in_root, "--json", "--cache-dir", in_cache] + (extra or [])
    return json.loads(subprocess.run(cmd, capture_output=True, text=True, check=True).stdout)
in1 = run_in()
assert in1["scan"]["was_incremental"] is False
in2 = run_in()
assert in2["scan"]["was_incremental"] is True and in2["scan"]["cached_dirs_reused"] >= 1, in2["scan"]
assert summary(in2) == summary(run_in(["--no-cache"]))
# Add unrelated user files with deceptive names (barrier-reports, work.dwcache, user_note.bin)
write_file(os.path.join(in_cache, "user_note.bin"), 32768, b"u")
write_file(os.path.join(in_cache, "barrier-reports"), 16384, b"b")
write_file(os.path.join(in_cache, "work.dwcache"), 16384, b"w")
in4 = run_in()
in4_full = run_in(["--no-cache"])
assert in4["scan"]["was_incremental"] is True, in4["scan"]
assert summary(in4) == summary(in4_full), (summary(in4), summary(in4_full))
assert in4["scan"]["total_files"] == 4, in4["scan"]
in5 = run_in()
assert in5["scan"]["was_incremental"] is True, in5["scan"]
assert summary(in5) == summary(in4_full)

# 19) Contended .cache.lock non-blocking publication + explicit /System/Volumes/Data prefix scan
lock_path = os.path.join(cache_dir, ".cache.lock")
with open(lock_path, "a+b") as lfh:
    fcntl.flock(lfh.fileno(), fcntl.LOCK_EX)
    try:
        t0 = time.monotonic()
        cont = run_json(["--full-scan"])
        dt = time.monotonic() - t0
        assert dt < 5.0, f"Contended .cache.lock blocked for {dt:.2f}s"
        assert summary(cont) == summary(run_json(["--no-cache"]))
        leftover_tmps = [f for f in os.listdir(cache_dir) if ".dwcache.tmp." in f]
        assert not leftover_tmps, f"Leftover temp files after contended save: {leftover_tmps}"
    finally:
        fcntl.flock(lfh.fileno(), fcntl.LOCK_UN)

dv_path = "/System/Volumes/Data" + os.path.realpath(root)
if os.path.isdir(dv_path):
    dv_cache = os.path.join(os.path.dirname(root), "dv_cache")
    os.makedirs(dv_cache, exist_ok=True)
    def run_dv(extra=None):
        cmd = [bin_path, "scan", dv_path, "--json", "--cache-dir", dv_cache] + (extra or [])
        return json.loads(subprocess.run(cmd, capture_output=True, text=True, check=True).stdout)
    dv1 = run_dv()
    assert dv1["scan"]["was_incremental"] is False
    write_file(os.path.join(root, "b", "dv_added.bin"), 49152, b"v")
    dv2 = run_dv()
    dv_full = run_dv(["--no-cache"])
    assert dv2["scan"]["was_incremental"] is True, dv2["scan"]
    assert summary(dv2) == summary(dv_full), (summary(dv2), summary(dv_full))

# 20) Mixed full + partial clone group (P0-1): delete full clones A & B, surviving partial C restores private_bytes
write_file(os.path.join(root, "a", "mix_a.bin"), 524288, b"m")
subprocess.run(["cp", "-c", os.path.join(root, "a", "mix_a.bin"), os.path.join(root, "b", "mix_b.bin")], check=True)
subprocess.run(["cp", "-c", os.path.join(root, "a", "mix_a.bin"), os.path.join(root, "c", "mix_c.bin")], check=True)
with open(os.path.join(root, "c", "mix_c.bin"), "r+b") as f:
    f.seek(0); f.write(b"p" * 131072)
assert_parity("mixed_clone_seed", run_json())
os.unlink(os.path.join(root, "a", "mix_a.bin"))
os.unlink(os.path.join(root, "b", "mix_b.bin"))
assert_parity("mixed_clone_del_fulls", run_json())

# 21) Hardlinked clone primary overwritten in place preserving length & mtime then unlinked (P0-2)
write_file(os.path.join(root, "a", "hlc_a.bin"), 262144, b"h")
subprocess.run(["cp", "-c", os.path.join(root, "a", "hlc_a.bin"), os.path.join(root, "c", "hlc_c.bin")], check=True)
os.link(os.path.join(root, "a", "hlc_a.bin"), os.path.join(root, "b", "hlc_b.bin"))
assert_parity("hl_clone_primary_seed", run_json())
st_orig = os.stat(os.path.join(root, "b", "hlc_b.bin"))
with open(os.path.join(root, "b", "hlc_b.bin"), "r+b") as f:
    f.seek(0); f.write(b"Q" * 262144)
os.utime(os.path.join(root, "b", "hlc_b.bin"), ns=(st_orig.st_atime_ns, st_orig.st_mtime_ns))
os.unlink(os.path.join(root, "b", "hlc_b.bin"))
assert_parity("hl_clone_primary_overwrite_unlink", run_json())

# 22) Sharing partners OUTSIDE the scanned root (P0-3: external clone delete + external hardlink grow & unlink)
ext_dir = os.path.join(os.path.dirname(root), "inc_outside_partners")
os.makedirs(ext_dir, exist_ok=True)
write_file(os.path.join(root, "a", "ext_clone_in.bin"), 524288, b"e")
subprocess.run(["cp", "-c", os.path.join(root, "a", "ext_clone_in.bin"), os.path.join(ext_dir, "ext_clone_out.bin")], check=True)
write_file(os.path.join(root, "a", "ext_hl_in.bin"), 65536, b"l")
os.link(os.path.join(root, "a", "ext_hl_in.bin"), os.path.join(ext_dir, "ext_hl_out.bin"))
assert_parity("ext_partner_seed", run_json(["--full-scan"]), expect_inc=False)
os.unlink(os.path.join(ext_dir, "ext_clone_out.bin"))
assert_parity("ext_clone_unlinked_outside", run_json())
with open(os.path.join(ext_dir, "ext_hl_out.bin"), "r+b") as f:
    f.seek(0, os.SEEK_END); f.write(b"G" * 131072)
assert_parity("ext_hl_grown_outside", run_json())
os.unlink(os.path.join(ext_dir, "ext_hl_out.bin"))
assert_parity("ext_hl_unlinked_outside", run_json())

# 23) Symlink replacement inside cache_dir (P0-4): target length change updates logical_bytes
in_link = os.path.join(in_cache, "user_link")
os.symlink("short", in_link)
in_l1 = run_in(["--full-scan"])
assert summary(in_l1) == summary(run_in(["--no-cache"]))
os.unlink(in_link)
os.symlink("a_much_longer_symlink_target_path_to_change_lstat_st_size", in_link)
in_l2 = run_in()
in_l2_full = run_in(["--no-cache"])
assert summary(in_l2) == summary(in_l2_full), (summary(in_l2), summary(in_l2_full))

# 24) Permission-denied directory stub retried when permissions are later granted (P1-6)
perm_dir = os.path.join(root, "perm_retry_dir")
write_file(os.path.join(perm_dir, "revealed.bin"), 131072, b"p")
os.chmod(perm_dir, 0o000)
try:
    p_locked = run_json(["--full-scan"])
    assert_parity("perm_locked_cold", p_locked, expect_inc=False)
    os.chmod(perm_dir, 0o755)
    p_unlocked = run_json()
    assert_parity("perm_unlocked_retry", p_unlocked)
finally:
    if os.path.exists(perm_dir):
        os.chmod(perm_dir, 0o755)

# 25) Recorder memory-budget exhaustion degrades gracefully without aborting cold or incremental scans (P1-1/P1-2)
low_cache = os.path.join(os.path.dirname(root), "low_budget_cache")
os.makedirs(low_cache, exist_ok=True)
low_env = dict(os.environ)
low_env["DW_CACHE_MEM_BUDGET_BYTES"] = "4096"
r_low_cold = subprocess.run([bin_path, "scan", root, "--json", "--cache-dir", low_cache],
                            capture_output=True, text=True, check=True, env=low_env)
j_low_cold = json.loads(r_low_cold.stdout)
assert summary(j_low_cold) == summary(run_json(["--no-cache"])), "Low-budget cold scan totals mismatch"
assert not [f for f in os.listdir(low_cache) if f.endswith(".dwcache")], "Low-budget exhausted scan should not publish cache"
# Now populate a valid cache under normal budget, mutate, and run incremental under tiny budget -> clean full fallback
assert_parity("low_budget_seed", run_json(["--full-scan"]), expect_inc=False)
write_file(os.path.join(root, "b", "low_b_mut.bin"), 32768, b"L")
r_low_inc = subprocess.run([bin_path, "scan", root, "--json", "--cache-dir", cache_dir],
                           capture_output=True, text=True, check=True, env=low_env)
j_low_inc = json.loads(r_low_inc.stdout)
assert j_low_inc["scan"]["was_incremental"] is False, j_low_inc["scan"]
assert summary(j_low_inc) == summary(run_json(["--no-cache"])), "Low-budget incremental fallback totals mismatch"
# Also prove post-worker incremental recorder exhaustion (passes Phase 1 admission, hits cap mid-scan!)
mid_root = os.path.join(os.path.dirname(root), "mid_exhaust_root")
mid_cache = os.path.join(os.path.dirname(root), "mid_exhaust_cache")
os.makedirs(os.path.join(mid_root, "a"), exist_ok=True)
os.makedirs(os.path.join(mid_root, "b"), exist_ok=True)
os.makedirs(mid_cache, exist_ok=True)
write_file(os.path.join(mid_root, "a", "base.bin"), 32768, b"a")
r_mid0 = subprocess.run([bin_path, "scan", mid_root, "--json", "--cache-dir", mid_cache],
                        capture_output=True, text=True, check=True)
assert json.loads(r_mid0.stdout)["scan"]["was_incremental"] is False
write_file(os.path.join(mid_root, "b", "hl1.bin"), 32768, b"b")
os.link(os.path.join(mid_root, "b", "hl1.bin"), os.path.join(mid_root, "b", "hl2.bin"))
mid_env = dict(os.environ)
mid_env["DW_CACHE_MAX_SHARED_REFS"] = "1"
r_mid1 = subprocess.run([bin_path, "scan", mid_root, "--json", "--cache-dir", mid_cache],
                        capture_output=True, text=True, check=True, env=mid_env)
r_mid_nc = subprocess.run([bin_path, "scan", mid_root, "--json", "--no-cache"],
                          capture_output=True, text=True, check=True)
j_mid1 = json.loads(r_mid1.stdout)
assert j_mid1["scan"]["was_incremental"] is False, j_mid1["scan"]
assert summary(j_mid1) == summary(json.loads(r_mid_nc.stdout)), "Post-worker recorder exhaustion totals mismatch"

# 26) CACHEDIR.TAG content tampering inside cache_dir (same length & preserved mtime) updates flag (P1-3)
DW_FLAG_CACHEDIR_TAG = 1 << 11
tag_root = os.path.join(os.path.dirname(root), "inc_cachedir_tag_root")
tag_cache = os.path.join(tag_root, "cache_sub")
os.makedirs(tag_cache, exist_ok=True)
tag_path = os.path.join(tag_cache, "CACHEDIR.TAG")
valid_sig = b"Signature: 8a477f597d28d172789f06886806bc55"
bad_sig = b"NotValid!: 00000000000000000000000000000000"
assert len(valid_sig) == 43 and len(bad_sig) == 43
with open(tag_path, "wb") as f:
    f.write(valid_sig)
def run_tag(extra=None):
    cmd = [bin_path, "scan", tag_root, "--json", "--cache-dir", tag_cache] + (extra or [])
    return json.loads(subprocess.run(cmd, capture_output=True, text=True, check=True).stdout)
t1 = run_tag(["--full-scan"])
assert (top_by_name(t1)["cache_sub"]["flags"] & DW_FLAG_CACHEDIR_TAG) != 0, top_by_name(t1)["cache_sub"]
st_tag = os.stat(tag_path)
with open(tag_path, "wb") as f:
    f.write(bad_sig)
os.utime(tag_path, ns=(st_tag.st_atime_ns, st_tag.st_mtime_ns))
t2 = run_tag()
t2_full = run_tag(["--no-cache"])
assert (top_by_name(t2)["cache_sub"]["flags"] & DW_FLAG_CACHEDIR_TAG) == 0, top_by_name(t2)["cache_sub"]
assert top_by_name(t2)["cache_sub"]["flags"] == top_by_name(t2_full)["cache_sub"]["flags"]
assert summary(t2) == summary(t2_full)

print("macOS FSEvents incremental scan checks OK (26 scenarios verified)")
PY

    # The injected library cannot be loaded ahead of a sanitizer runtime.
    if otool -L "${BIN}" | grep -q 'libclang_rt'; then
        echo "==> 8. macOS fault injection skipped (sanitizer build)"
    else
        echo "==> 8. macOS fault injection: interrupted and stalled opens, vanished folders, read errors"
        "${PY}" "$(dirname "$0")/ci_faults.py" "${BIN}"
    fi
fi

echo "==> All DiskWhere end-to-end CI checks passed."
