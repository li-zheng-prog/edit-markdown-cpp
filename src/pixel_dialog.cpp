// ============================================================================
// @file    src/pixel_dialog.cpp
// @module  ui.pixel_dialog
// @layer   UI
// @brief   Implementation of custom frameless Material You modal dialogs and popup context menus.
// @deps    pixel_dialog.h, pixel_draw.h, apple_corners.h, theme.h, Win32 User32/GDI/DWM (dwmapi.h)
// @exports showPixelDialog, showPixelMenu (plus internal Win32 popup window classes)
// @index
//   [SECTION:DIALOG_STATE_AND_WNDPROC] Frameless Modal Dialog State, Layout, and Window Procedure
//   [SECTION:MODAL_DIALOG_ENTRY] Modal Dialog Creation, DWM Framing, and Message Loop
//   [SECTION:MENU_STATE_AND_WNDPROC] Custom Popup Menu State, Hit-Testing, and Window Procedure
//   [SECTION:POPUP_MENU_ENTRY] Popup Menu Layout, Monitor Clamping, and Message Loop
// @invariants
//   - DialogState and MenuState live on the caller's stack and are bound to GWLP_USERDATA across WM_NCCREATE..WM_NCDESTROY.
//   - Win11 DWM rounded corners + themed border are preferred via DwmSetWindowAttribute; Win10 falls back to a crisp 1px painted square border.
//   - Modal loops capture and repost WM_QUIT after teardown so application shutdown is never swallowed.
// ============================================================================

#include "pixel_dialog.h"
#include <algorithm>
#include <cstring>
#include <dwmapi.h>
#include <vector>
#include <windowsx.h>

namespace moying {

// ----------------------------------------------------------------------------
// [SECTION:DIALOG_STATE_AND_WNDPROC] Frameless Modal Dialog State, Layout, and Window Procedure
// ----------------------------------------------------------------------------

namespace {

constexpr wchar_t kDialogClass[] = L"MoyingPixelDialog";
// Win32: DWMWA constants hardcoded for compatibility with older Windows SDK headers
// (DWMWA_WINDOW_CORNER_PREFERENCE=33, DWMWA_BORDER_COLOR=34, DWMWCP_ROUND=2, DWMWA_USE_IMMERSIVE_DARK_MODE=20).
constexpr DWORD kDwmWindowCornerPreference = 33;
constexpr DWORD kDwmBorderColor = 34;
constexpr DWORD kDwmCornerRound = 2;
constexpr DWORD kDwmUseImmersiveDarkMode = 20;

struct DialogButton {
    RECT rect{};
    std::wstring_view label;
    px::ButtonVariant variant;
    DialogChoice choice;
};

struct DialogState {
    const MaterialPalette* palette = nullptr;
    const PixelDialogSpec* spec = nullptr;
    HFONT titleFont = nullptr;
    HFONT bodyFont = nullptr;
    HFONT btnFont = nullptr;
    std::vector<DialogButton> buttons;
    int hovered = -1;
    int pressed = -1;
    int focusedIndex = -1;
    DialogChoice result = DialogChoice::Cancel;
    bool finished = false;
    bool dwmRounded = false;
    int dpi = 96;

    void createFonts(int targetDpi) {
        if (titleFont) DeleteObject(titleFont);
        if (bodyFont) DeleteObject(bodyFont);
        if (btnFont) DeleteObject(btnFont);
        const wchar_t* uiFace = px::uiEnFontFamily();
        titleFont = px::createUiFont(px::dpiScale(20, targetDpi), FW_SEMIBOLD, uiFace);
        bodyFont = px::createUiFont(px::dpiScale(14, targetDpi), FW_NORMAL, uiFace);
        btnFont = px::createUiFont(px::dpiScale(14, targetDpi), FW_SEMIBOLD, uiFace);
    }

