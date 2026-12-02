// 自绘弹窗与弹出菜单模块：提供无边框模态确认弹窗与自定义上下文菜单，
// 支持 Win11 DWM 原生圆角边框、Win10 回退描边、按父窗口 DPI 缩放及键盘导航。
#include "pixel_dialog.h"
#include <algorithm>
#include <dwmapi.h>
#include <vector>
#include <windowsx.h>

namespace moying {
namespace {

constexpr wchar_t kDialogClass[] = L"MoyingPixelDialog";
// Win11 DWM 扩展属性常量，显式定义以兼容较旧版本的 Windows SDK 头文件。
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

// 模态确认弹窗的运行时状态与交互布局上下文。
struct DialogState {
    const MaterialPalette* palette = nullptr;
    const PixelDialogSpec* spec = nullptr;
    HFONT titleFont = nullptr;
    HFONT bodyFont = nullptr;
    HFONT btnFont = nullptr;
    std::vector<DialogButton> buttons;
    int hovered = -1;
    int pressed = -1;
    DialogChoice result = DialogChoice::Cancel;
    bool finished = false;
    bool dwmRounded = false;
    int dpi = 96;

    // 从右向左排布弹窗底部按钮（主操作 -> 次操作 -> 取消），按文本测量宽度并保持最小触控宽。
    void layoutButtons(const RECT& client) {
        buttons.clear();
        const int padX = px::dpiScale(22, dpi);
        const int padBottom = px::dpiScale(20, dpi);
        const int btnH = px::dpiScale(36, dpi);
        const int gap = px::dpiScale(10, dpi);
        const int y1 = client.bottom - padBottom;
        const int y0 = y1 - btnH;

        HDC dc = GetDC(nullptr);
        auto measureBtn = [&](std::wstring_view lbl) {
            const int tw = dc ? px::measureTextWidth(dc, lbl, btnFont) : px::dpiScale(48, dpi);
            return std::max(px::dpiScale(76, dpi), tw + px::dpiScale(36, dpi));
        };

        int rightX = client.right - padX;
        if (!spec->primaryLabel.empty()) {
            const int w = measureBtn(spec->primaryLabel);
            buttons.push_back({RECT{rightX - w, y0, rightX, y1}, spec->primaryLabel,
                spec->dangerPrimary ? px::ButtonVariant::Danger : px::ButtonVariant::Filled, DialogChoice::Primary});
            rightX -= w + gap;
        }
        if (!spec->secondaryLabel.empty()) {
            const int w = measureBtn(spec->secondaryLabel);
            buttons.push_back({RECT{rightX - w, y0, rightX, y1}, spec->secondaryLabel,
                px::ButtonVariant::Tonal, DialogChoice::Secondary});
            rightX -= w + gap;
        }
        if (!spec->cancelLabel.empty()) {
            const int w = measureBtn(spec->cancelLabel);
            buttons.push_back({RECT{rightX - w, y0, rightX, y1}, spec->cancelLabel,
                px::ButtonVariant::Text, DialogChoice::Cancel});
        }
        if (dc) ReleaseDC(nullptr, dc);
    }

    int hitButton(int x, int y) const {
        POINT pt{x, y};
        for (size_t i = 0; i < buttons.size(); ++i) {
            if (PtInRect(&buttons[i].rect, pt)) return static_cast<int>(i);
        }
        return -1;
    }
};

// 模态确认弹窗窗口过程：负责双缓冲绘制、鼠标悬停/捕获点击校验及 Esc/Enter 快捷键响应。
LRESULT CALLBACK dialogWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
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
            // On Win11, DWMWCP_ROUND + DWMWA_BORDER_COLOR renders native smooth 8dp rounded border & shadow.
            // Only draw a fallback client border on Win10 where DWMWCP_ROUND is unavailable.
            if (!state->dwmRounded) {
                px::strokeRoundRect(dc, rc, 0.0f, p.outlineVariant, 1.0f);
            }

            const int padX = px::dpiScale(22, dpi);
            int y = px::dpiScale(22, dpi);

