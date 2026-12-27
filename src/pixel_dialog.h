// ============================================================================
// @file    src/pixel_dialog.h
// @module  ui.pixel_dialog
// @layer   UI
// @brief   Public API for custom frameless Material You modal confirmation dialogs and popup context menus.
// @deps    <windows.h>, pixel_draw.h, theme.h, C++ STL
// @exports DialogChoice, PixelDialogSpec, showPixelDialog, PixelMenuItem, showPixelMenu
// @invariants
//   - Must be called on the UI thread with an active px::GraphicsSession; blocks in a nested Win32 message loop until dismissed.
//   - All std::wstring_view labels/messages must remain valid until the blocking call returns.
//   - PixelMenuItem with id == 0 denotes a horizontal separator; showPixelMenu returns 0 on cancellation or empty items.
// ============================================================================

#pragma once
#include <windows.h>
#include <string_view>
#include <vector>
#include "pixel_draw.h"
#include "theme.h"

namespace moying {

// Outcome returned by showPixelDialog() corresponding to the activated action button or dismissal.
enum class DialogChoice {
    Primary,
    Secondary,
    Cancel,
};

// Content and action button configuration for a frameless modal dialog (empty label omits that button).
struct PixelDialogSpec {
    std::wstring_view title;
    std::wstring_view body;
    px::Icon icon = px::Icon::Info;
    std::wstring_view primaryLabel = L"\u786E\u5B9A";
    std::wstring_view secondaryLabel = {};
    std::wstring_view cancelLabel = {};
    bool dangerPrimary = false; // Uses errorContainer styling for badge and primary button when true.
};

// Displays a blocking frameless modal dialog centered over owner (or primary work area when owner is null).
// Returns DialogChoice::Cancel on Escape, close, WM_QUIT, or window creation failure.
DialogChoice showPixelDialog(HWND owner, HINSTANCE instance, const MaterialPalette& palette, const PixelDialogSpec& spec);

// Entry in a custom themed popup menu; id == 0 renders a non-interactive horizontal separator row.
struct PixelMenuItem {
    UINT id = 0;                // Non-zero command ID returned on activation; 0 = separator sentinel.
    std::wstring_view label;
    std::wstring_view shortcut; // Optional right-aligned accelerator hint text.
    bool enabled = true;
    px::Icon icon = px::Icon::None;
};

// Displays a blocking themed popup menu anchored at physical screen coordinates (screenX, screenY),
// clamped to the nearest monitor's work area. Returns chosen item id, or 0 if dismissed without selection.
UINT showPixelMenu(HWND owner, HINSTANCE instance, const MaterialPalette& palette,
    int screenX, int screenY, const std::vector<PixelMenuItem>& items);

// Returns true while a showPixelMenu() nested modal loop is currently active on the UI thread.
bool isPixelMenuOpen() noexcept;

// Dismisses any active showPixelMenu() popup window cleanly (used when owner receives deferred WM_CLOSE).
void dismissActivePixelMenu() noexcept;

}
