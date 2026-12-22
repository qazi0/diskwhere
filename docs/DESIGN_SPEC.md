# DiskWhere Visual Design and UI Specification

## 1. Views and Interaction

The Folder Tree follows the current selection in Treemap, Rings, and Layers. All three views use allocated bytes after hard-link and full-clone deduplication.

The following layout and palette references describe design targets. The current keyboard map and renderer defaults are listed separately.

### Core Visual Principles

1. The active lens controls color. Kinds is the default. Cleanup and Recent show safety tiers and age.
2. **Machined Structural Hierarchy**: Instead of identical rounded SaaS cards and soft drop shadows, DiskWhere distinguishes depth through recessed canvas wells (`#0D1015`), elevated chrome surfaces (`#161B23`), hairline partitions (`1px` `#252E3C`), and purposeful corner radii (`0px` internal treemap tile seams, `4px` micro-badges and action pills, `5px` inspector cards and segmented tracks, `6px` recessed treemap viewport frame, `10px` modal safety dialogs).
3. **Title Case Instrument Copy**: Every UI label, heading, KPI tile, tab, badge, menu item, and button uses strict Title Case. Avoid ALL-CAPS eyebrows, middle-dot metadata strings, decorative arrows on buttons, and vague apology error copy.
4. The CPU rasterizer produces an RGBA image and a parallel node hit map. SDL3 draws the image and FreeType glyphs.
5. Imported trees must remain read-only. For live scans, protected filesystem locations cannot be removed. The safety tier determines whether an otherwise eligible item requires confirmation.

---

## 2. Window Layout And Proportions

### 2.1 Viewport Targets And HiDPI Retina Scaling

- **Default Window Size**: `1440 x 900` logical points (`SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY`).
- **Minimum Window Size**: `1024 x 680` logical points (`SDL_SetWindowMinimumSize(window, 1024, 680)`).
- **Retina / HiDPI Pipeline**:
  - Query `float scale = SDL_GetWindowDisplayScale(window)` (or `pixel_w / (float)logical_w` via `SDL_GetWindowSizeInPixels`). On Apple Silicon Retina displays, `scale = 2.0f`.
  - Author all layout coordinates, padding, gaps, and font sizes in **logical points** (`pt`).
  - Render directly in **physical pixel coordinates** (`phys = roundf(logical * scale)`) without `SDL_SetRenderLogicalPresentation` upscaling so FreeType2 glyphs and 1px hairlines remain razor-sharp at native 2x/3x resolution.
  - Structural divider lines and treemap sibling gaps use `max(1.0f, roundf(1.0f * scale))` physical pixels for standard 1pt rules, and exact `1` physical pixel (`0.5pt` at 2x) for ultra-crisp inner leaf tile seams (`w < 48pt`).
  - Re-rasterize the FreeType2 glyph atlas whenever `scale` changes (e.g., dragging between a 1x external monitor and a 2x Retina display).

### 2.2 Master ASCII Wireframe (1440 x 900 Logical Points)

```text
+============================================================================================================+
| Top Toolbar (52px)                                                                                         |
| DiskWhere | Open Folder     Folder Tree | Treemap  Rings  Layers | [1] Cleanup [2] Recent [3] Kinds |
|              | [All] [24h] [7d] [30d] [90d]                | [ / Filter Names...             ]  [Rescan R] |
+------------------------------------------------------------------------------------------------------------+
| Volume Telemetry Strip (32px)                                                                              |
| [=========|=====|===============|===|----------]  Scanned Physical: 412.6 GiB  |  Immediately Reclaimable:  |
| 48.2 GiB  |  Hidden And Snapshots: 28.4 GiB (i)  |  [!] Skipped EPERM (14) - Grant Full Disk Access          |
+-------------------------------------------------------------------------+----------------------------------+
| Main Workspace (height = W_h - 114px = 786px at 1440x900)               | Inspector Panel (420px at 1440)  |
|                                                                         |----------------------------------|
| +---------------------------------------------------------------------+ | [ Culprits (24) ] [Worktrees (7)]|
| | Treemap Canvas Well (1004 x 770px inside 8px outer margin)          | |----------------------------------|
| | +-----------------------------------+-----------------------------+ | | +--------+ +--------+ +------+ |
| | | Library/Developer       118.4 GiB  | Users/dev/projects  94.2 GiB | | | |Safe To | |Agent & | |Recent| |
| | | +---------------+---------------+ | +---------------+---------+ | | | |Clean   | |Worktree| |7d    | |
| | | | DerivedData   | CoreSimulator | | | target        | src/    | | | | |48.2 GiB | |19.6 GiB | |+11.4G| |
| | | | 64.2 GiB       | 41.8 GiB       | | | 28.4 GiB       | 14.1 GiB | | | | +--------+ +--------+ +------+ |
| | | |               |               | | +---------------+---------+ | | |----------------------------------|
| | | +---------------+---------------+ | | node_modules  | .git/   | | | | Scrollable Ranked Cards          |
| | +-----------------------------------+-----------------------------+ | | +------------------------------+ |
| | | .cache/huggingface       52.0 GiB  | .gemini/antigravity 31.6 GiB | | | | Xcode DerivedData     [Safe] | |
| | | +-------------------------------+ | +---------------+---------+ | | | | 64.2 GiB  |  64.2 GiB Reclaim. | |
| | | | hub/models--...               | | | recordings    | brain/  | | | | | Regenerable Xcode Build Dir  | |
| | | +-------------------------------+ | +---------------+---------+ | | | | [Reveal] [Trash]  [Copy Cmd] | |
| | +-----------------------------------+-----------------------------+ | | +------------------------------+ |
| |                                                                     | | +------------------------------+ |
| |  [Scanning HUD: 1.42M Files | 84K Dirs | 412 GiB]  [Physical | Age]  | | | Playwright Browsers [Caution]| |
| +---------------------------------------------------------------------+ | | 11.8 GiB  |  +4.2 GiB / 7d     | |
|                                                                         | | Browser Binaries Re-Download | |
|                                                                         | | [Reveal] [Trash]  [Copy Cmd] | |
|                                                                         | +------------------------------+ |
+-------------------------------------------------------------------------+----------------------------------+
| Bottom Status Bar (30px)                                                                                   |
| /Users/dev/.../Xcode/DerivedData  |  64.2 GiB Physical  |  64.2 GiB Reclaimable  |  2h Ago (+8.4 GiB / 7d)    |
|                                                             [Safe] Regenerable Xcode Build Output          |
+============================================================================================================+
```

### 2.3 Exact Geometric Layout Formulas

Let `W` and `H` be the window logical width and height (`W >= 1024`, `H >= 680`).

| Region | X | Y | Width | Height | Surface Token | Border |
|---|---|---|---|---|---|---|
| **Top Toolbar** | `0` | `0` | `W` | `52` | `DW_COLOR_BG_WINDOW` | Bottom `1px` `DW_COLOR_BORDER_SUBTLE` |
| **Volume Telemetry Strip** | `0` | `52` | `W` | `32` | `DW_COLOR_BG_PANEL` | Bottom `1px` `DW_COLOR_BORDER_SUBTLE` |
| **Workspace Split Root** | `0` | `84` | `W` | `H - 114` | `DW_COLOR_BG_WINDOW` | Internal vertical split `1px` `DW_COLOR_BORDER_SUBTLE` |
| **Left Treemap Container** | `0` | `84` | `W - I_w` | `H - 114` | `DW_COLOR_BG_WINDOW` | Right `1px` `DW_COLOR_BORDER_SUBTLE` |
| **Treemap Canvas Well** | `8` | `92` | `W - I_w - 16` | `H - 130` | `DW_COLOR_BG_CANVAS` | `1px` `DW_COLOR_BORDER_SUBTLE`, `6px` radius |
| **Right Inspector Panel** | `W - I_w` | `84` | `I_w` | `H - 114` | `DW_COLOR_BG_PANEL` | Left `1px` `DW_COLOR_BORDER_SUBTLE` |
| **Bottom Status Bar** | `0` | `H - 30` | `W` | `30` | `DW_COLOR_BG_WINDOW` | Top `1px` `DW_COLOR_BORDER_SUBTLE` |

**Inspector Width Formula**:
```c
float inspector_w = clampf(roundf(window_w * 0.30f), 340.0f, 420.0f);
```
- At `1440 x 900`: `inspector_w = 420px`, Treemap container = `1020px` (canvas well = `1004 x 770px`), Workspace height = `786px`.
- At `1280 x 800`: `inspector_w = 384px`, Treemap container = `896px` (canvas well = `880 x 670px`), Workspace height = `686px`.
- At `1024 x 680`: `inspector_w = 340px`, Treemap container = `684px` (canvas well = `668 x 550px`), Workspace height = `566px`.

---

### 2.4 Top Toolbar Specification (`52px` Height)

All toolbar items are vertically centered (`control_h = 30px`, `y = 11px`) with `12px` left/right outer horizontal padding and `10px` group spacing. Every toolbar group sits on a single clean horizontal row at all widths from `1024px` to `2560px+` (zero wrapping).

#### Left Cluster: Brand Mark And Path Breadcrumb Bar

1. **DiskWhere Brand Mark (`86px` wide)**:
   - Custom 3-layer geometric slab mark (`20 x 20px`, `x = 12, y = 16`) rendered with 3 stacked horizontal parallelograms via `SDL_RenderGeometry` (top slab `#3DD1B7`, middle slab `#EBC054`, bottom slab `#56B0F0`, `4px` tall each with `2px` gap and progressive `2px` right-step offset evoking geological diskwhere).
   - Wordmark `DiskWhere` (`15px` Sans Semibold, `DW_COLOR_TEXT_PRIMARY`, `x = 38`, left-aligned).
   - Vertical divider `1px x 20px` (`DW_COLOR_BORDER_SUBTLE`) at `x = 98`.
2. **Open Folder Button (`92px` wide at `W >= 1200`, compact icon-only `30px` at `W < 1200`)**:
   - Label: `Open Folder` (`12px` Sans Medium, `DW_COLOR_TEXT_PRIMARY`).
   - Surface: `DW_COLOR_BG_CARD` (`#1C222D`), hover `DW_COLOR_BG_CARD_HOVER` (`#232B38`), `1px` `DW_COLOR_BORDER_STRONG`, `5px` radius.
