#pragma once
// 顶部多标签栏纯几何布局与命名模块：负责标签宽度自适应、溢出滚动、命中测试、拖拽排序及重名消歧。
#include <windows.h>
#include <string>
#include <string_view>
#include <vector>

namespace moying {

// 标签栏交互命中区域类型
enum class TabHitPart {
    None,
    DropdownButton,
    TabBody,
    TabClose,
    NewTabButton,
    ScrollLeftButton,
    ScrollRightButton,
};

// 单次命中测试结果（命中部件 + 对应标签索引）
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

// 标签栏排版度量参数（按当前 DPI 缩放后的像素值）
struct TabBarMetrics {
    RECT bounds{};
    int tabGap = 6;
    int minTabWidth = 120;
    int maxTabWidth = 216;
    int newBtnSize = 34;
    int newBtnGap = -1;      // < 0 defaults to tabGap
    int dropdownBtnSize = 0; // 0 disables the leading dropdown button
    int dropdownBtnGap = 0;
    int scrollBtnWidth = 26;
    int scrollBtnGap = 4;
    int overflowControlGap = -1; // < 0 preserves legacy dropdownBtnGap / max(tabGap, scrollBtnGap) in overflow mode
    int buttonTopInset = -1;     // < 0 centers buttons vertically in bounds; >= 0 aligns buttons at bounds.top + buttonTopInset
    int contentBottomInset = 0;  // Bottom attachment skirt height excluded when vertically centering tab content / close button
    int closeBtnSize = 20;
    int closeRightPad = 7;
};

// 单个标签槽位的布局矩形与未滚动内容偏移
struct TabSlotLayout {
    RECT rect{};
    RECT closeRect{};
    int contentLeft = 0; // Unscrolled X offset relative to viewport left
    int width = 0;
};

// 标签栏整体布局计算结果
struct TabBarLayout {
    RECT dropdownBtnRect{};
    RECT viewportRect{};
    RECT scrollLeftRect{};
    RECT scrollRightRect{};
    RECT newBtnRect{};
    RECT stripRect{}; // Occupied interactive span (dropdown + scroll arrows + viewport + '+' button)
    std::vector<TabSlotLayout> tabs;
    bool overflowing = false;
    int totalContentWidth = 0;
    int scrollX = 0;
    int maxScrollX = 0;
};

// Computes tab widths (shrinking smoothly to minTabWidth before enabling horizontal scroll),
// scroll button rectangles, '+' new tab button, and per-tab close button rectangles.
TabBarLayout computeTabBarLayout(
    const TabBarMetrics& metrics,
    const std::vector<int>& naturalWidths,
    int requestedScrollX);

// Returns a clamped scrollX that ensures tabs[tabIndex] is fully visible in the viewport.
int ensureTabVisibleScrollX(const TabBarLayout& layout, int tabIndex);

// Hit-tests client coordinates against the computed tab bar layout.
TabHit hitTestTabBarLayout(const TabBarLayout& layout, int x, int y);

// Returns the target index after dragging tab `dragIndex` to visual center X `dragCenterX`.
int computeTabDragTargetIndex(const TabBarLayout& layout, int dragIndex, int dragCenterX);

// Computes the next active tab index when closing `closingIndex` in a strip of `tabCount` (>1) tabs.
int nextActiveTabAfterClose(int tabCount, int activeIndex, int closingIndex);

// Canonicalizes a Windows file path for case-insensitive duplicate tab detection.
std::wstring canonicalFilePathKey(std::wstring_view path);

// Extracts basename (filename.ext) from a file path.
std::wstring fileBaseName(std::wstring_view path);

// Returns the lowest unused untitled display name ("未命名.md", "未命名 2.md", ... or "Untitled.md", "Untitled 2.md", ...).
std::wstring allocateUntitledTabName(const std::vector<std::wstring>& existingNames,
    std::wstring_view baseName = L"\u672A\u547D\u540D");

// Builds display labels for tabs, disambiguating identical basenames with their parent folder name.
std::vector<std::wstring> buildTabDisplayLabels(
    const std::vector<std::wstring>& paths,
    const std::vector<std::wstring>& untitledNames,
    std::wstring_view defaultUntitled = L"\u672A\u547D\u540D.md");

} // namespace moying
