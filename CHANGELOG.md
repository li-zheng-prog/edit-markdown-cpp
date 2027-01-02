# Changelog

All notable changes to **Edit Markdown** are documented in this file.  
Format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [2.13.0] - 2027-01-02

### Added
- **Full Obsidian Callout Specification & Shared Parser (`src/markdown.h`, `src/markdown.cpp`, `src/math_ast.cpp`)**:
  - Replaced the legacy 5-tag callout check with a shared Obsidian-compliant parser (`CalloutKind`, `CalloutFold`, `ParsedCalloutHeader`, `resolveObsidianCalloutKind()`, `parseObsidianCalloutHeader()`, `formatObsidianCalloutDefaultTitle()`) supporting all 13 built-in Obsidian callout families and official aliases (`note`, `abstract`/`summary`/`tldr`, `info`, `todo`, `tip`/`hint`/`important`, `success`/`check`/`done`, `question`/`help`/`faq`, `warning`/`caution`/`attention`, `failure`/`fail`/`missing`, `danger`/`error`, `bug`, `example`, `quote`/`cite`), optional `|metadata` modifiers (`[!warning|right]-`), foldable `+`/`-` suffixes, and arbitrary custom or non-ASCII UTF-8 types (e.g., `[!Notice]`, `[!Theorem]`) falling back to `Note` styling with Obsidian-style default title capitalization while rejecting malformed prefixes and linked badges.
  - Wired `parseObsidianCalloutHeader()` into editor Markdown syntax highlighting (`highlightInto()`, preserving inline math and span highlighting in custom callout titles) and math extraction / blockquote continuation checks (`looksLikeCalloutHeader()` in `src/math_ast.cpp`).
- **Obsidian-Style Tinted Callout Cards, Lucide Vector Icons & Interactive Folding (`src/preview_view.cpp`)**:
  - Promoted callout opening lines into dedicated `BlockKind::CalloutHeader` AST nodes (`ParseState::tryPromotePendingCalloutHeader()`, `CalloutInfo`), supporting rich inline Markdown/code/math in custom callout titles, clean title/body splitting on soft and hard breaks, and deterministic per-callout fold keys.
  - Rendered callouts as accent-tinted rounded cards (with concentric corner radii for nested callouts), custom Direct2D Lucide-style vector icons (`drawCalloutIcon()` with `roundStrokeStyle`) for all 13 families, and interactive expand/collapse chevrons (`drawCalloutChevron()`) with hover feedback.
  - Added clickable folding state (`calloutFoldOverrides`, `calloutToggles`, `toggleCalloutFold()`, `isCalloutCollapsed()`, `isBlockHiddenByCollapse()`, `pruneCalloutFoldOverrides()`), cleanly excluding collapsed callout bodies from hit-testing, `Ctrl+A` select-all, `Ctrl+C` clipboard copy, and incremental backfill reflow.
- **Regression Test Coverage (`tests/core.cpp`)**:
  - Added `[SECTION:TEST_OBSIDIAN_CALLOUTS]` covering all 13 built-in callout types and aliases, custom/UTF-8 fallback to `Note`, default title formatting, foldable `+/-` and `|metadata` header parsing, invalid/linked-image prefix rejection, editor syntax highlighting with inline math in callout titles, and math extraction / blockquote continuation boundaries.

### Changed
- **Settings Accent Palette 4-Column Responsive Grid & Swatch Styling (`src/app.cpp`, `src/pixel_draw.h`, `src/pixel_draw.cpp`)**:
  - Updated `Application::layoutSettings()` to lay out accent color swatches in a full-width 4-column responsive grid (`kSwatchGridCols = 4`) distributing card width evenly across tiles and clamping swatch circle diameter on narrow layouts.
  - Simplified `px::drawPixelSwatch()` by removing the unused `hovered` parameter and secondary hover outline ring so only the active selected swatch renders a ring.
- **Callout Body Typography & A4 PDF Pagination (`src/preview_view.cpp`)**:
  - Kept callout body paragraphs in primary surface ink (`palette.onSurface`) instead of muted plain-blockquote ink (`palette.onSurfaceVariant`).
  - Updated `computePdfPages()` to honor `calloutCardTopY`, `isCalloutTitle`, and `calloutHasBody` so callout headers stay attached to their card top edge and avoid orphan splits, while respecting initial `[-]` collapsed callouts in print mode.

## [2.12.0] - 2027-01-01

### Added
- **DirectComposition Topmost Floating Navigation Rail (`src/rail_overlay_visual.h`, `src/rail_overlay_visual.cpp`, `src/theme.h`, `src/pixel_draw.h`, `src/pixel_draw.cpp`, `src/app.h`, `src/app.cpp`, `CMakeLists.txt`)**:
  - Added `RailOverlayVisual` (`IDCompositionDevice`, topmost `CreateTargetForHwnd(..., TRUE)` visual tree, and premultiplied BGRA `IDXGISwapChain1` surface) so the floating Edit/Settings capsule composites strictly above DXGI Flip-Model Scintilla and Direct2D preview SwapChains and stays locked to the main window across Windows Snap, tiling, and resize transitions (automatically falling back to layered-child rendering after 3 consecutive DirectComposition/DXGI failures and resetting failure state on display/session recovery).
  - Added `computeRailAnchorPlacement()` (`src/theme.h`) and `Application::railEdgeBridgeRect()` (`src/app.cpp`) to keep the rail pill strictly clamped within host client bounds `[0, clientW] × [topBarH, clientH]`, plus `CachedBuffer::writeAlphaHitMask()` (`src/pixel_draw.h`, `src/pixel_draw.cpp`) to submit per-pixel `alpha = 1` hit-test masks via `UpdateLayeredWindow` while keeping surrounding shadow margins transparent and click-through.
