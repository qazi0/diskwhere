# DiskWhere C17 Systems Architecture

DiskWhere scans a directory into a shared tree, rolls up allocated bytes, and classifies cleanup candidates. The CLI and SDL3 interface read the same tree.

## 1. Repository Layout and Module Ownership

The core library builds without SDL3 or FreeType. The GUI links the library and owns the window, interaction state, and font atlas.

### Strict Header Isolation Rule

The 12 public headers depend on standard C17 headers and one another. Platform headers and third-party APIs stay in the implementation and the private UI header.

### Target Graph

The core includes the arena, platform helpers, scanner and selected backend, classifier, worktree inspector, snapshots, exports, treemap, cushion rasterizer, and Layers renderer. It links SQLite and platform threading and math libraries.
- `diskwhere` (executable): links `diskwhere_core` + `src/main.c` (+ `src/ui_font.c`, `src/ui_app.c`, `SDL3::SDL3`, `Freetype::Freetype` when `DISKWHERE_BUILD_GUI=ON`).

## 2. Memory Ownership and Concurrency Invariants

### Compact Tree Store (`DwTree`)

`DwTree` holds one entry per file and folder, indexed by dense `DwNodeId` (`uint32_t`, `DW_NODE_NONE = UINT32_MAX`, node `0` = scan root). Read it only through the `dw_tree_*` accessors in `dw_arena.h`.

| Store | Bytes | Per | Content |
|---|---|---|---|
| `DwNode` | 28 | Node | `parent`, `next_sibling`, `name_ref`, `acquired_time`, `alloc_or_dir`, `logical_size`, `attrs` (`uint32_t` each) |
| `DwDirStats` | 80 | Folder | Subtree bytes, logical, private, four age windows, newest, weighted age, counts, first child, dominant file kind |
| Names | Variable | Node | Each distinct basename once, NUL-terminated, in 1 MiB blocks |
| `node_class` | 2 | Node | Tier (2 bits), category (4 bits), rule (10 bits). Allocated by `dw_classify_tree()` |
| `growth` | Variable | Node | Folder deltas, one "new" bit per node, a sorted list for the other files. Only after a snapshot diff |
| Side columns | 12 | Exception | Sizes of 4 GiB and more, and files that are partly private |
| `mtime` column | 4 | Node | Only in blocks that hold a file whose mtime is older than its birthtime |

- Nodes, folder totals and names live in fixed blocks that never move, so growing the tree copies nothing and name pointers stay valid until reset.
- `alloc_or_dir` is the physical size of a file, or the `DwDirStats` index of a folder. `dw_tree_dir_index()` returns `DW_DIR_NONE` for a file.
- The name index and both dedup tables are freed as soon as the last worker exits, before the rollup.
- **Write protocol during scan**: Scanner workers parse each directory batch into worker-local `DwNodeInput` arrays with zero locking, then call `dw_tree_add_batch()` to commit the batch under a single `tree->lock` acquisition.
- **Read protocol during scan**: Live progressive UI frames MUST bracket accessor calls with `dw_tree_lock(tree)` / `dw_tree_unlock(tree)` so they cannot race with inserts.
- **Post-scan read protocol**: After `dw_scan_wait()` completes (all worker threads joined and `dw_tree_rollup()` finished), `DwTree` is read-only and may be accessed lock-free across threads unless mutated by `dw_classify_tree()`, `dw_snapshot_diff_tree()`, or `dw_tree_mark_deleted()`.
- `dw_tree_rollup()` MUST be iterative (non-recursive) so deeply nested directory trees (100+ levels) never risk stack overflow. It keeps one frame per open folder and reuses one sorting buffer sized for the widest folder.
- `dw_tree_rollup()` also sets `dominant_file_type`: the kind with the most bytes. `Other` wins only with at least 90% of them. Files of unknown type inside a bundle such as `.app` take the kind of the bundle.