            // Leading macOS continuous-squircle icon badge (40x40, 10dp continuous corner)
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
                    false, p, state->btnFont, dpi);
            }
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_MOUSEMOVE: {
        const int hit = state->hitButton(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        if (hit != state->hovered) {
            state->hovered = hit;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        SetCursor(LoadCursorW(nullptr, hit >= 0 ? IDC_HAND : IDC_ARROW));
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        if (state->hovered != -1 || state->pressed != -1) {
            state->hovered = -1;
            state->pressed = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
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
            DestroyWindow(hwnd);
        }
        return 0;
    }
    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            state->result = DialogChoice::Cancel;
            state->finished = true;
            DestroyWindow(hwnd);
            return 0;
        }
        if (wParam == VK_RETURN) {
            state->result = DialogChoice::Primary;
            state->finished = true;
            DestroyWindow(hwnd);
            return 0;
        }
        return 0;
    case WM_CLOSE:
        state->result = DialogChoice::Cancel;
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

} // namespace

// 显示自绘模态确认弹窗：按父窗口 DPI 创建字体、协商 Win11 DWM 原生圆角与边框色，
// 通过禁用父窗口并运行独立模态消息循环阻塞等待用户选择，退出时恢复父窗口焦点。
DialogChoice showPixelDialog(HWND owner, HINSTANCE instance, const MaterialPalette& palette, const PixelDialogSpec& spec) {
    static bool registered = false;
    if (!registered) {
        HICON dlgBig = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(101), IMAGE_ICON,
            GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_SHARED));
        HICON dlgSmall = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(101), IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
        WNDCLASSEXW wc{sizeof(wc), CS_HREDRAW | CS_VREDRAW | CS_DROPSHADOW, dialogWndProc, 0, 0, instance,
            dlgBig, LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, kDialogClass, dlgSmall};
        RegisterClassExW(&wc);
        registered = true;
    }

    DialogState state{};
    state.palette = &palette;
    state.spec = &spec;
    state.dpi = px::windowDpi(owner);
    const wchar_t* uiFace = px::uiEnFontFamily();
    state.titleFont = px::createUiFont(px::dpiScale(20, state.dpi), FW_SEMIBOLD, uiFace);
    state.bodyFont = px::createUiFont(px::dpiScale(14, state.dpi), FW_NORMAL, uiFace);
    state.btnFont = px::createUiFont(px::dpiScale(14, state.dpi), FW_SEMIBOLD, uiFace);

    const int dlgW = px::dpiScale(420, state.dpi);
    const int dlgH = px::dpiScale(208, state.dpi);

    RECT ownerRect{};
    if (owner && GetWindowRect(owner, &ownerRect)) {
        // Center on owner window
    } else {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &ownerRect, 0);
    }
    const int x = ownerRect.left + ((ownerRect.right - ownerRect.left) - dlgW) / 2;
    const int y = ownerRect.top + ((ownerRect.bottom - ownerRect.top) - dlgH) / 2;

    const std::wstring titleText(spec.title);
    HWND dlg = CreateWindowExW(0, kDialogClass, titleText.c_str(),
        WS_POPUP | WS_CLIPCHILDREN, x, y, dlgW, dlgH, owner, nullptr, instance, &state);
    if (!dlg) {
        DeleteObject(state.titleFont);
        DeleteObject(state.bodyFont);
        DeleteObject(state.btnFont);
        return DialogChoice::Cancel;
    }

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

    if (owner) EnableWindow(owner, FALSE);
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

    if (IsWindow(dlg)) {
        DestroyWindow(dlg);
    }
    if (owner && IsWindow(owner)) {
        EnableWindow(owner, TRUE);
        if (!gotQuit) {
            SetForegroundWindow(owner);
            SetActiveWindow(owner);
        }
    }
    if (gotQuit) {
        PostQuitMessage(quitCode);
    }

    DeleteObject(state.titleFont);
    DeleteObject(state.bodyFont);
    DeleteObject(state.btnFont);
    return state.result;
}

namespace {

constexpr wchar_t kMenuClass[] = L"MoyingPixelMenu";

struct MenuRow {
    PixelMenuItem item{};
    RECT rect{};
};

// 自定义弹出菜单的运行时状态，维护行布局、悬停/按下索引及键盘导航。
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