- **Bounded Non-Blocking Large-Document Word-Wrap & Checkpoint Lookback (`third_party/scintilla/src/Editor.h`, `third_party/scintilla/src/Editor.cxx`, `third_party/scintilla/win32/ScintillaWin.cxx`, `third_party/PATCHES.md`, `src/large_doc.h`, `src/app.h`, `src/app.cpp`)**:
  - Added `Editor::WrapLinesUpTo()` replacing whole-document `WrapScope::wsAll` stalls in `EnsureLineVisible()` and `MovedCaret()`, bounded `wsVisible` (8 ms) and `wsIdle` (3 ms) budgets plus secondary upward-exposed wraps, and deferred `SC_WIN_IDLE` (6 ms cap) while `smoothScrollActive` is true so opening or scrolling large wrapped files never freezes the UI thread.
  - Added `BlockStateCheckpointCache::stateBeforeLineChunkedBounded()` / `BoundedBlockScanResult` (`src/large_doc.h`) and `Application::scanBlockStateBeforeLineBounded()` (`src/app.cpp`) with per-call chunk budgets and `overrideEnterState` local lookback so jumping deep into 50–100+ MiB documents resolves entering fence/math context without full-prefix UI stalls.
- **Build Configuration & Regression Test Coverage (`CMakeLists.txt`, `tests/core.cpp`, `tests/editor_scroll.cpp`)**:
  - Added the `EDITMARKDOWN_ENABLE_LTO` CMake option (`ON` by default) and MinGW parallel LTO joblauncher (`MAKE=mingw32-make`, `-flto=<N>`).
  - Expanded `tests/core.cpp` covering bounded checkpoint chunk scanning, `overrideEnterState` synthetic prefix generation, and `computeRailAnchorPlacement()` Snap/tile clamping; expanded `tests/editor_scroll.cpp` covering `WrapLinesUpTo` bounded large-document wrap/scroll performance and `WS_CHILD | WS_EX_LAYERED` rail attachment with `alpha = 1` hit-mask `WindowFromPoint` verification.

### Changed
- **In-Window Child Navigation Rail Hit-Target (`src/app.cpp`)**: Converted `railOverlay_` from a `WS_POPUP` tool window to a `WS_CHILD | WS_CLIPSIBLINGS` (`WS_EX_LAYERED | WS_EX_NOPARENTNOTIFY`) child window synchronized via `WM_WINDOWPOSCHANGED`, `ensureRailOverlayTopmost()`, and `hideRailOverlay()`.
- **Viewport-Priority Deferred Preview Layout & Async Large-Doc Pipeline (`src/preview_view.cpp`, `src/app.h`, `src/app.cpp`)**:
  - Lowered `kLargeDocBlockThreshold` to `160` blocks and deferred DirectWrite `TextLayout` creation, inline code-pill geometry allocation, exact table column width measurement (`estimateCellWidthsFast()` / `tableWidthsExact`), math box layout (`mathBuilt`), and mindmap/flowchart layouts (`mindmapLayoutsBuilt` / `flowchartLayoutsBuilt`) until blocks enter the viewport or complete inside time-sliced `stepBackfill()` (`ensurePreparedBlockBuilt()`).
  - Switched `Application::refreshPreview()` to asynchronous background `parseMarkdownDocument` parsing for documents above 64 KiB, added `512 KiB` bulk-read line caching in `enqueueWindowedPreviewParse()`, added a ~45 ms leading-throttle `TIMER_RESTYLE_DEBOUNCE` during smooth scrolling, and preserved non-sync-scroll preview restoration via `pendingRestorePreviewTabId_`.

### Fixed
- **Rail Detachment, Snap Clamping & Windowed Scroll-Sync Edge Cases (`src/app.cpp`, `src/theme.h`, `src/preview_view.cpp`)**: Eliminated floating-rail detachment during Windows Snap/tiling and fast window moves, avoided synchronous wrap stalls in `editorScrollPxForDocLine(..., true)` during tab switching and `bindTabToEditor()`, and suppressed tail-blend distortion in `previewCurrentGlobalDocLine()` / `previewScrollYForGlobalDocLine()` on truncated bottom windowed slices.

## [2.11.0] - 2026-12-31

### Added
- **Windows 11 System Backdrop Material Switcher (`Solid / Mica / Acrylic`) (`src/theme.h`, `src/theme.cpp`, `src/app.h`, `src/app.cpp`, `src/vsync_clock.h`, `tests/core.cpp`)**:
  - Added `BackdropMaterial` (`Solid`, `Mica`, `Acrylic`, persisted in `HKCU\Software\Edit Markdown\BackdropMaterial` with `Acrylic` default) and `isSystemBackdropBuild()` / `isWindows11SystemBackdropSupported()` to gate native `DWMWA_SYSTEMBACKDROP_TYPE` support on Windows 11 22H2+ (Build 22621+).
  - Added a spring-animated **Material** (`材质`) segmented selector (`ID_BACKDROP_SOLID`, `ID_BACKDROP_MICA`, `ID_BACKDROP_ACRYLIC`, `kVsyncBackdropAnim`) in the Settings root card, mapped via `dwmBackdropForMaterial()` to `DWMSBT_NONE`, `DWMSBT_MAINWINDOW` (Mica), and `DWMSBT_TRANSIENTWINDOW` (Acrylic) and applied dynamically through `Application::applyBackdropMaterial()`.
  - Added unit tests in `tests/core.cpp` verifying `AppSettings::backdropMaterial` defaults and `isSystemBackdropBuild()` OS version/build thresholds.

### Changed
- **Settings Preview Position Segmented Control Alignment (`src/app.cpp`)**: Adjusted `settingsPreviewPosSegRect_` ("Preview Position" / “预览”模块位置) in `Application::layoutSettings()` so each of its 2 segments matches the exact width of each segment in the 3-option "Floating Bar" / “悬浮栏”位置 control below it, keeping the outer capsule compact and right-aligned with the lower control.

### Fixed
- **Zero-Black-Flash Backdrop Material & Theme Switching (`src/app.h`, `src/app.cpp`)**:
  - Added `forceOpaqueBackdropPaint_` pre-paint synchronization in `Application::applyBackdropMaterial()`: switching from Mica/Acrylic to Solid paints `palette_.canvasBg` with `alpha=0xFF` and flushes (`GdiFlush()` + `DwmFlush()`) before shrinking `DwmExtendFrameIntoClientArea` margins and switching to `DWMSBT_NONE`; switching from Solid to Mica/Acrylic pre-paints opaque `alpha=0xFF` surfaces before enabling extended glass and backdrop; switching between Mica and Acrylic updates only `DWMWA_SYSTEMBACKDROP_TYPE` without redundant margin resets.
  - Synchronized `forceOpaqueBackdropPaint_` across main and settings `WM_PAINT`, Scintilla `WM_NCPAINT` / `syncEditorBufferedDraw()`, and `refreshTheme()` (`settingsBufContentValid_` invalidation and `applyDwmAttributes()` ordering prior to `RedrawWindow`), and stopped `backdropAnimActive_` in settings `WM_DESTROY`.

