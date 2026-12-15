#pragma once
// 主题与配色引擎：负责 Material You (OKLCH) 动态调色板生成、系统外观读取及注册表设置持久化。
#include <windows.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include "fonts.h"

namespace moying {

// 应用明暗主题模式
enum class ThemeMode : int {
    System = 0,
    Light = 1,
    Dark = 2,
};

// 界面语言模式
enum class LanguageMode : int {
    System = 0,
    Chinese = 1,
    English = 2,
};

// 实际解析后的界面显示语言
enum class UiLanguage : int {
    Chinese = 0,
    English = 1,
};

// 工作区视图模式（双栏 / 仅源码 / 仅预览）
enum class ViewMode : int {
    Split = 0,
    Editor = 1,
    Preview = 2,
};

// 双栏模式下预览模块所在侧（居左 / 居右；默认居左，保持与旧版一致）
enum class PreviewPosition : int {
    Left = 0,
    Right = 1,
};

// 悬浮导航栏停靠位置（居左 / 居右 / 底部；默认底部）
enum class RailPosition : int {
    Left = 0,
    Right = 1,
    Bottom = 2,
};

// 工作区左/右/底三边外留白（像素）
struct WorkspaceInsets {
    int left = 0;
    int right = 0;
    int bottom = 0;
};

// 仅在悬浮栏停靠边预留独立外边距通道 railGutter，其余边恢复常规 panelGap
inline constexpr WorkspaceInsets computeWorkspaceInsets(RailPosition railPos, int panelGap, int railGutter) {
    return WorkspaceInsets{
        (railPos == RailPosition::Left) ? railGutter : panelGap,
        (railPos == RailPosition::Right) ? railGutter : panelGap,
        (railPos == RailPosition::Bottom) ? railGutter : panelGap,
    };
}

// 计算双栏分屏下左侧窗格应占宽度比例（previewRatio 为预览区占比，限制行宽时锁定 0.5）
inline constexpr double computeLeftPaneRatio(PreviewPosition previewPos, double previewRatio, bool limitLineWidth) {
    if (limitLineWidth) return 0.5;
    const double clamped = std::clamp(previewRatio, 0.20, 0.80);
    return (previewPos == PreviewPosition::Left) ? clamped : (1.0 - clamped);
}

// 根据拖拽得到的左侧窗格占比反算预览区占比（使切换左右位置时比例跟随模块翻转）
inline constexpr double previewRatioFromLeftPaneRatio(PreviewPosition previewPos, double leftPaneRatio) {
    const double clamped = std::clamp(leftPaneRatio, 0.20, 0.80);
    return (previewPos == PreviewPosition::Left) ? clamped : (1.0 - clamped);
}

// 单个工作区窗格右侧滚动进度条轨道的水平区间及内容区右内边距（像素）
struct PaneScrollGutterLayout {
    int trackLeft = 0;
    int trackRight = 0;
    int contentRightPad = 0;
};

// 计算窗格右侧滚动条轨道区间：贴外边时紧邻卡片右缘；贴中缝且可拖拽分栏时避开分栏拖拽热区 splitHitHalf，避免命中冲突与滑块遮挡。
inline constexpr PaneScrollGutterLayout computePaneScrollGutter(
    int paneRight, int scrollGutterW, int outerRightInset, int splitHitHalf, bool atSplitSeam, bool splitDraggable) {
    const int safeOuter = (outerRightInset > 0) ? outerRightInset : 1;
    const int trackW = (scrollGutterW - safeOuter > 1) ? (scrollGutterW - safeOuter) : 1;
    const int rightMargin = (atSplitSeam && splitDraggable && splitHitHalf > safeOuter) ? splitHitHalf : safeOuter;
    const int trackRight = paneRight - rightMargin;
    const int trackLeft = trackRight - trackW;
    return PaneScrollGutterLayout{trackLeft, trackRight, paneRight - trackLeft};
}

// 预设强调色方案及其三分区色板预览颜色
struct AccentPreset {
    const wchar_t* name;
    const wchar_t* nameEn;
    COLORREF seed;
    COLORREF swatchTop;
    COLORREF swatchBottomLeft;
    COLORREF swatchBottomRight;
};

inline constexpr size_t kAccentPresetCount = 7; // 0 = Follow System, 1..6 = Pixel Presets
inline constexpr int kReadableLineWidthDp = 740; // Default readable max content width (dp at 96 DPI)

// 持久化到 Windows 注册表的应用配置项
struct AppSettings {
    bool wordWrap = true;
    bool syncScroll = true;
    bool limitLineWidth = true;
    bool syntaxBarExpanded = true;
    bool railExpanded = true;
    ThemeMode themeMode = ThemeMode::System;
    LanguageMode languageMode = LanguageMode::System;
    int accentIndex = 0; // 0 = System Accent
    ViewMode viewMode = ViewMode::Split;
    PreviewPosition previewPosition = PreviewPosition::Left;
    RailPosition railPosition = RailPosition::Bottom;
    int fontSizePt = 12;
    int splitPercent = 50; // 预览区宽度占比（20..80，切换左右时跟随预览模块翻转）
    FontConfig fonts{};
};

// 完整 Material 3 语义调色板（含核心角色、表面层级与编辑器语法配色）
struct MaterialPalette {
    bool dark = false;
    COLORREF seed = RGB(26, 115, 232);

