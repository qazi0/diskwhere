# DiskWhere

Fast, pure C (~6 MB) visual disk space analyzer built for modern dev machines and the AI coding agent era.

![DiskWhere Treemap](docs/screenshots/treemap.png)

## Install

Download `DiskWhere-v1.0.0-macos-arm64.zip` from [GitHub Releases](https://github.com/qazi0/diskwhere/releases), drag `DiskWhere.app` to `/Applications`, and clear Gatekeeper quarantine once:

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
- **APFS Clone-Accurate:** Deduplicates macOS copy-on-write clones and hard links, never triggers iCloud downloads, and jumps from `Macintosh HD` to `Home` without rescanning.
- **Tiny Pure C Footprint:** ~6 MB app bundle using ~65 MiB peak memory on 1.1M files and ~705 MiB on 16.5M files (up to 9x less RAM than Go and Rust tree tools).

![DiskWhere 3D Layers Animation](docs/screenshots/layers.gif)

| Rings (`Kinds` Default) | Layers (Single-Plate Focus) |
|---|---|
| ![DiskWhere Rings](docs/screenshots/rings.png) | ![DiskWhere Single Layer Focus](docs/screenshots/layers-focused.png) |

## Benchmarks

Apple M5 Pro (`Mac17,8`, 18 cores), macOS 26.6.2, sequential randomized rounds via [scripts/bench_competitors.py](scripts/bench_competitors.py) (Python wall time, `/usr/bin/time -l` peak memory, `1 MiB = 1,048,576 B`). Raw data: [competitors-v8-2026-12-22.jsonl](docs/benchmarks/competitors-v8-2026-12-22.jsonl), [memory-v8-2026-12-22.jsonl](docs/benchmarks/memory-v8-2026-12-22.jsonl).

### `/opt/homebrew` (11.67 GiB, `n=7` Rounds)

| Tool | Scope | Median Wall | Peak Footprint | Max RSS |
|---|---|---:|---:|---:|
| `dua -t 16` | Sum only | 0.545 s | 9.5 MiB | 14.9 MiB |
| `dua --deduplicate-apfs-clones -t 16` | Sum only + full clones | 0.580 s | 10.2 MiB | 15.6 MiB |
| **DiskWhere `--bench`** | **Full tree + full clones** | **0.611 s** | **25.5 MiB** | **32.4 MiB** |
| `gdu -n -p -x -o /dev/null` | Full tree | 0.725 s | 184.8 MiB | 195.4 MiB |
| `diskus` | Sum only | 0.902 s | 26.2 MiB | 27.0 MiB |
| `dust -x -d 1 -o b` | Tree | 0.926 s | 123.4 MiB | 128.3 MiB |
| **DiskWhere `--json`** | **Full tree + classify + worktrees** | **1.185 s** | **25.4 MiB** | **32.3 MiB** |
| `/usr/bin/du -skx` | Single-threaded | 1.326 s | 4.7 MiB | 5.0 MiB |
| `ncdu -x -O /dev/null` | Single-threaded binary export | 3.423 s | 2.6 MiB | 3.4 MiB |

### APFS-Cloned Worktrees (1.10M Entries, `n=5` Rounds)

| Tool | Scope | Median Wall | Peak Footprint | Reported Size |
|---|---|---:|---:|---:|
| `dua -t 16` | Sum only | 1.917 s | 15.0 MiB | 23.82 GiB |
| `gdu -n -p -x -o /dev/null` | Full tree | 2.198 s | 550.6 MiB | - |
| **DiskWhere `--bench`** | **Full tree + full clones** | **2.627 s** | **61.0 MiB** | - |
| `dua --deduplicate-apfs-clones -t 16` | Sum only + full clones | 3.225 s | 59.3 MiB | 16.69 GiB |
| `dust -x -d 1 -o b` | Tree | 5.095 s | 441.8 MiB | - |
| **DiskWhere `--json`** | **Full tree + classify + worktrees** | **5.136 s** | **64.0 MiB** | **16.69 GiB** |
| `diskus` | Sum only | 6.093 s | 36.7 MiB | - |
| `/usr/bin/du -skx` | Single-threaded | 11.569 s | 2.9 MiB | 23.82 GiB |
| `ncdu -x -O /dev/null` | Single-threaded binary export | 21.464 s | 4.6 MiB | - |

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
| `T` / `D` / `/` | Cleanup & Worktrees / Growth diff / Filter names |
| `F` / `Space` / `Cmd+C` | Reveal / Quick Look / Copy path |
| `Cmd+Backspace` / `Shift+Cmd+Backspace` | Trash / Permanent delete (disabled on protected & imported trees) |

## License

Copyright (c) 2026 Siraj Qazi. [MIT License](LICENSE). See [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt) and [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).