## [2.10.2] - 2026-12-30

### Changed
- **Unified 96-DPI Control Tokens & Narrow-Window Layout Stability (`src/app.cpp`, `src/app.h`, `src/pixel_dialog.cpp`)**: Removed `compactRail_` / `ultraCompactTopBar_` size contractions and the Settings `wDp < 540` secondary breakpoint so top-bar buttons, tab metrics, window controls, panel gaps, rail padding, card padding (`20dp`), standard controls (`34dp`), compact inline controls (`28dp`), and settings rows (`50dp`) stay constant across window widths. Color swatches are fixed at `104 × 104dp` with `12dp` gaps, column count derived from available width and the grid centered; Settings root segmented controls share a `236dp` width; font-category segments use a fixed `320dp` track; hotkey filter segments fill the content width.
- **Equal-Width Modal Dialog Buttons (`src/pixel_draw.h`, `src/pixel_draw.cpp`, `src/pixel_dialog.cpp`)**: Added `px::computeUniformButtonWidth()` so Cancel / secondary / primary actions in `showPixelDialog()` share one width, clamped to the dialog's available button row.
- **Slender Left/Right Navigation Rail (`src/app.cpp`, `src/app.h`, `src/pixel_draw.h`, `src/pixel_draw.cpp`)**: Restored the docked Left/Right rail to a narrow vertical capsule. Chinese labels stack one character per line under the icon; English labels stay on one line and rotate 90° clockwise via `px::drawTextRotated90CWAlpha()`. The Bottom rail keeps the horizontal icon-and-label capsule with optical centering.
- **Font List Selection Weight (`src/app.cpp`, `src/app.h`)**: Font-list rows keep `14dp` type when selected via new `uiMediumBoldFont_` (`FW_SEMIBOLD`).

### Fixed
- **Optical Centering of Icon + Label Controls (`src/pixel_draw.h`, `src/pixel_draw.cpp`, `src/app.cpp`)**: Added `px::drawIconF()`, icon visual-inset measurement, mixed-script edge-bearing queries, and `px::computeOpticalIconLabelLayout()` so segmented controls, the tab-dropdown view switcher, the bottom rail capsule, and `drawPillButton()` center visible ink rather than the logical icon+text box. Selected-segment check marks no longer push labels to the right; overflow uses symmetric padding and ellipsis.
- **Per-Monitor DPI, Display-Change, and Startup Geometry (`src/app.cpp`, `src/app.h`, `src/pixel_dialog.cpp`)**: Track `fontDpi_` and rebuild UI fonts/icons through `ensureFontsForDpi()` from `layout()` and `WM_DISPLAYCHANGE`. Initial window size now scales the `960 × 620` minima by the cursor monitor DPI and work area. `showPixelDialog()` reads DPI from the target monitor and loads caption icons with `GetSystemMetricsForDpi`. Font-popover and tooltip edge clamping use DPI-scaled `4dp` padding. Text-measure caches for rail labels, syntax toggle, and tab titles are written only after a valid `HDC`/`HFONT` measurement.

## [2.10.1] - 2026-12-27

### Added
- **Scintilla Scroll & Contraction-State Regression Suite**: Added `tests/editor_scroll.cpp` (`moying_editor_tests` / CTest target `editor_scroll` in `CMakeLists.txt`) verifying that `SCI_CREATEDOCUMENT` and `SCI_CREATELOADER` preserve the active document's `ContractionState` and that wrapped/unwrapped vertical scroll positions, carets, and selections survive new-tab creation, tab switching, line-number gutter width changes, and temporary `SCI_SETDOCPOINTER` swaps without spurious smooth-scroll wakes.

### Fixed
- **Active Document `ContractionState` Clobbering on Detached Document Creation (`third_party/scintilla/src/Editor.cxx`, `third_party/PATCHES.md`)**: Removed erroneous `pcs = ContractionStateCreate(pdoc->IsLarge())` calls from `Message::CreateDocument` and `Message::CreateLoader` so creating a detached document or loader (such as opening a new tab or background loading) no longer resets the currently displayed document's line-wrap and display-line mapping table.
- **Tab-Switch & Save-As Scroll/Selection Preservation (`src/app.h`, `src/app.cpp`)**:
  - Added `Application::resetTabSwitchScrollState()` and `Application::restoreEditorSelectionAndScroll()` (using `SCI_SETEMPTYSELECTION` + `SCI_SETANCHOR` instead of `SCI_SETSEL` so offscreen carets never trigger `EnsureCaretVisible()` or unintended smooth-scroll animations, while recording `lastProgrammaticEditorScrollPx_` for echo suppression).
  - Updated `createNewTab()`, `activateTab()`, `bindTabToEditor()`, `reopenClosedTab()`, `ensureTabDocumentLoaded()`, and inactive-tab Save-As in `chooseFile()` to reset transient scroll/sync state before saving view state, apply final line-number and readable-width margins (`updateEditorMargins()`) prior to wrapped scroll restoration (deferring windowed syntax restyling until after scroll restore), and guard zero/non-finite inputs in `editorDocLineAtScrollPx()` and `editorScrollPxForDocLine()`.

## [2.10.0] - 2026-12-27

### Added
- **Preview Link Sanitization, Heading Anchors & Relative Markdown Navigation**: Added pure-C++ link validation and classification (`src/preview_link.h`: `classifyPreviewLink`, `percentDecodeUtf8ToWide`, `slugifyHeadingText`, `headingMatchesAnchor`) integrated into `MarkdownPreview` (`src/preview_view.cpp`) and `Application::openRelativeMarkdownLink()` (`src/app.cpp`):
  - Strictly restricts `ShellExecuteW` external links to sanitized `http://`, `https://`, and `mailto:` targets (blocking dangerous control/whitespace/shell-injection characters and encoded CR/LF/NUL, and suppressing hand cursors on invalid schemes such as `javascript:`).
  - Supports in-document `#heading-slug` anchor scrolling (`MarkdownPreview::scrollToHeadingAnchor`) with duplicate-heading suffix matching, and opens safe relative `.md`/`.markdown`/`.mdown`/`.mkd` links (with optional `#fragment`) in tabs.
