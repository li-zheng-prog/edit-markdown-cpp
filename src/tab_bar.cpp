// 多标签栏布局与辅助逻辑模块：负责标签自适应排版、水平溢出滚动、
// 命中测试、拖拽重排目标计算、关闭后焦点转移，以及文件路径归一化与重名消歧。
#include "tab_bar.h"
#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <unordered_map>
#include <unordered_set>

namespace moying {
namespace {

bool ptInRect(const RECT& r, int x, int y) {
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

// 提取路径的直接父目录名用于同名标签消歧；自动跳过末尾多余分隔符并忽略 "C:" 等盘符。
std::wstring parentFolderName(std::wstring_view path) {
    if (path.empty()) return {};
    const size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring_view::npos || slash == 0) return {};
    size_t end = slash;
    while (end > 0 && (path[end - 1] == L'\\' || path[end - 1] == L'/')) --end;
    if (end == 0) return {};
    const size_t prevSlash = path.find_last_of(L"\\/", end - 1);
    const size_t start = (prevSlash == std::wstring_view::npos) ? 0 : (prevSlash + 1);
    std::wstring folder(path.substr(start, end - start));
    if (folder.size() == 2 && folder[1] == L':') return {};
    return folder;
}

// 使用 Win32 API 做 Unicode 感知的大小写折叠，用于不区分大小写的路径和文件名比对。
std::wstring toLowerAsciiAndUnicode(std::wstring s) {
    if (!s.empty()) {
        CharLowerBuffW(s.data(), static_cast<DWORD>(s.size()));
    }
    return s;
}

} // namespace

// 计算标签栏的三段式自适应布局：
// 1. 自然宽度可放下：直接按自然宽度排列，不出现滚动按钮；
// 2. 总最小宽度可放下：保留最小宽度，按各标签超出 minW 的弹性空间等比分配余量；
// 3. 仍放不下：进入水平溢出滚动模式，展示左右滚动按钮（极窄窗口下隐藏箭头保底）。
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

    // 可选的最左侧下拉按钮（支持指定顶边内缩或默认垂直居中于标签条高度）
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
        // 弹性压缩模式：每个标签先保底 minW，再按超出 minW 的余量等比分配剩余宽度，
        // 整除产生的像素余数依次补给尚未达到自然宽度的标签。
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
        int usedW = (n - 1) * gap;
        for (int w : widths) usedW += w;
        out.viewportRect = RECT{tabsAreaLeft, top, tabsAreaLeft + usedW, bottom};
        out.newBtnRect = RECT{out.viewportRect.right + newGap, newTop, out.viewportRect.right + newGap + newSz, newTop + newH};
        out.stripRect = RECT{metrics.bounds.left, top, out.newBtnRect.right, bottom};
        out.totalContentWidth = usedW;
        out.scrollX = 0;
        out.maxScrollX = 0;
    } else {
        // Overflow mode: keep tabs at minW and show left/right scroll buttons when viewport fits.
        // 溢出滚动模式：固定右侧新建按钮；若剩余视口足够宽则展示左右滚动按钮，否则回退为无箭头布局以最大化标签可视区。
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

        if (vpRight - vpLeft >= std::max(44, minW / 2)) {
            out.overflowing = true;
            out.scrollLeftRect = RECT{leftArrowLeft, newTop, leftArrowRight, newTop + newH};
            out.scrollRightRect = RECT{rightArrowLeft, newTop, rightArrowRight, newTop + newH};
            out.viewportRect = RECT{vpLeft, top, vpRight, bottom};
            out.newBtnRect = RECT{newLeft, newTop, metrics.bounds.right, newTop + newH};
            out.stripRect = RECT{metrics.bounds.left, top, metrics.bounds.right, bottom};
        } else {
            // Ultra-narrow window fallback: omit scroll buttons to maximize visible tab area
            out.overflowing = (n > 1);
            const int fallbackVpRight = std::max(tabsAreaLeft, newLeft - newGap);
            out.viewportRect = RECT{tabsAreaLeft, top, fallbackVpRight, bottom};
            out.newBtnRect = RECT{newLeft, newTop, metrics.bounds.right, newTop + newH};
            out.stripRect = RECT{metrics.bounds.left, top, metrics.bounds.right, bottom};
        }

        const int vpW = std::max(0, static_cast<int>(out.viewportRect.right - out.viewportRect.left));
        const int tabW = (vpW > 0) ? std::min(minW, std::max(44, vpW)) : minW;
        widths.assign(static_cast<size_t>(n), tabW);
        out.totalContentWidth = n * tabW + (n - 1) * gap;
        out.maxScrollX = std::max(0, out.totalContentWidth - vpW);
        out.scrollX = std::clamp(requestedScrollX, 0, out.maxScrollX);
    }

    // 按内容坐标 contentX 与滚动偏移 scrollX 生成每个标签的屏幕矩形；仅宽度足够时保留右侧关闭按钮区域。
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
        if (cl > x0 + closePad) {
            slot.closeRect = RECT{cl, ct, cr, ct + closeSz};
        }
        out.tabs[static_cast<size_t>(i)] = slot;
        contentX += w + gap;
    }

    return out;
}

