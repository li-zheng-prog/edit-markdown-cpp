// ============================================================================
// @file    src/tab_bar.h
// @module  ui.tab_bar
// @layer   Layout
// @brief   Pure-geometry tab-bar layout, overflow scrolling, hit testing, drag-reorder, and tab label API.
// @deps    Win32 (<windows.h> for RECT), STL (<string>, <string_view>, <vector>).
// @exports TabHitPart, TabHit, TabBarMetrics, TabSlotLayout, TabBarLayout, computeTabBarLayout,
//          ensureTabVisibleScrollX, hitTestTabBarLayout, computeTabDragTargetIndex,
//          nextActiveTabAfterClose, canonicalFilePathKey, fileBaseName,
//          allocateUntitledTabName, buildTabDisplayLabels.
// @invariants
//   - All layout coordinates, widths, gaps, and scrollX values share the caller's client pixel space.
//   - TabSlotLayout::rect is viewport-scrolled (viewportRect.left + contentLeft - scrollX);
//     TabSlotLayout::contentLeft is scroll-invariant within [0, totalContentWidth].
//   - Negative gap/inset fields in TabBarMetrics act as sentinels requesting derived default spacing.
// ============================================================================

#pragma once
#include <windows.h>
#include <string>
#include <string_view>
#include <vector>

namespace moying {

// Interactive control region identified by hitTestTabBarLayout().
enum class TabHitPart {
    None,
    DropdownButton,
    TabBody,
    TabClose,
    NewTabButton,
    ScrollLeftButton,
    ScrollRightButton,
};

// Hit-test result pairing a control region with a 0-based tab index (-1 when not on a tab).
struct TabHit {
    TabHitPart part = TabHitPart::None;
    int tabIndex = -1;

    bool operator==(const TabHit& other) const {
        return part == other.part && tabIndex == other.tabIndex;
    }
    bool operator!=(const TabHit& other) const {
        return !(*this == other);
    }
};

// Input geometry constraints (client px) driving computeTabBarLayout().
struct TabBarMetrics {
    RECT bounds{};
    int tabGap = 6;
    int minTabWidth = 120; // Enforced lower bound is max(36, minTabWidth).
    int maxTabWidth = 216;
    int newBtnSize = 34;
    int newBtnGap = -1; // Sentinel < 0: inherits tabGap.
    int dropdownBtnSize = 0; // <= 0 omits the leading tab-list dropdown button.
    int dropdownBtnGap = 0;
    int scrollBtnWidth = 26;
    int scrollBtnGap = 4;
    int overflowControlGap = -1; // Sentinel < 0: uses max(tabGap, scrollBtnGap).
    int buttonTopInset = -1; // Sentinel < 0: vertically centers buttons inside bounds.
    int contentBottomInset = 0; // Inset from bounds.bottom excluded when vertically centering tab close buttons.
    int closeBtnSize = 20;
    int closeRightPad = 7;
};

// Resolved geometry for one tab slot in both scroll-space (contentLeft) and client-space (rect).
struct TabSlotLayout {
    RECT rect{}; // Scrolled client-space bounding box of the tab.
    RECT closeRect{}; // Client-space close button box; empty (all zeros) if the tab is too narrow.
    int contentLeft = 0; // Unscrolled X offset inside the tab strip [0, totalContentWidth].
    int width = 0;
};

// Full computed tab-bar layout including control bounds, overflow state, scroll range, and per-tab slots.
struct TabBarLayout {
    RECT dropdownBtnRect{};
    RECT viewportRect{};
    RECT scrollLeftRect{};
    RECT scrollRightRect{};
    RECT newBtnRect{};
    RECT stripRect{}; // Tight bounding box spanning visible tab-bar chrome (used for titlebar hit testing).
    std::vector<TabSlotLayout> tabs;
    bool overflowing = false;
    int totalContentWidth = 0;
    int scrollX = 0; // Clamped to [0, maxScrollX].
    int maxScrollX = 0;
};

// Computes 3-tier adaptive tab layout (natural fit -> proportional flex shrink -> fixed-width overflow
// with scroll arrows) and clamps requestedScrollX to [0, maxScrollX].
TabBarLayout computeTabBarLayout(
    const TabBarMetrics& metrics,
    const std::vector<int>& naturalWidths,
    int requestedScrollX);

// Returns the minimal clamped scrollX needed to keep tabIndex completely inside layout.viewportRect.
int ensureTabVisibleScrollX(const TabBarLayout& layout, int tabIndex);

// Maps client point (x, y) to a TabHit; outer controls take precedence, and tab slots are clipped to
// layout.viewportRect (with TabClose checked before TabBody).
TabHit hitTestTabBarLayout(const TabBarLayout& layout, int x, int y);

// Returns the target reorder index when dragging tab `dragIndex` whose visual center is at `dragCenterX`.
int computeTabDragTargetIndex(const TabBarLayout& layout, int dragIndex, int dragCenterX);

// Computes the post-close active tab index; returns 0 if tabCount <= 1, and prefers the right neighbor
// (or left neighbor for the last tab) when closing the active tab.
int nextActiveTabAfterClose(int tabCount, int activeIndex, int closingIndex);

// Normalizes a Win32 path (GetFullPathNameW, '\' separators, trimmed trailing slashes except drive roots,
// Unicode lowercase) for case-insensitive duplicate-tab detection; returns empty on empty input.
std::wstring canonicalFilePathKey(std::wstring_view path);

// Returns the filename segment after the last '\' or '/', or the full view if no separator exists.
std::wstring fileBaseName(std::wstring_view path);

// Allocates the lowest unused untitled display name ("<base>.md", "<base> 2.md", ..., "<base> 9999.md").
std::wstring allocateUntitledTabName(const std::vector<std::wstring>& existingNames,
    std::wstring_view baseName = L"\u672A\u547D\u540D");

// Builds per-tab display labels (falling back to untitledNames/defaultUntitled for unsaved tabs) and
// prefixes "parentFolder/" whenever two or more saved tabs share a case-insensitive basename.
std::vector<std::wstring> buildTabDisplayLabels(
    const std::vector<std::wstring>& paths,
    const std::vector<std::wstring>& untitledNames,
    std::wstring_view defaultUntitled = L"\u672A\u547D\u540D.md");

}