- **Large-Document Windowed Sliding Scheduler & Checkpoint Cache**: Extended `src/large_doc.h` and `src/app.cpp` with `WindowedSlideScheduler`, `BlockStateCheckpointCache`, `computeWindowedPreviewScrollbarMetrics()`, `sameBlockContext()`, `classifyWindowedEditImpact()`, and pixel-aware `previewWindowNeedsRecenter()` so continuous high-frequency scrolling across huge files never starves slice updates or deadlocks at tall-viewport edges, mid-fence/math slices synthesize matching opening fences (`syntheticPrefix`) instead of inverting parity, and truncated mid-document slices preserve 1:1 scroll-sync mapping. Added `MarkdownPreview::setOverscrollCallback()` to hand off boundary overscroll smoothly across windowed slices.
- **Modular UI & Third-Party Patch Inventory**: Extracted `SpringValue` / `stepSpringScalar` (`src/spring_value.h`), `FontPreviewSurface` (`src/font_preview_surface.h`/`.cpp`), and `SplitDragOverlay` (`src/split_drag_overlay.h`/`.cpp`) from `src/app.cpp`; documented all local `md4c` and `scintilla` modifications in `third_party/PATCHES.md`.
- **Regression Test Coverage**: Expanded section 7 of `tests/core.cpp` covering windowed preview scrollbar metrics, CommonMark fence/math checkpoint parity and synthetic openers, 240-byte JS template & 1000-subgraph flowchart complexity caps, preview link sanitization & heading anchor matching, NSIS-quoted HKLM icon comparison & portable-mode HKCU skip, TOML/C#/Markdown-math/LaTeX-matrix/hotkeys parsing fixes, non-finite guards in `scroll_sync.h` / `incremental_reflow.h`, `SpringValue` convergence, and `WindowedSlideScheduler` / `BlockStateCheckpointCache` / `classifyWindowedEditImpact` invariants.

### Changed
- **Portable Mode Zero-Pollution Registry Behavior**: Updated `ensureCurrentUserMarkdownFileAssociations()` (`src/file_assoc.h`/`.cpp`) with `isPortableExecutablePath()` (supporting an explicit `portable.txt` marker or non-`Program Files` directories without `uninstall.exe`) and `skipInPortableMode = true` so running a portable executable from USB or Downloads no longer writes transient `HKCU` shell association paths; normalized outer quotes in `shellIconLocationsMatch()` to match NSIS-quoted `HKLM` paths.
- **Hardened PDF Temp Staging & Small-File Read Probe**: Replaced manual tick/PID temp filename generation in `exportMarkdownToPdf()` (`src/preview_view.cpp`) with COM `CoCreateGuid()` + `CREATE_NEW` (`ScopedComInit`) and verified `WICPixelFormat24bppBGR` negotiation; updated `readDocument()` (`src/document.cpp`) to probe EOF with a 4 KiB stack buffer before allocating the 256 KiB drain buffer; and updated `icon/make_icon.py` to accept CLI path arguments via `argparse` (removing hardcoded paths and unused `files_icon/files_icon.png`).
- **Safe `ComPtr::reset()` & Font Prewarm Thread Ownership**: Updated `ComPtr::reset()` (`src/com_ptr.h`) to swap before `Release()` against re-entrant release cycles, and wrapped the background font prewarm thread in an RAII `PrewarmThreadOwner` (`src/fonts.cpp`) with cancellation wakeup during cache invalidation.

### Fixed
- **Complexity & DoS Hardening in Lexer & Flowcharts**: Bounded failed brace-interpolation backtracking in Python f-strings, JS template literals, and C# interpolated strings (`src/syntax.cpp`), fixed TOML multiline token offsets and C# `$@` prefix token spans, capped `kMaxFlowSubgraphs` at `512`, and replaced $O(S^2)$ subgraph depth scans with an $O(S)$ iterative 3-color cycle-safe pass (`src/flowchart.cpp`).
- **Editor Math Highlighting, LaTeX Matrix & Hotkeys JSON Edge Cases**: Added `\(...\)`, `\[...\]`, bare `\begin{align|equation|...}` environments, and `$$` trailing-text parity to editor Markdown math highlighting (`src/markdown.cpp`); propagated `inMatrixCell` through `\math*`, `\overset`/`\underset`, `\xrightarrow`, accents, `\phantom`, `\smash`, and `\not` in `src/math_ast.cpp` so missing arguments do not swallow `&`, `\\`, or `\end`; and added UTF-16 surrogate pair decoding plus strict `bindings` object validation in `src/hotkeys.cpp`.
- **Window Lifecycle, Dirty Savepoint & Modal Menu Guards**: Added `TabState::savepointInvalid` (`src/app.cpp`) so restored dirty tabs cannot silently clear `dirty` via `Ctrl+Z` back to initial savepoint; guarded `WM_CLOSE`, `WM_DROPFILES`, and external file forwarding while `showPixelMenu()` is open (`isPixelMenuOpen()`, `dismissActivePixelMenu()` in `src/pixel_dialog.h`/`.cpp`); fixed `WM_SETCURSOR` and left/right keyboard focus wrap in `pixel_dialog.cpp`; synchronized GDI/GDI+ flushes in `pixel_draw.cpp`; isolated editor scrolling from preview when Sync Scroll is disabled; added non-finite guards across `scroll_sync.h`, `incremental_reflow.h`, and `preview_view.cpp` spatial binning; and removed premature `hardwareBackendDisabled` latching on transient GPU errors in `preview_view.cpp`.

## [2.9.0] - 2026-12-27