3. **Path Breadcrumb Bar (Flexible Remaining Width, `min 160px`)**:
   - Displays clickable ancestor segments from scan root to current zoom root separated by crisp `>` chevron glyphs (`DW_COLOR_TEXT_MUTED`, `6px` horizontal padding).
   - Current terminal segment renders in `DW_COLOR_TEXT_PRIMARY` (`13px` Sans Semibold); ancestor segments render in `DW_COLOR_TEXT_SECONDARY` (`13px` Sans Medium), lighting up to `DW_COLOR_BG_CARD_HOVER` pill (`4px` radius) on hover.
   - **Overflow Collapse Rule**: Always preserve the root segment (`/` or `~`) and the final 2 segments; collapse middle segments into a clickable `...` segment (`28px` wide) when total width exceeds available breadcrumb space.

#### Center-Right Cluster: Lens Segmented Control And Age Scrubber

4. **Lens Segmented Control (`284px` at `W >= 1280`, compact `228px` at `W < 1280` omitting keycap prefix)**:
   - Track: `DW_COLOR_BG_CANVAS` (`#0D1015`), `1px` `DW_COLOR_BORDER_SUBTLE`, `5px` radius, `2px` internal padding.
   - The lens keys select three modes.
     - [1] Cleanup
     - [2] Recent
     - [3] Kinds
   - The APFS lens is available through the command line.
   - Active segment fills with `DW_COLOR_BG_ELEVATED` (`#262F3F`) and `DW_COLOR_TEXT_PRIMARY` (`12px` Semibold) plus its `2px` bottom semantic indicator strip. Inactive segments use `DW_COLOR_TEXT_SECONDARY`. Keycap hint `[1]` renders in `11px` Mono `DW_COLOR_TEXT_MUTED`.
5. **Age Scrubber Pills (`188px` wide)**:
   - Track: `DW_COLOR_BG_CANVAS` (`#0D1015`), `1px` `DW_COLOR_BORDER_SUBTLE`, `5px` radius, `2px` internal padding.
   - 5 tight pills (`height 26px`, `36px` each, `4px` radius): `All`, `24h`, `7d`, `30d`, `90d`.
   - Active pill fills with `DW_COLOR_BG_ELEVATED` (`#262F3F`), `1px` `DW_COLOR_BORDER_STRONG`, and `DW_COLOR_TEXT_PRIMARY`. When any window other than `All` is active, a `2px` bottom indicator in `DW_L2_TIME_24H` (`#E65243`) signals active spotlight filtering.

#### Right Cluster: Search Filter And Rescan

6. **Search Filter Box (`196px` at `W >= 1320`, `140px` at `1024 <= W < 1320`)**:
   - Surface: `DW_COLOR_BG_CANVAS` (`#0D1015`), `1px` `DW_COLOR_BORDER_SUBTLE` (`DW_COLOR_ACCENT_FOCUS` when focused via click or `/` hotkey), `5px` radius.
   - Placeholder text: `Filter Paths` (`12px` Sans Regular, `DW_COLOR_TEXT_MUTED`), right-aligned `/` keycap badge (`18 x 18px`, `DW_COLOR_BG_CARD`, `3px` radius).
   - While non-empty, displays a match count chip (`11px` Mono, e.g., `142`) and a `16 x 16px` `X` clear button (`Esc` clears and blurs).
   - Matching behavior: case-insensitive substring match against node path/name; non-matching tiles dim using the exact same spotlight dimming formula as the Age Scrubber, and Inspector cards filter live.
7. **Rescan Button (`80px` wide at `W >= 1140`, `32px` icon-only at `W < 1140`)**:
   - Idle label: `Rescan` (`12px` Sans Medium, `DW_COLOR_TEXT_PRIMARY`, shortcut `R`).
   - Active scan state: transforms to `Cancel` with `DW_DANGER_BG` (`#331819`), `DW_DANGER_BORDER` (`#6E2B2D`), and `DW_DANGER_FG` (`#FF7B72`).

#### Responsive Width Budget Check At Minimum `1024px`

| Toolbar Element | Width At `1440px` | Width At `1024px` | Priority Rule |
|---|---|---|---|
| Brand Mark + Divider | `98px` | `98px` | Fixed |
| Open Folder Button | `92px` | `30px` (Icon) | Collapses label `< 1200px` |
| Breadcrumb Bar | `370px` (Flex) | `172px` (Flex) | Middle-collapses segments |
| Lens Segmented Control | `284px` | `228px` | Drops `[1]` prefix `< 1280px` |
| Age Scrubber Pills | `188px` | `188px` | Fixed |
| Search Filter Box | `196px` | `140px` | Compresses `< 1320px` |
| Rescan Button | `80px` | `32px` (Icon) | Collapses label `< 1140px` |
| Padding + Gaps | `132px` | `136px` | Exact `8px-10px` gaps |
| **Total** | **`1440px`** | **`1024px`** | **Zero overlap or clipping** |

---

### 2.5 Volume Telemetry Strip (`32px` Height)

Sits directly beneath the toolbar across the full window width (`padding: 0 12px`, `y = 52..84`). Reconciles scanned file totals with OS volume capacity (`statfs`) and APFS local snapshots so hidden storage is never invisible.

1. **Segmented Horizontal Capacity Bar (`width: clamp(180px, W * 0.22, 320px)`, `height: 8px`, `4px` radius, `y = 64`)**:
   - Background track: `DW_COLOR_BG_CANVAS` (`#0D1015`) with `1px` `DW_COLOR_BORDER_SUBTLE`.
   - Proportional horizontal segments separated by `1px` `#0D1015` hairlines (minimum visible width `3px` if `> 0` bytes):
     - Segment 1 (`DW_L1_SAFE_TILE` `#1E8F7B`): Safe Regenerable bytes.
     - Segment 2 (`DW_L1_CAUTION_TILE` `#BE8B2A`): Caution Re-download bytes.
     - Segment 3 (`DW_L1_REVIEW_TILE` `#B85A3A`): Review State / Agent History bytes.
     - Segment 4 (`DW_L1_PROTECTED_TILE` `#3D4E6E`): Protected / Novel Source bytes.
     - Segment 5 (`#64538A` Muted Amethyst): Hidden / APFS Local Snapshots (`volume_used - scanned_physical`, clamped `>= 0`).
     - Remaining track (`#1C222D` at 55%): Available Free Volume Space.
   - Hovering any segment shows a crisp `220px` anchored tooltip listing the exact segment name, bytes, and percentage of volume capacity.
2. **Telemetry Metric Pills (`height: 22px`, `4px` radius, `1px` `DW_COLOR_BORDER_SUBTLE`, `DW_COLOR_BG_CARD`, `8px` spacing)**:
   - **Scanned Physical Pill**: Label `Scanned Physical` (`11px` `DW_COLOR_TEXT_MUTED`) + value in `12px` Mono Bold `DW_COLOR_TEXT_PRIMARY` (e.g., `412.6 GiB`). Represents deduplicated `ALLOCSIZE`.
   - **Immediately Reclaimable Pill**: `6px` dot in `#3DD1B7` + label `Immediately Reclaimable` + value in `12px` Mono Bold `#3DD1B7` (sum of `PRIVATESIZE` for scanned safe/reclaimable nodes). Hover tooltip explains: `Bytes Freed Immediately On Delete (Excludes Shared APFS Clones And Local Snapshots)`.
   - **Hidden And Snapshots Pill**: `6px` dot in `#B09AE8` + label `Hidden And Snapshots` + value in `12px` Mono Bold `DW_COLOR_TEXT_PRIMARY` (e.g., `28.4 GiB (4 Snapshots)`) + `(i)` info glyph. Hover tooltip lists discovered APFS snapshot dates (`dw_platform_list_apfs_snapshots`) and notes `Inspect Via: diskutil apfs listSnapshots /System/Volumes/Data`.
   - **Skipped EPERM / Full Disk Access Pill** (conditionally visible whenever `errors_eperm > 0` or `!dw_platform_check_fda()`):
     - Styled in Caution tint: `DW_L1_CAUTION_BG` (`#2E2514`), `1px` `DW_L1_CAUTION_BORDER` (`#664E1C`), text `DW_L1_CAUTION_FG` (`#EBC054`).
     - Label: `Skipped EPERM (14) - Grant Full Disk Access` (compacts to `Skipped EPERM (14)` at `W < 1200`).
     - Clicking invokes `dw_platform_open_fda_settings()` (macOS Privacy Full Disk Access pane) and shows an inline tooltip explaining protected TCC directories (`Mail`, `Messages`, `Safari`, protected app containers).

---

### 2.6 Main Split Workspace: Left Treemap Canvas (~70% Width)

The Treemap Canvas Well occupies `x = 8, y = 92, w = W - I_w - 16, h = H - 130` with a `6px` rounded outer clip frame, `DW_COLOR_BG_CANVAS` (`#0D1015`) fill, and `1px` `DW_COLOR_BORDER_SUBTLE` (`#252E3C`) rim.

#### Squarified Nested Layout Visual Rules

- The canvas uses allocated bytes. The standalone treemap layout API defaults to a 10-point minimum tile, 1-point padding, and a 22-point group header.
- **Inset Hierarchy Padding**:
  - Outer canvas internal inset: `4px` all sides.
  - Depth 0 (direct children of current zoom root): `2px` gap between sibling frames; if directory tile has `w >= 84px && h >= 44px`, reserve a `20px` top header bar inside the frame and inset children by `2px` left/right/bottom.
  - Depth 1 containers: `1px` gap; reserve `18px` top header bar only when `w >= 110px && h >= 52px`.
  - Depth 2+ containers and leaf files: `1px` logical gap (`1` physical px when tile `min(w, h) < 40px`), zero extra header bar.
- **Sub-Pixel Leaf Culling**:
  - Stop subdividing a directory when remaining inner width `< 3.0px` or height `< 3.0px`, or when a child leaf would have `min(w, h) < 2.0px` or `w * h < 6.0px^2`. Render the aggregated remainder as a single cushion tile representing the parent container (keeps GPU tile count strictly `<= 25,000` quads even on 3M-file volumes for locked 120 FPS rendering).
- **Directory Group Headers (`20px` Depth-0 / `18px` Depth-1)**:
  - Drawn over the top strip of large directory frames as a crisp semi-opaque obsidian band: `#0D1015` at `72%` opacity (`#0D1015B8`), separated from inner tiles by a `1px` `#090C10` groove.
  - Left-aligned folder name (`11px` Sans Semibold `#F0F4F9`, single-line ellipsis truncation), right-aligned size (`11px` Mono Medium `#C8D3E3`, hidden if header width `< 130px`).
