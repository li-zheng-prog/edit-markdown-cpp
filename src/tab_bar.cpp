// ============================================================================
// @file    src/tab_bar.cpp
// @module  ui.tab_bar
// @layer   Layout
// @brief   Implementation of adaptive tab-strip geometry, scrolling, hit testing, drag-reorder, and label disambiguation.
// @deps    tab_bar.h, Win32 (GetFullPathNameW, CharLowerBuffW), STL (<algorithm>, <cstdint>, <cwctype>, <unordered_map>, <unordered_set>).
// @exports Implements tab_bar.h and internal rect/path helpers.
// @index
//   [SECTION:INTERNAL_HELPERS] Rect Hit Helper, Parent Folder Extraction & Unicode Case Folding
//   [SECTION:LAYOUT_ENGINE] 3-Tier Adaptive Tab-Bar Geometry Solver
//   [SECTION:SCROLL_AND_INTERACTION] Viewport Scrolling, Hit Testing, Drag-Reorder & Close Selection
//   [SECTION:PATH_AND_LABELS] Canonical Path Keys, Untitled Allocation & Basename Disambiguation
// @invariants
//   - Tab hit testing is strictly clipped to viewportRect so scrolled-out tabs never shadow scroll/dropdown buttons.
//   - Overflow mode degrades gracefully by omitting scroll arrows if viewport width would drop below max(44, minW/2).
//   - Canonical path keys keep trailing backslashes on drive roots (e.g. "c:\") while stripping them on deeper paths.
// ============================================================================

#include "tab_bar.h"
#include <algorithm>
#include <climits>
#include <cstdint>
#include <cwctype>
#include <unordered_map>
#include <unordered_set>

