# Changelog

All notable changes to **Edit Markdown** are documented in this file.  
Format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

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
