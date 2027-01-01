# Vendored Third-Party Patches

This document records the upstream baselines and every local modification applied to vendored libraries under `third_party/`, so future upstream security and bugfix updates can be rebased cleanly.

---

## 1. `third_party/md4c`

- **Upstream**: [mity/md4c](https://github.com/mity/md4c) (MIT License; vendored `md4c.h`, `md4c.c`, `entity.h`, `entity.c`)
- **Modified files**:
  - `third_party/md4c/md4c.h` (+4 lines)
  - `third_party/md4c/md4c.c` (+12 lines)
- **Patch summary**:
  1. Added optional `void (*block_range)(MD_BLOCKTYPE type, MD_OFFSET beg, MD_OFFSET end, void* userdata)` callback to `struct MD_PARSER` (nullable, binary-compatible tail extension).
  2. Invoked `block_range` right before `MD_ENTER_BLOCK` in `md_process_leaf_block()` (supporting both `MD_VERBATIMLINE` for code/HTML blocks and `MD_LINE` for all other leaf blocks) and in `md_process_table_row()` (`MD_BLOCK_TR`).
  3. **Purpose**: Exposes exact UTF-8 byte source offsets for every leaf block and table row so `src/preview_view.cpp` can build accurate line-to-Y `ScrollAnchor` tables for bidirectional scroll sync and click-to-source navigation.

---

## 2. `third_party/scintilla`

- **Upstream**: Scintilla 5.x (Historical Permission Notice and Disclaimer; vendored `include/`, `src/`, `win32/`)
- **Modified files**:
  - `third_party/scintilla/include/Scintilla.h`
  - `third_party/scintilla/src/Editor.h`
  - `third_party/scintilla/src/Editor.cxx`
  - `third_party/scintilla/src/UndoHistory.cxx`
  - `third_party/scintilla/win32/PlatWin.h`
  - `third_party/scintilla/win32/PlatWin.cxx`
  - `third_party/scintilla/win32/ScintillaWin.cxx`
- **Patch summary**:
  1. **Sub-line pixel-precise vertical scrolling (`Scintilla.h`, `Editor.h`, `Editor.cxx`, `ScintillaWin.cxx`)**:
     - Added custom messages `SCI_GETVSCROLLPIXELPOS` (`2900`), `SCI_GETVSCROLLPIXELMAX` (`2901`), and `SCI_SETVSCROLLPIXELPOS` (`2902`) plus smooth-scroll target adjustment (`ShiftSmoothVerticalScrollByLines`) during `Editor::WrapLines()` so wrapping changes above the viewport preserve smooth-scroll continuity without snapping.
  2. **DirectWrite1 GPU rendering & DXGI Flip-Model SwapChain (`PlatWin.h`, `PlatWin.cxx`, `ScintillaWin.cxx`)**:
     - Upgraded `SC_TECHNOLOGY_DIRECTWRITE1` surface management with DXGI Flip-Model SwapChain presentation, persistent GPU vertical scroll-blit fast path, `TextLayoutCache` (512-entry LRU cache on `RenderingParams`), and `modSequence`/`OnFullRedraw`/`OnInvalidateStyleData` cache invalidation hooks.
  3. **Custom Win32 host coordination messages (`ScintillaWin.cxx`, `WM_APP + 0x201 .. 0x209`)**:
     - `WM_APP + 0x201` (`SCI_WIN_SET_OPAQUE_ALPHA`): Forces `0xFF` alpha channel on rendered editor surfaces under Win11 DWM Acrylic backdrop.
     - `WM_APP + 0x202` (`SCI_WIN_INIT_DRAGDROP`): Defers OLE `RegisterDragDrop` initialization until after first frame reveal for faster cold startup.
     - `WM_APP + 0x203` (`SCI_WIN_TRIM_GRAPHICS`): Releases transient Direct2D/GDI surfaces when hidden or idle.
     - `WM_APP + 0x204` (`SCI_WIN_SET_EXTERNAL_SCROLL_PUMP`), `WM_APP + 0x205` (`SCI_WIN_STEP_SMOOTH_SCROLL`), `WM_APP + 0x206` (`SCI_WIN_PRESENT_NOW`), `WM_APP + 0x209` (`SCI_WIN_CANCEL_SMOOTH_SCROLL`): Integrates Scintilla smooth scrolling and presentation with the application's single `VsyncClock` frame phase.
     - `WM_APP + 0x207` (`SCI_WIN_SET_INTERACTIVE_RESIZE`): Bounds visible-region wrapping budget during live split/window resizing (`Editor::interactiveResize`).
     - `WM_APP + 0x208` (`SCI_WIN_PREPARE_REVEAL`): Pre-resizes and presents the hidden DXGI SwapChain prior to showing the child HWND to eliminate initial black frames.
  4. **External styling wrap-desync fix & undo memory compaction (`Editor.cxx`, `UndoHistory.cxx`)**:
     - Fixed external `SCI_SETSTYLINGEX` line-wrap recalculation desynchronization.
     - Added `shrink_to_fit()` in `ScaledVector::Clear()`, `UndoActions::Clear()`, and `ScrapStack::Clear()` so closing or resetting large documents promptly returns undo buffer memory to the OS.
  5. **Preserve active `ContractionState` on `SCI_CREATEDOCUMENT` / `SCI_CREATELOADER` (`Editor.cxx`)**:
     - Removed erroneous `pcs = ContractionStateCreate(pdoc->IsLarge())` from `Message::CreateDocument` and `Message::CreateLoader` so creating a detached document never clobbers the currently attached document's line-wrap and display-line mapping table.
  6. **Bounded non-blocking word-wrap & idle yielding during smooth scroll (`Editor.h`, `Editor.cxx`, `ScintillaWin.cxx`)**:
     - Added `Editor::WrapLinesUpTo()` replacing whole-document `WrapScope::wsAll` in `EnsureLineVisible()` and `MovedCaret()`, bounded `wsVisible` (8 ms) and `wsIdle` (3 ms) budgets plus secondary upward-exposed wraps, and yielded `SC_WIN_IDLE` (6 ms cap) while `smoothScrollActive` is true so opening and scrolling large wrapped documents never freezes the UI thread.
