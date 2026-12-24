# Changelog

All notable changes to **Edit Markdown** are documented in this file.  
Format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [2.4.0] - 2026-12-24

### Added
- **Dedicated Markdown File Icon**: Embedded a dedicated Markdown document icon (`MoyingFile.ico`) for `.md`, `.markdown`, `.mdown`, and `.mkd` files in Windows Explorer, registered via both the NSIS installer (`HKLM`) and automatic background per-user sync (`HKCU`) for portable builds alongside **Open With** and Default Apps capabilities without overriding existing user default choices.
- **Expanded LaTeX Math Commands & Environments**: Broadened native LaTeX AST and 2D rendering support for additional math commands, multi-line/matrix environments, text/math styles, and adaptive delimiter scaling.
- **Richer Editor & Preview Syntax Coverage**: Expanded fenced code block language profiles and keyword tables; added editor syntax styles for `***bold italic***`, `~~strikethrough~~`, `==highlight==`, HTML/Obsidian comments, inline HTML tags, and dedicated dark/light LaTeX math token slots (replacing the legacy solid purple block background), as well as preview support for `==highlight==`, hidden `%%...%%` comments, and inline HTML formatting (`<sup>`, `<sub>`, `<mark>`, `<kbd>`, `<u>`, etc.).

### Changed
- **Significantly Lower Memory Footprint**: Eliminated redundant in-memory document copies between the editor and preview, introduced viewport-windowed lazy layout materialization for large documents, pooled DirectWrite text formats and rounded-corner geometry, and added tiered automatic memory trimming when idle, minimized, switching pages, or closing large tabs.
- **Zero-Idle-Wakeup Scrollbars & Leaner Runtime**: Stopped high-refresh-rate scrollbar animations from ticking while idle, reduced per-keystroke and tab-bar layout allocations, streamed PDF export output directly, and deferred loading transient system DLLs until file dialogs or PDF export are actually invoked.

### Fixed
- **Editor Line-Wrap & Magenta Bar Glitch**: Fixed a Scintilla wrapping desync where external syntax styling (`SCI_SETSTYLINGEX`, such as inline code or bold spans changing font widths after initial layout) invalidated line caches without queueing line-wrap height recalculation—eliminating `#FF00FE` magenta diagnostic bars on shrunk lines and clipped trailing text on expanded lines; also ensured `WrapLines` refreshes style data before computing `wrapWidth`, re-reads `wrapPending` bounds after styling, and wraps newly exposed lines when visible contraction shifts `topLine`.
- **LaTeX Math Parsing & 2D Layout**: Fixed parser infinite loops on edge-case inputs, unintended line-break removal, prime (`'`) superscript overwrites, multiline math sentinel leaks, inline math line-height collapse, and duplicate table layout passes in preview.
- **Markdown Preview & Editor Highlighting**: Fixed edge cases in preview images, links, callouts, inline HTML/highlights, and nested lists, along with editor Markdown syntax highlighting gaps and Scintilla composite CJK/Latin font handling.
- **Code Block Syntax Highlighting**: Fixed token truncation and multi-language lexical edge cases in fenced code blocks.
- **Mermaid Flowcharts & Mind Maps**: Fixed compact arrow parsing (such as `C-.-D`), inline label unescaping (preserving backslashes in Windows paths and `__dunder__` identifiers), layout accuracy, and click-to-source line jumps.
- **Font Fallback & Transition Resource Stability**: Fixed concurrent font-scan races, mixed CJK/ASCII fallback thrashing, and transient offscreen buffer retention across page and settings transitions.

---

## [2.3.0] - 2026-12-15

### Added
- **Per-Machine (`HKLM`) Windows Installer & Default Apps Integration**: Upgraded the NSIS installer to install globally to `C:\Program Files\Edit Markdown`, register native Windows Default Apps capabilities (**Settings → Apps → Default apps**), automatically migrate legacy per-user (`HKCU`) installs, and provide zero-residue uninstallation with an optional prompt to remove personal settings and caches.
- **Dynamic DirectX Loading**: Loaded Direct2D and DirectWrite dynamically for cleaner startup behavior and reduced static runtime dependencies.

### Changed
- **Cold-Start Optimization & Portable/Installed Config Split**: Accelerated cold startup and asynchronous system font prewarming; stored custom hotkeys in `%APPDATA%\Edit Markdown\hotkeys.json` for installed builds while keeping portable builds self-contained beside the executable.

### Fixed
- **Preview Responsiveness & Blank-Line Preservation**: Improved live Markdown preview responsiveness, preserved consecutive blank lines in preview output, and hardened single-instance tab forwarding and Scintilla Direct2D stability.

---

## [2.1.1] - 2026-12-05

### Added
- **Unified Floating Rail for All Dock Edges**: The hover-expandable navigation rail now shares one capsule design on the Left, Right and Bottom edges. The Bottom edge lays the two items out horizontally with the icon inline with the label; the Left/Right edges stack the characters vertically (upright, not rotated) with the icon above them. Either way only the active item shows an icon, and every capsule is a full stadium shape.
- **Google Photos-Style Rail Motion**: Rail icons scale and fade in on hover-expand with a per-item staggered reveal, and cross-fade in sync with the sliding selection indicator when switching between Edit and Settings via an ease-out-back pop.

