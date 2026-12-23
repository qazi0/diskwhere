# DiskWhere

Fast, pure C (~7 MB) visual disk space analyzer built for modern dev machines and the AI coding agent era.

![DiskWhere](docs/screenshots/layers.gif)

## Install

Download `DiskWhere-v1.1.0-macos-arm64.zip` from [GitHub Releases](https://github.com/qazi0/diskwhere/releases), drag `DiskWhere.app` to `/Applications`, and clear Gatekeeper quarantine once:

```sh
xattr -cr /Applications/DiskWhere.app
```

Build from source (macOS):

```sh
brew install cmake sdl3 freetype sqlite
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
./scripts/package_macos_app.sh && ditto build/DiskWhere.app /Applications/DiskWhere.app
```

Headless CLI build (macOS / Linux):

```sh
cmake -S . -B build-cli -DCMAKE_BUILD_TYPE=Release -DDISKWHERE_BUILD_GUI=OFF
cmake --build build-cli -j
```

## Highlights

- **Four Synchronized Views:** Expandable Folder Tree beside Cushion Treemap, colorful Rings, and a 3D Layers stack split by file age so you immediately see what filled up your drive today versus months ago.
- **Built For The AI-Agent Era:** Surfaces and safely cleans `node_modules`, `.next`, `target`, Docker/Colima VMs, Hugging Face and MLX model weights, and hundreds of Claude/Codex/Git worktrees while blocking folders with `.env` secrets, unmerged changes, or open files.
- **Instant Incremental Rescans (macOS):** Saves a compact local LZ4 scan cache and queries macOS FSEvents so reopening DiskWhere or clicking `Rescan` only rescans folders that changed since the last scan (`Shift+R` or `--full-scan` forces a full crawl).
- **APFS Clone-Accurate:** Deduplicates macOS copy-on-write clones and hard links, never triggers iCloud downloads, and jumps from `Macintosh HD` to `Home` without rescanning.
- **Tiny Pure C Footprint:** ~6 MB app bundle using ~65 MiB peak memory on 1.1M files and ~705 MiB on 16.5M files (up to 9x less RAM than Go and Rust tree tools).

## Benchmarks

![DiskWhere Benchmarks](docs/screenshots/benchmarks.png)

Apple M5 Pro (`Mac17,8`, 18 cores), macOS 26.6.2, sequential randomized rounds via [scripts/bench_competitors.py](scripts/bench_competitors.py) (Python wall time, `/usr/bin/time -l` peak memory, `1 MiB = 1,048,576 B`). Raw logs: [competitors-v8-2026-12-22.jsonl](docs/benchmarks/competitors-v8-2026-12-22.jsonl), [memory-v8-2026-12-22.jsonl](docs/benchmarks/memory-v8-2026-12-22.jsonl).

### 1.10M APFS-Cloned Worktrees (16.69 GiB True Allocated, `n=5` Rounds)

| Tool | Scope | Median Wall | Speed vs DiskWhere | Peak Footprint | RAM vs DiskWhere |
|---|---|---:|---|---:|---|
| **DiskWhere `--bench`** | **Full tree + full clones** | **2.63 s** | **1.0x (Fastest Full-Clone)** | **61.0 MiB** | **1.0x** |
| `dua --deduplicate-apfs-clones -t 16` | Sum only + full clones | 3.23 s | DiskWhere **1.23x faster** | 59.3 MiB | 1.0x (no tree) |
| `dust -x -d 1 -o b` | Tree, no clone dedup | 5.10 s | DiskWhere **1.94x faster** | 441.8 MiB | **7.2x less RAM** |
| `diskus` | Sum only, no clone dedup | 6.09 s | DiskWhere **2.32x faster** | 36.7 MiB | (no tree) |
| `/usr/bin/du -skx` | Single-threaded (+42.8% overcount) | 11.57 s | DiskWhere **4.40x faster** | 2.9 MiB | (no tree) |
| `ncdu -x -O /dev/null` | Single-threaded binary export | 21.46 s | DiskWhere **8.17x faster** | 4.6 MiB | (no tree) |
| `gdu -n -p -x -o /dev/null` | Full tree, no clone dedup | 2.20 s | 0.84x (skips clone dedup) | 550.6 MiB | **9.0x less RAM** |

On `/opt/homebrew` (11.67 GiB, `n=7` rounds), `DiskWhere --bench` (`0.611 s`, `25.5 MiB`) is **1.19x faster** and uses **7.2x less RAM** than `gdu` (`0.725 s`, `184.8 MiB`), **1.52x faster** than `dust` (`0.926 s`, `123.4 MiB`), **2.17x faster** than `/usr/bin/du` (`1.326 s`), and **5.60x faster** than `ncdu -O` (`3.423 s`).

### Full-Volume Memory (`diskwhere --json`, `/usr/bin/time -l`)

| Target | Nodes | Sample | Peak Footprint | Max RSS | Bytes Per Node | Wall |
|---|---:|---|---:|---:|---:|---:|
| APFS-cloned worktrees | 1,098,814 | `n=3` median | 65.2 MiB | 83.8 MiB | 62.2 B | 5.20 s |
| Home directory | 16.55M | `n=2` mean | 705.4 MiB | 712.1 MiB | 44.7 B | 67.6 s |
| `Macintosh HD` (`/`) | 18.37M | `n=1` | 796.1 MiB | 802.8 MiB | 45.4 B | 73.6 s |

*DiskWhere and `dua` ran with 16 threads; `gdu`, `dust`, and `diskus` used default concurrency; `ncdu 2.9.2` used its single-thread default. Partial CoW clones retain allocated size. Logs were recorded on the same v8 arena prior to snapshot v2 and live preflight patches.*

## CLI

```sh
diskwhere                                    # Open launch picker
diskwhere ~/dev                              # Open GUI directly on path
diskwhere culprits ~ --min-mb 100            # Ranked regenerable caches
diskwhere worktrees ~/dev --prune-safe --dry-run
diskwhere scan ~ --save-snapshot && diskwhere diff ~ --window 7d
diskwhere export-ncdu ~/dev -o tree.ncdu.json
diskwhere --import-ncdu tree.ncdu.json       # Read-only GUI viewer
diskwhere import-ncdu tree.ncdu.json         # Terminal report
```

## Shortcuts

| Shortcut | Action |
|---|---|
| `Cmd+` / `Cmd-` / `Cmd+0` | Zoom UI (`100%`, `115%`, `130%`, `145%`) / reset |
| `G` / `B` / `L` | Treemap / Rings / Layers (`M` cycles) |
| `1` / `2` / `3` | Cleanup / Recent / Kinds lens |
| `V` / `0` | Cycle Layers (`Flat`, `Stack`, `Spread`) / reset camera |
| `R` / `Shift+R` | Incremental rescan / Full rescan (ignores cache) |
| `T` / `D` / `/` | Cleanup & Worktrees / Growth diff / Filter names |
| `F` / `Space` / `Cmd+C` | Reveal / Quick Look / Copy path |
| `Cmd+Backspace` / `Shift+Cmd+Backspace` | Trash / Permanent delete (disabled on protected & imported trees) |

## License

Copyright (c) 2026 Siraj Qazi. [MIT License](LICENSE). See [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt) and [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).