### Concurrent Directory Work Queue (`DwWorkQueue`)

- Uses an internal mutex, condition variable, dynamic ring buffer, and an `active_workers` counter for race-free termination detection.
- `dw_wq_push()` duplicates `path` into queue-owned heap memory.
- `dw_wq_pop()` blocks while `queue_len == 0 && active_workers > 0 && !cancelled`. Upon returning `true`, it increments `active_workers` and transfers `out_item->path` ownership to the caller.
- Every worker that receives `true` from `dw_wq_pop()` MUST push any newly discovered child directories BEFORE calling `dw_wq_task_done()`, and MUST free `item.path` via `dw_wq_item_free()`.
- When `queue_len == 0` and `active_workers` hits `0` (or `dw_wq_cancel()` is called), all waiting workers wake and receive `false`.

### Sharded Deduplication Table (`DwDedupTable`)

- Open-addressing hash table partitioned into power-of-two lock stripes (default 64 shards), each with its own mutex.
- Used independently for hard links (`key = (dev_id, file_id)` when `link_count > 1`) and APFS full CoW clones (`key = (dev_id, clone_id)` when `EF_SHARES_ALL_BLOCKS` is set).
- A slot takes 10 bytes: the 8-byte file or clone ID, and a 2-byte mark with a tag and an index into the shard's device list. Shards are at most 75% full.
- `dw_dedup_insert_if_absent()` returns `true` for the first occurrence (count physical `alloc_size`) and `false` for subsequent occurrences (mark `DW_FLAG_HARDLINK_DUP` or `DW_FLAG_CLONE_SHARED` and zero `alloc_size`).

### Progress Atomics (`DwScanProgress`)

- All live scan counters (`files_scanned`, `dirs_scanned`, `bytes_scanned`, `errors_eperm`, `errors_other`, `hardlinks_deduped`, `clones_deduped`, `dataless_skipped`, `state`, `last_error`) use C17 `_Atomic` types (`memory_order_relaxed` for counters, `memory_order_release`/`acquire` for `state`).
- External callers read a clean plain struct via `dw_scan_poll_progress()`.

## 3. Mandatory macOS APFS Scanner Correctness Rules

`src/scanner_darwin.c` MUST implement every verified APFS rule from host `MacOSX.sdk` testing:

1. **Single-pass `getattrlistbulk(2)` with 128-256 KB per-worker buffer**:
   - Use FSOPT_ATTR_CMN_EXTENDED when supported. Omit FSOPT_PACK_INVAL_ATTRS and consume only fields marked in the returned masks.
   - Request returned attributes, per-entry error, name, device, object type, creation and modification times, flags, and file ID.
   - `dirattr`: `ATTR_DIR_MOUNTSTATUS`.
   - Request link count, total size, and allocated size.
   - Request clone ID and extended flags. Request private size in bulk when the volume has snapshots or the snapshot probe fails. On clone-heavy folders without snapshots, the scanner can reuse known clone flags and query remaining files individually.
2. **XNU Buffer Ordering And Alignment Trap**:
   - Inside each returned entry, `uint32_t entry_len` is followed by `ATTR_CMN_RETURNED_ATTRS` (`attribute_set_t`, 20 bytes) FIRST, and **`ATTR_CMN_ERROR` (`uint32_t`, 4 bytes) IMMEDIATELY SECOND (before `ATTR_CMN_NAME`)**, breaking numeric bitmask order.
   - All packed fields (including `uint64_t`, `off_t`, `struct timespec`) are only **4-byte aligned**. Workers MUST read fields via `memcpy` into aligned local variables (never cast unaligned pointers, which triggers UBSan alignment faults).