// 计算将目标标签完整滚入可见视口所需的最小水平滚动偏移（左出界左对齐，右出界右对齐）。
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

// 按交互优先级执行命中测试（下拉按钮 > 滚动按钮 > 新建按钮 > 视口内关闭按钮 > 标签主体），
// 且仅在 viewportRect 内检测标签，避免命中被水平滚动裁切到视口外的槽位。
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

// 计算拖拽重排目标索引：采用“过半触发”滞回策略，仅当拖拽标签中心越过相邻标签中线时
// 才移动目标位置，避免不等宽标签交换后立即回弹抖动。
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

// 计算关闭指定标签后应激活的新索引：关闭左侧标签则当前索引左移，关闭当前标签优先激活补位进来的右侧邻页。
int nextActiveTabAfterClose(int tabCount, int activeIndex, int closingIndex) {
    if (tabCount <= 1) return 0;
    if (closingIndex < 0 || closingIndex >= tabCount) {
        return std::clamp(activeIndex, 0, tabCount - 1);
    }
    if (closingIndex < activeIndex) return activeIndex - 1;
    if (closingIndex > activeIndex) return activeIndex;
    // Closing the active tab: prefer the tab moving into the same slot (right neighbor), else left neighbor.
    return (closingIndex + 1 < tabCount) ? closingIndex : (closingIndex - 1);
}

// 将文件路径规范化为绝对路径、统一反斜杠、去除末尾多余斜杠并小写化，用作已打开文档的去重键。
std::wstring canonicalFilePathKey(std::wstring_view path) {
    if (path.empty()) return {};
    std::wstring input(path);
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
    std::replace(full.begin(), full.end(), L'/', L'\\');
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

// 为未保存标签分配最小可用序号（如 "未命名.md"、"未命名 2.md"），优先复用关闭后空出的编号。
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

// 生成各标签的展示标题：统计同名文件出现次数（不区分大小写），存在重名时附加直接父目录名以消歧。
std::vector<std::wstring> buildTabDisplayLabels(
    const std::vector<std::wstring>& paths,
    const std::vector<std::wstring>& untitledNames,
    std::wstring_view defaultUntitled) {
    const size_t n = paths.size();
    std::vector<std::wstring> labels(n);
    std::unordered_map<std::wstring, int> baseCounts;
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
            ++baseCounts[toLowerAsciiAndUnicode(labels[i])];
        }
    }

    for (size_t i = 0; i < n; ++i) {
        if (paths[i].empty()) continue;
        const std::wstring key = toLowerAsciiAndUnicode(labels[i]);
        auto it = baseCounts.find(key);
        if (it != baseCounts.end() && it->second > 1) {
            const std::wstring parent = parentFolderName(paths[i]);
            if (!parent.empty()) {
                labels[i] = parent + L"/" + labels[i];
            }
        }
    }
    return labels;
}

} // namespace moying