### Changed
- **Uniform Icon Weight**: Dropped the selected-item stroke thickening (`1.75 → 1.97`), so active and inactive rail icons share one weight and selection is conveyed by the capsule fill and foreground colour alone.
- **Roomier Rail Proportions**: Rail icons are `19 dp` (compact `17 dp`) with a `4.8 dp` solid rim between the capsule edge and the selection fill, `4 dp` between the two items and `5 dp` between icon and label. The Bottom capsule measures roughly `160 × 50 dp`, the side capsule roughly `47 × 160 dp`.
- **Symmetric Bottom Clearance**: The collapsed edge strip keeps equal spacing above and below (`5 dp` each) instead of the earlier asymmetric `3 dp / 5 dp`, so it no longer sits on the workspace card's lower edge.
- **Workspace Reclaims the Bottom Rail Gutter**: The page bottom inset now follows the actual strip geometry instead of reserving a fixed `20 dp` channel.

### Fixed
- **Rail Label Stutter at the End of a Switch**: The rail label used to jump about `5 px` and rebound in the final frames; layout progress is now strictly monotonic and the pop overshoot is confined to the icon glyph.

---

## [2.1.0] - 2026-12-03

### Added
- **Customizable Split & Floating Rail Layout**: Added Settings options to place the Preview pane on the Left or Right (automatically mirroring the split ratio) and dock the hover-expandable navigation rail to the Left, Right, or Bottom edge.

### Changed
- **Solid Floating Navigation Rail (Default Bottom)**: Restored the hover-expandable navigation rail (`Edit` / `Settings`) to an opaque solid floating surface with solid active/hover fills, removed the background capture and 3-pass Gaussian blur pipeline, and set the default rail dock position to **Bottom** (preserving existing user preferences).

### Fixed
- **Fast Splitter Drag Incomplete Rendering**: Switched live splitter dragging (when Readable Line Width is disabled) to single-surface atomic offscreen composition in the main window backbuffer (`BitBlt` per frame, with alpha-gated pane reveal on release) and display-refresh-aware drag pacing, eliminating black strips, partial panes, and DWM `WS_EX_LAYERED` resize tearing across both panes.
- **Cold-Start Black Flash**: Gated Acrylic layered child panes (`alpha=0`) until theme background submission and verified synchronous first-frame painting complete, with bounded retries and safe fallback; non-Acrylic paths perform final-layout synchronous first paint without adding layered styles.
- **View-Mode Switch Black Flash**: Unified Code / Split / Preview view switching behind the same pane-reveal synchronization pipeline so hidden-to-visible panes and resized layered panes paint their latest content before becoming opaque, with non-client frame refresh for horizontal scrollbars.
- **Core Control Creation & Preview Render Resilience**: Reported fatal Scintilla editor/document creation failures cleanly instead of opening an unusable window; degraded gracefully to Code-only mode with notification if preview creation fails; added zero-allocation theme-color fallback, error-aware Direct2D device-resource recreation, and bounded retry for preview buffer or `EndDraw` failures.

---

## [2.0.0] - 2026-12-02

### Added
- **Browser-Style Multi-Tab Bar & Quick Control Panel (`∨`)**: Attached squircle tabs with spring open/close/reorder animations, tab recovery (`Ctrl+Shift+T`), plus a floating panel for file actions, view modes (Code / Split / Preview), and font-size slider.
- **Hover-Expandable Frosted-Glass Rail**: Collapses to a slim edge strip and expands on hover with real-time Gaussian blur for switching between Editor and Settings.
- **Readable Line Width**: Centered `740 dp` column enabled by default in editor and preview (toggleable in Settings or via shortcut).
- **Single-Instance & Windows Shell Integration**: Opening Markdown files routes into existing window tabs (`--new-window` supported); per-user (`HKCU`) NSIS installer adds optional Explorer context menu and **Open With** registration with full cleanup on uninstall.
- **4-Category Font System**: Independent Chinese, English, Code, and OpenType Math font selection with live preview.
- **Frameless Overlay Scrollbar**: Single auto-fading proportional scrollbar along the workspace edge.

### Changed
- **Unified Workspace Card**: Combined editor and preview into one continuous-corner card with a clean hairline split.
- **Pure-Neutral Dark Mode + Acrylic**: Removed theme-hue tint from all dark-mode surfaces (`R == G == B`) while preserving Windows 11 DWM Acrylic translucency and keeping Material You accents on interactive controls.
- **Cold-Start Blank Document**: Opens directly to an empty untitled document instead of preloading welcome text.
- **Unified Syntax Bar Drawer**: Redesigned collapse/expand into a single continuous sliding-and-fading drawer with symmetric spring physics and narrow-pane overflow menu (`…`).
- **High-Refresh-Rate Motion**: Display-refresh-aware spring animations (60–240 Hz) across pages, tabs, switches, and overlays.

### Fixed
- Hardened Scintilla Direct2D/DirectWrite render-target recovery on resize and DPI changes.
- Prevented hidden native scrollbar flicker and layered child-window alpha artifacts over Acrylic backdrops.

---

## [1.0.0] - 2026-11-27

### Added
- Initial **1.0.0** release of **Edit Markdown** (C++17, Win32, Direct2D, DirectWrite, GDI+, Scintilla, MD4C).
- Material You (OKLCH) dynamic palette engine with Windows accent support and 6 presets.
- Live Markdown preview with bidirectional scroll sync, LaTeX math, mind maps, and Mermaid flowcharts.
- A4 vector PDF export (`*.pdf`) via Save As, atomic UTF-8 I/O, and NSIS installer.

### Fixed
- Removed saturated Save button fill on unsaved changes and fixed dialog non-client border artifacts.
