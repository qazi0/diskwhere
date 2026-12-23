#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${1:-${REPO_ROOT}/build}"
DESTINATION="${2:-${BUILD_DIR}/DiskWhere.app}"

BINARY="${BUILD_DIR}/diskwhere"
ICON_ICNS="${REPO_ROOT}/assets/DiskWhere.icns"

if [[ ! -x "${BINARY}" ]]; then
    echo "Error: executable not found at ${BINARY}. Build Release first." >&2
    exit 1
fi

APP_VERSION="$(python3 -c '
import re, sys
txt = open(sys.argv[1], "r", encoding="utf-8").read()
m = re.search(r"project\s*\(\s*diskwhere\b[^)]*\bVERSION\s+([0-9]+\.[0-9]+\.[0-9]+)", txt)
if not m:
    sys.exit("Could not parse project VERSION from CMakeLists.txt")
print(m.group(1))
' "${REPO_ROOT}/CMakeLists.txt")"

BIN_VERSION="$("${BINARY}" --version | awk '{print $2}')"
if [[ "${BIN_VERSION}" != "${APP_VERSION}" ]]; then
    echo "Error: binary version (${BIN_VERSION}) does not match CMakeLists.txt (${APP_VERSION}). Rebuild first." >&2
    exit 1
fi

if [[ ! -f "${ICON_ICNS}" ]]; then
    echo "Error: macOS icon not found at ${ICON_ICNS}." >&2
    exit 1
fi

DESTINATION="$(python3 -c 'import os,sys; print(os.path.abspath(sys.argv[1]))' "$DESTINATION")"
PARENT="$(dirname "$DESTINATION")"
mkdir -p "$PARENT"

validate_destination() {
    if [[ -L "$DESTINATION" ]] || [[ -e "$DESTINATION" && ! -d "$DESTINATION" ]]; then
        echo "Error: refusing to replace a symlink or file at $DESTINATION" >&2
        exit 1
    fi
    if [[ -d "$DESTINATION" ]]; then
        local plist="$DESTINATION/Contents/Info.plist"
        if [[ -L "$DESTINATION/Contents" || -L "$plist" || ! -f "$plist" ]] ||
           [[ "$(plutil -extract CFBundleIdentifier raw -o - "$plist" 2>/dev/null)" != com.diskwhere.app ]]; then
            echo "Error: refusing to replace an existing directory without a DiskWhere bundle ID: $DESTINATION" >&2
            exit 1
        fi
    fi
}

validate_destination
STAGE="$(mktemp -d "$PARENT/.dw-package.XXXXXXXX")"
cleanup_stage() {
    python3 -c 'import shutil,sys; shutil.rmtree(sys.argv[1])' "$STAGE"
}
trap cleanup_stage EXIT
APP_PATH="$STAGE/DiskWhere.app"
echo "==> Assembling $DESTINATION"
mkdir -p "${APP_PATH}/Contents/MacOS" \
         "${APP_PATH}/Contents/Frameworks" \
         "${APP_PATH}/Contents/Resources"

cp -p "${BINARY}" "${APP_PATH}/Contents/MacOS/diskwhere"
chmod 755 "${APP_PATH}/Contents/MacOS/diskwhere"
cp -p "${ICON_ICNS}" "${APP_PATH}/Contents/Resources/DiskWhere.icns"
cp -p "$REPO_ROOT/LICENSE" "$APP_PATH/Contents/Resources/LICENSE"
cp -p "$REPO_ROOT/THIRD_PARTY_NOTICES.txt" "$APP_PATH/Contents/Resources/THIRD_PARTY_NOTICES.txt"

cat > "${APP_PATH}/Contents/Resources/Credits.rtf" <<'RTF'
{\rtf1\ansi\ansicpg1252\cocoartf2870
\cocoatextscaling0\cocoaplatform0{\fonttbl\f0\fnil\fcharset0 HelveticaNeue-Medium;\f1\fnil\fcharset0 HelveticaNeue;}
\pard\pardeftab720\ql\sa60\partightenfactor0
\f0\fs22 Fast, pure C visual disk space analyzer.\
\pard\pardeftab720\ql\partightenfactor0
\f1\fs20 {\field{\*\fldinst{HYPERLINK "https://github.com/qazi0/diskwhere"}}{\fldrslt \ul github.com/qazi0/diskwhere}}
}
RTF

cat > "${APP_PATH}/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>en</string>
    <key>CFBundleDisplayName</key>
    <string>DiskWhere</string>
    <key>CFBundleExecutable</key>
    <string>diskwhere</string>
    <key>CFBundleIconFile</key>
    <string>DiskWhere</string>
    <key>CFBundleIdentifier</key>
    <string>com.diskwhere.app</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>DiskWhere</string>
    <key>CFBundlePackageType</key>
    <string>APPL</string>
    <key>CFBundleShortVersionString</key>
    <string>${APP_VERSION}</string>
    <key>CFBundleVersion</key>
    <string>${APP_VERSION}</string>
    <key>LSApplicationCategoryType</key>
    <string>public.app-category.utilities</string>
    <key>NSHighResolutionCapable</key>
    <true/>
    <key>NSHumanReadableCopyright</key>
    <string>Copyright © 2026 Siraj Qazi · MIT License</string>
    <key>NSSupportsAutomaticGraphicsSwitching</key>
    <true/>