### Added
- **Unbounded Large-Document Support & Tiered Protection**: Removed the legacy 4 MiB document size cap (`maxDocumentBytes`) across `src/document.h`, `src/document.cpp`, `src/large_doc.h`, and `src/app.h`/`.cpp`:
  - Added a standalone RFC 3629 strict UTF-8 + embedded-NUL validator (`isValidStrictUtf8`) with an 8-byte SWAR ASCII fast path so multi-megabyte and > 2 GiB payloads validate cleanly without `MultiByteToWideChar`'s `INT_MAX` limit while rejecting overlong sequences, UTF-16 surrogates, and code points above `U+10FFFF`.
  - Added pure-C++ large-document protection policies in `src/large_doc.h`: **Tier 2 (> 2 MiB)** switches Scintilla to viewport-windowed syntax highlighting (`computeEditorStyleWindow`, `editorViewportNeedsRestyle`, `SCI_GETTEXTRANGEFULL` zero-gap-buffer-move reads, UTF-8 safe `clampUtf8ByteRange`, and a strict 256 KiB single-line cap) and enforces off-UI-thread async Markdown preview parsing; **Tier 3 (> 8 MiB)** activates a fence- and `$$` display-math-boundary-aware sliding-window Markdown preview (`computePreviewWindowSlice`, `previewWindowNeedsRecenter`, `enqueueWindowedPreviewParse`, `TIMER_WINDOWED_PREVIEW_SLIDE`) capped at 256 KiB even on 50–100 MiB+ minified single-line files, with windowed scroll-sync and `jumpToSourceLine()` line-offset mapping, a one-time bilingual protection toast (`maybeNotifyLargeFileProtection`), wait-cursor feedback on open, and a confirmation dialog before exporting > 8 MiB files to PDF.
- **Hardware DirectComposition + DXGI Flip-Model Split-Drag Overlay**: Dynamically loaded `DCompositionCreateDevice` from `System32\dcomp.dll` (`createDCompositionDeviceDynamic` in `src/dx_loader.h`/`.cpp`), exposed read-only backing DIB memory accessors (`bits()`, `strideBytes()`, `capacityWidth()`, `capacityHeight()`) on `px::CachedBuffer` (`src/pixel_draw.h`), and added `Application::SplitDragOverlay` (`src/app.h`/`.cpp`) backed by `IDCompositionDevice`/`IDCompositionTarget`/`IDCompositionVisual` + `CreateSwapChainForComposition` (`DXGI_SWAP_EFFECT_FLIP_DISCARD`, `DXGI_ALPHA_MODE_PREMULTIPLIED`) to upload premultiplied BGRA workspace frames via `CopyFromMemory` and commit atomically with `Present1` + `dcompDevice->Commit()`, eliminating horizontal splitter tearing while preserving translucent Acrylic corners on Windows 11 and opaque corners on Windows 10 (with automatic fallback to `DwmFlush()`-paced GDI compositing if DirectComposition is unavailable or fails mid-drag).
- **Regression Test Coverage**: Added release-active tests in `tests/core.cpp` covering `isValidStrictUtf8()` (SWAR ASCII fast path, embedded NUL, overlong, surrogate, > `U+10FFFF`, and truncated UTF-8), > 5 MiB BOM and non-BOM `writeDocument()`/`readDocument()` round-trips, `large_doc.h` protection thresholds, adaptive debouncing, `clampUtf8ByteRange()`, fence-safe `computePreviewWindowSlice()`, 50 MiB single-line byte caps (`computePreviewWindowSlice`, `computeEditorStyleWindow`), and `createDCompositionDeviceDynamic()` null-argument validation.

### Changed
- **Zero-Shift Large-File I/O & Fast Buffer Loading**: Updated `readDocument()` (`src/document.cpp`) to strip leading 3-byte UTF-8 BOMs on the initial read (avoiding $O(N)$ `erase(0, 3)` buffer shifts), read directly into pre-sized payload buffers in 4 MiB chunks while draining concurrent growth, and report `std::bad_alloc` as `ERROR_NOT_ENOUGH_MEMORY`; updated `Application::setEditorText()` to suspend undo recording and pre-allocate Scintilla's gap buffer (`SCI_SETUNDOCOLLECTION`, `SCI_ALLOCATE`); skipped eager full-document parsing and syntax lexing for > 2 MiB files in `startDeferredStartupIoWorker()`; scaled restyle/preview debounce via `computeRestyleDebounceMs()` / `computePreviewDebounceMs()`; skipped closed-tab body snapshots above 4 MiB in `closeTab()`; and skipped redundant Scintilla `WM_PRINT` (`PRF_NONCLIENT`) calls in `captureChildIntoDc()` when no scrollbars or borders are active.
- **Atomic Split-Drag Overlay Handoff & Memory Trimming**: Coordinated `BeginDeferWindowPos` handoffs between sibling child panes and `SplitDragOverlay` on drag start (`beginSplitDragCompositing()`) and release (`endSplitDragCompositing()`, after painting the settled parent frame and pre-presenting hidden child SwapChains + `DwmFlush()`), and released idle `SplitDragOverlay` DirectX device resources in `trimMemory(TrimLevel::Deep)` and `WM_DESTROY`.

### Fixed
- **Bidirectional Scroll-Sync Leadership Arbitration & Anti-Jump-Back**: Added explicit scroll-sync leader tracking (`scrollSyncLeaderPane_`, `scrollSyncLeaderQpc_`, `claimScrollSyncLeader()`) across editor input (`editorSubclassProc`, wheel forwarding), direct preview user input (`MarkdownPreview::setUserScrollInputCallback`), and scrollbar dragging (`applyPaneScrollRatio`), immediately cancelling opposing smooth-scroll animations (`MarkdownPreview::cancelSmoothScroll()`, `SCI_WIN_CANCEL_SMOOTH_SCROLL`), adding anti-jump-back guards in `previewView_.setScrollCallback` and `SCN_UPDATEUI` (`SC_UPDATE_V_SCROLL`), allowing `<= 1 px` programmatic echo tolerance, and recording actual post-scroll `SCI_GETVSCROLLPIXELPOS` in `syncEditorToPreview()` to suppress wrap/reflow echo loops.
- **Smooth-Scroll Continuity Across Dynamic Line Wrap**: Replaced `CancelSmoothVerticalScroll()` with `ShiftSmoothVerticalScrollByLines(deltaLines)` in `Editor::WrapLines()` (`third_party/scintilla/src/Editor.h`, `Editor.cxx`, `win32/ScintillaWin.cxx`) so dynamic line-wrap adjustments shift active smooth-scroll current/target offsets smoothly instead of abruptly aborting momentum scrolling.