- **Inline Leaf Tile Labels**:
  - Drawn only when tile is non-dimmed (or hovered) and `w >= 54px && h >= 22px`.
  - Padding: `5px` horizontal, `4px` vertical.
  - Line 1: Filename (`11px` Sans Medium, truncated with `...`).
  - Line 2 (only if `h >= 38px`): Formatted size (`11px` Mono Regular, `85%` opacity of Line 1 color).
  - **Dynamic Text Contrast Pick**: Compute shaded tile relative luminance `L_tile = 0.2126 * R_lin + 0.7152 * G_lin + 0.0722 * B_lin` using the tile base color multiplied by mean cushion factor `0.77`.
    - If `L_tile <= 0.22`: render text in `DW_COLOR_TEXT_TILE_LIGHT` (`#F4F7FA`) with a crisp `1px` offset drop-shadow in `#090C10` at `65%` alpha.
    - If `L_tile > 0.22`: render text in `DW_COLOR_TEXT_TILE_DARK` (`#0D1015`) with no shadow.

#### Hover Spotlight, Parent Path Glow, And Linked Brushing

- **Direct Hover Tile**:
  - Brighten tile vertex color by `1.12x` (clamped to `1.0`).
  - Draw a `2px` crisp outer selection border in `DW_COLOR_TEXT_PRIMARY` (`#E8EEF5`) with a `1px` inner `#090C10` contrast halo so it reads crisply over both dark slate and bright amber/coral tiles.
- **Parent Path Glow**:
  - Walk up `parent` pointers from the hovered tile to the zoom root; for every ancestor directory container tile rendered on screen, stroke its perimeter with a `1px` `DW_COLOR_ACCENT_FOCUS` (`#56B0F0`) border at `60%` alpha (`#56B0F099`) and brighten its `20px` header strip to `#172536E0`.
- **Selected Tile (Single Click)**:
  - Strokes a persistent `2px` `DW_COLOR_ACCENT_FOCUS` (`#56B0F0`) border. Clicking a tile pins the Bottom Status Bar to that node even if the mouse moves to the Inspector.
- **Inspector Linked Brushing**:
  - Hovering any Culprit or Worktree card highlights the matching `node_id` tile (and its subtree if visible in the current zoom root) with a `2px` semantic-tier border (`#3DD1B7`, `#EBC054`, `#EE8E6C`, or `#98B2DE`) and dims all non-target tiles on the canvas by multiplying luminance by `0.58` so the culprit jumps out instantly. If the culprit lies outside the current zoom root, show a subtle top-center canvas pill: `Outside Current Zoom - Click Card To Jump`.

#### Floating Canvas Controls And Live Progressive Scan Overlay

- **Bottom-Right Mode Pill Group** (floats `10px` from bottom-right corner of the treemap well, `height 26px`, `#11151BE6` backdrop, `1px` `DW_COLOR_BORDER_STRONG`, `5px` radius):
  - L switches to Layers. The graphical views use allocated bytes.
  - When `DW_LENS_TIME` is active and a prior SQLite snapshot exists: `Acquired Age` / `Growth Diff` toggle button (`D` hotkey).
- **Live Progressive Scan Overlay**:
  - While `dw_scan_poll_progress` reports scanning active:
    1. Re-run squarified layout on currently discovered top-level directories at a capped cadence of **15 Hz** (every `66ms`) so the treemap visibly fills and settles in real time without frame drops.
    2. Render a non-blocking **Live Scan HUD** anchored `10px` from the bottom-left corner of the treemap well (`width 308px`, `height 52px`, `#11151BF0` surface, `1px` `DW_COLOR_BORDER_STRONG`, `6px` radius):
       - Left: 3-bar pulsing stratigraphic scan indicator (`#3DD1B7`, `#EBC054`, `#56B0F0`, cycling smoothly at `1.2s` period).
       - Top Line (`12px` Sans Semibold `DW_COLOR_TEXT_PRIMARY`): `Scanning Volume` + right-aligned elapsed time (`11px` Mono `DW_COLOR_TEXT_MUTED`, e.g., `2.4s`).
       - Bottom Line (`11px` Mono `DW_COLOR_TEXT_SECONDARY`): Live counters `1,248,400 Files | 82,110 Dirs | 384.2 GiB`.
    3. On scan completion, perform one final full layout + classification pass and fade out the Live Scan HUD over `180ms`.

---

### 2.7 Main Split Workspace: Right Culprits And Worktrees Inspector (`340px - 420px`)

Occupies `x = W - I_w, y = 84, w = I_w, h = H - 114` on `DW_COLOR_BG_PANEL` (`#161B23`).

#### Tab Header (`36px` Height)

- 2 equal-width tabs spanning `I_w` with `1px` bottom border `DW_COLOR_BORDER_SUBTLE`:
  - `Culprits` + count pill (e.g., `24` in `11px` Mono on `DW_COLOR_BG_CARD`, `3px` radius).
  - `Worktrees` + count pill (e.g., `7`).
- Active tab uses `DW_COLOR_TEXT_PRIMARY` (`13px` Sans Semibold) with a `2px` bottom bar in `DW_COLOR_ACCENT_FOCUS` (`#56B0F0`). Inactive tab uses `DW_COLOR_TEXT_SECONDARY` (`13px` Sans Medium). Toggleable via hotkey `T`.

#### Top KPI Summary Strip (`80px` Height Including Padding)

- Container padding: `10px 10px 6px 10px`.
- 3 equal-width KPI tiles separated by `6px` gaps (`height: 64px`, `5px` radius, `DW_COLOR_BG_CARD` `#1C222D`, `1px` `DW_COLOR_BORDER_SUBTLE`):
  1. **Tile 1**: Title `Safe To Clean` (`11px` Sans Medium `DW_COLOR_TEXT_MUTED`, 1-line clipped) / Value (`15px` Mono Bold `#3DD1B7`, e.g., `48.2 GiB`) / Subtext (`11px` Sans Regular `DW_COLOR_TEXT_SECONDARY`, e.g., `14 Items`).
  2. **Tile 2**: Title `Agent And Worktree Bloat` (compacts to `Agent Bloat` when `I_w < 370px`) / Value (`15px` Mono Bold `#EBC054`, e.g., `19.6 GiB`) / Subtext (`11px` Sans Regular `DW_COLOR_TEXT_SECONDARY`, e.g., `6 Worktrees`).
  3. **Tile 3**: Title `Recent 7d Growth` / Value (`15px` Mono Bold `#F57068` if `+delta`, `#3DD1B7` if `-delta`, `#8A99AE` if no prior snapshot, e.g., `+11.4 GiB` or `First Scan`) / Subtext (`11px` Sans Regular `DW_COLOR_TEXT_SECONDARY`, e.g., `Since Dec 14` or `Baseline Saved`).
- Clicking KPI Tile 1 switches to Lens 1 (`Safety`) and filters/scrolls to Safe culprits; clicking KPI Tile 2 switches to the `Worktrees` tab; clicking KPI Tile 3 switches to Lens 2 (`Time`) with `7d` Age Scrubber active.

#### Scrollable Ranked Card List (`height = H - 114 - 36 - 80`)

- Padding: `6px 10px 10px 10px`, vertical card gap `8px`.
- Virtualized scrolling: compute `first_visible = floor(scroll_y / (card_h + 8))` and render only visible cards plus 2 overscan cards.
- Custom thin scrollbar on the right edge (`width 4px`, `2px` inset from panel right edge, thumb `#38465C`, hover `#56B0F0`, `2px` radius).

#### Culprit Card Anatomy (`height: 102px`, `padding: 10px`, `5px` radius)

- Surface: `DW_COLOR_BG_CARD` (`#1C222D`), hover `DW_COLOR_BG_CARD_HOVER` (`#232B38`).
- Border: `1px` `DW_COLOR_BORDER_SUBTLE`, shifting to the card's semantic border color on hover/selection. Plus a `3px` left accent stripe (`0px` inner seam) colored by Safety Tier (`#1E8F7B` Safe, `#BE8B2A` Caution, `#B85A3A` Review, `#3D4E6E` Protected).
- **Row 1 (`y + 10`, `height 18px`)**:
  - Left: Culprit Title (`13px` Sans Semibold `DW_COLOR_TEXT_PRIMARY`, e.g., `Xcode DerivedData`, `Playwright Browsers`, `Antigravity Recordings`, `Ollama Model Cache`), truncated with ellipsis leaving `8px` gap before badge.
  - Right: Safety Tier Badge pill (`height 18px`, `padding 0 6px`, `4px` radius, `11px` Sans Semibold): `Safe`, `Caution`, `Review`, or `Protected`.
- **Row 2 (`y + 32`, `height 16px`)**:
  - Left: Physical Size (`13px` Mono Bold `DW_COLOR_TEXT_PRIMARY`, e.g., `64.2 GiB`).
  - Middle: Reclaimable or Growth tag (`11px` Mono Medium):
    - If `private_size < alloc_size`: `18.4 GiB Reclaimable` (`DW_COLOR_TEXT_SECONDARY`).
    - Else if `growth_7d > 0`: `+4.2 GiB / 7d` (`#F57068`).
    - Else: `100% Reclaimable` (`#3DD1B7`).
  - Right optional chips (`11px` Sans Medium, `4px` radius):
    - If `is_process_running`: `Running` chip (`DW_L1_CAUTION_FG` on `DW_L1_CAUTION_BG`).
    - If `is_duplicate_model`: `Duplicate` chip (`DW_L3_APFS_SPARSE_FG` on `DW_L3_APFS_SPARSE_BG`).
- **Row 3 (`y + 52`, `height 16px`)**:
  - Short 1-line explanation (`12px` Sans Regular `DW_COLOR_TEXT_SECONDARY`, single-line ellipsis), e.g., `Regenerable Build Artifacts Beside Cargo.toml`.
- **Row 4 (`y + 72`, `height 22px`, `6px` gap between buttons)**:
  - Compact action buttons (`11px` Sans Medium, `height 22px`, `padding 0 8px`, `4px` radius, `DW_COLOR_BG_ELEVATED` fill, `1px` `DW_COLOR_BORDER_STRONG`, hover `#313D52`):
    - `Reveal` (calls `dw_platform_reveal_in_file_manager`).
    - `Trash` (calls `dw_platform_move_to_trash` directly for `Safe` when `!is_process_running`, or opens Safety Guard confirmation dialog for `Caution`/`Review`/`Protected` or running processes; styled with `DW_DANGER_FG` text on hover).
    - `Copy Cmd` (copies `cli_clean_cmd` via `dw_platform_copy_clipboard` when non-empty; flips text to `Copied` in `#3DD1B7` for `1500ms`).

#### Worktree Card Anatomy (`height: 112px`, `padding: 10px`, `5px` radius)

- Left `3px` accent stripe keyed to `DwWorktreeStatus`:
  - `SAFE_REMOVE` -> `#1E8F7B`, Badge `Safe`.
  - `NEEDS_DECISION` -> `#B85A3A`, Badge `Review`.
  - `KEEP_ACTIVE` -> `#3D4E6E`, Badge `Keep Active`.
