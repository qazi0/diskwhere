# DiskWhere

DiskWhere is a C17 disk usage analyzer with an SDL3 and FreeType interface and a headless CLI. It scans directory trees, groups cleanup candidates, and compares usage against saved snapshots.

![DiskWhere Treemap and Folder Tree](docs/screenshots/treemap.png)

## Views

The Folder Tree on the left follows your selection in Treemap, Rings, and Layers.

- **Treemap** uses a squarified cushion layout. Tile area represents allocated bytes after deduplication. The status bar shows the selected or hovered path when it fits.
- **Rings** colors a sunburst by dominant file kind, cleanup tier, or age. Select an Others slice to reveal its largest hidden child.
- **Layers** divides allocated bytes across five age bands based on the later of creation and modification time. Hover a plate or click an age label to focus it.

| Rings (`Kinds` Default Lens) | Layers (Full 5-Plate Stack) |
|---|---|
| ![DiskWhere Rings View](docs/screenshots/rings.png) | ![DiskWhere Layers Full Stack](docs/screenshots/layers.png) |

![DiskWhere Single Layer Focus](docs/screenshots/layers-focused.png)

## APFS Accounting and Cleanup

- **APFS Scans** use `getattrlistbulk(2)` for full-clone-deduplicated accounting. DiskWhere counts hard links once per device and file ID. It counts full clones once per device and clone ID when `EF_SHARES_ALL_BLOCKS` is set. Partial CoW clones retain their allocated size, so shared extents can still contribute more than once. Dataless entries contribute zero local bytes.
- **Subtree Navigation** shows the Data volume (`/System/Volumes/Data`) under logical root `/` on macOS. If Home is present in the scan, selecting it reuses the existing tree.
- **Cleanup** groups recognized caches, model weights, and VM images by safety tier. Unknown items default to Protected. A detected owner process moves a Safe cache to Caution. Protected descendants exclude the containing folder from cleanup candidates.
- **Protected Paths** include the macOS system directories, `/Library/Apple`, `/private/var/vm`, `/private/var/db`, and `/usr` including `/usr/local` itself. Descendants of `/usr/local` are exempt from the `/usr` rule. DiskWhere also protects the roots of Applications, Users, Home, Desktop, Documents, Downloads, Library, and Trash.
- **Git Worktrees** show registration, branch, commit, and cleanup status. Automatic removal requires an in-scope linked checkout, live Git checks, and completed ignored-secret inspection. Stale metadata requires manual review. DiskWhere never passes `--force` to Git.
- **Memory Layout** uses [28-byte nodes and 80-byte directory records](include/dw_arena.h). The [deduplication table](src/arena.c) stores an 8-byte ID and a 2-byte mark per slot. The scanner frees the tables before rollup.
- **Snapshots and ncdu** support SQLite WAL baselines and ncdu JSON import and export. Save a new baseline after upgrading from the original snapshot format. Older snapshots remain visible as incomplete. Imported ncdu trees open read-only in both the CLI and GUI, with all filesystem actions disabled.

## Benchmarks

The [competitor script](scripts/bench_competitors.py) runs tools sequentially in a seeded random order after one discarded DiskWhere scan per target. Wall time uses Python’s monotonic clock around the subprocess, including output capture. Peak footprint and maximum RSS are medians of per-run peaks from `/usr/bin/time -l`, divided by 1,048,576 for MiB. A dash in the size column means the script did not capture a byte total. The tables summarize [competitor runs](docs/benchmarks/competitors-v8-2026-12-22.jsonl) and [memory runs](docs/benchmarks/memory-v8-2026-12-22.jsonl) collected before the cleanup and snapshot changes.

- The **benchmark host** was an Apple M5 Pro (`Mac17,8`, 18 logical CPUs) running macOS 26.6.2 (`25G83`).
- DiskWhere 1.0.0 and dua 3.2.0 requested 16 workers. ncdu 2.9.2 used its single-thread default with `-x -O /dev/null`. gdu 6.0.0, dust 1.2.8, and diskus 0.9.0 used default concurrency. The system `/usr/bin/du` ran with `-skx`.

### Speed and Memory on `/opt/homebrew` (11.67 GiB, `n=7` Rounds)