## [2.8.0] - 2026-12-26

### Changed
- **Atomic Split-Drag Compositing Policy & Deferred Activation**: Replaced `Application::canUseGpuSplitPresent()` with `needsSplitDragCompositing()` and `shouldUseSplitDragCompositing()` (`src/theme.h`, `src/app.h`, `src/app.cpp`) so live split-divider dragging with Readable Line Width disabled always uses atomic parent-frame compositing—even when both the Scintilla editor and Direct2D preview run on independent DXGI Flip-Model SwapChains—avoiding broken divider lines and black bands across sibling child windows. Deferred entering `splitDragCompositing_` and `interactiveResize` (`splitInteractiveResizeActive_`) from `WM_LBUTTONDOWN` to actual pointer motion in `WM_MOUSEMOVE` so stationary clicks on the splitter never hide child panes or churn tiles/SwapChains, and ordered `beginSplitDragCompositing()` ahead of `beginInteractivePaneResize()` so frame-0 capture reuses warm preview tiles.
- **64 px Bucketed Readback & Staging Buffer Reuse**: Split `MarkdownPreview::Impl::ensureReadbackTargetBitmap` from `ensureReadbackBitmaps` (`src/preview_view.cpp`) and updated `ScintillaWin::EnsureCpuReadStagingBitmap` / `EnsureOpaqueDib` (`third_party/scintilla/win32/ScintillaWin.cxx`) to round D2D readback, CPU-read staging, and opaque DIB bitmaps up to 64 px capacity buckets and reuse oversized buffers during active `interactiveResize`, releasing transient readback/staging bitmaps when interactive resizing ends and avoiding unnecessary `swapChain` allocation during `renderToDc` readback (`needSwapChain = false`, and `PaintHardwareToDc` reusing `pRetainedBitmap` directly when clean).
- **Regression Test Coverage**: Added unit tests in `tests/core.cpp` verifying `shouldUseSplitDragCompositing()` invariants across GPU SwapChain, view-mode, Readable Line Width, and DirectComposition-parent combinations.

### Fixed
- **Zero-Black-Flash DXGI Flip-Model Reveal & DWM Handshake**: Eliminated black flashes on first click and fast split-divider drags with Readable Line Width disabled across `src/app.cpp`, `src/preview_view.cpp`, and `third_party/scintilla/win32/ScintillaWin.cxx`:
  - Added `Application::revealWorkspacePanesAtomically()` and `preparePaneForReveal()` (`MarkdownPreview::prepareForReveal()`, `SCI_WIN_PREPARE_REVEAL`) to resize, render, and present hidden DXGI Flip-Model SwapChains offscreen—and latch them via `DwmFlush()`—before atomically showing child panes with `BeginDeferWindowPos(SWP_SHOWWINDOW | SWP_NOREDRAW)` (while `interactiveResize` is still active during drag release so tiles backfill asynchronously afterward), followed by a sub-ms visible-state re-present and Acrylic NC scrollbar refresh.
  - Added `DwmFlush()` synchronization before hiding child panes in `beginSplitDragCompositing()` and `showPage()`, and refactored `presentMainFrameUnclipped()` to render offscreen while `WS_CLIPCHILDREN` remains active so clipping is stripped only during the final `BitBlt`.
  - Deferred `ScintillaWin::CreateSwapChain()` until `PaintHardwareToSwapChain()` completes offscreen retained rendering (with up to 4 `PaintState::abandoned` retries), removed non-presenting `pDXGISwapChain->ResizeBuffers()` calls from `ScintillaWin::SizeWindow()`, and updated `MarkdownPreview::Impl::renderHardwareAndPresent()` to pre-rasterize viewport tiles or render interactive frames offscreen before `CreateSwapChainForHwnd`/`ResizeBuffers`.
  - Synced `IDXGISwapChain1::SetBackgroundColor()` to the active theme background color in both `ScintillaWin` and `MarkdownPreview`, forced opaque alpha (`makeClippedOpaque`) for composited preview panes under Acrylic, preserved `SaveDC`/`RestoreDC` around Scintilla `WM_PRINT`, and validated the parent client rect (`ValidateRect`) after presenting the composited frame.

## [2.6.0] - 2026-12-26

### Added
- **Unified On-Demand DWM VSync Frame Scheduler**: Added `VsyncClock` (`src/vsync_clock.h`, `src/vsync_clock.cpp`) using a dedicated `DwmFlush()` worker thread with automatic `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` fallback when DWM returns early (minimized/RDP), per-monitor native refresh rate detection (`30..500 Hz`, removing the previous 144 Hz cap), idempotent bitmask consumer tracking (`VsyncReason`), single-frame coalesced `WM_APP_VSYNC_FRAME` delivery in `Application::onVsyncFrame()`, and 0% CPU sleep while idle.
- **GPU Direct2D 1.1 & DXGI Flip-Model Preview Engine**: Extended `src/dx_loader.h`/`.cpp` with dynamic `d3d11.dll` loading (`createD3D11DeviceDynamic`, `createSharedDxDevice`, Hardware with WARP fallback) and extracted `src/com_ptr.h`; upgraded `MarkdownPreview` (`src/preview_view.cpp`) to `ID2D1DeviceContext` + `IDXGISwapChain1` (`DXGI_SWAP_EFFECT_FLIP_DISCARD`, `DXGI_ALPHA_MODE_IGNORE`, non-blocking `Present1(0, 0)`) with a 16-slot 512 px GPU static tile pool (`PreviewTile`), layered `DynamicOverlay` rendering (code copy buttons, selections, active mind maps/flowcharts), 512 px spatial binning (`visualBins`, `textBoxBins`) for rendering and `hitTestDoc`, cached wrapped highlight/code-pill rectangles (`ensureCachedSpanRects`), and `WM_PRINTCLIENT` / `renderToDc` CPU readback support.
- **Hardware Scintilla `DirectWrite1` + GPU Scroll Blit**: Switched `Application::syncEditorTechnology` to `SC_TECHNOLOGY_DIRECTWRITE1` and extended `ScintillaWin` / `Editor` / `PlatWin` with `DXGI_SWAP_EFFECT_FLIP_DISCARD`, persistent GPU `pRetainedBitmap` + `pScrollScratchBitmap` ping-pong vertical pixel scrolling (`ScrollVerticalPixels`), external VSync pump messages (`SCI_WIN_SET_EXTERNAL_SCROLL_PUMP`, `SCI_WIN_STEP_SMOOTH_SCROLL`, `SCI_WIN_PRESENT_NOW`, `SCI_WIN_SET_INTERACTIVE_RESIZE`), and a 512-entry `TextLayoutCache` in `SurfaceD2D::DrawTextCommon`.
- **Viewport-Priority Incremental Reflow & Reading-Anchor Math**: Added `src/incremental_reflow.h` (`captureResizeAnchor`, `resolveAnchoredScrollY`, `estimateScaledBlockHeight`, `computeExactReflowWindow`) and `MarkdownPreview::setInteractiveResize` so continuous width drags during split-divider or window resizing lay out only the viewport window while estimating offscreen blocks in $O(1)$ and backfilling them within a 2 ms budget after release.
- **Background Markdown Parsing & Frame Telemetry (`--profile-frames`)**: Added a single-slot background `parseMarkdownDocument` worker (`WM_APP_PREVIEW_PARSED`) for live edits above 4 KB paired with FNV-1a/structural block content hashing (`computeBlockAstHash`) in `MarkdownPreview::Impl::rebuildBlocks()` to move-reuse unchanged `PreparedBlock`, `LaidOutTextBox`, `MathBox`, and diagram states; added `--profile-frames` CLI telemetry logging frame deltas, effective/1% low FPS, step/reflow/preview/editor/chrome timings, and dropped frames to `%TEMP%\EditMarkdown_frame_profile.log`.
- **Regression Test Coverage**: Expanded `tests/core.cpp` with release-active unit tests for `VsyncClock`, `incremental_reflow.h` anchor/window math, and `--profile-frames` CLI flag parsing.