    // Lays out action buttons right-to-left along the bottom edge: [Cancel] [Secondary] [Primary].
    void layoutButtons(const RECT& client) {
        buttons.clear();
        const int padX = px::dpiScale(22, dpi);
        const int padBottom = px::dpiScale(20, dpi);
        const int btnH = px::dpiScale(34, dpi);
        const int gap = px::dpiScale(10, dpi);
        const int y1 = client.bottom - padBottom;
        const int y0 = y1 - btnH;

        HDC dc = GetDC(nullptr);
        const std::vector<std::wstring_view> labels{
            spec->primaryLabel, spec->secondaryLabel, spec->cancelLabel};
        const int availableW = std::max(0, static_cast<int>(client.right - client.left) - padX * 2);
        const int w = px::computeUniformButtonWidth(dc, labels, btnFont, dpi, availableW, gap);
        if (dc) ReleaseDC(nullptr, dc);

        int rightX = client.right - padX;
        if (!spec->primaryLabel.empty()) {
            buttons.push_back({RECT{rightX - w, y0, rightX, y1}, spec->primaryLabel,
                spec->dangerPrimary ? px::ButtonVariant::Danger : px::ButtonVariant::Filled, DialogChoice::Primary});
            rightX -= w + gap;
        }
        if (!spec->secondaryLabel.empty()) {
            buttons.push_back({RECT{rightX - w, y0, rightX, y1}, spec->secondaryLabel,
                px::ButtonVariant::Tonal, DialogChoice::Secondary});
            rightX -= w + gap;
        }
        if (!spec->cancelLabel.empty()) {
            buttons.push_back({RECT{rightX - w, y0, rightX, y1}, spec->cancelLabel,
                px::ButtonVariant::Text, DialogChoice::Cancel});
        }

        // Reverse into visual left-to-right order ([Cancel] [Secondary] [Primary]) so Tab / Arrow keys move naturally.
        std::reverse(buttons.begin(), buttons.end());

        if (buttons.empty()) {
            focusedIndex = -1;
        } else if (focusedIndex >= 0) {
            focusedIndex = std::min(focusedIndex, static_cast<int>(buttons.size()) - 1);
        } else if (!spec->primaryLabel.empty()) {
            focusedIndex = static_cast<int>(buttons.size()) - 1;
        }
    }