    // Material 3 Core Roles
    COLORREF primary = 0;
    COLORREF onPrimary = 0;
    COLORREF primaryContainer = 0;
    COLORREF onPrimaryContainer = 0;

    COLORREF secondary = 0;
    COLORREF onSecondary = 0;
    COLORREF secondaryContainer = 0;
    COLORREF onSecondaryContainer = 0;

    COLORREF tertiary = 0;
    COLORREF onTertiary = 0;
    COLORREF tertiaryContainer = 0;
    COLORREF onTertiaryContainer = 0;

    // Surface Hierarchy
    COLORREF surface = 0;
    COLORREF surfaceContainerLowest = 0;
    COLORREF surfaceContainerLow = 0;
    COLORREF surfaceContainer = 0;
    COLORREF surfaceContainerHigh = 0;
    COLORREF surfaceContainerHighest = 0;

    COLORREF onSurface = 0;
    COLORREF onSurfaceVariant = 0;
    COLORREF outline = 0;
    COLORREF outlineVariant = 0;

    COLORREF inverseSurface = 0;
    COLORREF inverseOnSurface = 0;
    COLORREF inversePrimary = 0;

    COLORREF error = 0;
    COLORREF onError = 0;
    COLORREF errorContainer = 0;
    COLORREF onErrorContainer = 0;

    // Editor & Preview Semantic Roles
    COLORREF canvasBg = 0;
    COLORREF cardBg = 0;
    COLORREF railBg = 0;
    COLORREF toolbarBg = 0;
    COLORREF tabBarBg = 0;
    COLORREF tabActiveBg = 0;
    COLORREF tabHoverBg = 0;
    COLORREF tabButtonBg = 0;
    COLORREF gutterBg = 0;
    COLORREF gutterText = 0;
    COLORREF caretLine = 0;
    COLORREF selectionBg = 0;

    COLORREF syntaxHeading = 0;
    COLORREF syntaxMarker = 0;
    COLORREF syntaxLink = 0;
    COLORREF syntaxCode = 0;
    COLORREF syntaxQuote = 0;
    COLORREF syntaxFence = 0;
    COLORREF codeSurface = 0;
};

// 获取预设强调色列表与本地化名称
const std::array<AccentPreset, kAccentPresetCount>& accentPresets();
const wchar_t* accentPresetName(const AccentPreset& preset, UiLanguage lang);

// 读取 Windows 系统主题、强调色、语言与默认字体/区域设置
COLORREF readSystemAccent();
bool readSystemDarkMode();
UiLanguage readSystemLanguage();
UiLanguage resolveUiLanguage(LanguageMode mode);
std::wstring readSystemDefaultFontFamily();
std::wstring readSystemDefaultLocaleName();

// 颜色线性混合与前景对比文字色计算
COLORREF blendColor(COLORREF base, COLORREF overlay, float alpha);
COLORREF contrastTextOn(COLORREF bg);

// 基于种子色与深浅模式生成完整的 Material You 调色板
MaterialPalette buildMaterialPalette(COLORREF seed, bool dark);
MaterialPalette buildPaletteForSettings(const AppSettings& settings);

// 从注册表读取/保存用户配置（首次加载自动兼容迁移旧键）
AppSettings loadSettings();
void saveSettings(const AppSettings& settings);

} // namespace moying