### Changed
- **First-Frame Wheel Response & Single-Pass Sync**: Eliminated initial `SetTimer` frame delay across `MarkdownPreview`, `ScintillaWin`, and Settings smooth scrolling by immediately advancing the initial QPC step when resuming from idle, and removed cascading synchronous `UpdateWindow` calls inside `syncPreviewToEditor` and `syncEditorToPreview`.
- **Zero-Tearing GPU Split Drag & Window Resize**: Bypassed `beginSplitDragCompositing()` software `WM_PRINTCLIENT` capture whenever both panes run on hardware SwapChains, driving coalesced split/window-resize (`inSizeMove_`) layouts directly inside `onVsyncFrame()` with `SWP_NOREDRAW`, capped `wsVisible` wrap budget (`2.5 ms`), and non-destructive `Editor::ChangeSize()`.
- **High-Frequency Interaction & Memory Buffer Tuning**: Coalesced `WM_MOUSEMOVE` events for editor/preview/settings scrollbars, tab dragging, mind-map/flowchart panning, and preview text selection; replaced per-zoom CPU dot-grid bitmap regeneration with a fixed `64x64` wrapped `ID2D1BitmapBrush` transform (`drawDotGrid`); switched preview edge auto-selection scroll to continuous `dt`-paced `stepFrame` updates; narrowed `restyleEditor()` updates to changed style spans (`appliedEditorStyles_`, 8 KB debounce threshold); decoupled `layoutSettings()` scroll coordinates from `setSettingsScrollY()` (`px::ScopedBufferOrigin` + `CachedBuffer::shiftVerticalRows` scanline reuse); split `mainLocalDirtyBuf_` (`allowShrink = false`) from `mainBuffer_` and excluded vertical scrollbar slots from `px::drawCard` rebuilds in `paintWorkspaceCards`; interpolated `railCurCardRect_` directly during rail expansion; switched `CachedBuffer::drawScaledFrom` to `InterpolationModeBilinear`; and extended idle buffer trim timers (`TIMER_MAIN_BUF_TRIM` 20 s, `TIMER_RAIL_BUF_TRIM` 10 s, `TIMER_SETTINGS_BUF_TRIM` 15 s).

### Fixed
- **Acrylic Blackout & Flicker under `DirectWrite1`**: Gated Scintilla's `requireOpaqueAlpha` GDI DIB patching to `Technology::Default` and `Technology::DirectWriteDC` so `DXGI_ALPHA_MODE_IGNORE` Flip-Model SwapChains composite opaquely over Windows 11 Acrylic without blank frames or double CPU alpha scans, and fixed `DynamicOverlay` inline-code pill selection tinting and layout-eviction thrashing (`scheduleLayoutEviction` deferred 1.5 s after idle, threshold raised to 250 blocks, `cachedCodeTokens` preserved across evictions).

## [2.5.0] - 2026-12-25

### Added
- **Anchor-Based Bidirectional Scroll Sync**: Added pure-C++ piecewise-linear anchor normalization and interpolation (`src/scroll_sync.h`) paired with full source-line tracking across LaTeX math extraction (`MathPreprocessResult::lineMap`, `ExtractedMath::sourceStartLine`/`sourceEndLine`), blank-line spacers (`preserveExtraBlankLines`), MD4C leaf and table-row callbacks (`MD_PARSER::block_range`), and preview layout blocks (`MarkdownPreview::scrollYForSourceLine`, `sourceLineForScrollY`, `setScrollYPx`). Replaced ratio-only scrolling with top-line anchor alignment, wrap-aware editor line-to-pixel conversion, bijective tail blending when editor and preview scroll ranges diverge, echo suppression (`lastProgrammaticEditorScrollPx_`), and wrap-invariant tab scroll restoration.
- **Editor Drag-and-Drop File Opening**: Extended `ScintillaWin` OLE drop handling (`CF_HDROP`) so dropping files onto the editor pane forwards `WM_DROPFILES` to the main window to open them as tabs.
- **Ctrl + Mouse Wheel Font Zoom**: Added `Ctrl + Mouse Wheel` font-size scaling (`applyFontSizePt`) across the editor and main window while keeping Scintilla's internal zoom fixed at `0`.
- **Windows Session Shutdown Protection**: Added `WM_QUERYENDSESSION` and `WM_ENDSESSION` handlers using `ShutdownBlockReasonCreate`/`Destroy` to protect unsaved tabs and active PDF exports during Windows logoff or shutdown.
- **Installer-Controlled File-Association Opt-Out**: Recorded `HKLM\Software\Edit Markdown\RegisterFileAssoc` during NSIS installation (`0` for core-only, `1` when file associations are enabled) so `file_assoc` honors machine-level opt-out without overriding it in `HKCU`.
- **DLL Search-Path Hardening**: Added `/DEPENDENTLOADFLAG:0x800` for MSVC link targets and called `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)` at startup in `wWinMain`.
- **Release-Active Regression Tests**: Replaced debug-only `assert()` checks in `tests/core.cpp` with release-active `REQUIRE()` assertions and RAII cleanup guards, and added regression coverage for `scroll_sync`, MD4C `block_range`, math/blank-line line maps, LaTeX AST edge cases, syntax tokenizers, mind-map/flowchart layouts, concurrent font cache invalidation, hotkey JSON validation, and deep tab disambiguation.