</dict>
</plist>
PLIST

plutil -lint "${APP_PATH}/Contents/Info.plist" >/dev/null

echo "==> Bundling and rewriting non-system dylibs recursively"
python3 - "${APP_PATH}" "${BINARY}" <<'PY'
import collections
import plistlib
import re
import os
import shutil
import stat
import subprocess
import sys

app_path = os.path.abspath(sys.argv[1])
orig_exec = os.path.abspath(sys.argv[2])
exec_path = os.path.join(app_path, "Contents", "MacOS", "diskwhere")
fw_dir = os.path.join(app_path, "Contents", "Frameworks")


def run(cmd):
    return subprocess.check_output(cmd, text=True)


def get_rpaths(macho_path):
    out = run(["otool", "-l", macho_path])
    rpaths = []
    lines = out.splitlines()
    for i, line in enumerate(lines):
        if "cmd LC_RPATH" in line:
            for j in range(i + 1, min(i + 5, len(lines))):
                s = lines[j].strip()
                if s.startswith("path "):
                    path = s[len("path "):].split(" (offset", 1)[0].strip()
                    rpaths.append(path)
                    break
    return rpaths


def prepare_staged_binary(path):
    # Rewriting load commands invalidates the original signature. Strip it on
    # the staged copy only, then sign the finished bundle after verification.
    if "cmd LC_CODE_SIGNATURE" in run(["otool", "-l", path]):
        subprocess.check_call(["codesign", "--remove-signature", path])


def get_install_id(macho_path):
    out = run(["otool", "-D", macho_path]).splitlines()
    if len(out) >= 2:
        return out[1].strip()
    return None


def get_deps(macho_path):
    out = run(["otool", "-L", macho_path]).splitlines()
    own_id = get_install_id(macho_path)
    deps = []
    for line in out[1:]:
        s = line.strip()
        if not s:
            continue
        dep = s.split(" (compatibility version", 1)[0].strip()
        if own_id and dep == own_id:
            continue
        deps.append(dep)
    return deps


def is_system_dep(dep):
    return dep.startswith("/System/Library/") or dep.startswith("/usr/lib/")


def resolve_dep(dep, src_macho, src_rpaths):
    src_dir = os.path.dirname(src_macho)
    src_real_dir = os.path.dirname(os.path.realpath(src_macho))

    if os.path.isabs(dep):
        if os.path.exists(dep):
            return os.path.realpath(dep)
        raise FileNotFoundError(f"Missing absolute dylib {dep} referenced by {src_macho}")

    if dep.startswith("@rpath/"):
        rel = dep[len("@rpath/"):]
        candidates = []
        for rp in src_rpaths:
            if rp.startswith("@loader_path"):
                suffix = rp[len("@loader_path"):].lstrip("/")
                candidates.append(os.path.normpath(os.path.join(src_real_dir, suffix, rel)))
                candidates.append(os.path.normpath(os.path.join(src_dir, suffix, rel)))
            elif rp.startswith("@executable_path"):
                suffix = rp[len("@executable_path"):].lstrip("/")
                candidates.append(os.path.normpath(os.path.join(os.path.dirname(orig_exec), suffix, rel)))
            else:
                candidates.append(os.path.normpath(os.path.join(rp, rel)))
        candidates.extend([
            os.path.join("/opt/homebrew/lib", rel),
            os.path.join("/usr/local/lib", rel),
        ])
        for c in candidates:
            if os.path.exists(c):
                return os.path.realpath(c)
        raise FileNotFoundError(f"Could not resolve {dep} from {src_macho} (rpaths={src_rpaths})")

    if dep.startswith("@loader_path/"):
        rel = dep[len("@loader_path/"):]
        for base in (src_real_dir, src_dir):
            c = os.path.normpath(os.path.join(base, rel))
            if os.path.exists(c):
                return os.path.realpath(c)
        raise FileNotFoundError(f"Could not resolve {dep} from {src_macho}")

    raise FileNotFoundError(f"Unsupported non-system dependency path: {dep} in {src_macho}")


# BFS queue entries: (bundled_path, original_source_path, is_executable)
prepare_staged_binary(exec_path)
queue = collections.deque([(exec_path, orig_exec, True)])
bundled_by_name = {}  # basename -> bundled_path

