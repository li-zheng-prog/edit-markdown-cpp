<div align="center">

<img src="icon/icon_1024_ios_squircle.png" alt="Edit Markdown" width="92" height="92" />

# Edit Markdown

**A lightweight, pure-native Windows Markdown editor crafted with C++17, Direct2D, and Material You.**  
Zero Electron. Zero WebView2. 60–240 Hz spring motion, native LaTeX math, interactive diagrams, and clean typography in a single lightweight executable.

[![Release](https://img.shields.io/github/v/release/li-zheng-prog/edit-markdown-cpp?display_name=tag&style=flat-square&color=1a73e8)](https://github.com/li-zheng-prog/edit-markdown-cpp/releases)
[![Platform](https://img.shields.io/badge/platform-Windows%2010%20%2F%2011%20x64-0078D4?style=flat-square)](#system-requirements)
[![Stack](https://img.shields.io/badge/native-C%2B%2B17%20%2F%20Win32%20%2F%20Direct2D-00599C?style=flat-square)](#technology-and-dependencies)
[![License](https://img.shields.io/badge/license-GPL--3.0--only-2ea043?style=flat-square)](LICENSE)

[Download](#download) • [Why Edit Markdown](#why-edit-markdown) • [Features](#features) • [Shortcuts and CLI](#shortcuts-and-cli) • [Build from Source](#build-from-source)

</div>

---

## Why Edit Markdown

Most modern Markdown editors ship an entire web browser just to render text. **Edit Markdown** is built from the ground up on native Windows graphics and text APIs (`Win32`, `Direct2D`, `DirectWrite`, `GDI+`, and `DWM`) to deliver instant startup, crisp typography, and fluid desktop-class interaction without the memory or disk overhead of Electron or WebView2.

| Pillar | What Makes It Different |
| --- | --- |
| **Pure Native Speed** | Written in C++17 with statically linked Scintilla and MD4C. Cold-starts directly to a blank document, runs as a single portable executable with zero external runtimes, and performs zero-COM-allocation resize reflow. |
| **Visual & Motion Craft** | OKLCH Material You dynamic color palettes, pure-neutral dark surfaces (`R = G = B`) with selectable Windows 11 Solid / Mica / Acrylic window materials, continuous squircle & concentric corners, and 60–240 Hz display-refresh-aware spring animations. |
| **Zero-JS Math & Diagrams** | Native C++ LaTeX math AST & 2D Direct2D renderer, interactive mind maps (Markmap & Mermaid), Mermaid flowcharts, and VS Code Dark+/Light+ highlighting for 30+ languages — no headless browser or JavaScript bundles. |
| **Clean Windows Citizen** | Per-Monitor V2 DPI scaling, bilingual UI (English / Simplified Chinese), atomic UTF-8 file saves, single-instance tab forwarding, and a per-machine (`HKLM`) installer with native Windows Default Apps integration and zero-residue uninstall. |

---

## Download

Get the latest Windows x64 builds from [**GitHub Releases**](https://github.com/li-zheng-prog/edit-markdown-cpp/releases).

| Distribution | Best For | Installation & System Footprint |
| --- | --- | --- |
| **Windows Installer** (`*-win64-setup.exe`) | Daily Windows use & Explorer integration | Installs globally for all users into `C:\Program Files\Edit Markdown` (requires administrator privileges). Uses native Windows Default Apps registration (`HKLM`) with a dedicated Markdown file icon (`MoyingFile.ico`) for `.md`, `.markdown`, `.mdown`, and `.mkd` so double-clicking lets Windows prompt and remember your default editor and lists Edit Markdown in **Settings → Apps → Default apps**, with complete registry cleanup on uninstall (and an optional prompt to remove personal settings/cache). Custom hotkeys are stored in `%APPDATA%\Edit Markdown\hotkeys.json`. |
| **Portable Build** (`*-win64-portable.exe`) | USB drives, zero-install, or clean evaluation | Single self-contained executable requiring **no installation**; skips `HKCU` file-association writes in portable mode (`portable.txt` or outside `Program Files` without `uninstall.exe`) to avoid leaving stale registry paths. Custom hotkeys stay local in `hotkeys.json` alongside the executable. |

### System Requirements

- **OS:** 64-bit Windows 10 (version 1809 or later) or Windows 11
- **Architecture:** x64 (`amd64`)

---

## Features

### Native Speed & High-Refresh-Rate Motion

- **60–240 Hz Spring Physics:** Display-refresh-aware spring animations power tab open/close/reorder, page transitions, switches, overlays, and the collapsible syntax bar.
- **Instant Cold Start:** Opens immediately into a clean, empty untitled document instead of preloading bloated templates or runtime containers.
- **Smooth Split Resizing:** Width-independent DirectWrite text layouts are pre-built once per edit or theme change so resizing the window or dragging the split divider stays responsive. Double-click the divider to restore a 50/50 split.
- **Per-Monitor V2 DPI:** Cleanly rescales Direct2D render targets, DirectWrite typography, and vector icons across mixed-DPI monitors.

### Visual Craft & Workspace Ergonomics

- **Browser-Style Multi-Tab Bar & Quick Control Panel (`∨`):** Attached squircle tabs with drag-to-reorder, automatic duplicate-filename disambiguation (showing parent folder names), closed-tab recovery (`Ctrl+Shift+T`), and a floating quick panel for file actions, view modes (*Editor / Split / Preview*), and font size.
- **Unified Workspace Card:** Editor and live preview live inside a single continuous-corner card separated by a clean hairline split, paired with a frameless auto-fading overlay scrollbar along the workspace edge.
- **Hover-Expandable Navigation Rail:** Collapses into a slim edge strip to maximize writing space and expands on hover into a solid floating surface to switch between Editor and Settings. Left and Right docks expand into a slender vertical capsule: Chinese labels stack one character per line, and English labels rotate 90° clockwise. The Bottom dock keeps a horizontal icon-and-label capsule.
- **Material You (OKLCH) Dynamic Colors:** Perceptually uniform OKLCH tonal palette generation with smooth sRGB gamut clamping. Follow the Windows system accent color or choose from 6 built-in presets (*Classic Blue*, *Sage Green*, *Terracotta*, *Lavender*, *Sea Salt*, and *Berry Pink*).
- **Pure-Neutral Dark Mode + Selectable Window Backdrop (Solid / Mica / Acrylic):** Dark surfaces use strictly neutral grays (`R = G = B`) with zero color-cast tint, paired with native Windows 11 DWM Solid, Mica, or Acrylic window materials (switchable live in Settings on Windows 11 22H2+) while keeping Material You accents focused on interactive controls.
- **Unified Syntax Bar Drawer:** Collapses and expands as a single continuous sliding-and-fading drawer with symmetric spring motion and an automatic overflow menu (`…`) on narrow panes.

### Rich Markdown, Native Math & Interactive Diagrams

Powered by **Scintilla** for source editing and **MD4C + Direct2D / DirectWrite** for live preview — including bidirectional proportional scroll sync, mouse text selection, `Ctrl+C` copy, clickable `http`/`https`/`mailto:` links, in-document `#heading` anchors, relative `.md` file navigation, CommonMark, GFM tables, task lists, nested blockquotes, and Obsidian & GitHub Callouts (all 13 built-in types, aliases, custom types, rich titles, and interactive folding).

| Content Type | Syntax / Fence Languages | Native Capabilities |
| --- | --- | --- |
| **LaTeX Math** | `$...$`, `$$...$$`, ```` ```math ````, ```` ```katex ```` | Pure-C++ AST parser & 2D Direct2D/DirectWrite renderer supporting fractions, roots, matrices, `aligned`/`cases`, big operators, accents, scripts, and delimiters — while safely ignoring code blocks and currency (`$5`). |
| **Mind Maps** | ```` ```mindmap ````, ```` ```markmap ````, ```` ```mermaid ```` (`mindmap`) | Dual syntax (Markdown/Markmap outlines & Mermaid mind maps), **Rightward Tree** and **XMind-style Bidirectional** layouts, interactive pan/zoom, collapsible branches, and click-to-jump to source lines. |
| **Flowcharts** | ```` ```mermaid ```` (`flowchart` / `graph`), ```` ```flowchart ```` | Layered 2D auto-layout supporting `TB`/`TD`, `BT`, `LR`, and `RL` directions, 13 node shapes, solid/dashed/thick edges, back-edge loop routing, nested subgraphs, interactive pan/zoom, and click-to-jump to source lines. |
| **Syntax Highlighting** | 30+ languages (C/C++, Python, JS/TS/JSX/TSX, Rust, Go, Java, C#, Kotlin, Swift, HTML/XML, CSS/SCSS, Shell/PowerShell/Batch, SQL, JSON, YAML/TOML/INI, CMake/Makefile, Dockerfile, Diff, LaTeX, etc.) | Built-in multi-family lexer with 16 TextMate-aligned semantic token categories styled with authentic **VS Code Dark+ / Light+** palettes in both editor and preview. |

### Typography, Customization & Safe File Handling

- **4-Category Font System:** Configure **Chinese (CJK)**, **English (Latin)**, **Code**, and **OpenType Math** fonts independently, or pick from 4 adaptive presets (*System*, *Modern Sans*, *Academic Serif*, *Literary*) tailored to fonts installed on your machine. Context-aware CJK/Latin script run splitting and DirectWrite fallback chains keep mixed-script documents visually balanced.
- **Readable Line Width:** Centered `740 dp` reading and writing column enabled by default in both editor and preview (toggleable in Settings or via shortcut).
- **Bilingual Interface:** Native English and Simplified Chinese UI with automatic Windows system language detection.
- **Obsidian-Style Customizable Hotkeys:** 50+ bindable actions across 4 categories with live conflict detection, one-click conflict resolution, and human-editable `hotkeys.json` persistence (`%APPDATA%\Edit Markdown\hotkeys.json` when installed, or beside the executable in portable mode).
- **Smart A4 Vector PDF Export:** Press `Ctrl+Shift+S` to save as Markdown, plain text, or a light-theme paginated **A4 PDF**. Pagination avoids mid-block splits and orphan headings, using native Direct2D 1.1 vector printing (*Microsoft Print to PDF*) with an automatic zero-dependency high-DPI PDF 1.4 fallback.
- **Unbounded Atomic UTF-8 I/O & Large-File Protection:** Reads strict RFC 3629 UTF-8 files of arbitrary size (with or without a BOM, bounded only by available memory) and writes via temp-file + flush + replace so interrupted saves never corrupt existing files. Adaptive tiered protection automatically switches to viewport-windowed syntax highlighting and asynchronous parsing above 2 MiB, and fence-safe sliding-window preview above 8 MiB so 20–100+ MiB files stay responsive.
- **Single-Instance Forwarding & Clean Settings:** Opening files from Explorer, drag-and-drop, or the CLI opens them as new tabs in the running window. Preferences are stored under `HKCU\Software\Edit Markdown` (automatically migrating from `HKCU\Software\Moying` on first launch).

---

## Shortcuts and CLI

### Default Keyboard Shortcuts

All shortcuts follow an Obsidian-inspired layout and can be customized or rebound in **Settings → Hotkeys** (persisted to `hotkeys.json`).

| Category | Action | Default Shortcut |
| --- | --- | --- |
| **File & Tabs** | New document / Open / Save / Save as (incl. PDF) | `Ctrl+N` / `Ctrl+O` / `Ctrl+S` / `Ctrl+Shift+S` |
| **File & Tabs** | New tab / Close tab / Reopen closed tab | `Ctrl+T` / `Ctrl+W` / `Ctrl+Shift+T` |
| **File & Tabs** | Next / Previous tab | `Ctrl+Tab` / `Ctrl+Shift+Tab` |
| **File & Tabs** | Jump to tab 1–8 / Last tab | `Ctrl+1` … `Ctrl+8` / `Ctrl+9` |
| **View & App** | Toggle reading / editing view | `Ctrl+E` |
| **View & App** | Zoom in / Zoom out / Reset font size | `Ctrl+=` / `Ctrl+-` / `Ctrl+0` |
| **View & App** | Open / close Settings | `Ctrl+,` |
| **Editing** | Redo / Paste as plain text / Delete line | `Ctrl+Shift+Z` / `Ctrl+Shift+V` / `Ctrl+D` |
| **Editing** | Indent / Unindent line | `Ctrl+]` / `Ctrl+[` |
| **Formatting** | Bold / Italic / Insert link | `Ctrl+B` / `Ctrl+I` / `Ctrl+K` |
| **Formatting** | Toggle task checkbox / Toggle comment | `Ctrl+L` / `Ctrl+/` |

> **More bindable actions:** Direct view-mode switches (*Editor / Split / Preview*), light/dark theme toggle, word wrap, sync scroll, readable line width, move/duplicate line, strikethrough, highlight, inline code, code block, blockquote, lists, horizontal rule, and headings `H1`–`H6` are also available to bind in **Settings → Hotkeys**.

### Command-Line Usage

```powershell
# Open one or more files as tabs in the existing window (or launch if not running)
EditMarkdown.exe README.md docs\notes.md

# Force a separate window instance
EditMarkdown.exe --new-window draft.md

# Stop option parsing (for filenames starting with '-')
EditMarkdown.exe -- -notes.md
```

---

## Technology and Dependencies

| Component | Role | License |
| --- | --- | --- |
| **Win32, Direct2D, DirectWrite, DirectComposition, GDI+, DWM, UxTheme, WIC** | Native windowing, hardware-accelerated rendering, tear-free split-drag compositing, Acrylic backdrop, PDF printing, and OS integration | Windows system components |
| [**Scintilla**](third_party/scintilla/) | Source editing, line numbers, Direct2D text rendering, and syntax styling | [Scintilla License](third_party/scintilla/License.txt) |
| [**MD4C**](third_party/md4c/) | Fast CommonMark and GFM parsing | [MIT License](third_party/md4c/LICENSE.md) |

---

## Build from Source

<details>
<summary><strong>Build Instructions (MinGW + Ninja, Visual Studio MSVC, Tests, and NSIS Installer)</strong></summary>

### Prerequisites

- **CMake 3.21+**
- **x64 Toolchain:** either **Ninja + x64 MinGW-w64** (GCC & `windres.exe`) or **Visual Studio 2022+** with the x64 MSVC toolchain
- **NSIS 3.x** (`makensis.exe` on `PATH`) — optional, only required to package the installer

### Option A: MinGW-w64 + Ninja

```powershell
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-release --parallel 8
```

> **Note on non-ASCII paths:** If `windres.exe` fails when the repository or build path contains non-ASCII characters, place the source and build directories under an ASCII-only path (e.g., `C:\edit-markdown`) and rerun the commands.

### Option B: Visual Studio 2022 (MSVC x64)

```powershell
cmake -S . -B build-msvc -G "Visual Studio 17 2022" -A x64
cmake --build build-msvc --config Release --parallel
```

### Run Unit Tests

```powershell
ctest --test-dir build-release --output-on-failure
```

### Package the Windows NSIS Installer

Run from the repository root after building `EditMarkdown.exe`:

```powershell
New-Item -ItemType Directory -Force -Path '.\dist' | Out-Null
makensis /V4 /INPUTCHARSET UTF8 "/DEXE_PATH=$PWD\build-release\EditMarkdown.exe" /DOUT_FILE=..\dist\EditMarkdown-2.13.0-win64-setup.exe installer\Moying.nsi
```

The generated installer is written to `dist\EditMarkdown-2.13.0-win64-setup.exe`.

</details>

<details>
<summary><strong>Project Layout</strong></summary>

```text
├── CHANGELOG.md                          # Release history
├── CMakeLists.txt                        # CMake build and CTest configuration
├── LICENSE                               # GNU General Public License v3.0
├── README.md                             # Project documentation
├── icon/                                 # Application icon assets & generator script
├── installer/
│   └── Moying.nsi                        # Per-machine (HKLM) NSIS installer & zero-residue uninstaller
├── src/
│   ├── app.h, app.cpp                    # Main window, multi-tab workspace, editor & settings UI
│   ├── apple_corners.h                   # Continuous squircle & concentric corner geometry
│   ├── com_ptr.h                         # Lightweight COM smart pointer shared across DirectX modules
│   ├── document.h, document.cpp          # Strict RFC 3629 UTF-8 validation & unbounded atomic file I/O
│   ├── dx_loader.h, dx_loader.cpp        # Dynamic Direct2D / DirectWrite / D3D11 / DXGI / DComp system DLL loader
│   ├── file_assoc.h, file_assoc.cpp      # Per-user (HKCU) Markdown file icon & Open With sync
│   ├── flowchart.h, flowchart.cpp        # Native Mermaid flowchart parser & 2D layout engine
│   ├── font_preview_surface.h, .cpp      # Software Direct2D/DirectWrite live font preview card
│   ├── fonts.h, fonts.cpp                # 4-category font catalog, presets & CJK/Latin fallback
│   ├── hotkeys.h, hotkeys.cpp            # Obsidian-style hotkeys, conflict resolver & hotkeys.json
│   ├── incremental_reflow.h              # Viewport-priority incremental reflow & reading-anchor math
│   ├── large_doc.h                       # Large-document protection tiers, viewport syntax & preview window slicing
│   ├── markdown.h, markdown.cpp          # Scintilla Markdown styling & RTF helpers
│   ├── math_ast.h, math_ast.cpp          # LaTeX math extractor & pure-C++ AST parser
│   ├── math_render.h, math_render.cpp    # Direct2D / DirectWrite 2D math renderer
│   ├── mindmap.h, mindmap.cpp            # Markmap & Mermaid mind-map parser & layout engine
│   ├── pixel_dialog.h, pixel_dialog.cpp  # Custom frameless confirmation & feedback dialogs
│   ├── pixel_draw.h, pixel_draw.cpp      # Custom GDI+/Direct2D controls & vector icons
│   ├── preview_link.h                    # Link sanitization, heading anchor slugging & relative link classifier
│   ├── preview_view.h, preview_view.cpp  # Live GPU Direct2D 1.1 Markdown preview & A4 PDF exporter
│   ├── rail_overlay_visual.h, .cpp       # DirectComposition topmost visual host for the floating navigation rail
│   ├── single_instance.h, single_instance.cpp # Startup mutex, CLI parser & WM_COPYDATA IPC
│   ├── split_drag_overlay.h, .cpp        # DirectComposition + DXGI Flip-Model split-drag overlay
│   ├── spring_value.h                    # Shared damped-spring animation integrator
│   ├── syntax.h, syntax.cpp              # 30+ language lexer & VS Code Dark+/Light+ palettes
│   ├── tab_bar.h, tab_bar.cpp            # Tab geometry, overflow scroll, drag reorder & disambiguation
│   ├── theme.h, theme.cpp                # Material You (OKLCH) palette & registry settings
│   ├── vsync_clock.h, vsync_clock.cpp    # Unified on-demand DWM VSync frame scheduler
│   ├── Moying.ico                        # Application icon
│   ├── MoyingFile.ico                    # Dedicated Markdown document file icon
│   ├── Moying.manifest                   # Per-Monitor V2 DPI & Common Controls v6 manifest
│   └── Moying.rc                         # Windows resources & version metadata
├── tests/
│   ├── core.cpp                          # Core unit tests (I/O, math, diagrams, fonts, hotkeys, tabs, IPC)
│   └── editor_scroll.cpp                 # Scintilla wrap-state & tab-switch scroll preservation tests
└── third_party/
    ├── PATCHES.md                        # Upstream baselines and local patch inventory
    ├── md4c/                             # MD4C source and MIT license
    └── scintilla/                        # Scintilla source and license
```

</details>

---

## Changelog & License

See [CHANGELOG.md](CHANGELOG.md) for the full release history.

**Edit Markdown** is licensed under the GNU General Public License version 3 only (`GPL-3.0-only`). See [LICENSE](LICENSE) for full terms.

- **Scintilla** is copyright 1998–2021 by Neil Hodgson ([Scintilla License](third_party/scintilla/License.txt)).
- **MD4C** is copyright 2016–2024 by Martin Mitáš ([MIT License](third_party/md4c/LICENSE.md)).