| Tool | Scope | Median Wall | Min to Max | Peak Footprint | Max RSS | Reported Bytes |
|---|---|---|---|---|---|---|
| `dua -t 16` | Sum only, no clone dedup | 0.545 s | 0.502 - 0.665 s | 9.5 MiB | 14.9 MiB | 12,525,355,008 |
| `dua --deduplicate-apfs-clones -t 16` | Sum only + full-clone dedup | 0.580 s | 0.482 - 0.663 s | 10.2 MiB | 15.6 MiB | 12,525,355,008 |
| **DiskWhere `--bench`** | **Full tree + full-clone dedup** | **0.611 s** | **0.534 - 0.637 s** | **25.5 MiB** | **32.4 MiB** | - (human summary) |
| `gdu -n -p -x -o /dev/null` | Full tree, no clone dedup | 0.725 s | 0.615 - 30.823 s | 184.8 MiB | 195.4 MiB | - |
| `diskus` | Sum only, no clone dedup | 0.902 s | 0.763 - 1.053 s | 26.2 MiB | 27.0 MiB | - |
| `dust -x -d 1 -o b` | Tree, no clone dedup | 0.926 s | 0.813 - 1.389 s | 123.4 MiB | 128.3 MiB | - |
| **DiskWhere `--json`** | **Full tree + classify + worktrees + JSON** | **1.185 s** | **1.120 - 1.254 s** | **25.4 MiB** | **32.3 MiB** | **12,525,355,008** |
| `/usr/bin/du -skx` | Single-threaded, no clone dedup | 1.326 s | 1.246 - 2.125 s | 4.7 MiB | 5.0 MiB | 12,525,355,008 |
| `ncdu -x -O /dev/null` | Binary export, no clone dedup | 3.423 s | 1.953 - 4.729 s | 2.6 MiB | 3.4 MiB | - |

### Speed and Memory on APFS-Cloned Worktrees (1.10M Entries, `n=5` Rounds)

DiskWhere and clone-aware dua both reported `17,917,206,528 B` (`16.69 GiB`). Raw dua and system du reported `25,578,172,416 B` (`23.82 GiB`), a difference of `7.13 GiB` (`+42.8%` relative to the lower figure). These totals compare how the tools count allocations. They do not establish the number of unique physical extents.

| Tool | Scope | Median Wall | Min to Max | Peak Footprint | Max RSS | Reported Size |
|---|---|---|---|---|---|---|
| `dua -t 16` | Sum only, no clone dedup | 1.917 s | 1.820 - 1.975 s | 15.0 MiB | 20.4 MiB | 23.82 GiB |
| `gdu -n -p -x -o /dev/null` | Full tree, no clone dedup | 2.198 s | 1.977 - 2.391 s | 550.6 MiB | 561.1 MiB | - (no clone dedup) |
| **DiskWhere `--bench`** | **Full tree + full-clone dedup** | **2.627 s** | **2.446 - 2.769 s** | **61.0 MiB** | **67.9 MiB** | - (human summary) |
| `dua --deduplicate-apfs-clones -t 16` | Sum only + full-clone dedup | 3.225 s | 3.102 - 3.802 s | 59.3 MiB | 64.7 MiB | 16.69 GiB |
| `dust -x -d 1 -o b` | Tree, no clone dedup | 5.095 s | 4.915 - 5.380 s | 441.8 MiB | 446.5 MiB | - (no clone dedup) |
| **DiskWhere `--json`** | **Full tree + classify + worktrees + JSON** | **5.136 s** | **4.963 - 5.291 s** | **64.0 MiB** | **83.9 MiB** | **16.69 GiB** |
| `diskus` | Sum only, no clone dedup | 6.093 s | 5.777 - 6.807 s | 36.7 MiB | 37.5 MiB | - (no clone dedup) |
| `/usr/bin/du -skx` | Single-threaded, no clone dedup | 11.569 s | 10.488 - 13.051 s | 2.9 MiB | 3.2 MiB | 23.82 GiB |
| `ncdu -x -O /dev/null` | Binary export, no clone dedup | 21.464 s | 19.911 - 21.922 s | 4.6 MiB | 5.4 MiB | - (no clone dedup) |

Removing the slowest run from each tool preserves the median wall-time rankings in both tables.

### Full-Volume Memory Scaling (`diskwhere --json`)

The [memory script](scripts/bench_memory.py) uses the scanner’s automatic thread count and `/usr/bin/time -l` real time. These rows use the `after` samples. Bytes per node is the footprint in bytes divided by the corresponding node count. The volume measurement has a single sample.

| Target | Nodes | Sample | Peak Footprint | Max RSS | Bytes per Node | Wall Time |
|---|---|---|---|---|---|---|
| APFS-cloned worktrees | 1,098,814 | `n=3` (median) | 65.2 MiB | 83.8 MiB | 62.2 B | 5.20 s |
| Home directory | 16.55M | `n=2` (mean) | 705.4 MiB | 712.1 MiB | 44.7 B | 67.6 s |
| `Macintosh HD` (`/`) | 18.37M | `n=1` | 796.1 MiB | 802.8 MiB | 45.4 B | 73.6 s |

## Build and Install

### Dependencies

Build with a C17 compiler, CMake 3.20 or later, and SQLite 3.24 or later. The default GUI build also requires SDL3 and FreeType. PNG screenshot output requires SDL 3.4 or later.