while queue:
    target_path, orig_src_path, is_exec = queue.popleft()
    orig_rpaths = get_rpaths(orig_src_path)
    deps = get_deps(target_path)

    for dep in deps:
        if is_system_dep(dep):
            continue

        dep_name = os.path.basename(dep)
        resolved_src = resolve_dep(dep, orig_src_path, orig_rpaths)

        if dep_name not in bundled_by_name:
            dest_dylib = os.path.join(fw_dir, dep_name)
            shutil.copyfile(resolved_src, dest_dylib)
            os.chmod(dest_dylib, stat.S_IRWXU | stat.S_IRGRP | stat.S_IXGRP | stat.S_IROTH | stat.S_IXOTH)
            prepare_staged_binary(dest_dylib)
            subprocess.check_call(["install_name_tool", "-id", f"@loader_path/{dep_name}", dest_dylib])
            bundled_by_name[dep_name] = dest_dylib
            queue.append((dest_dylib, resolved_src, False))

        new_ref = (
            f"@executable_path/../Frameworks/{dep_name}"
            if is_exec
            else f"@loader_path/{dep_name}"
        )
        if dep != new_ref:
            subprocess.check_call(["install_name_tool", "-change", dep, new_ref, target_path])

    # Strip all external or stale LC_RPATH entries from bundled target
    for rp in get_rpaths(target_path):
        subprocess.check_call(["install_name_tool", "-delete_rpath", rp, target_path])

# Strict verification across main binary and every bundled dylib
all_targets = [(exec_path, True)] + [(p, False) for _, p in sorted(bundled_by_name.items())]
print(f"Bundled {len(bundled_by_name)} dylib(s): {', '.join(sorted(bundled_by_name.keys()))}")
for tpath, is_exec in all_targets:
    rpaths = get_rpaths(tpath)
    for rp in rpaths:
        if "/opt/homebrew" in rp or "/usr/local" in rp:
            raise RuntimeError(f"External LC_RPATH remains in {tpath}: {rp}")
    for dep in get_deps(tpath):
        if "/opt/homebrew" in dep or "/usr/local" in dep or dep.startswith("@rpath/"):
            raise RuntimeError(f"Unrewritten dependency remains in {tpath}: {dep}")
        if is_system_dep(dep):
            continue
        expected_prefix = "@executable_path/../Frameworks/" if is_exec else "@loader_path/"
        if not dep.startswith(expected_prefix):
            raise RuntimeError(f"Unexpected dependency prefix in {tpath}: {dep}")
        dep_file = os.path.join(fw_dir, dep[len(expected_prefix):])
        if not os.path.exists(dep_file):
            raise RuntimeError(f"Missing bundled dependency {dep_file} referenced by {tpath}")

# Account for all architectures of the executable and every bundled dependency.
versions = []
for target, _ in all_targets:
    load_commands = run(["otool", "-arch", "all", "-l", target])
    for version in re.findall(r"^\s*minos\s+(\d+(?:\.\d+)*)\s*$", load_commands, re.M):
        versions.append(tuple(map(int, version.split("."))))
minimum = ".".join(map(str, max(versions, default=(14, 0))))
plist_path = os.path.join(app_path, "Contents", "Info.plist")
with open(plist_path, "rb") as fh:
    plist = plistlib.load(fh)
plist["LSMinimumSystemVersion"] = minimum
with open(plist_path, "wb") as fh:
    plistlib.dump(plist, fh, sort_keys=False)
print(f"Minimum macOS {minimum}")

print("Verified: 0 /opt/homebrew, 0 /usr/local, and 0 dangling @rpath references.")
PY

echo "==> Ad-hoc signing bundled dylibs and app bundle"
for dylib in "${APP_PATH}/Contents/Frameworks/"*.dylib; do
    if [[ -f "${dylib}" ]]; then
        codesign --force --sign - "${dylib}"
    fi
done
codesign --force --deep --sign - "${APP_PATH}"
codesign --verify --deep --strict --verbose=2 "${APP_PATH}"

# Both paths are on the same volume. Swap a validated bundle into staging
# or require an absent destination. A failed install leaves the old app intact.
validate_destination
python3 - "$APP_PATH" "$DESTINATION" <<'INSTALL'
import ctypes
import os
import plistlib
import stat
import sys

source, destination = map(os.fsencode, sys.argv[1:])
rename = ctypes.CDLL(None, use_errno=True).renamex_np
rename.argtypes = (ctypes.c_char_p, ctypes.c_char_p, ctypes.c_uint)
rename.restype = ctypes.c_int
RENAME_SWAP, RENAME_EXCL = 2, 4
flags = RENAME_EXCL
if os.path.lexists(destination):
    old = os.lstat(destination)
    contents = os.path.join(destination, b"Contents")
    manifest = os.path.join(contents, b"Info.plist")
    if not stat.S_ISDIR(old.st_mode) or os.path.islink(contents) or os.path.islink(manifest):
        raise SystemExit("Refusing to replace an unverified destination")
    with open(manifest, "rb") as fh:
        if plistlib.load(fh).get("CFBundleIdentifier") != "com.diskwhere.app":
            raise SystemExit("Refusing to replace another bundle")
    flags = RENAME_SWAP
if rename(source, destination, flags):
    code = ctypes.get_errno()
    raise OSError(code, os.strerror(code), os.fsdecode(destination))
if flags == RENAME_SWAP and not os.path.samestat(old, os.lstat(source)):
    if rename(source, destination, RENAME_SWAP):
        # Keep the unexpected directory outside the staging cleanup path.
        os.rename(source, os.path.dirname(source) + b".recovery")
    raise SystemExit("Destination changed during packaging")
INSTALL
echo "==> Successfully packaged and signed $DESTINATION"
