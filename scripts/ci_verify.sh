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
"${BIN}" --version | grep -q "DiskWhere"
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
"${BIN}" --json -o "${JSON_OUT}" --no-snapshot "${SCAN_DIR}"
"${BIN}" export-ncdu "${SCAN_DIR}" -o "${NCDU_OUT}"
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
"${BIN}" --culprits --min-mb 1 --json -o "${CLS_JSON}" --no-snapshot "${CLS_DIR}"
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
"${BIN}" worktrees --json -o "${WT_OUT}" --no-snapshot "${WT_ROOT}"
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
"${BIN}" scan --cli --save-snapshot --snapshot-db "${SNAP_DB}" "${SNAP_DIR}" >/dev/null
"${PY}" - "${SNAP_DIR}/data/file.bin" 1310720 <<'PY'
import sys
with open(sys.argv[1], "wb") as f:
    f.write(b"b" * int(sys.argv[2]))
PY
DIFF_JSON="${TMP_ROOT}/diff.json"
"${BIN}" diff --json -o "${DIFF_JSON}" --snapshot-db "${SNAP_DB}" "${SNAP_DIR}"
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

if "${BIN}" scan --cli --save-snapshot --snapshot-db "${SNAP_DIR}" "${SNAP_DIR}" >/dev/null 2>&1; then
    echo "Error: expected nonzero exit code when --snapshot-db points to a directory" >&2
    exit 1
fi
if [[ "$(uname -s)" != MINGW* && "$(uname -s)" != MSYS* ]]; then
    if "${BIN}" scan --cli --save-snapshot --snapshot-db "${SNAP_DB}/bad.sqlite3" "${SNAP_DIR}" >/dev/null 2>&1; then
        echo "Error: expected nonzero exit code on invalid snapshot DB path" >&2
        exit 1
    fi
fi
echo "Invalid snapshot DB nonzero exit OK"

if [[ "${CHECK_GUI}" == "1" ]]; then
    echo "==> 6. Headless GUI screenshot capture (Treemap, Rings, Layers)"
    for view in treemap rings layers; do
        SHOT="${TMP_ROOT}/${view}.png"
        SDL_VIDEODRIVER=dummy "${BIN}" --view "${view}" --screenshot "${SHOT}" --no-snapshot "${SCAN_DIR}" \
            || "${BIN}" --view "${view}" --screenshot "${SHOT}" --no-snapshot "${SCAN_DIR}"
        if [[ ! -s "${SHOT}" ]]; then
            echo "Error: screenshot missing or empty for view=${view}" >&2
            exit 1
        fi
    done
    echo "Headless GUI screenshot checks OK"
fi

echo "==> All DiskWhere end-to-end CI checks passed."