- **Row 1 (`y + 10`, `height 18px`)**:
  - Left: Repository Name and Branch (`13px` Sans Semibold `DW_COLOR_TEXT_PRIMARY`, e.g., `diskwhere / feat-apfs-clones`).
  - Right: Origin tag (`Codex`, `Claude`, `Cursor`, `Git` in `11px` Mono `DW_COLOR_TEXT_MUTED`) + Status Badge (`Safe`, `Review`, `Keep Active`).
- **Row 2 (`y + 32`, `height 16px`)**:
  - Total physical size (`13px` Mono Bold) + Build artifacts breakdown (`11px` Mono `DW_L1_SAFE_FG`, e.g., `3.8 GiB Build Artifacts`) + git state flag pill (`Merged`, `Dirty`, `Locked`, `Orphaned`, or `Ignored Secrets`).
- **Row 3 (`y + 52`, `height 16px`)**:
  - Short 1-line reason (`12px` Sans Regular `DW_COLOR_TEXT_SECONDARY`), e.g., `Clean Branch Merged Into Main With 3.4 GiB Node Modules`.
- **Row 4 (`y + 78`, `height 22px`, `6px` gap)**:
  - `Reveal`
  - Primary cleanup action:
    - If `SAFE_REMOVE`: `Prune` (runs `dw_worktree_remove_safe` after re-verifying clean merged status).
    - Artifact cleanup requires a live, scoped, inactive checkout and completed checks on all selected artifact folders. Block the entire operation if a candidate contains a secret or could not be inspected.
  - Stale registrations require manual review. Never offer a repository-wide prune as a single-item action.

#### Empty States (Actionable Direction, Never Vague)

- **Empty Culprits List**: Centered `13px` Title `No Cleanup Culprits In Current View` + `12px` helper `Zoom Out Or Clear Path Filter To Inspect Full Volume` + `Reset Filters` button.
- **Empty Worktrees List**: Centered `13px` Title `No Git Worktrees Found` + `12px` helper `Scan Home Directory Or Developer Root To Inspect Linked Agent Worktrees`.

---

### 2.8 Bottom Status Bar (`30px` Height)

Full width (`y = H - 30`), `DW_COLOR_BG_WINDOW` (`#11151B`), `1px` top border `DW_COLOR_BORDER_SUBTLE`, `padding: 0 12px`, `12px` baseline typography. Displays the currently hovered treemap node, falling back to the selected node, falling back to the current zoom root.

Left-to-right horizontal layout (separated by `1px x 14px` vertical hairline dividers `#252E3C` with `10px` horizontal margin):

1. **Full Path (Flexible Width, `min 200px`, `12px` Mono `DW_COLOR_TEXT_PRIMARY`)**:
   - Give the path priority over statistics. Wrap it when available space permits.
2. **Physical Size (`12px` Mono Bold `DW_COLOR_TEXT_PRIMARY`)**:
   - Example: `64.2 GiB Physical`.
   - If `DW_FLAG_SPARSE`, `DW_FLAG_COMPRESSED`, or `DW_FLAG_DATALESS` is set, append logical size in secondary text: `(128.0 GiB Logical)`.
3. **Reclaimable Bytes (`12px` Mono Medium)**:
   - Displays `private_size`: e.g., `64.2 GiB Reclaimable` (`#3DD1B7`) when `private_size > 0`, or `0 B Reclaimable (Clone Or Snapshot)` (`#EBC054`) when `alloc_size > 0 && private_size == 0`.
4. **Acquired Age And Growth Delta (`12px` Mono `DW_COLOR_TEXT_SECONDARY`)**:
   - Relative age from `acquired_time = max(birthtime, mtime)`: `2h Ago`, `3d Ago`, `14d Ago`, `8mo Ago`, `2y Ago`.
   - If SQLite snapshot diff is loaded and `subtree_growth_delta != 0`, append growth delta in semantic color (`#F57068` for growth, `#3DD1B7` for shrink): `+4.2 GiB / 7d`.
5. **Safety Tier Pill And Short Reason (Right-Aligned)**:
   - Compact `18px` pill (`Safe`, `Caution`, `Review`, `Protected`) + short 1-line reason (`12px` Sans Regular `DW_COLOR_TEXT_SECONDARY`, truncated cleanly if narrow, hidden at `W < 1150px` while keeping the Safety Tier pill visible).

---

## 3. Exact Color System (RGBA Hex And Linear Values)

Every color below specifies 8-digit RGBA Hex (`#RRGGBBAA`), normalized sRGB float `(r, g, b, a)` for direct `SDL_FColor` usage in standard sRGB SDL3 renderers, and exact IEC 61966-2-1 linear float `(r, g, b, a)` for physically accurate luminance calculation and linear-space blending.

### 3.1 Base Surfaces, Hairlines, And Typography

| Token Name | RGBA Hex | sRGB Float `(r, g, b, a)` | Linear Float `(r, g, b, a)` | Role |
|---|---|---|---|---|
| `DW_COLOR_BG_WINDOW` | `#11151BFF` | `(0.0667, 0.0824, 0.1059, 1.00)` | `(0.0056, 0.0075, 0.0110, 1.00)` | Toolbar, Status Bar, Outer Frame |
| `DW_COLOR_BG_CANVAS` | `#0D1015FF` | `(0.0510, 0.0627, 0.0824, 1.00)` | `(0.0040, 0.0052, 0.0075, 1.00)` | Recessed Treemap Well, Control Tracks |
| `DW_COLOR_BG_PANEL` | `#161B23FF` | `(0.0863, 0.1059, 0.1373, 1.00)` | `(0.0080, 0.0110, 0.0168, 1.00)` | Inspector Panel, Telemetry Strip |
| `DW_COLOR_BG_CARD` | `#1C222DFF` | `(0.1098, 0.1333, 0.1765, 1.00)` | `(0.0116, 0.0160, 0.0262, 1.00)` | KPI Tiles, Inspector Cards, Buttons |
| `DW_COLOR_BG_CARD_HOVER` | `#232B38FF` | `(0.1373, 0.1686, 0.2196, 1.00)` | `(0.0168, 0.0242, 0.0395, 1.00)` | Hovered Cards, Hovered Buttons |
| `DW_COLOR_BG_ELEVATED` | `#262F3FFF` | `(0.1490, 0.1843, 0.2471, 1.00)` | `(0.0194, 0.0284, 0.0497, 1.00)` | Active Segment, Context Menu, Modals |
| `DW_COLOR_BORDER_SUBTLE` | `#252E3CFF` | `(0.1451, 0.1804, 0.2353, 1.00)` | `(0.0185, 0.0273, 0.0452, 1.00)` | Structural 1px Hairlines, Card Rims |
| `DW_COLOR_BORDER_STRONG` | `#38465CFF` | `(0.2196, 0.2745, 0.3608, 1.00)` | `(0.0395, 0.0612, 0.1070, 1.00)` | Active Rims, Button Outlines, Popovers |
| `DW_COLOR_BORDER_GROOVE` | `#090C10FF` | `(0.0353, 0.0471, 0.0627, 1.00)` | `(0.0027, 0.0037, 0.0052, 1.00)` | Treemap Seam Grooves, Shadow Halos |
| `DW_COLOR_TEXT_PRIMARY` | `#E8EEF5FF` | `(0.9098, 0.9333, 0.9608, 1.00)` | `(0.8070, 0.8550, 0.9131, 1.00)` | Primary Headings, Values, Active Labels |
| `DW_COLOR_TEXT_SECONDARY` | `#9FAEC2FF` | `(0.6235, 0.6824, 0.7608, 1.00)` | `(0.3467, 0.4233, 0.5395, 1.00)` | Card Reasons, Ancestor Crumbs, Meta |
| `DW_COLOR_TEXT_MUTED` | `#8A99AEFF` | `(0.5412, 0.6000, 0.6824, 1.00)` | `(0.2542, 0.3185, 0.4233, 1.00)` | Keycaps, Subtle Labels, Placeholders |
| `DW_COLOR_TEXT_TILE_LIGHT` | `#F4F7FAFF` | `(0.9569, 0.9686, 0.9804, 1.00)` | `(0.9047, 0.9301, 0.9560, 1.00)` | Text On Dark Treemap Tiles (`L <= 0.22`) |
| `DW_COLOR_TEXT_TILE_DARK` | `#0D1015FF` | `(0.0510, 0.0627, 0.0824, 1.00)` | `(0.0040, 0.0052, 0.0075, 1.00)` | Text On Bright Treemap Tiles (`L > 0.22`) |
| `DW_COLOR_ACCENT_FOCUS` | `#56B0F0FF` | `(0.3373, 0.6902, 0.9412, 1.00)` | `(0.0931, 0.4342, 0.8714, 1.00)` | Focus Ring, Selection Rim, Parent Glow |
| `DW_COLOR_ACCENT_DANGER` | `#F57068FF` | `(0.9608, 0.4392, 0.4078, 1.00)` | `(0.9131, 0.1620, 0.1384, 1.00)` | Destructive Text, Positive Growth Alert |
| `DW_DANGER_FG` | `#FF7B72FF` | `(1.0000, 0.4824, 0.4471, 1.00)` | `(1.0000, 0.1981, 0.1683, 1.00)` | Danger Button Text / Protected Warning |
| `DW_DANGER_BG` | `#331819FF` | `(0.2000, 0.0941, 0.0980, 1.00)` | `(0.0331, 0.0091, 0.0097, 1.00)` | Danger Button Fill / Warning Banner Fill |
| `DW_DANGER_BORDER` | `#6E2B2DFF` | `(0.4314, 0.1686, 0.1765, 1.00)` | `(0.1559, 0.0242, 0.0262, 1.00)` | Danger Button / Warning Banner Border |

#### Verified WCAG AA Contrast Matrix

| Foreground Token | On `BG_WINDOW` | On `BG_PANEL` | On `BG_CARD` | On `BG_ELEVATED` | WCAG Status |
|---|---|---|---|---|---|
| `DW_COLOR_TEXT_PRIMARY` | `15.68:1` | `14.80:1` | `13.66:1` | `11.52:1` | Pass AAA |
| `DW_COLOR_TEXT_SECONDARY` | `8.12:1` | `7.66:1` | `7.07:1` | `5.96:1` | Pass AA+ |
| `DW_COLOR_TEXT_MUTED` | `6.32:1` | `5.96:1` | `5.51:1` | `4.64:1` | Pass AA |
| `DW_COLOR_ACCENT_FOCUS` | `7.73:1` | `7.29:1` | `6.74:1` | `5.68:1` | Pass AA+ |
| `DW_COLOR_ACCENT_DANGER` | `6.45:1` | `6.09:1` | `5.62:1` | `4.74:1` | Pass AA |