### Changed
- **Faster Document Opening & Editor Layout**: Precomputed Scintilla syntax styles (`highlightInto`) on the startup I/O worker thread and ran initial styling and margin updates synchronously on document open so the first frame renders highlighted with a single wrap pass; enabled `SCI_SETLAYOUTTHREADS` (up to 4 threads), raised `SCI_SETPOSITIONCACHE` to `4096`, skipped redundant restyles on tab switches (`TabState::needsRestyle`), deferred `SCN_UPDATEUI` margin updates via `WM_UPDATE_EDITOR_MARGINS`, and added a pure-ASCII fast path to `ApplyCjkFontRunsSci`.
- **Stable Mind-Map Node IDs & Balanced Collapse**: Switched mind-map node IDs to structural FNV-1a path+text hashing so collapse state persists across nearby edits, and balanced `Bidirectional` layouts using `uncollapsedHeight` so collapsing a branch does not flip siblings across sides.
- **Hardened Atomic Document I/O & PDF Export**: Enhanced `writeDocument` with `\\?\` long-path normalization, reparse-point resolution via `GetFinalPathNameByHandleW`, directory/read-only rejection, short `.m-<hex>.tmp` staging files, and `ReplaceFileW` preservation of ACLs/attributes/ADS (now shared by `HotkeyManager::saveToFile`); updated `exportMarkdownToPdf` with unique `.m-<hex>.pdf.tmp` staging paths, `FlushFileBuffers` error checks, and direct error reporting without falling back to WIC JPEG when Direct2D print control fails.
- **Multi-Monitor Dialog Ergonomics & Deep Tab Disambiguation**: Upgraded `showPixelDialog` and `showPixelMenu` with content-measured sizing, `WM_DPICHANGED` handling, keyboard navigation, focus restoration, and multi-monitor work-area clamping; restored `WS_SYSMENU` on the main window with small-screen size clamping; expanded `canonicalFilePathKey` (stripping `\\?\` and normalizing 8.3 short paths) and `buildTabDisplayLabels` to iteratively disambiguate duplicate filenames using nested ancestor folders.
- **NSIS Upgrade & Uninstall Cleanup**: Quoted registry icon paths, expanded silent `EnsureAppClosed` to close all matching windows (returning exit code `1618` on timeout) and invoked it in `Uninstall`, and cleaned up legacy desktop shortcuts, prior install directories when changing install paths, and migrated `hotkeys.json` files.

### Fixed
- **Scintilla Direct2D Paint Recovery & Wrap-Mode Redraw**: Prevented `ScintillaWin::WndPaint` from blitting abandoned offscreen surfaces or clearing newly invalidated regions, added 4-attempt paint retry (`paintRetryTimerID`) with automatic fallback from Direct2D to `Technology::Default` on persistent target failures, had `Editor::Paint` mark failed surface/pixmap frames as `PaintState::abandoned`, triggered full `Redraw()` on `ModificationFlags::ChangeStyle` during word-wrap, and replaced global `g_d2dLoadLibraryFlags` with thread-safe `GetSystem32LoadLibraryFlags()`.
- **Window Lifecycle, Save-As & Offscreen Buffer Stability**: Guarded asynchronous startup preview delivery with content hash/length and `!dirty` checks, flushed pending restyle and preview sync when restoring from minimized, fixed `WM_SETTINGCHANGE` auto-hide taskbar frame updates, prevented `WM_CLOSE` re-entrancy, drained queued files after modal dialogs, copied `HDROP` paths before `DragFinish`, updated `SCI_SETSAVEPOINT` and deduplicated tabs on Save-As, reported missing files cleanly in `reopenClosedTab`, released scrollbar mouse capture across page/view switches, and fixed `CachedBuffer::beginOffscreen` GDI/D2D synchronization and `DoubleBuffer` zero-area handling.
- **Hotkey Dispatch & Font Cache Concurrency**: Fixed `dispatchHotkeyMessage` swallowing unbound keys, ignored Win keys and AltGr printable chords, bounded `HotkeyManager` JSON recursion depth and rejected mouse virtual keys/trailing data, switched `cachedSystemFonts()` to `std::shared_ptr<const ...>` and `systemDefaultFontFamilyCached()` to value return to eliminate cache-invalidation races, and fixed async prewarm lock ordering and `GetSystemFontCollection` refresh flags.
- **Markdown, Syntax, LaTeX & Diagram Parsing**: Eliminated $O(N^2)$ inline delimiter scans in `markdown.cpp`, `syntax.cpp` (CSS selector lookahead), and `mindmap.cpp`; tightened inline HTML tag validation (`x<y && z>w`) and nested list/quote fence termination; capped JSX recursion (`32`) and aligned LaTeX UTF-8/UTF-16 offsets; fixed `\\*` row breaks, unclosed `\left` inside matrices, nested same-name environments, `\color`+`\over` precedence, surrogate-pair code points, `\displaystyle`/`\scriptstyle` size resets, and `DelimitedBox` fallback caching in math layout/rendering; fixed flowchart quoted labels, nested shapes, pipe-label semicolons, iterative DFS, cycle-safe nested subgraphs, multi-self-loops, and back-edge routing; and hardened `SingleInstanceLock` mutex DACLs, `tab_bar` layout bounds, odd-byte registry string reads, and `apple_corners` float clamping.

---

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