namespace moying {
namespace {

// ----------------------------------------------------------------------------
// [SECTION:INTERNAL_HELPERS] Rect Hit Helper, Parent Folder Extraction & Unicode Case Folding
// ----------------------------------------------------------------------------

// Half-open [left, right) x [top, bottom) containment check matching Win32 PtInRect semantics.
bool ptInRect(const RECT& r, int x, int y) {
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

// Win32: Uses locale-invariant LCMapStringEx for deterministic case folding consistent with NTFS semantics.
std::wstring toLowerAsciiAndUnicode(std::wstring s) {
    if (s.empty()) return s;
    const int len = LCMapStringEx(
        LOCALE_NAME_INVARIANT,
        LCMAP_LOWERCASE,
        s.data(),
        static_cast<int>(s.size()),
        nullptr,
        0,
        nullptr,
        nullptr,
        0);
    if (len > 0) {
        std::wstring out(static_cast<size_t>(len), L'\0');
        const int written = LCMapStringEx(
            LOCALE_NAME_INVARIANT,
            LCMAP_LOWERCASE,
            s.data(),
            static_cast<int>(s.size()),
            out.data(),
            len,
            nullptr,
            nullptr,
            0);
        if (written > 0) {
            out.resize(static_cast<size_t>(written));
            return out;
        }
    }
    CharLowerBuffW(s.data(), static_cast<DWORD>(s.size()));
    return s;
}

void stripExtendedPathPrefix(std::wstring& p) {
    if (p.compare(0, 8, L"\\\\?\\UNC\\") == 0) {
        p = L"\\\\" + p.substr(8);
    } else if (p.compare(0, 4, L"\\\\?\\") == 0 && p.size() >= 6 && p[5] == L':') {
        p.erase(0, 4);
    }
}

}

// ----------------------------------------------------------------------------
// [SECTION:LAYOUT_ENGINE] 3-Tier Adaptive Tab-Bar Geometry Solver
// ----------------------------------------------------------------------------

TabBarLayout computeTabBarLayout(
    const TabBarMetrics& metrics,
    const std::vector<int>& naturalWidths,
    int requestedScrollX) {
    TabBarLayout out{};
    const int availW = std::max(0, static_cast<int>(metrics.bounds.right - metrics.bounds.left));
    const int top = static_cast<int>(metrics.bounds.top);
    const int bottom = static_cast<int>(metrics.bounds.bottom);
    const int barH = bottom - top;
    const int n = static_cast<int>(naturalWidths.size());
    if (availW <= 0 || barH <= 0) return out;

    const int gap = std::max(0, metrics.tabGap);
    const int minW = std::max(36, metrics.minTabWidth);
    const int maxW = std::max(minW, metrics.maxTabWidth);
    const int scrollW = std::max(16, metrics.scrollBtnWidth);
    const int scrollGap = std::max(0, metrics.scrollBtnGap);

    int tabsAreaLeft = static_cast<int>(metrics.bounds.left);
    if (metrics.dropdownBtnSize > 0) {
        const int ddW = std::min(metrics.dropdownBtnSize, availW);
        const int ddH = std::min(ddW, barH);
        const int ddTop = (metrics.buttonTopInset >= 0)
            ? std::clamp(top + metrics.buttonTopInset, top, bottom - ddH)
            : (top + (barH - ddH) / 2);
        out.dropdownBtnRect = RECT{metrics.bounds.left, ddTop, metrics.bounds.left + ddW, ddTop + ddH};
        tabsAreaLeft = std::min(static_cast<int>(metrics.bounds.right),
            static_cast<int>(out.dropdownBtnRect.right) + std::max(0, metrics.dropdownBtnGap));
    }

    const int tabsAvailW = std::max(0, static_cast<int>(metrics.bounds.right) - tabsAreaLeft);
    const int newSz = std::min(std::max(16, metrics.newBtnSize), tabsAvailW);
    const int newH = std::min(newSz, barH);
    const int newTop = (metrics.buttonTopInset >= 0)
        ? std::clamp(top + metrics.buttonTopInset, top, bottom - newH)
        : (top + (barH - newH) / 2);
    const int newGap = (metrics.newBtnGap >= 0) ? metrics.newBtnGap : gap;

    if (n == 0) {
        if (newSz > 0) {
            out.newBtnRect = RECT{tabsAreaLeft, newTop, tabsAreaLeft + newSz, newTop + newH};
        }
        const int stripRight = (out.newBtnRect.right > out.newBtnRect.left)
            ? static_cast<int>(out.newBtnRect.right)
            : static_cast<int>(out.dropdownBtnRect.right);
        out.stripRect = RECT{metrics.bounds.left, top, stripRight, bottom};
        return out;
    }

    std::vector<int> clampedNatural(static_cast<size_t>(n));
    int64_t totalNatural = static_cast<int64_t>(n - 1) * gap;
    for (int i = 0; i < n; ++i) {
        const int w = std::clamp(naturalWidths[static_cast<size_t>(i)], minW, maxW);
        clampedNatural[static_cast<size_t>(i)] = w;
        totalNatural += w;
    }

    const int maxTabsNoArrows = std::max(0, tabsAvailW - newGap - newSz);
    const int64_t totalMin = static_cast<int64_t>(n) * minW + static_cast<int64_t>(n - 1) * gap;

    std::vector<int> widths(static_cast<size_t>(n), minW);
    if (totalNatural <= maxTabsNoArrows) {
        // Tier 1: All tabs fit at their clamped natural widths alongside the new-tab button.
        out.overflowing = false;
        widths = clampedNatural;
        const int usedW = static_cast<int>(totalNatural);
        out.viewportRect = RECT{tabsAreaLeft, top, tabsAreaLeft + usedW, bottom};
        out.newBtnRect = RECT{out.viewportRect.right + newGap, newTop, out.viewportRect.right + newGap + newSz, newTop + newH};
        out.stripRect = RECT{metrics.bounds.left, top, out.newBtnRect.right, bottom};
        out.totalContentWidth = usedW;
        out.scrollX = 0;
        out.maxScrollX = 0;
    } else if (totalMin <= maxTabsNoArrows) {
        // Tier 2: Minimum widths fit; distribute remaining budget proportionally to each tab's flex above minW.
        out.overflowing = false;
        const int extraBudget = maxTabsNoArrows - static_cast<int>(totalMin);
        int64_t totalFlex = 0;
        for (int i = 0; i < n; ++i) {
            totalFlex += std::max(0, clampedNatural[static_cast<size_t>(i)] - minW);
        }
        int assignedExtra = 0;
        if (totalFlex > 0 && extraBudget > 0) {
            for (int i = 0; i < n; ++i) {
                const int flex = std::max(0, clampedNatural[static_cast<size_t>(i)] - minW);
                const int add = static_cast<int>((static_cast<int64_t>(flex) * extraBudget) / totalFlex);
                widths[static_cast<size_t>(i)] = minW + add;
                assignedExtra += add;
            }
            int rem = extraBudget - assignedExtra;
            for (int i = 0; i < n && rem > 0; ++i) {
                if (widths[static_cast<size_t>(i)] < clampedNatural[static_cast<size_t>(i)]) {
                    ++widths[static_cast<size_t>(i)];
                    --rem;
                }
            }
        }
        int64_t usedW64 = static_cast<int64_t>(n - 1) * gap;
        for (int w : widths) usedW64 += w;
        const int usedW = static_cast<int>(std::min<int64_t>(usedW64, INT_MAX));
        out.viewportRect = RECT{tabsAreaLeft, top, tabsAreaLeft + usedW, bottom};
        out.newBtnRect = RECT{out.viewportRect.right + newGap, newTop, out.viewportRect.right + newGap + newSz, newTop + newH};
        out.stripRect = RECT{metrics.bounds.left, top, out.newBtnRect.right, bottom};
        out.totalContentWidth = usedW;
        out.scrollX = 0;
        out.maxScrollX = 0;
    } else {
        // Tier 3: Overflow mode -- pin the new-tab button right and reserve scroll arrows if n > 1 and space permits.
        const int newLeft = metrics.bounds.right - newSz;
        const int outerCtrlGap = (metrics.overflowControlGap >= 0) ? metrics.overflowControlGap : std::max(gap, scrollGap);
        const int rightArrowRight = newLeft - outerCtrlGap;
        const int rightArrowLeft = rightArrowRight - scrollW;
        const int leftArrowLeft = (metrics.overflowControlGap >= 0 && out.dropdownBtnRect.right > out.dropdownBtnRect.left)
            ? std::min(static_cast<int>(metrics.bounds.right), static_cast<int>(out.dropdownBtnRect.right) + metrics.overflowControlGap)
            : tabsAreaLeft;
        const int leftArrowRight = leftArrowLeft + scrollW;
        const int vpLeft = leftArrowRight + scrollGap;
        const int vpRight = rightArrowLeft - scrollGap;

        if (n > 1 && vpRight - vpLeft >= std::max(44, minW / 2)) {
            out.scrollLeftRect = RECT{leftArrowLeft, newTop, leftArrowRight, newTop + newH};
            out.scrollRightRect = RECT{rightArrowLeft, newTop, rightArrowRight, newTop + newH};
            out.viewportRect = RECT{vpLeft, top, vpRight, bottom};
            out.newBtnRect = RECT{newLeft, newTop, metrics.bounds.right, newTop + newH};
            out.stripRect = RECT{metrics.bounds.left, top, metrics.bounds.right, bottom};
        } else {
            // Fallback (or single-tab narrow window): omit scroll arrows and clip strip.
            const int fallbackVpRight = std::max(tabsAreaLeft, newLeft - newGap);
            out.viewportRect = RECT{tabsAreaLeft, top, fallbackVpRight, bottom};
            out.newBtnRect = RECT{newLeft, newTop, metrics.bounds.right, newTop + newH};
            out.stripRect = RECT{metrics.bounds.left, top, metrics.bounds.right, bottom};
        }

        const int vpW = std::max(0, static_cast<int>(out.viewportRect.right - out.viewportRect.left));
        const int tabW = (vpW > 0) ? std::min(minW, std::max(44, vpW)) : minW;
        widths.assign(static_cast<size_t>(n), tabW);
        const int64_t totalContent64 = static_cast<int64_t>(n) * tabW + static_cast<int64_t>(n - 1) * gap;
        out.totalContentWidth = static_cast<int>(std::min<int64_t>(totalContent64, INT_MAX));
        out.maxScrollX = static_cast<int>(std::max<int64_t>(0, totalContent64 - vpW));
        out.scrollX = std::clamp(requestedScrollX, 0, out.maxScrollX);
        out.overflowing = (out.maxScrollX > 0);
    }

    out.tabs.resize(static_cast<size_t>(n));
    const int contentBottom = std::max(top + 1, bottom - std::max(0, metrics.contentBottomInset));
    const int closeSz = std::max(12, metrics.closeBtnSize);
    const int closePad = std::max(2, metrics.closeRightPad);
    const int ct = top + (contentBottom - top - closeSz) / 2;
    int contentX = 0;
    for (int i = 0; i < n; ++i) {
        const int w = widths[static_cast<size_t>(i)];
        const int x0 = out.viewportRect.left + contentX - out.scrollX;
        const int x1 = x0 + w;
        TabSlotLayout slot{};
        slot.contentLeft = contentX;
        slot.width = w;
        slot.rect = RECT{x0, top, x1, bottom};
        const int cr = x1 - closePad;
        const int cl = cr - closeSz;
        // Invariant: Leave closeRect empty when the tab is too narrow to reserve leading title space.
        if (cl > x0 + closePad) {
            slot.closeRect = RECT{cl, ct, cr, ct + closeSz};
        }
        out.tabs[static_cast<size_t>(i)] = slot;
        contentX += w + gap;
    }

    return out;
}

// ----------------------------------------------------------------------------
// [SECTION:SCROLL_AND_INTERACTION] Viewport Scrolling, Hit Testing, Drag-Reorder & Close Selection
// ----------------------------------------------------------------------------

int ensureTabVisibleScrollX(const TabBarLayout& layout, int tabIndex) {
    if (tabIndex < 0 || tabIndex >= static_cast<int>(layout.tabs.size())) {
        return std::clamp(layout.scrollX, 0, layout.maxScrollX);
    }
    if (layout.maxScrollX <= 0) return 0;
    const int vpW = std::max(0, static_cast<int>(layout.viewportRect.right - layout.viewportRect.left));
    if (vpW <= 0) return 0;
    const auto& slot = layout.tabs[static_cast<size_t>(tabIndex)];
    int scroll = std::clamp(layout.scrollX, 0, layout.maxScrollX);
    if (slot.contentLeft < scroll) {
        scroll = slot.contentLeft;
    } else if (slot.contentLeft + slot.width > scroll + vpW) {
        scroll = slot.contentLeft + slot.width - vpW;
    }
    return std::clamp(scroll, 0, layout.maxScrollX);
}

TabHit hitTestTabBarLayout(const TabBarLayout& layout, int x, int y) {
    if (layout.dropdownBtnRect.right > layout.dropdownBtnRect.left && ptInRect(layout.dropdownBtnRect, x, y)) {
        return {TabHitPart::DropdownButton, -1};
    }
    if (layout.scrollLeftRect.right > layout.scrollLeftRect.left && ptInRect(layout.scrollLeftRect, x, y)) {
        return {TabHitPart::ScrollLeftButton, -1};
    }
    if (layout.scrollRightRect.right > layout.scrollRightRect.left && ptInRect(layout.scrollRightRect, x, y)) {
        return {TabHitPart::ScrollRightButton, -1};
    }
    if (layout.newBtnRect.right > layout.newBtnRect.left && ptInRect(layout.newBtnRect, x, y)) {
        return {TabHitPart::NewTabButton, -1};
    }
    // Invariant: Clip tab hit tests to viewportRect so scrolled-out slots cannot steal clicks from outer controls.
    if (ptInRect(layout.viewportRect, x, y)) {
        for (size_t i = 0; i < layout.tabs.size(); ++i) {
            const auto& slot = layout.tabs[i];
            if (!ptInRect(slot.rect, x, y)) continue;
            if (slot.closeRect.right > slot.closeRect.left && ptInRect(slot.closeRect, x, y)) {
                return {TabHitPart::TabClose, static_cast<int>(i)};
            }
            return {TabHitPart::TabBody, static_cast<int>(i)};
        }
    }
    return {};
}

int computeTabDragTargetIndex(const TabBarLayout& layout, int dragIndex, int dragCenterX) {
    const int n = static_cast<int>(layout.tabs.size());
    if (dragIndex < 0 || dragIndex >= n || n <= 1) return dragIndex;

    int target = dragIndex;
    while (target > 0) {
        const RECT& prev = layout.tabs[static_cast<size_t>(target - 1)].rect;
        const int prevMid = (prev.left + prev.right) / 2;
        if (dragCenterX < prevMid) {
            --target;
        } else {
            break;
        }
    }
    if (target == dragIndex) {
        while (target + 1 < n) {
            const RECT& next = layout.tabs[static_cast<size_t>(target + 1)].rect;
            const int nextMid = (next.left + next.right) / 2;
            if (dragCenterX > nextMid) {
                ++target;
            } else {
                break;
            }
        }
    }
    return target;
}

int nextActiveTabAfterClose(int tabCount, int activeIndex, int closingIndex) {
    if (tabCount <= 1) return 0;
    if (closingIndex < 0 || closingIndex >= tabCount) {
        return std::clamp(activeIndex, 0, tabCount - 1);
    }
    if (closingIndex < activeIndex) return activeIndex - 1;
    if (closingIndex > activeIndex) return activeIndex;
    return (closingIndex + 1 < tabCount) ? closingIndex : (closingIndex - 1);
}

// ----------------------------------------------------------------------------
// [SECTION:PATH_AND_LABELS] Canonical Path Keys, Untitled Allocation & Basename Disambiguation
// ----------------------------------------------------------------------------

std::wstring canonicalFilePathKey(std::wstring_view path) {
    if (path.empty()) return {};
    std::wstring input(path);
    stripExtendedPathPrefix(input);
    const DWORD needed = GetFullPathNameW(input.c_str(), 0, nullptr, nullptr);
    std::wstring full = input;
    if (needed > 0) {
        full.resize(static_cast<size_t>(needed), L'\0');
        const DWORD written = GetFullPathNameW(input.c_str(), needed, full.data(), nullptr);
        if (written > 0 && written < needed) {
            full.resize(static_cast<size_t>(written));
        } else {
            full = input;
        }
    }
    const DWORD longNeeded = GetLongPathNameW(full.c_str(), nullptr, 0);
    if (longNeeded > 0) {
        std::wstring longBuf(static_cast<size_t>(longNeeded), L'\0');
        const DWORD longWritten = GetLongPathNameW(full.c_str(), longBuf.data(), longNeeded);
        if (longWritten > 0 && longWritten < longNeeded) {
            longBuf.resize(static_cast<size_t>(longWritten));
            full = std::move(longBuf);
        }
    }
    stripExtendedPathPrefix(full);
    std::replace(full.begin(), full.end(), L'/', L'\\');
    // Invariant: Preserve trailing backslash on drive roots (e.g. "C:\") while stripping it on deeper paths.
    while (full.size() > 3 && full.back() == L'\\') {
        full.pop_back();
    }
    return toLowerAsciiAndUnicode(std::move(full));
}

std::wstring fileBaseName(std::wstring_view path) {
    if (path.empty()) return {};
    const size_t slash = path.find_last_of(L"\\/");
    return std::wstring(slash == std::wstring_view::npos ? path : path.substr(slash + 1));
}

std::wstring allocateUntitledTabName(const std::vector<std::wstring>& existingNames, std::wstring_view baseName) {
    std::unordered_set<std::wstring> used(existingNames.begin(), existingNames.end());
    const std::wstring base = baseName.empty() ? std::wstring(L"\u672A\u547D\u540D") : std::wstring(baseName);
    const std::wstring first = base + L".md";
    if (used.find(first) == used.end()) return first;
    for (int n = 2; n < 10000; ++n) {
        std::wstring candidate = base + L" " + std::to_wstring(n) + L".md";
        if (used.find(candidate) == used.end()) return candidate;
    }
    return first;
}

// Extracts ancestor directory segments from innermost to outermost (including drive/UNC root).
std::vector<std::wstring> dirAncestorsInnerToOuter(std::wstring_view path) {
    std::vector<std::wstring> out;
    if (path.empty()) return out;
    const size_t lastSlash = path.find_last_of(L"\\/");
    if (lastSlash == std::wstring_view::npos || lastSlash == 0) return out;
    std::wstring dir(path.substr(0, lastSlash));
    stripExtendedPathPrefix(dir);
    size_t end = dir.size();
    while (end > 0) {
        while (end > 0 && (dir[end - 1] == L'\\' || dir[end - 1] == L'/')) --end;
        if (end == 0) break;
        const size_t prevSlash = dir.find_last_of(L"\\/", end - 1);
        const size_t start = (prevSlash == std::wstring_view::npos) ? 0 : (prevSlash + 1);
        out.emplace_back(dir.substr(start, end - start));
        end = start;
    }
    return out;
}

std::vector<std::wstring> buildTabDisplayLabels(
    const std::vector<std::wstring>& paths,
    const std::vector<std::wstring>& untitledNames,
    std::wstring_view defaultUntitled) {
    const size_t n = paths.size();
    std::vector<std::wstring> labels(n);
    std::vector<std::vector<std::wstring>> ancestors(n);
    std::vector<size_t> nextAncestor(n, 0);
    const std::wstring fallback = defaultUntitled.empty()
        ? std::wstring(L"\u672A\u547D\u540D.md")
        : std::wstring(defaultUntitled);

    for (size_t i = 0; i < n; ++i) {
        if (paths[i].empty()) {
            labels[i] = (i < untitledNames.size() && !untitledNames[i].empty())
                ? untitledNames[i]
                : fallback;
        } else {
            labels[i] = fileBaseName(paths[i]);
            ancestors[i] = dirAncestorsInnerToOuter(paths[i]);
        }
    }

    while (true) {
        std::unordered_map<std::wstring, int> labelCounts;
        for (size_t i = 0; i < n; ++i) {
            if (!paths[i].empty()) {
                ++labelCounts[toLowerAsciiAndUnicode(labels[i])];
            }
        }
        bool progressed = false;
        for (size_t i = 0; i < n; ++i) {
            if (paths[i].empty() || nextAncestor[i] >= ancestors[i].size()) continue;
            const auto it = labelCounts.find(toLowerAsciiAndUnicode(labels[i]));
            if (it != labelCounts.end() && it->second > 1) {
                labels[i] = ancestors[i][nextAncestor[i]++] + L"/" + labels[i];
                progressed = true;
            }
        }
        if (!progressed) break;
    }
    return labels;
}

}