3. **Never Size Treemap Tiles By `ATTR_CMNEXT_PRIVATESIZE`**:
   - On any Mac with APFS local Time Machine snapshots, older files report `PRIVATESIZE == 0` because their extents are pinned by a snapshot.
   - Treemap tile areas MUST use deduplicated `alloc_size` / `subtree_alloc`. Store `ATTR_CMNEXT_PRIVATESIZE` exclusively in `private_size` / `subtree_private` and present it in UI telemetry as "Immediately Reclaimable".
4. **Mountpoint And Firmlink Trap**:
   - Respect mount status and foreign device IDs. At the Data volume root, a same-device firmlink is the real directory. Other firmlinks stop traversal by default.
5. **Non-APFS Volume Fallback**:
   - Check volume capabilities (`VOL_CAP_FMT_CLONE_MAPPING` / `f_fstypename == "apfs"`); on HFS+/ExFAT/SMB/NFS, omit `FSOPT_ATTR_CMN_EXTENDED` and `forkattr` (or fall back on `EINVAL`).
6. **Full vs Partial CoW Clones**:
   - Deduplicate via `(dev_id, clone_id)` ONLY when `EF_SHARES_ALL_BLOCKS` is set (mark duplicates `DW_FLAG_CLONE_SHARED` and zero `alloc_size`).
   - When `EF_MAY_SHARE_BLOCKS` is set without `EF_SHARES_ALL_BLOCKS`, mark `DW_FLAG_CLONE_PARTIAL` and keep `alloc_size` (never open files during bulk scan).
7. **Dataless Cloud Placeholders (`SF_DATALESS`)**:
   - Defensively call `setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_PROCESS, IOPOL_MATERIALIZE_DATALESS_FILES_OFF)` on scan startup.
   - When `SF_DATALESS` is set, record `DW_FLAG_DATALESS`, set `alloc_size = 0` and `private_size = 0`, and NEVER descend into dataless directories or bundles.
8. **Fast Xattr And Marker Gating**:
   - Check the backup exclusion attribute on the root and selected cache directories when enabled.
   - Detect `.git` (directory -> `DW_FLAG_GIT_REPO`, file -> `DW_FLAG_GIT_WORKTREE`) and `CACHEDIR.TAG` (verify header `"Signature: 8a477f597d28d172789f06886806bc55"`) during the same directory pass.
9. **APFS Snapshot Reconciliation**:
   - Reconcile `statfs` volume used bytes against `scanned_alloc_bytes` when scanning a volume root.
   - Probe snapshot count during initialization. The UI can query the full list through the platform layer.

### Scanner Internal Backend Contract

`src/scanner.c` orchestrates thread pool setup, `DwWorkQueue`, `DwDedupTable` instances (one hardlink table, one clone table), progress atomics, and `dw_tree_rollup()`. Each platform file (`scanner_darwin.c`, `scanner_posix.c`, `scanner_win32.c`) exposes a private backend interface (declared in a small internal block inside `scanner.c` or a private `src/scanner_internal.h` owned by `scanner-darwin`):
- Volume initialization (querying `DwVolumeStats`, root `dev_id`, APFS capability flags, and `setiopolicy_np`).
- Single-directory worker scan callback taking the popped `DwWorkItem`, worker-local reusable buffer, `DwTree`, `DwWorkQueue`, dedup tables, and `DwScanProgress`.

## 4. Safety Classification, Worktrees, and Subprocesses

- **Zero `system()` / `popen()`**: All external commands (`git`, `/usr/bin/trash`, `/usr/bin/open`, `/usr/bin/qlmanage`, `/usr/bin/pbcopy`, `/usr/sbin/diskutil`) MUST run via `dw_platform_exec_capture()` or direct `posix_spawn` / Win32 APIs with fixed `argv` arrays.
- **Default Protected**: Every unknown file and directory defaults to `DW_SAFETY_PROTECTED_NOVEL` (Tier 4).
- **Never Equate `.gitignore` With Safe**: Ignored secrets (`.env*`, `*.pem`, `*.key`, `*.sqlite*`, `credentials.json`, `settings.json`, `CLAUDE.md`, `memory/`, `skills/`) remain Tier 4 (`DW_SAFETY_PROTECTED_NOVEL`).
- **Process Guard**: If a Tier 1 cache's owning process is running (`dw_platform_is_process_running()`), downgrade it to Tier 2 (`DW_SAFETY_CAUTION_REDOWNLOAD`) with `is_process_running = true`.
- **Worktree Removal** requires a canonical target below the recorded scan root. Recheck registration, locks, activity, dirty files, ignored secrets, and merge status before removal. Incomplete verification blocks cleanup. Stale metadata requires manual review.

