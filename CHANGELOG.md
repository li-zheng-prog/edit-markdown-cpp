# Changelog

All notable changes to **Edit Markdown** are documented in this file.  
Format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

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