---

### 3.2 Lens 1: Safety And Regenerability (`DW_LENS_SAFETY`)

Four calm, unmistakable mineral pigment families. Novel source and protected user data stay recessive in deep basalt slate-indigo so cleanable teal caches and amber/copper agent bloat stand out immediately.

| Semantic Tier (`DwSafetyTier`) | Role | Token Name | RGBA Hex | sRGB Float `(r, g, b, a)` | Linear Float `(r, g, b, a)` | Badge Contrast |
|---|---|---|---|---|---|---|
| `DW_SAFETY_SAFE_REGENERABLE` | Treemap Tile | `DW_L1_SAFE_TILE` | `#1E8F7BFF` | `(0.1176, 0.5608, 0.4824, 1.00)` | `(0.0130, 0.2747, 0.1981, 1.00)` | - |
| `DW_SAFETY_SAFE_REGENERABLE` | Badge Text | `DW_L1_SAFE_FG` | `#3DD1B7FF` | `(0.2392, 0.8196, 0.7176, 1.00)` | `(0.0467, 0.6376, 0.4735, 1.00)` | `7.59:1` |
| `DW_SAFETY_SAFE_REGENERABLE` | Badge Fill | `DW_L1_SAFE_BG` | `#122E2AFF` | `(0.0706, 0.1804, 0.1647, 1.00)` | `(0.0060, 0.0273, 0.0232, 1.00)` | - |
| `DW_SAFETY_SAFE_REGENERABLE` | Badge Border | `DW_L1_SAFE_BORDER` | `#1F5E54FF` | `(0.1216, 0.3686, 0.3294, 1.00)` | `(0.0137, 0.1119, 0.0887, 1.00)` | - |
| `DW_SAFETY_CAUTION_REDOWNLOAD` | Treemap Tile | `DW_L1_CAUTION_TILE` | `#BE8B2AFF` | `(0.7451, 0.5451, 0.1647, 1.00)` | `(0.5149, 0.2582, 0.0232, 1.00)` | - |
| `DW_SAFETY_CAUTION_REDOWNLOAD` | Badge Text | `DW_L1_CAUTION_FG` | `#EBC054FF` | `(0.9216, 0.7529, 0.3294, 1.00)` | `(0.8308, 0.5271, 0.0887, 1.00)` | `8.77:1` |
| `DW_SAFETY_CAUTION_REDOWNLOAD` | Badge Fill | `DW_L1_CAUTION_BG` | `#2E2514FF` | `(0.1804, 0.1451, 0.0784, 1.00)` | `(0.0273, 0.0185, 0.0070, 1.00)` | - |
| `DW_SAFETY_CAUTION_REDOWNLOAD` | Badge Border | `DW_L1_CAUTION_BORDER` | `#664E1CFF` | `(0.4000, 0.3059, 0.1098, 1.00)` | `(0.1329, 0.0762, 0.0116, 1.00)` | - |
| `DW_SAFETY_REVIEW_STATE` | Treemap Tile | `DW_L1_REVIEW_TILE` | `#B85A3AFF` | `(0.7216, 0.3529, 0.2275, 1.00)` | `(0.4793, 0.1022, 0.0423, 1.00)` | - |
| `DW_SAFETY_REVIEW_STATE` | Badge Text | `DW_L1_REVIEW_FG` | `#EE8E6CFF` | `(0.9333, 0.5569, 0.4235, 1.00)` | `(0.8550, 0.2705, 0.1500, 1.00)` | `6.74:1` |
| `DW_SAFETY_REVIEW_STATE` | Badge Fill | `DW_L1_REVIEW_BG` | `#301B15FF` | `(0.1882, 0.1059, 0.0824, 1.00)` | `(0.0296, 0.0110, 0.0075, 1.00)` | - |
| `DW_SAFETY_REVIEW_STATE` | Badge Border | `DW_L1_REVIEW_BORDER` | `#6B3624FF` | `(0.4196, 0.2118, 0.1412, 1.00)` | `(0.1470, 0.0369, 0.0176, 1.00)` | - |
| `DW_SAFETY_PROTECTED_NOVEL` | Treemap Tile | `DW_L1_PROTECTED_TILE` | `#3D4E6EFF` | `(0.2392, 0.3059, 0.4314, 1.00)` | `(0.0467, 0.0762, 0.1559, 1.00)` | - |
| `DW_SAFETY_PROTECTED_NOVEL` | Badge Text | `DW_L1_PROTECTED_FG` | `#98B2DEFF` | `(0.5961, 0.6980, 0.8706, 1.00)` | `(0.3140, 0.4452, 0.7305, 1.00)` | `7.32:1` |
| `DW_SAFETY_PROTECTED_NOVEL` | Badge Fill | `DW_L1_PROTECTED_BG` | `#1A2334FF` | `(0.1020, 0.1373, 0.2039, 1.00)` | `(0.0103, 0.0168, 0.0343, 1.00)` | - |
| `DW_SAFETY_PROTECTED_NOVEL` | Badge Border | `DW_L1_PROTECTED_BORDER` | `#344463FF` | `(0.2039, 0.2667, 0.3882, 1.00)` | `(0.0343, 0.0578, 0.1248, 1.00)` | - |

#### Directory-Depth Shading And Sibling Separation Formula (Applies To All Lenses)

To keep nested blocks of the same semantic family visually legible without breaking tier identity:

```c
// rel_depth = clamp_int(tile_depth - root_depth, 0, 6)
float depth_mult = 1.0f - 0.042f * (float)rel_depth; // 1.00 at depth 0 down to 0.748 at depth 6
uint32_t h = (node_id * 2654435761u) >> 28;          // 0..15 deterministic hash
float sibling_jitter = ((float)h - 7.5f) * 0.004f;   // -0.030 to +0.030 subtle value shift
float mult = clampf(depth_mult + sibling_jitter, 0.68f, 1.04f);
out_r = clampf(base_r * mult, 0.0f, 1.0f);
out_g = clampf(base_g * mult, 0.0f, 1.0f);
out_b = clampf(base_b * mult, 0.0f, 1.0f);
```

---

### 3.3 Lens 2: Time And Growth (`DW_LENS_TIME`)

#### Mode A: Acquired Age Heatmap (Default Zero-Setup Mode)

Uses `acquired_time = max(birthtime, mtime)` for files and byte-weighted `subtree_weighted_age` for directories. Interpolated piecewise-linearly in sRGB over logarithmic age `t = log2f(age_hours + 1.0f)` so recently acquired storage (`< 24h` and `< 7d`) resolves sharply against older files.

| Stop Knot | Age | `log2(hours + 1)` | Token Name | RGBA Hex | sRGB Float `(r, g, b, a)` | Linear Float `(r, g, b, a)` |
|---|---|---|---|---|---|---|
| Stop 0 | `<= 24h` (Hot) | `0.000 - 4.644` | `DW_L2_TIME_24H` | `#E65243FF` | `(0.9020, 0.3216, 0.2627, 1.00)` | `(0.7913, 0.0844, 0.0561, 1.00)` |
| Stop 1 | `7d` (168h) | `7.401` | `DW_L2_TIME_7D` | `#DC8535FF` | `(0.8627, 0.5216, 0.2078, 1.00)` | `(0.7157, 0.2346, 0.0356, 1.00)` |
| Stop 2 | `30d` (720h) | `9.494` | `DW_L2_TIME_30D` | `#C4A43FFF` | `(0.7686, 0.6431, 0.2471, 1.00)` | `(0.5520, 0.3712, 0.0497, 1.00)` |
| Stop 3 | `90d` (2160h) | `11.077` | `DW_L2_TIME_90D` | `#566E86FF` | `(0.3373, 0.4314, 0.5255, 1.00)` | `(0.0931, 0.1559, 0.2384, 1.00)` |
| Stop 4 | `>= 365d` (Old) | `>= 13.097` | `DW_L2_TIME_OLD` | `#2D394AFF` | `(0.1765, 0.2235, 0.2902, 1.00)` | `(0.0262, 0.0409, 0.0685, 1.00)` |

Exact interpolation rule:
- If `age_hours <= 24.0f`: hold `DW_L2_TIME_24H` with slight warmth ramp (`<= 2h` gets `1.05x` brightness clamped to `1.0`).
- For `age_hours > 24.0f`: compute `t = log2f(age_hours + 1.0f)` and linearly interpolate between the enclosing knot pair `(4.644, 7.401, 9.494, 11.077, 13.097)`. Clamp `t >= 13.097` to `DW_L2_TIME_OLD`.

#### Mode B: Diverging Snapshot Growth Diff (`D` Hotkey When SQLite Snapshot Available)

Highlights in-place append growth (Docker `.raw` images, SQLite DBs, logs, packfiles) computed from `subtree_growth_delta`.

| Diff Level | Signed Log Score `s` | Token Name | RGBA Hex | sRGB Float `(r, g, b, a)` | Linear Float `(r, g, b, a)` |
|---|---|---|---|---|---|
| High Growth (`>= +10 GiB`) | `+1.0` | `DW_L2_DIFF_GROW_HI` | `#E24A4AFF` | `(0.8863, 0.2902, 0.2902, 1.00)` | `(0.7605, 0.0685, 0.0685, 1.00)` |
| Moderate Growth (`~+100 MiB`) | `+0.5` | `DW_L2_DIFF_GROW_LO` | `#BF684AFF` | `(0.7490, 0.4078, 0.2902, 1.00)` | `(0.5210, 0.1384, 0.0685, 1.00)` |
| Unchanged (`0 B`) | `0.0` | `DW_L2_DIFF_ZERO` | `#2E3847FF` | `(0.1804, 0.2196, 0.2784, 1.00)` | `(0.0273, 0.0395, 0.0630, 1.00)` |
| Moderate Shrink (`~-100 MiB`) | `-0.5` | `DW_L2_DIFF_SHRINK_LO` | `#2D7B6EFF` | `(0.1765, 0.4824, 0.4314, 1.00)` | `(0.0262, 0.1981, 0.1559, 1.00)` |
| High Shrink (`<= -10 GiB`) | `-1.0` | `DW_L2_DIFF_SHRINK_HI` | `#24A88EFF` | `(0.1412, 0.6588, 0.5569, 1.00)` | `(0.0176, 0.3916, 0.2705, 1.00)` |

Exact signed log mapping formula:
```c
// delta_bytes is signed int64_t from snapshot diff
float abs_mb = fabsf((float)delta_bytes) / (1024.0f * 1024.0f);
float mag = clampf(log10f(1.0f + abs_mb) / 4.0f, 0.0f, 1.0f); // saturates at 10,000 MiB (~10 GiB)
float s = (delta_bytes >= 0) ? mag : -mag;
// Interpolate piecewise across stops: -1.0, -0.5, 0.0, +0.5, +1.0
```