    int hitButton(int x, int y) const {
        POINT pt{x, y};
        for (size_t i = 0; i < buttons.size(); ++i) {
            if (PtInRect(&buttons[i].rect, pt)) return static_cast<int>(i);
        }
        return -1;
    }
};

LRESULT CALLBACK dialogWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    // Win32: Bind stack-owned DialogState* on WM_NCCREATE and clear on WM_NCDESTROY.
    auto* state = reinterpret_cast<DialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        state = static_cast<DialogState*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
    }
    if (!state) return DefWindowProcW(hwnd, msg, wParam, lParam);

    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC rawDc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        {
            px::DoubleBuffer buf(rawDc, rc);
            HDC dc = buf.dc();
            const auto& p = *state->palette;
            const int dpi = state->dpi;

            px::fillSolid(dc, rc, p.surfaceContainerHigh);
            // Fallback: On Win10 where DWM corner preference is unsupported, paint a crisp 1px square border.
            if (!state->dwmRounded) {
                px::strokeRoundRect(dc, rc, 0.0f, p.outlineVariant, 1.0f);
            }

            const int padX = px::dpiScale(22, dpi);
            int y = px::dpiScale(22, dpi);

            const int badgeD = px::dpiScale(40, dpi);
            const COLORREF badgeBg = state->spec->dangerPrimary ? p.errorContainer : p.secondaryContainer;
            const COLORREF badgeFg = state->spec->dangerPrimary ? p.onErrorContainer : p.onSecondaryContainer;
            RECT badgeRect{padX, y, padX + badgeD, y + badgeD};
            px::fillRoundRect(dc, badgeRect, px::dpiScaleF(apple::kIconBadgeRadiusDp, dpi), badgeBg);
            const int iconSz = px::dpiScale(20, dpi);
            RECT ir{padX + (badgeD - iconSz) / 2, y + (badgeD - iconSz) / 2,
                padX + (badgeD + iconSz) / 2, y + (badgeD + iconSz) / 2};
            px::drawIcon(dc, ir, state->spec->icon, badgeFg, 1.9f);

            RECT titleRect{padX + badgeD + px::dpiScale(14, dpi), y, rc.right - padX, y + badgeD};
            px::drawText(dc, titleRect, state->spec->title, p.onSurface, state->titleFont,
                DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);

            y += badgeD + px::dpiScale(14, dpi);
            RECT bodyRect{padX, y, rc.right - padX, rc.bottom - px::dpiScale(76, dpi)};
            px::drawText(dc, bodyRect, state->spec->body, p.onSurfaceVariant, state->bodyFont,
                DT_LEFT | DT_WORDBREAK);

            for (size_t i = 0; i < state->buttons.size(); ++i) {
                const auto& b = state->buttons[i];
                px::drawPillButton(dc, b.rect, b.label, px::Icon::None, b.variant,
                    state->hovered == static_cast<int>(i),
                    state->pressed == static_cast<int>(i),
                    state->focusedIndex == static_cast<int>(i), p, state->btnFont, dpi);
            }
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT) {
            SetCursor(LoadCursorW(nullptr, state->hovered >= 0 ? IDC_HAND : IDC_ARROW));
            return TRUE;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    case WM_MOUSEMOVE: {
        const int hit = state->hitButton(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        if (hit != state->hovered) {
            state->hovered = hit;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE: {
        const bool clearPressed = (GetCapture() != hwnd);
        if (state->hovered != -1 || (clearPressed && state->pressed != -1)) {
            state->hovered = -1;
            if (clearPressed) state->pressed = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (reinterpret_cast<HWND>(lParam) != hwnd && state->pressed != -1) {
            state->pressed = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_CANCELMODE:
        if (GetCapture() == hwnd) ReleaseCapture();
        if (state->pressed != -1) {
            state->pressed = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_DPICHANGED: {
        const int newDpi = std::max(96, static_cast<int>(HIWORD(wParam)));
        if (newDpi != state->dpi) {
            state->dpi = newDpi;
            state->createFonts(newDpi);
        }
        if (const auto* suggested = reinterpret_cast<const RECT*>(lParam)) {
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                suggested->right - suggested->left, suggested->bottom - suggested->top,
                SWP_NOZORDER | SWP_NOACTIVATE);
        }
        RECT client{};
        GetClientRect(hwnd, &client);
        state->layoutButtons(client);
        InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
    }
    case WM_LBUTTONDOWN: {
        const int hit = state->hitButton(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        if (hit >= 0) {
            state->pressed = hit;
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        const int wasPressed = state->pressed;
        state->pressed = -1;
        if (GetCapture() == hwnd) ReleaseCapture();
        const int hit = state->hitButton(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        InvalidateRect(hwnd, nullptr, FALSE);
        if (hit >= 0 && hit == wasPressed) {
            state->result = state->buttons[static_cast<size_t>(hit)].choice;
            state->finished = true;
        }
        return 0;
    }
    case WM_KEYDOWN: {
        if (wParam == VK_ESCAPE) {
            state->result = DialogChoice::Cancel;
            state->finished = true;
            return 0;
        }
        const int n = static_cast<int>(state->buttons.size());
        if (wParam == VK_TAB && n > 0) {
            const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if (state->focusedIndex < 0) {
                state->focusedIndex = shift ? (n - 1) : 0;
            } else {
                state->focusedIndex = (state->focusedIndex + (shift ? n - 1 : 1)) % n;
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == VK_LEFT && n > 0) {
            state->focusedIndex = (state->focusedIndex < 0) ? (n - 1) : (state->focusedIndex + n - 1) % n;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == VK_RIGHT && n > 0) {
            state->focusedIndex = (state->focusedIndex < 0) ? 0 : (state->focusedIndex + 1) % n;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if ((wParam == VK_RETURN || wParam == VK_SPACE) &&
            state->focusedIndex >= 0 && state->focusedIndex < n) {
            state->result = state->buttons[static_cast<size_t>(state->focusedIndex)].choice;
            state->finished = true;
            return 0;
        }
        return 0;
    }
    case WM_CLOSE:
        state->result = DialogChoice::Cancel;
        state->finished = true;
        return 0;
    case WM_DESTROY:
        state->finished = true;
        return 0;
    case WM_NCDESTROY:
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

int monitorDpiForHandle(HMONITOR mon, HWND fallbackOwner) {
    if (mon) {
        HMODULE shcore = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (shcore) {
            using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
            FARPROC raw = GetProcAddress(shcore, "GetDpiForMonitor");
            GetDpiForMonitorFn fn = nullptr;
            if (raw) std::memcpy(&fn, &raw, sizeof(fn));
            UINT dpiX = 96;
            UINT dpiY = 96;
            const bool ok = fn && SUCCEEDED(fn(mon, 0, &dpiX, &dpiY)) && dpiX > 0;
            FreeLibrary(shcore);
            if (ok) return std::max(96, static_cast<int>(dpiX));
        }
    }
    return px::windowDpi(fallbackOwner);
}

int monitorDpiForPoint(POINT pt, HWND fallbackOwner) {
    return monitorDpiForHandle(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), fallbackOwner);
}

}

// ----------------------------------------------------------------------------
// [SECTION:MODAL_DIALOG_ENTRY] Modal Dialog Creation, DWM Framing, and Message Loop
// ----------------------------------------------------------------------------

DialogChoice showPixelDialog(HWND owner, HINSTANCE instance, const MaterialPalette& palette, const PixelDialogSpec& spec) {
    const HWND prevFocus = GetFocus();
    const bool validOwner = owner && IsWindow(owner);
    const bool wasOwnerEnabled = validOwner && IsWindowEnabled(owner);

    RECT workArea{0, 0, 1920, 1080};
    RECT ownerRect{};
    bool hasOwnerRect = false;
    HMONITOR mon = nullptr;
    if (validOwner && !IsIconic(owner) && GetWindowRect(owner, &ownerRect)) {
        hasOwnerRect = true;
        mon = MonitorFromRect(&ownerRect, MONITOR_DEFAULTTONEAREST);
    } else if (validOwner) {
        mon = MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST);
    } else {
        POINT pt{};
        GetCursorPos(&pt);
        mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    }
    if (mon) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi)) workArea = mi.rcWork;
    } else {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    }

    DialogState state{};
    state.palette = &palette;
    state.spec = &spec;
    state.dpi = monitorDpiForHandle(mon, validOwner ? owner : nullptr);
    state.createFonts(state.dpi);

    static bool registered = false;
    const UINT dpiU = static_cast<UINT>(std::max(96, state.dpi));
    HICON dlgBig = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(101), IMAGE_ICON,
        GetSystemMetricsForDpi(SM_CXICON, dpiU), GetSystemMetricsForDpi(SM_CYICON, dpiU), LR_SHARED));
    HICON dlgSmall = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(101), IMAGE_ICON,
        GetSystemMetricsForDpi(SM_CXSMICON, dpiU), GetSystemMetricsForDpi(SM_CYSMICON, dpiU), LR_SHARED));
    if (!registered) {
        WNDCLASSEXW wc{sizeof(wc), CS_HREDRAW | CS_VREDRAW | CS_DROPSHADOW, dialogWndProc, 0, 0, instance,
            dlgBig, LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, kDialogClass, dlgSmall};
        RegisterClassExW(&wc);
        registered = true;
    }

    const int waW = std::max(1, static_cast<int>(workArea.right - workArea.left));
    const int waH = std::max(1, static_cast<int>(workArea.bottom - workArea.top));
    const int maxW = std::max(px::dpiScale(260, state.dpi), (waW * 9) / 10);
    const int maxH = std::max(px::dpiScale(160, state.dpi), (waH * 9) / 10);

    const int padX = px::dpiScale(22, state.dpi);
    const int gap = px::dpiScale(10, state.dpi);
    int minBtnRowW = padX * 2;
    int btnCount = 0;
    HDC measureDc = GetDC(nullptr);
    const std::vector<std::wstring_view> btnLabels{spec.primaryLabel, spec.secondaryLabel, spec.cancelLabel};
    for (std::wstring_view lbl : btnLabels) {
        if (!lbl.empty()) ++btnCount;
    }
    if (btnCount > 0) {
        const int sharedW = px::computeUniformButtonWidth(
            measureDc, btnLabels, state.btnFont, state.dpi, std::max(0, maxW - padX * 2), gap);
        minBtnRowW += btnCount * sharedW + gap * (btnCount - 1);
    }

    const int baseW = px::dpiScale(420, state.dpi);
    const int dlgW = std::min(maxW, std::max(baseW, minBtnRowW));

    const int bodyW = std::max(px::dpiScale(120, state.dpi), dlgW - padX * 2);
    int bodyH = px::dpiScale(40, state.dpi);
    if (measureDc && !spec.body.empty()) {
        const HGDIOBJ oldF = SelectObject(measureDc, state.bodyFont);
        RECT calcRc{0, 0, bodyW, 0};
        DrawTextW(measureDc, spec.body.data(), static_cast<int>(spec.body.size()), &calcRc,
            DT_LEFT | DT_WORDBREAK | DT_CALCRECT);
        SelectObject(measureDc, oldF);
        bodyH = std::max(bodyH, static_cast<int>(calcRc.bottom - calcRc.top) + px::dpiScale(4, state.dpi));
    }
    if (measureDc) ReleaseDC(nullptr, measureDc);

    const int headerH = px::dpiScale(22 + 40 + 14, state.dpi);
    const int footerH = px::dpiScale(76, state.dpi);
    const int minDlgH = px::dpiScale(208, state.dpi);
    const int dlgH = std::min(maxH, std::max(minDlgH, headerH + bodyH + footerH));

    const RECT& anchorRect = hasOwnerRect ? ownerRect : workArea;
    int x = anchorRect.left + ((anchorRect.right - anchorRect.left) - dlgW) / 2;
    int y = anchorRect.top + ((anchorRect.bottom - anchorRect.top) - dlgH) / 2;
    x = std::clamp(x, static_cast<int>(workArea.left),
        std::max(static_cast<int>(workArea.left), static_cast<int>(workArea.right) - dlgW));
    y = std::clamp(y, static_cast<int>(workArea.top),
        std::max(static_cast<int>(workArea.top), static_cast<int>(workArea.bottom) - dlgH));

    const std::wstring titleText(spec.title);
    HWND dlg = CreateWindowExW(0, kDialogClass, titleText.c_str(),
        WS_POPUP | WS_CLIPCHILDREN, x, y, dlgW, dlgH, owner, nullptr, instance, &state);
    if (!dlg) {
        DeleteObject(state.titleFont);
        DeleteObject(state.bodyFont);
        DeleteObject(state.btnFont);
        return DialogChoice::Cancel;
    }
    if (dlgBig) SendMessageW(dlg, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(dlgBig));
    if (dlgSmall) SendMessageW(dlg, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(dlgSmall));

    // Win32: Request Win11 DWM rounded corners and themed 1px border; failure on Win10 enables WM_PAINT fallback border.
    const BOOL darkAttr = palette.dark ? TRUE : FALSE;
    DwmSetWindowAttribute(dlg, kDwmUseImmersiveDarkMode, &darkAttr, sizeof(darkAttr));
    const DWORD corner = kDwmCornerRound;
    const HRESULT cornerHr = DwmSetWindowAttribute(dlg, kDwmWindowCornerPreference, &corner, sizeof(corner));
    state.dwmRounded = SUCCEEDED(cornerHr);
    if (state.dwmRounded) {
        const COLORREF borderCol = palette.outlineVariant;
        DwmSetWindowAttribute(dlg, kDwmBorderColor, &borderCol, sizeof(borderCol));
    }

    RECT client{};
    GetClientRect(dlg, &client);
    state.layoutButtons(client);

    // Win32: Disable owner window to enforce modality; re-enable owner before DestroyWindow on teardown.
    if (wasOwnerEnabled) EnableWindow(owner, FALSE);
    ShowWindow(dlg, SW_SHOW);
    UpdateWindow(dlg);
    SetFocus(dlg);

    MSG msg{};
    bool gotQuit = false;
    int quitCode = 0;
    while (!state.finished) {
        const BOOL gm = GetMessageW(&msg, nullptr, 0, 0);
        if (gm == 0) {
            gotQuit = true;
            quitCode = static_cast<int>(msg.wParam);
            break;
        }
        if (gm < 0) break;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (wasOwnerEnabled && IsWindow(owner)) {
        EnableWindow(owner, TRUE);
    }
    if (IsWindow(dlg)) {
        DestroyWindow(dlg);
    }
    if (validOwner && IsWindow(owner) && !gotQuit) {
        SetForegroundWindow(owner);
        SetActiveWindow(owner);
        if (prevFocus && IsWindow(prevFocus) && (prevFocus == owner || IsChild(owner, prevFocus))) {
            SetFocus(prevFocus);
        }
    } else if (!gotQuit && prevFocus && IsWindow(prevFocus)) {
        SetFocus(prevFocus);
    }
    // Invariant: Re-post WM_QUIT after modal teardown so the outer application loop terminates cleanly.
    if (gotQuit) {
        PostQuitMessage(quitCode);
    }

    DeleteObject(state.titleFont);
    DeleteObject(state.bodyFont);
    DeleteObject(state.btnFont);
    return state.result;
}

// ----------------------------------------------------------------------------
// [SECTION:MENU_STATE_AND_WNDPROC] Custom Popup Menu State, Hit-Testing, and Window Procedure
// ----------------------------------------------------------------------------

namespace {

constexpr wchar_t kMenuClass[] = L"MoyingPixelMenu";

struct MenuRow {
    PixelMenuItem item{};
    RECT rect{};
};

struct MenuState {
    const MaterialPalette* palette = nullptr;
    HFONT itemFont = nullptr;
    HFONT shortcutFont = nullptr;
    std::vector<MenuRow> rows;
    int hovered = -1;
    int pressed = -1;
    UINT result = 0;
    bool finished = false;
    bool dwmRounded = false;
    bool hasIcons = false;
    int dpi = 96;

    void createFonts(int targetDpi) {
        if (itemFont) DeleteObject(itemFont);
        if (shortcutFont) DeleteObject(shortcutFont);
        const wchar_t* uiFace = px::uiEnFontFamily();
        itemFont = px::createUiFont(px::dpiScale(13, targetDpi), FW_NORMAL, uiFace);
        shortcutFont = px::createUiFont(px::dpiScale(12, targetDpi), FW_NORMAL, uiFace);
    }

    SIZE layoutRows(HWND refWnd) {
        const int pad = px::dpiScale(5, dpi);
        const int rowH = px::dpiScale(hasIcons ? 34 : 30, dpi);
        const int sepH = px::dpiScale(9, dpi);
        const int textPadX = px::dpiScale(10, dpi);
        const int iconColW = hasIcons ? (px::dpiScale(16, dpi) + px::dpiScale(10, dpi)) : 0;
        const int scGap = px::dpiScale(22, dpi);

        int maxRowW = px::dpiScale(164, dpi);
        int totalH = pad * 2;
        HDC dc = GetDC(refWnd);
        for (const auto& row : rows) {
            const auto& it = row.item;
            if (it.id == 0) {
                totalH += sepH;
            } else {
                const int lw = dc ? px::measureTextWidth(dc, it.label, itemFont) : px::dpiScale(80, dpi);
                const int sw = (!it.shortcut.empty() && dc)
                    ? (scGap + px::measureTextWidth(dc, it.shortcut, shortcutFont))
                    : 0;
                maxRowW = std::max(maxRowW, iconColW + lw + sw + textPadX * 2);
                totalH += rowH;
            }
        }
        if (dc) ReleaseDC(refWnd, dc);

        const int menuW = maxRowW + pad * 2;
        int y = pad;
        for (auto& row : rows) {
            const int h = (row.item.id == 0) ? sepH : rowH;
            row.rect = RECT{pad, y, menuW - pad, y + h};
            y += h;
        }
        return SIZE{menuW, totalH};
    }

    int hitRow(int x, int y) const {
        POINT pt{x, y};
        for (size_t i = 0; i < rows.size(); ++i) {
            const auto& r = rows[i];
            if (r.item.id != 0 && r.item.enabled && PtInRect(&r.rect, pt)) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    // Cycles keyboard hover selection forward (+1) or backward (-1), skipping separators and disabled rows.
    int stepSelection(int delta) const {
        const int n = static_cast<int>(rows.size());
        if (n == 0) return -1;
        int idx = hovered;
        for (int tries = 0; tries < n; ++tries) {
            if (idx < 0) {
                idx = (delta > 0) ? 0 : (n - 1);
            } else {
                idx = (idx + delta + n) % n;
            }
            if (rows[static_cast<size_t>(idx)].item.id != 0 && rows[static_cast<size_t>(idx)].item.enabled) {
                return idx;
            }
        }
        return -1;
    }
};

LRESULT CALLBACK menuWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<MenuState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        state = static_cast<MenuState*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
    }
    if (!state) return DefWindowProcW(hwnd, msg, wParam, lParam);

    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC rawDc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        {
            px::DoubleBuffer buf(rawDc, rc);
            HDC dc = buf.dc();
            const auto& p = *state->palette;
            const int dpi = state->dpi;
            const COLORREF bg = p.dark ? p.surfaceContainerHigh : p.cardBg;
            px::fillSolid(dc, rc, bg);
            // Fallback: Paint a crisp 1px outer border on Win10 when DWM rounded framing is unavailable.
            if (!state->dwmRounded) {
                px::strokeRoundRect(dc, rc, 0.0f, p.outlineVariant, 1.0f);
            }

            const int pad = px::dpiScale(5, dpi);
            const float rowR = px::dpiScaleF(apple::kChipRadiusDp, dpi);
            const int textPadX = px::dpiScale(10, dpi);
            const COLORREF divColor = blendColor(bg, p.outlineVariant, 0.7f);

            for (size_t i = 0; i < state->rows.size(); ++i) {
                const auto& row = state->rows[i];
                if (row.item.id == 0) {
                    const int cy = (row.rect.top + row.rect.bottom) / 2;
                    px::fillSolid(dc, RECT{rc.left + pad + textPadX / 2, cy,
                        rc.right - pad - textPadX / 2, cy + 1}, divColor);
                    continue;
                }
                const bool hov = (state->hovered == static_cast<int>(i));
                const bool pre = (state->pressed == static_cast<int>(i));
                if (row.item.enabled && (hov || pre)) {
                    px::fillRoundRect(dc, row.rect, rowR,
                        blendColor(bg, p.onSurface, pre ? 0.13f : 0.075f));
                }

                const COLORREF fg = row.item.enabled
                    ? p.onSurface
                    : blendColor(bg, p.onSurfaceVariant, 0.45f);
                const COLORREF iconFg = row.item.enabled
                    ? ((hov || pre) ? p.onSurface : p.onSurfaceVariant)
                    : blendColor(bg, p.onSurfaceVariant, 0.40f);
                const COLORREF scFg = row.item.enabled
                    ? p.onSurfaceVariant
                    : blendColor(bg, p.onSurfaceVariant, 0.35f);

                int textLeft = row.rect.left + textPadX;
                if (state->hasIcons) {
                    const int iconSz = px::dpiScale(16, dpi);
                    const int iconGap = px::dpiScale(10, dpi);
                    if (row.item.icon != px::Icon::None) {
                        const int iy = row.rect.top + (static_cast<int>(row.rect.bottom - row.rect.top) - iconSz) / 2;
                        px::drawIcon(dc, RECT{textLeft, iy, textLeft + iconSz, iy + iconSz},
                            row.item.icon, iconFg, 1.8f);
                    }
                    textLeft += iconSz + iconGap;
                }

                RECT labelRc{textLeft, row.rect.top, row.rect.right - textPadX, row.rect.bottom};
                px::drawText(dc, labelRc, row.item.label, fg, state->itemFont,
                    DT_LEFT | DT_SINGLELINE | DT_VCENTER);
                if (!row.item.shortcut.empty()) {
                    px::drawText(dc, labelRc, row.item.shortcut, scFg, state->shortcutFont,
                        DT_RIGHT | DT_SINGLELINE | DT_VCENTER);
                }
            }
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT) {
            SetCursor(LoadCursorW(nullptr, state->hovered >= 0 ? IDC_HAND : IDC_ARROW));
            return TRUE;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    case WM_MOUSEMOVE: {
        const int hit = state->hitRow(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        if (hit != state->hovered) {
            state->hovered = hit;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE: {
        const bool clearPressed = (GetCapture() != hwnd);
        if (state->hovered != -1 || (clearPressed && state->pressed != -1)) {
            state->hovered = -1;
            if (clearPressed) state->pressed = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (reinterpret_cast<HWND>(lParam) != hwnd && state->pressed != -1) {
            state->pressed = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_CANCELMODE:
        if (GetCapture() == hwnd) ReleaseCapture();
        if (state->pressed != -1) {
            state->pressed = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_DPICHANGED: {
        const int newDpi = std::max(96, static_cast<int>(HIWORD(wParam)));
        if (newDpi != state->dpi) {
            state->dpi = newDpi;
            state->createFonts(newDpi);
            const SIZE sz = state->layoutRows(hwnd);
            if (const auto* suggested = reinterpret_cast<const RECT*>(lParam)) {
                SetWindowPos(hwnd, nullptr, suggested->left, suggested->top, sz.cx, sz.cy,
                    SWP_NOZORDER | SWP_NOACTIVATE);
            } else {
                SetWindowPos(hwnd, nullptr, 0, 0, sz.cx, sz.cy,
                    SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
            InvalidateRect(hwnd, nullptr, TRUE);
        }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        const int hit = state->hitRow(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        if (hit >= 0) {
            state->pressed = hit;
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        const int wasPressed = state->pressed;
        state->pressed = -1;
        if (GetCapture() == hwnd) ReleaseCapture();
        const int hit = state->hitRow(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        if (hit >= 0 && hit == wasPressed) {
            state->result = state->rows[static_cast<size_t>(hit)].item.id;
            state->finished = true;
            DestroyWindow(hwnd);
        } else {
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            state->result = 0;
            state->finished = true;
            DestroyWindow(hwnd);
            return 0;
        }
        if (wParam == VK_DOWN) {
            state->hovered = state->stepSelection(+1);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == VK_UP) {
            state->hovered = state->stepSelection(-1);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == VK_RETURN && state->hovered >= 0 &&
            state->hovered < static_cast<int>(state->rows.size())) {
            const auto& item = state->rows[static_cast<size_t>(state->hovered)].item;
            if (item.id != 0 && item.enabled) {
                state->result = item.id;
                state->finished = true;
                DestroyWindow(hwnd);
            }
            return 0;
        }
        return 0;
    case WM_ACTIVATE:
        // Win32: Dismiss popup menu automatically when activation moves to another window.
        if (LOWORD(wParam) == WA_INACTIVE && !state->finished) {
            state->finished = true;
            DestroyWindow(hwnd);
        }
        return 0;
    case WM_CLOSE:
        state->finished = true;
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        state->finished = true;
        return 0;
    case WM_NCDESTROY:
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

}

// ----------------------------------------------------------------------------
// [SECTION:POPUP_MENU_ENTRY] Popup Menu Layout, Monitor Clamping, and Message Loop
// ----------------------------------------------------------------------------

namespace {
int g_activePixelMenuDepth = 0;
HWND g_activePixelMenuHwnd = nullptr;
}

bool isPixelMenuOpen() noexcept {
    return g_activePixelMenuDepth > 0;
}

void dismissActivePixelMenu() noexcept {
    if (g_activePixelMenuHwnd && IsWindow(g_activePixelMenuHwnd)) {
        PostMessageW(g_activePixelMenuHwnd, WM_CLOSE, 0, 0);
    }
}

UINT showPixelMenu(HWND owner, HINSTANCE instance, const MaterialPalette& palette,
    int screenX, int screenY, const std::vector<PixelMenuItem>& items) {
    if (items.empty()) return 0;

    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{sizeof(wc), CS_HREDRAW | CS_VREDRAW | CS_DROPSHADOW, menuWndProc, 0, 0, instance,
            nullptr, LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, kMenuClass, nullptr};
        RegisterClassExW(&wc);
        registered = true;
    }

    POINT pt{screenX, screenY};
    MenuState state{};
    state.palette = &palette;
    state.dpi = monitorDpiForPoint(pt, owner);
    state.createFonts(state.dpi);

    state.rows.reserve(items.size());
    for (const auto& it : items) {
        if (it.id != 0 && it.icon != px::Icon::None) {
            state.hasIcons = true;
        }
        state.rows.push_back({it, RECT{}});
    }

    const SIZE menuSize = state.layoutRows(owner);
    const int menuW = menuSize.cx;
    const int menuH = menuSize.cy;

    // Clamp popup position to the nearest monitor's work area on all 4 edges, flipping left/up if overflowing.
    RECT workArea{0, 0, 1920, 1080};
    if (HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST)) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi)) workArea = mi.rcWork;
    } else {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    }
    const int waLeft = static_cast<int>(workArea.left);
    const int waTop = static_cast<int>(workArea.top);
    const int waRight = static_cast<int>(workArea.right);
    const int waBottom = static_cast<int>(workArea.bottom);
    int x = screenX;
    int py = screenY;
    if (x + menuW > waRight) x = screenX - menuW;
    if (py + menuH > waBottom) py = screenY - menuH;
    x = std::clamp(x, waLeft, std::max(waLeft, waRight - menuW));
    py = std::clamp(py, waTop, std::max(waTop, waBottom - menuH));

    HWND menu = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kMenuClass, nullptr,
        WS_POPUP | WS_CLIPCHILDREN, x, py, menuW, menuH, owner, nullptr, instance, &state);
    if (!menu) {
        DeleteObject(state.itemFont);
        DeleteObject(state.shortcutFont);
        return 0;
    }

    const DWORD corner = kDwmCornerRound;
    const HRESULT cornerHr = DwmSetWindowAttribute(menu, kDwmWindowCornerPreference, &corner, sizeof(corner));
    state.dwmRounded = SUCCEEDED(cornerHr);
    if (state.dwmRounded) {
        const COLORREF borderCol = palette.outlineVariant;
        DwmSetWindowAttribute(menu, kDwmBorderColor, &borderCol, sizeof(borderCol));
    }
    const BOOL darkAttr = palette.dark ? TRUE : FALSE;
    DwmSetWindowAttribute(menu, kDwmUseImmersiveDarkMode, &darkAttr, sizeof(darkAttr));

    ShowWindow(menu, SW_SHOW);
    UpdateWindow(menu);
    SetForegroundWindow(menu);
    SetFocus(menu);

    struct MenuDepthGuard {
        HWND prevHwnd = nullptr;
        explicit MenuDepthGuard(HWND cur) : prevHwnd(g_activePixelMenuHwnd) {
            ++g_activePixelMenuDepth;
            g_activePixelMenuHwnd = cur;
        }
        ~MenuDepthGuard() {
            g_activePixelMenuHwnd = prevHwnd;
            if (g_activePixelMenuDepth > 0) --g_activePixelMenuDepth;
        }
    } menuGuard(menu);

    MSG msg{};
    bool gotQuit = false;
    int quitCode = 0;
    bool hasReplayMsg = false;
    MSG replayMsg{};
    std::vector<MSG> deferredOwnerMsgs;
    while (!state.finished) {
        const BOOL gm = GetMessageW(&msg, nullptr, 0, 0);
        if (gm == 0) {
            gotQuit = true;
            quitCode = static_cast<int>(msg.wParam);
            break;
        }
        if (gm < 0) break;
        // Guard against re-entrant owner lifecycle/drop/IPC messages while the popup menu loop is active.
        if (msg.hwnd != menu && (msg.message == WM_CLOSE || msg.message == WM_DROPFILES ||
            (msg.message == WM_SYSCOMMAND && (msg.wParam & 0xFFF0) == SC_CLOSE))) {
            state.finished = true;
            deferredOwnerMsgs.push_back(msg);
            DestroyWindow(menu);
            break;
        }
        if (msg.hwnd != menu && msg.message >= WM_APP && msg.message <= WM_APP + 0x100) {
            deferredOwnerMsgs.push_back(msg);
            continue;
        }
        // Win32: Intercept clicks/wheel targeting outside windows so the menu closes immediately
        // and the original input event is replayed after DestroyWindow without requiring a second click.
        if (msg.hwnd != menu && (msg.message == WM_LBUTTONDOWN || msg.message == WM_RBUTTONDOWN ||
            msg.message == WM_MBUTTONDOWN || msg.message == WM_XBUTTONDOWN ||
            msg.message == WM_LBUTTONDBLCLK || msg.message == WM_RBUTTONDBLCLK ||
            msg.message == WM_MBUTTONDBLCLK || msg.message == WM_XBUTTONDBLCLK ||
            msg.message == WM_NCLBUTTONDOWN || msg.message == WM_NCRBUTTONDOWN ||
            msg.message == WM_NCMBUTTONDOWN || msg.message == WM_NCXBUTTONDOWN ||
            msg.message == WM_NCLBUTTONDBLCLK || msg.message == WM_NCRBUTTONDBLCLK ||
            msg.message == WM_NCMBUTTONDBLCLK || msg.message == WM_NCXBUTTONDBLCLK ||
            msg.message == WM_MOUSEWHEEL || msg.message == WM_SYSKEYDOWN)) {
            state.finished = true;
            replayMsg = msg;
            hasReplayMsg = true;
            DestroyWindow(menu);
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (IsWindow(menu)) DestroyWindow(menu);
    if (owner && IsWindow(owner) && !gotQuit) {
        SetActiveWindow(owner);
    }
    DeleteObject(state.itemFont);
    DeleteObject(state.shortcutFont);
    if (gotQuit) {
        PostQuitMessage(quitCode);
    } else {
        for (const MSG& dm : deferredOwnerMsgs) {
            if (dm.hwnd && IsWindow(dm.hwnd)) {
                PostMessageW(dm.hwnd, dm.message, dm.wParam, dm.lParam);
            }
        }
        if (hasReplayMsg && replayMsg.hwnd && IsWindow(replayMsg.hwnd)) {
            PostMessageW(replayMsg.hwnd, replayMsg.message, replayMsg.wParam, replayMsg.lParam);
        }
    }
    return state.result;
}

}