Imported ncdu trees set `DwTree.is_imported`. The CLI refuses imported worktree operations and snapshot writes. A live scan resets this flag. The GUI must check it before offering or dispatching any filesystem action.

## 5. Time and Growth

- **Tier A (Single-Scan Zero-Setup)**: Every file records `acquired_time = max(birthtime, mtime)` (catching `tar`, `cp -p`, and `git checkout` extractions with old mtimes). `dw_tree_rollup()` computes byte-weighted `subtree_weighted_age` and rolling physical totals `subtree_recent_{24h,7d,30d,90d}` so a tiny log file never lights up an old multi-GB folder.
- **SQLite Growth Diffs** store every directory within the requested depth and separate rows for files at or above the threshold (1 MiB by default). Smaller nonempty files share the parent row as a sequence of NUL-terminated basenames and eight-byte little-endian sizes. The diff reads these records per directory. Zero depth means unlimited. Version 2 keeps legacy snapshots visible and excludes them from comparisons because they may lack file sizes or entire directories. A failed save rolls back the transaction.

## 6. Verified Host Toolchain And Build Commands

Verified on this Apple Silicon macOS 26.6.2 (`arm64-apple-darwin25.6.0`) host:
- Compiler: Apple Clang 21.0.0 (`/usr/bin/clang`), strict C17 (`-std=c17 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror`)
- Build system: CMake 4.4.5 (`/opt/homebrew/bin/cmake`)
- SDL3: `/opt/homebrew/opt/sdl3` (3.4.22, CMake package `SDL3::SDL3`)
- FreeType2: `/opt/homebrew/opt/freetype` (2.15.0, CMake package `Freetype::Freetype`)
- SQLite3: `/opt/homebrew/opt/sqlite` (3.53.4) and macOS SDK (3.54.0, CMake package `SQLite3::SQLite3` / `SQLite::SQLite3`)
- Native Trash CLI: `/usr/bin/trash`
- Verified System Fonts: `/System/Library/Fonts/SFNS.ttf`, `/System/Library/Fonts/HelveticaNeue.ttc`, `/System/Library/Fonts/SFNSMono.ttf`, `/System/Library/Fonts/Menlo.ttc`

### Build Matrix

```sh
# 1. Default Release build (-O3)
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j

# 2. AddressSanitizer + UndefinedBehaviorSanitizer build
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DDISKWHERE_ASAN=ON
cmake --build build-asan -j


# 3. ThreadSanitizer build (verify concurrent scanner + UI reads)
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DDISKWHERE_TSAN=ON
cmake --build build-tsan -j


# 4. Headless core-only build (zero SDL3 or FreeType2 dependency)
cmake -S . -B build-headless -DCMAKE_BUILD_TYPE=Release -DDISKWHERE_BUILD_GUI=OFF
cmake --build build-headless -j

# 5. Automated GUI visual verification mode
./build/diskwhere --screenshot /tmp/diskwhere_safety.bmp --lens safety /path/to/dir
./build/diskwhere --screenshot /tmp/diskwhere_time.bmp   --lens time   /path/to/dir
./build/diskwhere --screenshot /tmp/diskwhere_apfs.bmp   --lens apfs   /path/to/dir
./build/diskwhere --screenshot /tmp/diskwhere_type.bmp   --lens type   /path/to/dir
```