#### Age Scrubber Spotlight Dimming Formula (Active Across All 4 Lenses)

When `age_window != DW_AGE_ALL` (`24h`, `7d`, `30d`, `90d`) OR when a Search Filter query is active:

- **Matching Tiles** (file acquired within window, or directory with matching bytes, or matching search query):
  - Render at `100%` lens saturation and `100%` luminance.
  - Stroke a crisp `1px` spotlight rim in `#FFFFFF` at `28%` alpha (`#FFFFFF47`) when tile `min(w, h) >= 12px`.
- **Non-Matching Tiles** (`dimmed = true`):
  - Desaturate by `78%` (retaining `22%` original hue identity), attenuate brightness to `42%`, and blend `60%` over `DW_COLOR_BG_CANVAS` (`#0D1015`):
```c
const float bg_r = 0.0510f, bg_g = 0.0627f, bg_b = 0.0824f;
float gray = 0.2126f * r + 0.7152f * g + 0.0722f * b;
float dr = (gray + 0.22f * (r - gray)) * 0.42f;
float dg = (gray + 0.22f * (g - gray)) * 0.42f;
float db = (gray + 0.22f * (b - gray)) * 0.42f;
out_r = bg_r + 0.60f * (dr - bg_r);
out_g = bg_g + 0.60f * (dg - bg_g);
out_b = bg_b + 0.60f * (db - bg_b);
```
  - Verified dimmed reference outputs: `#1E8F7B` -> `#1E2526`, `#BE8B2A` -> `#2C2A27`, `#E65243` -> `#282122`, `#2D394A` -> `#131517`. Old tiles stay quietly legible as spatial map context while newly acquired giants pop off the canvas immediately.

---

### 3.4 APFS and Storage (Command-Line Lens)

Evaluated in strict flag priority order so overlapping filesystem attributes resolve deterministically:

| Priority | Condition (`DwNodeFlags`) | Label | Token Name | RGBA Hex | sRGB Float `(r, g, b, a)` | Linear Float `(r, g, b, a)` |
|---|---|---|---|---|---|---|
| 1 | `DW_FLAG_DATALESS` | Dataless iCloud | `DW_L3_APFS_DATALESS` | `#4B5768FF` | `(0.2941, 0.3412, 0.4078, 1.00)` | `(0.0704, 0.0953, 0.1384, 1.00)` |
| 1 (Overlay) | `DW_FLAG_DATALESS` Hatch | 45-Deg Diagonal Hatch | `DW_L3_APFS_DATALESS_HATCH` | `#74849B8C` | `(0.4549, 0.5176, 0.6078, 0.55)` | `(0.1746, 0.2307, 0.3278, 0.55)` |
| 2 | `DW_FLAG_CLONE_SHARED` | APFS CoW Clone | `DW_L3_APFS_CLONE` | `#2698BAFF` | `(0.1490, 0.5961, 0.7294, 1.00)` | `(0.0194, 0.3140, 0.4910, 1.00)` |
| 3 | `DW_FLAG_PURGEABLE` | Purgeable Storage | `DW_L3_APFS_PURGEABLE` | `#BE8B2AFF` | `(0.7451, 0.5451, 0.1647, 1.00)` | `(0.5149, 0.2582, 0.0232, 1.00)` |
| 4 | `DW_FLAG_SPARSE \| DW_FLAG_COMPRESSED` | Sparse Or Compressed | `DW_L3_APFS_SPARSE` | `#7C63B8FF` | `(0.4863, 0.3882, 0.7216, 1.00)` | `(0.2016, 0.1248, 0.4793, 1.00)` |
| 5 | `DW_FLAG_HARDLINK_DUP` | Hardlink Alias | `DW_L3_APFS_HARDLINK` | `#3A7C96FF` | `(0.2275, 0.4863, 0.5882, 1.00)` | `(0.0423, 0.2016, 0.3050, 1.00)` |
| 6 | Default | Unique Physical | `DW_L3_APFS_UNIQUE` | `#334156FF` | `(0.2000, 0.2549, 0.3373, 1.00)` | `(0.0331, 0.0529, 0.0931, 1.00)` |

- **Badge Text / Fill Pairs (WCAG AA Verified)**:
  - Clone: `#52CCF0` on `#132B34` (`7.91:1`)
  - Sparse / Compressed: `#B09AE8` on `#231D34` (`6.66:1`)
  - Purgeable: `#EBC054` on `#2E2514` (`8.77:1`)
  - Dataless: `#A4B2C4` on `#1E2530` (`7.15:1`)
- Dataless placeholders have zero allocated bytes and occupy no treemap area.

---

### 3.5 Kinds (Default Lens)

Eight muted, luminance-balanced extension categories spaced cleanly around the hue wheel with zero neon clash:

| Category | Representative Extensions | Token Name | RGBA Hex | sRGB Float `(r, g, b, a)` | Linear Float `(r, g, b, a)` |
|---|---|---|---|---|---|
| **Code** | `.c .h .cpp .rs .go .ts .tsx .js .jsx .py .swift .zig .java .kt .rb .sh .sql .html .css .json .yaml .toml .xml` | `DW_L4_TYPE_CODE` | `#3B7AA6FF` | `(0.2314, 0.4784, 0.6510, 1.00)` | `(0.0437, 0.1946, 0.3813, 1.00)` |
| **Binaries And Libs** | `.o .a .so .dylib .dll .exe .bin .wasm .rlib .rmeta .pyc .class .jar .framework .app .dSYM` | `DW_L4_TYPE_BINARY` | `#6268A6FF` | `(0.3843, 0.4078, 0.6510, 1.00)` | `(0.1221, 0.1384, 0.3813, 1.00)` |
| **Media** | `.mp4 .mov .mkv .webm .png .jpg .jpeg .webp .heic .gif .svg .psd .wav .mp3 .flac .aac .tiff .raw` | `DW_L4_TYPE_MEDIA` | `#A65872FF` | `(0.6510, 0.3451, 0.4471, 1.00)` | `(0.3813, 0.0976, 0.1683, 1.00)` |
| **Archives And VMs** | `.zip .tar .gz .tgz .zst .xz .bz2 .7z .rar .dmg .iso .pkg .whl .deb .rpm .qcow2 .vmdk .vdi` | `DW_L4_TYPE_ARCHIVE` | `#AE7D3AFF` | `(0.6824, 0.4902, 0.2275, 1.00)` | `(0.4233, 0.2051, 0.0423, 1.00)` |
| **Databases And Logs** | `.db .sqlite .sqlite3 .sqlite-wal .jsonl .log .vscdb .ldb .parquet .duckdb .csv` | `DW_L4_TYPE_DB_LOG` | `#398A7CFF` | `(0.2235, 0.5412, 0.4863, 1.00)` | `(0.0409, 0.2542, 0.2016, 1.00)` |
| **Models And Weights** | `.gguf .safetensors .pt .pth .ckpt .onnx .mlmodel .mlpackage .mlx .ggml` | `DW_L4_TYPE_MODEL` | `#845BA6FF` | `(0.5176, 0.3569, 0.6510, 1.00)` | `(0.2307, 0.1046, 0.3813, 1.00)` |
| **Documents** | `.pdf .md .txt .docx .xlsx .pptx .rtf .epub .pages .numbers .key .tex` | `DW_L4_TYPE_DOC` | `#668652FF` | `(0.4000, 0.5255, 0.3216, 1.00)` | `(0.1329, 0.2384, 0.0844, 1.00)` |
| **Other** | Extensionless or unclassified files | `DW_L4_TYPE_OTHER` | `#495465FF` | `(0.2863, 0.3294, 0.3961, 1.00)` | `(0.0666, 0.0887, 0.1301, 1.00)` |

#### Canvas Palette And Rings Colors

The canvas palette lives in `src/cushion.c`. Legends read it through `dw_cushion_kind_color()`, `dw_cushion_tier_color()` and `dw_cushion_age_color()`, so a key always shows the color on the canvas.

| Kinds | Color | Recent | Color | Cleanup | Color |
|---|---|---|---|---|---|
| Code | `#36B7CC` | Under 24 Hours | `#FF5B4B` | Safe | `#22D3A6` |
| Binaries | `#9574E2` | 7 Days | `#FF9A3C` | Caution | `#FFB648` |
| Media | `#D96C9A` | 30 Days | `#EDC84A` | Review | `#FF705D` |
| Archives | `#E98A38` | 90 Days | `#5E86D2` | Your Files | `#62708F` |
| Databases | `#A7BD48` | 1 Year And Older | `#46538A` | | |
| Models | `#EABF43` | | | | |
| Docs | `#51BE91` | | | | |
| Other | `#6C8FD6` | | | | |

Rings start from the same color and shift it in OKLCH:

- Siblings step through a fixed sequence of hues: up to 11 degrees for a known kind, 30 degrees for `Other` and `Your Files`, 4 degrees where the hue itself is the message (tiers and ages). A folder passes 55% of its step on to its children.
- Each ring outward is 0.013 lighter and 5% less saturated. Neighbors alternate by 0.032 in lightness.
- Small items share one dark slice in the hue that holds most of their bytes.
- In Recent, a folder shows the age that its newest 15% of bytes stay under. Wedges older than the chosen window stay on the ramp at about three quarters of the lightness.

---

## 4. Cushion Rendering and Reference Texture

The main canvas uses the per-pixel rasterizer in src/cushion.c. Its default initial height is 0.68, attenuation is 0.72, and ambient illumination is 0.28. The following texture model is a reference for the separate texture generator.

### 4.1 Exact Mathematical Model

For every texel coordinate `(px, py)` with `0 <= px < 64`, `0 <= py < 64`:

1. **Texel-Center Normalized Coordinates**:
   $$u = \frac{px + 0.5}{64.0}, \qquad v = \frac{py + 0.5}{64.0}$$
   $$x = 2u - 1 \in (-1, 1), \qquad y = 2v - 1 \in (-1, 1)$$

2. **Additive Parabolic Cushion Ridge Normal** (ridge height $h_0 = 0.40$):
   $$z(x, y) = h_0 (1 - x^2) + h_0 (1 - y^2)$$
   $$\vec{n} = \left(-\frac{\partial z}{\partial x}, -\frac{\partial z}{\partial y}, 1\right) = (2 h_0 x,\; 2 h_0 y,\; 1.0), \qquad \vec{N} = \frac{\vec{n}}{\|\vec{n}\|}$$