    // 键盘上下键循环步进选中项，自动跳过分割线（id == 0）与禁用项。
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

// 弹出菜单窗口过程：双缓冲绘制菜单行/分割线/高亮态与右对齐快捷键，
// 支持键盘上下导航与 Enter/Esc，并在窗口失焦（WA_INACTIVE）时自动关闭。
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
    case WM_MOUSEMOVE: {
        const int hit = state->hitRow(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        if (hit != state->hovered) {
            state->hovered = hit;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        SetCursor(LoadCursorW(nullptr, hit >= 0 ? IDC_HAND : IDC_ARROW));
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        if (state->hovered != -1) {
            state->hovered = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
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

} // namespace

// 在指定屏幕坐标显示自绘上下文菜单：根据各菜单项及快捷键文本动态定宽，
// 结合目标显示器工作区边界自动翻转防截断；点击菜单外区域时先关闭菜单再透传原消息。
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

    MenuState state{};
    state.palette = &palette;
    state.dpi = px::windowDpi(owner);
    const wchar_t* uiFace = px::uiEnFontFamily();
    state.itemFont = px::createUiFont(px::dpiScale(13, state.dpi), FW_NORMAL, uiFace);
    state.shortcutFont = px::createUiFont(px::dpiScale(12, state.dpi), FW_NORMAL, uiFace);

    for (const auto& it : items) {
        if (it.id != 0 && it.icon != px::Icon::None) {
            state.hasIcons = true;
            break;
        }
    }

    const int pad = px::dpiScale(5, state.dpi);
    const int rowH = px::dpiScale(state.hasIcons ? 34 : 30, state.dpi);
    const int sepH = px::dpiScale(9, state.dpi);
    const int textPadX = px::dpiScale(10, state.dpi);
    const int iconColW = state.hasIcons ? (px::dpiScale(16, state.dpi) + px::dpiScale(10, state.dpi)) : 0;
    const int scGap = px::dpiScale(22, state.dpi);

    int maxRowW = px::dpiScale(164, state.dpi);
    int totalH = pad * 2;
    HDC dc = GetDC(owner);
    for (const auto& it : items) {
        if (it.id == 0) {
            totalH += sepH;
        } else {
            const int lw = dc ? px::measureTextWidth(dc, it.label, state.itemFont) : px::dpiScale(80, state.dpi);
            const int sw = (!it.shortcut.empty() && dc) ? (scGap + px::measureTextWidth(dc, it.shortcut, state.shortcutFont)) : 0;
            maxRowW = std::max(maxRowW, iconColW + lw + sw + textPadX * 2);
            totalH += rowH;
        }
    }
    if (dc) ReleaseDC(owner, dc);

    const int menuW = maxRowW + pad * 2;
    const int menuH = totalH;

    int y = pad;
    state.rows.reserve(items.size());
    for (const auto& it : items) {
        const int h = (it.id == 0) ? sepH : rowH;
        state.rows.push_back({it, RECT{pad, y, menuW - pad, y + h}});
        y += h;
    }

    RECT workArea{0, 0, 1920, 1080};
    POINT pt{screenX, screenY};
    if (HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST)) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi)) workArea = mi.rcWork;
    } else {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    }
    int x = screenX;
    int py = screenY;
    if (x + menuW > workArea.right) x = std::max(static_cast<int>(workArea.left), screenX - menuW);
    if (py + menuH > workArea.bottom) py = std::max(static_cast<int>(workArea.top), screenY - menuH);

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

    MSG msg{};
    bool gotQuit = false;
    int quitCode = 0;
    bool hasReplayMsg = false;
    MSG replayMsg{};
    while (!state.finished) {
        const BOOL gm = GetMessageW(&msg, nullptr, 0, 0);
        if (gm == 0) {
            gotQuit = true;
            quitCode = static_cast<int>(msg.wParam);
            break;
        }
        if (gm < 0) break;
        if (msg.hwnd != menu && (msg.message == WM_LBUTTONDOWN || msg.message == WM_RBUTTONDOWN ||
            msg.message == WM_MBUTTONDOWN || msg.message == WM_NCLBUTTONDOWN ||
            msg.message == WM_NCRBUTTONDOWN || msg.message == WM_MOUSEWHEEL)) {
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
    } else if (hasReplayMsg && replayMsg.hwnd && IsWindow(replayMsg.hwnd)) {
        PostMessageW(replayMsg.hwnd, replayMsg.message, replayMsg.wParam, replayMsg.lParam);
    }
    return state.result;
}

} // namespace moying