```sh
# macOS (Homebrew)
brew install cmake sdl3 freetype sqlite
```

```sh
# Debian / Ubuntu
sudo apt install cmake build-essential libsqlite3-dev libfreetype-dev libsdl3-dev
```

### Build

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

For a CLI-only binary without SDL3 or FreeType2:

```sh
cmake -S . -B build-cli -DCMAKE_BUILD_TYPE=Release -DDISKWHERE_BUILD_GUI=OFF
cmake --build build-cli -j
```

### Package Self-Contained macOS `.app`

The [packaging script](scripts/package_macos_app.sh) builds and signs a staged app, bundles non-system dylibs, and verifies their load paths. It sets the minimum macOS version from the executable and bundled libraries. It replaces an existing destination only if it identifies itself as DiskWhere.

```sh
./scripts/package_macos_app.sh
ditto build/DiskWhere.app /Applications/DiskWhere.app
ln -sf /Applications/DiskWhere.app/Contents/MacOS/diskwhere ~/.local/bin/diskwhere
```

If you download an ad-hoc signed `.app` from GitHub Releases on another Mac, clear the browser quarantine attribute once before opening:

```sh
xattr -cr /Applications/DiskWhere.app
```

## CLI

Launching `diskwhere` with no path opens the launch location picker (`Home`, `Macintosh HD`, or `Choose Folder...`) without scanning until you start. Pass a path or subcommand to scan directly or run headless:

```sh
diskwhere /path/to/scan                      # Open GUI directly on path
diskwhere scan /path --cli                   # Terminal summary report
diskwhere culprits ~ --min-mb 100            # Ranked regenerable caches and AI stores
diskwhere worktrees ~/dev                    # Inspect Git worktrees and safe cleanup status
diskwhere worktrees ~/dev --prune-safe --dry-run
diskwhere scan ~ --save-snapshot             # Save the first baseline
diskwhere diff ~ --window 7d                 # Use the closest available complete baseline
diskwhere --json -o report.json ~/dev        # Structured JSON output
diskwhere export-ncdu ~/dev -o tree.ncdu.json
diskwhere --import-ncdu tree.ncdu.json       # Open the GUI viewer
diskwhere import-ncdu tree.ncdu.json         # Print a terminal report
diskwhere --bench --threads 16 /opt/homebrew # Scanner throughput benchmark
```

Capture a view for visual verification with the following commands.

```sh
diskwhere --view rings --lens kinds --screenshot out.png /opt/homebrew
diskwhere --view layers --screenshot layers.png /opt/homebrew
```

## Shortcuts

| Shortcut | Action |
|---|---|
| `Cmd+` / `Cmd-` / `Cmd+0` | Step UI zoom across `100%`, `115%`, `130%`, `145%`, or reset |
| `G` / `B` / `L` | Switch to Treemap, Rings, or Layers (`M` cycles views) |
| `1` / `2` / `3` | Switch color lens (`Cleanup`, `Recent`, `Kinds`) |
| `V` / `0` | Cycle Layers layout (`Flat`, `Stack`, `Spread`) / reset camera |
| `T` | Open Cleanup, switch to Worktrees, then close the inspector |
| `D` | Toggle snapshot growth diff lens |
| `/` | Filter Folder Tree basenames and inspector results |
| `Cmd+[` / `Cmd+]` / `Backspace` | Navigate back, forward, or up one directory |
| `Cmd+O` / `R` | Open a folder dialog / rescan the scan root or cancel the running scan |
| `F` / `Space` / `Cmd+C` | Reveal in Finder / Quick Look / copy full path |
| `Cmd+Backspace` / `Shift+Cmd+Backspace` | Move to Trash / delete permanently (disabled on protected paths and imported trees) |

## Platform Support

| Platform | Scanner Backend | Status |
|---|---|---|
| macOS | `src/scanner_darwin.c` | Release, sanitizer, and app packaging checks on Apple Silicon |
| Linux | `src/scanner_posix.c` | Strict x86-64 GNU object compilation. Native runtime validation pending |
| Windows | `src/scanner_win32.c` | Strict x86-64 GNU object compilation. Native runtime validation pending |

## Architecture and Documentation

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md): `DwTree` fixed-block memory layout, lock protocol, sharded deduplication, and macOS APFS invariants.
- [docs/DESIGN_SPEC.md](docs/DESIGN_SPEC.md): Visual layout, typography, OKLCH ring palette, and interaction rules.
- [Third-Party Notices](THIRD_PARTY_NOTICES.txt) lists bundled dependencies, acknowledgments, and license references.

## License

Copyright (c) 2026 Siraj Qazi. Licensed under the [MIT License](LICENSE).