3. **Directional Top-Left Key Light And Blinn-Phong Half-Vector** (screen space: $+x$ right, $+y$ down, $+z$ toward viewer):
   $$\vec{L} = \text{normalize}(-0.38, -0.48, 0.7906) = (-0.380029,\; -0.480036,\; 0.790660)$$
   $$\vec{V} = (0, 0, 1), \qquad \vec{H} = \frac{\vec{L} + \vec{V}}{\|\vec{L} + \vec{V}\|} = (-0.200814,\; -0.253660,\; 0.946219)$$

4. **Ambient + Diffuse + Soft Specular Surface Illumination** ($k_a = 0.50,\; k_d = 0.41,\; k_s = 0.09,\; p = 10.0$):
   $$I_{\text{lit}} = k_a + k_d \cdot \max(0, \vec{N} \cdot \vec{L}) + k_s \cdot \max(0, \vec{N} \cdot \vec{H})^{10}$$

5. **Edge Ambient Occlusion And Architectural Perimeter Seam**:
   $$e = \min(u,\; 1 - u,\; v,\; 1 - v), \qquad t = \text{clamp}\left(\frac{e}{0.10}, 0, 1\right), \qquad s = t^2 (3 - 2t)$$
   $$A_{\text{edge}} = 0.82 + 0.18 \cdot s$$
   $$\text{seam}(px, py) = \begin{cases} 0.80 & \text{if } px = 63 \text{ or } py = 63 \\ 0.96 & \text{else if } px = 0 \text{ or } py = 0 \\ 1.00 & \text{otherwise} \end{cases}$$

6. **Final Clamped Intensity And Texel Encoding**:
   $$I(px, py) = \text{clamp}(I_{\text{lit}} \cdot A_{\text{edge}} \cdot \text{seam}(px, py),\; 0.34,\; 1.00)$$
   $$c = \text{round}(I(px, py) \times 255), \qquad \text{RGBA}(px, py) = (c,\; c,\; c,\; 255)$$

This calibration guarantees **zero highlight clipping** and **zero shadow floor clipping** across all 4,096 texels (`min = 89`, `max = 251`, `mean = 196`).

### 4.2 Reference C17 Generator Implementation

```c
#include <math.h>
#include <stddef.h>
#include <stdint.h>

void dw_generate_cushion_texture_rgba8(uint8_t out_rgba[64 * 64 * 4]) {
    const float h0 = 0.40f;
    const float lx = -0.380029f, ly = -0.480036f, lz = 0.790660f;
    const float hx = -0.200814f, hy = -0.253660f, hz = 0.946219f;
    const float ka = 0.50f, kd = 0.41f, ks = 0.09f;

    for (int py = 0; py < 64; ++py) {
        float v = ((float)py + 0.5f) / 64.0f;
        float y = 2.0f * v - 1.0f;
        for (int px = 0; px < 64; ++px) {
            float u = ((float)px + 0.5f) / 64.0f;
            float x = 2.0f * u - 1.0f;

            float nx = 2.0f * h0 * x;
            float ny = 2.0f * h0 * y;
            float nz = 1.0f;
            float inv_n = 1.0f / sqrtf(nx * nx + ny * ny + nz * nz);
            nx *= inv_n; ny *= inv_n; nz *= inv_n;

            float ndotl = nx * lx + ny * ly + nz * lz;
            if (ndotl < 0.0f) ndotl = 0.0f;

            float ndoth = nx * hx + ny * hy + nz * hz;
            if (ndoth < 0.0f) ndoth = 0.0f;

            float diff = ka + kd * ndotl;
            float spec = ks * powf(ndoth, 10.0f);

            float ex = u < (1.0f - u) ? u : (1.0f - u);
            float ey = v < (1.0f - v) ? v : (1.0f - v);
            float e = ex < ey ? ex : ey;
            float t = e / 0.10f;
            if (t < 0.0f) t = 0.0f;
            if (t > 1.0f) t = 1.0f;
            float s = t * t * (3.0f - 2.0f * t);
            float ao = 0.82f + 0.18f * s;

            float seam = 1.0f;
            if (px == 0 || py == 0) seam = 0.96f;
            if (px == 63 || py == 63) seam = 0.80f;

            float val = (diff + spec) * ao * seam;
            if (val < 0.34f) val = 0.34f;
            if (val > 1.00f) val = 1.00f;

            uint8_t c = (uint8_t)(val * 255.0f + 0.5f);
            size_t idx = ((size_t)py * 64u + (size_t)px) * 4u;
            out_rgba[idx + 0] = c;
            out_rgba[idx + 1] = c;
            out_rgba[idx + 2] = c;
            out_rgba[idx + 3] = 255u;
        }
    }
}
```

#### Verified Numerical Test Vectors

| Texel `(px, py)` | Location | Float `I` | Exact `uint8` |
|---|---|---|---|
| `(0, 0)` | Top-Left Bevel Corner | `0.7308` | `186` |
| `(1, 1)` | Inner Top-Left | `0.7842` | `200` |
| `(16, 16)` | Upper-Left Specular Shoulder | `0.9809` | `250` |
| `(20, 18)` | Specular Highlight Peak | `0.9845` | `251` |
| `(31, 31)` | Tile Center | `0.8834` | `225` |
| `(48, 48)` | Lower-Right Slope | `0.6557` | `167` |
| `(62, 62)` | Inner Bottom-Right AO | `0.4543` | `116` |
| `(63, 63)` | Bottom-Right Recessed Seam | `0.3497` | `89` |

### 4.3 Batched `SDL_RenderGeometry` Upload Spec

- Create texture with `SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, 64, 64)` (byte-order RGBA in memory on little-endian ARM64/x86_64; or `SDL_PIXELFORMAT_RGBA32` which is endian-safe across all platforms).
- Set `SDL_SetTextureScaleMode(tex, SDL_SCALEMODE_LINEAR)` and `SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND)`.
- **UV Half-Texel Inset**: Sample corners at `u0 = 0.5f / 64.0f` (`0.0078125f`) and `u1 = 63.5f / 64.0f` (`0.9921875f`) to prevent bilinear wrap artifacts on GPU edges.
- **Per-Tile Vertices**: Emit `4` `SDL_Vertex` structs and `6` `int` indices (`0, 1, 2, 0, 2, 3`) per visible tile into a pre-allocated reusable frame buffer, then submit all visible treemap tiles in **one single `SDL_RenderGeometry` call**.
- **Modulating Cushion Depth**: For directory group container frames (which hold nested children underneath), flatten cushion curvature slightly by sampling the inner UV window `[0.18f, 0.82f]` instead of `[0.0078f, 0.9922f]`, giving containers a broader, calmer bevel while leaf tiles keep crisp dome relief.

### 4.4 Procedural 8x8 Dataless Hatch Overlay Texture

The following optional hatch is a design reference for dataless entries.

- Size: `8 x 8` RGBA32 (`SDL_SCALEMODE_NEAREST`, `SDL_BLENDMODE_BLEND`).
- Formula: For each `(px, py)` in `0..7`, if `((px + py) % 8) < 2`, write `#74849B` with alpha `140` (`55%`); else write `(0, 0, 0, 0)`.
- Draw on top of the base tile quad with `SDL_Vertex.tex_coord` tiled cleanly using `SDL_RenderGeometry` (with `SDL_TEXTURE_ADDRESS_WRAP` or clamped sub-tile quads if wrap is unavailable; in SDL3 GPU/Metal/Vulkan/D3D12 backends, `SDL_RenderGeometryRaw` with texture tiling or 8x8 repeating `SDL_RenderTextureTiled` draws zero-allocation seamless 45-degree stripes).

---

## 5. Typography And FreeType2 HiDPI Pipeline

### 5.1 Type Scale (Logical Points)

Two font families only: crisp UI Sans for structure, headings, and labels; Monospace with tabular alignment for all byte counts, percentages, ages, deltas, paths, and keyboard shortcut caps.

| Role | Logical Size | Line Height | Family And Weight | Usage |
|---|---|---|---|---|
| **Micro And Badges** | `11px` | `14px` | Sans Semibold / Mono Medium | Safety Tier Badges, Keycap Hints, Directory Tile Headers, Leaf Labels, Telemetry Labels |
| **Status And Cards** | `12px` | `16px` | Sans Regular / Medium / Mono | Card 1-Line Reasons, Action Buttons, Status Bar Path And Metrics, Search Input, Tooltips |
| **Body And Breadcrumbs** | `13px` | `18px` | Sans Medium / Semibold / Mono Bold | Breadcrumb Segments, Inspector Tab Titles, Card Titles, Card Byte Sizes, Context Menu Items |
| **KPI Numbers** | `15px` | `20px` | Mono Bold (Sans Semibold for Brand) | Top KPI Tile Values (`48.2 GiB`, `+11.4 GiB`), `DiskWhere` Toolbar Wordmark |
| **Section And Dialog Titles** | `16px` | `22px` | Sans Semibold | Confirmation Modal Titles, Empty-State Headings, Onboarding Prompts |

### 5.2 Cross-Platform System Font Fallback Order

`dw_platform_default_font_paths` probes these exact paths in order and loads the first readable file via FreeType2 (`FT_New_Face`):

#### macOS (Apple Silicon / Intel)
- **UI Sans**:
  1. `/System/Library/Fonts/SFNS.ttf` (Apple San Francisco Variable Font; set FreeType `wght` axis to `400.0` Regular, `500.0` Medium, `600.0` Semibold via `FT_Set_Var_Design_Coordinates`)
  2. `/System/Library/Fonts/Helvetica.ttc` (face index `0` Regular, face index `1` Bold)
  3. `/System/Library/Fonts/Supplemental/Arial.ttf`
- **Monospace**:
  1. `/System/Library/Fonts/SFNSMono.ttf` (SF Mono Variable Font; `wght` `400.0` / `600.0`)
  2. `/System/Library/Fonts/Menlo.ttc` (face index `0` Regular, face index `1` Bold)
  3. `/System/Library/Fonts/Monaco.ttf`

#### Linux
- **UI Sans**:
  1. `/usr/share/fonts/truetype/inter/Inter-Regular.ttf` (and `-Medium.ttf`, `-SemiBold.ttf`)
  2. `/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf`
  3. `/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf`
  4. `/usr/share/fonts/noto/NotoSans-Regular.ttf`
- **Monospace**:
  1. `/usr/share/fonts/truetype/jetbrains-mono/JetBrainsMono-Regular.ttf`
  2. `/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf`
  3. `/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf`

#### Windows
- **UI Sans**:
  1. `C:\Windows\Fonts\segoeui.ttf` (and `seguisb.ttf` Semibold)
  2. `C:\Windows\Fonts\arial.ttf`
- **Monospace**:
  1. `C:\Windows\Fonts\CascadiaMono.ttf`
  2. `C:\Windows\Fonts\consola.ttf` (and `consolab.ttf` Bold)

### 5.3 FreeType2 Retina Glyph Atlas Rules

- Rasterize glyphs at exact physical pixel size: `FT_Set_Pixel_Sizes(face, 0, (FT_UInt)roundf(logical_pt * display_scale))`.
- Use `FT_LOAD_RENDER | FT_LOAD_TARGET_NORMAL` (grayscale anti-aliased alpha bitmap).
- Pack into a `1024 x 1024` `SDL_PIXELFORMAT_RGBA32` atlas with white RGB (`255, 255, 255`) and glyph coverage in the Alpha channel (`A = bitmap.buffer[i]`) with `1px` padding between packed glyphs.
- Set `SDL_SetTextureScaleMode(atlas_tex, SDL_SCALEMODE_NEAREST)` and `SDL_SetTextureBlendMode(atlas_tex, SDL_BLENDMODE_BLEND)`.
- Snap every glyph baseline origin `(pen_x, pen_y)` to integer physical pixels (`floorf(x + 0.5f)`) so text never blurs on 1x or 2x displays. Colorize glyphs per-vertex through `SDL_Vertex.color`.

---

## 6. Interaction Model, Keyboard Map, And Context Menu

### 6.1 Complete Keyboard And Mouse Map

| Input | Scope | Action |
|---|---|---|
| 1 | Outside Text Input | Select Cleanup |
| 2 | Outside Text Input | Select Recent |
| 3 | Outside Text Input | Select Kinds |
| G / B / L / M | Outside Text Input | Treemap / Rings / Layers / Cycle Views |
| `Click` | Treemap Tile | Select node and pin Bottom Status Bar to it |
| `Double-Click` | Treemap Directory Tile | Zoom into directory (updates Breadcrumb Bar and re-runs layout) |
| `Click` | Inspector Card | Select node, zoom treemap if outside current view, and pulse spotlight |
| `Backspace` / `Esc` | Treemap / Global | Zoom out one directory level (`Esc` first closes Context Menu / Dialog / blurs Search) |
| `Right-Click` | Treemap Tile Or Card | Open Context Menu anchored at cursor (clamped inside window bounds) |
| `F` | Global (Not Typing) | Reveal selected (or hovered) item in Finder / OS File Manager |
| `Cmd+Backspace` (macOS) / `Ctrl+Backspace` (Linux/Win) | Global (Not Typing) | Move selected item to OS Trash (enforces Safety Guard rules below) |
| `Space` | Global (Not Typing) | Quick Look preview of selected item (`dw_platform_quick_preview`) |
| / | Global | Filter Folder Tree basenames and inspector results |
| `R` | Global (Not Typing) | Rescan current root path (or cancel if currently scanning) |
| `T` | Global (Not Typing) | Toggle Inspector between `Culprits` and `Worktrees` tabs |
| V / 0 | Layers | Cycle Layout / Reset Camera |
| `D` | Global (Not Typing) | Toggle Lens 2 between `Acquired Age` and `Growth Diff` (when snapshot available) |
| `Cmd+O` / `Ctrl+O` | Global | Open Folder picker (`SDL_ShowOpenFolderDialog`) |
| `Cmd+C` / `Ctrl+C` | Global (Not Typing) | Copy full path of selected item to clipboard |
| `Up` / `Down` | Inspector Focused | Move selection through Culprit / Worktree cards with linked treemap spotlight |
| `Enter` | Treemap / Inspector | Zoom into selected directory (never confirms destructive `Protected` delete) |

### 6.2 Right-Click Context Menu Specification

- Container: `width 224px`, `padding 4px`, `6px` radius, `DW_COLOR_BG_ELEVATED` (`#262F3F`), `1px` `DW_COLOR_BORDER_STRONG` (`#38465C`), plus `1px` outer `#090C10` halo.
- Item row: `height 28px`, `padding 0 10px`, `4px` hover radius (`#323E54`), left-aligned Title Case label (`12px` Sans Medium `DW_COLOR_TEXT_PRIMARY`), right-aligned shortcut hint (`11px` Mono `DW_COLOR_TEXT_MUTED`).
- Separator: `1px` `DW_COLOR_BORDER_SUBTLE` with `4px` vertical margin.

| Menu Item | Shortcut Hint | Behavior And Availability |
|---|---|---|
| `Zoom Into Folder` | `Double-Click` | Enabled only when `DW_FLAG_DIR` is set |
| `Zoom Out` | `Backspace` | Enabled when current zoom root != scan root |
| *(Separator)* | | |
| `Reveal In Finder` *(macOS)* / `Reveal In File Manager` | `F` | Calls `dw_platform_reveal_in_file_manager(path)` |
| `Quick Look` | `Space` | Calls `dw_platform_quick_preview(path)` |
| `Copy Path` | `Cmd+C` | Copies absolute path via `dw_platform_copy_clipboard` |
| `Copy Command` | | Enabled when node has a matched `cli_clean_cmd` |
| *(Separator)* | | |
| `Move To Trash` | `Cmd+Backspace` | Styled in `DW_DANGER_FG` (`#FF7B72`); routes through Safety Guard FSM |

---

## 7. Safety Guard UX And Confirmation Dialogs

Imported trees and protected filesystem locations must have no destructive actions. In confirmation dialogs, Enter and Escape both cancel.

### 7.1 Tiered Deletion Policy Matrix

| Target Classification | Pre-Action Verification | Confirmation Dialog? | Execution Backend | Post-Action Feedback |
|---|---|---|---|---|
| **Safe Regenerable** (`DW_SAFETY_SAFE_REGENERABLE`, `!is_process_running`) | Recheck the live target, activity, and scope. Stop on any failed preflight. | One-click Trash only. Permanent deletion always requires confirmation. | OS Trash (`dw_platform_move_to_trash`) | Bottom-right toast (`3.5s`): `Moved To Trash: DerivedData (64.2 GiB)` + live tree removal |
| **Safe Worktree** (`SAFE_REMOVE`) | Re-verify clean tree + merged branch immediately before execution | **Compact Confirm** (1-click `Prune Worktree`) | `dw_worktree_remove_safe` (never `--force`) | Toast: `Pruned Worktree: feat-apfs-clones (3.8 GiB Reclaimed)` |
| **Caution / Re-download** (`DW_SAFETY_CAUTION_REDOWNLOAD`) OR `is_process_running` | Detect active owning process name (`owning_process`) | **Required** (Amber Warning Dialog) | OS Trash (`dw_platform_move_to_trash`) | Toast with reclaimed size; advises restarting app if running |
| **Review State / Agent History** (`DW_SAFETY_REVIEW_STATE`) OR `NEEDS_DECISION` Worktree | Show unmerged/dirty/session-history reason | **Required** (Copper Warning Dialog, Default Focus `Cancel`) | OS Trash (`dw_platform_move_to_trash`) | Toast: `Moved To Trash` (reversible via Finder Trash) |
| **Your Files** (`DW_SAFETY_PROTECTED_NOVEL`) | Require a live scan and a path outside protected locations. Exclude from automatic and batch cleanup. | Confirm Trash or Delete Permanently for one explicitly selected item. Default to Cancel. | OS Trash or permanent deletion, as confirmed | Refresh the tree after removal |
| **Protected System and Home Paths** | Block any path for which `dw_platform_is_protected_path` returns true, regardless of tier. | No destructive controls or shortcuts | Block execution | Show Protected |
| **Imported Trees** | Treat every imported node as read-only, regardless of its path or tier. | No destructive controls or shortcuts | Block execution | Show Read-Only |

### 7.2 Confirmation Modal Geometry

- **Backdrop Scrim**: Full-window quad `#090C10` at `68%` opacity (`#090C10AD`), trapping all mouse and keyboard events (`Esc` always cancels and closes).
- **Modal Card**: Centered `(W - 460) / 2`, `(H - 256) / 2`, `width 460px`, dynamic height `224px - 276px`, `10px` radius, `DW_COLOR_BG_ELEVATED` (`#262F3F`), `1px` `DW_COLOR_BORDER_STRONG`, `20px` internal padding.
- **Header**: Semantic tier badge (`Caution`, `Review`, or `Protected`) + `16px` Title (`Confirm Move To Trash` or `Protected Source Warning`).
- **Target Box** (`DW_COLOR_BG_CANVAS` `#0D1015`, `1px` `DW_COLOR_BORDER_SUBTLE`, `5px` radius, `10px` padding):
  - Full wrapped path (`12px` Mono `DW_COLOR_TEXT_PRIMARY`, max 2 lines with middle truncation).
  - Size & Reclaimable line (`12px` Mono `DW_COLOR_TEXT_SECONDARY`): e.g., `14.2 GiB Physical | 14.2 GiB Reclaimable`.
- **Risk Explanation**:
  - For `Review` / `Protected`: `12px` Sans Regular inside a `DW_DANGER_BG` (`#331819`) / `DW_DANGER_BORDER` (`#6E2B2D`) callout (`8px` padding, `5px` radius) explicitly naming the safety reason (e.g., `Contains Git Tracked Source Or Ignored Secrets (.env). Moving To OS Trash Is Reversible From Finder Trash.`).
  - For `is_process_running`: Amber callout (`DW_L1_CAUTION_BG`) stating `Owning Process Is Currently Running (Cursor). Quit The App Before Cleaning To Avoid Corrupted Cache State.`
- **Footer Buttons** (right-aligned, `8px` gap, `height 30px`, `5px` radius):
  - `Cancel` (`DW_COLOR_BG_CARD`, `1px` `DW_COLOR_BORDER_STRONG`, receives initial focus ring `DW_COLOR_ACCENT_FOCUS` for all `Review` and `Protected` dialogs).
  - Confirm Action (`Move To Trash` or `Delete Permanently`, styled in `DW_DANGER_BG`, `1px` `DW_DANGER_BORDER`, text `DW_DANGER_FG`, hover fill `#4A1F21`).

---

## 8. Automated Visual Verification Mode (`--screenshot`)

When invoked with `diskwhere --screenshot <out.bmp> --lens <safety|time|apfs|type>` for headless/automated UI verification:

1. Use the default 1440 x 900 logical points unless overridden. SDL 3.4 or later saves PNG on request. Older versions save BMP.
2. Complete the scan, tree rollup, semantic classification, and worktree inspection **before** rendering the screenshot frame so zero spinning progress HUD or half-populated placeholders appear.
3. Set deterministic UI state: `active_lens` set from `--lens`, `age_window = DW_AGE_ALL`, `hover_node = DW_NODE_NONE`, `selected_node = top_culprit_or_largest_child`, `scroll_y = 0`, no transient toasts or context menus open.
4. This guarantees reproducible, crystal-clear verification captures across all 4 color lenses for automated visual regression review.
