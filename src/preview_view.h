#pragma once
// Markdown 实时预览子窗口与 PDF 导出接口：基于 md4c + Direct2D/DirectWrite 渲染富文本、公式、思维导图与流程图。
#include <windows.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include "theme.h"

namespace moying {

// 纯 C++ 后台线程预解析的 Markdown 文档 AST 句柄（零 UI/COM/D2D 依赖）
struct ParsedMarkdownDoc {
    struct Data;
    std::unique_ptr<Data> data;
    ParsedMarkdownDoc();
    ~ParsedMarkdownDoc();
    ParsedMarkdownDoc(ParsedMarkdownDoc&&) noexcept;
    ParsedMarkdownDoc& operator=(ParsedMarkdownDoc&&) noexcept;
    ParsedMarkdownDoc(const ParsedMarkdownDoc&) = delete;
    ParsedMarkdownDoc& operator=(const ParsedMarkdownDoc&) = delete;
    void reset() noexcept;
    explicit operator bool() const noexcept { return static_cast<bool>(data); }
};

ParsedMarkdownDoc parseMarkdownDocument(std::string_view utf8, bool englishUi = false);

// 原生 Win32 Direct2D + DirectWrite Markdown 预览控件，支持平滑滚动、双向同步、文本选中复制、链接点击与图表交互。
// Native Win32 Direct2D + DirectWrite Markdown preview control.
// Renders Markdown (parsed via md4c) with crisp DirectWrite typography and
// unified rounded corners for inline code pills, fenced code blocks,
// blockquotes, and tables. Supports scrolling, bidirectional sync, mouse text
// selection, Ctrl+C copy, Ctrl+A select-all, and clickable http/https links.
class MarkdownPreview {
public:
    MarkdownPreview();
    ~MarkdownPreview();
    MarkdownPreview(const MarkdownPreview&) = delete;
    MarkdownPreview& operator=(const MarkdownPreview&) = delete;

    bool create(HWND parent, HINSTANCE instance, int controlId, const MaterialPalette& palette, int baseFontPt,
        const ResolvedFonts& fonts = {}, bool englishUi = false, bool limitLineWidth = true);
    void configureInitial(const ResolvedFonts& fonts, bool englishUi, bool limitLineWidth, std::string_view utf8);
    HWND hwnd() const;

    void setMarkdown(std::string_view utf8);
    void setParsedMarkdown(std::string_view utf8, ParsedMarkdownDoc&& parsed);
    void setSourceProvider(std::function<std::string_view()> provider);
    void setLoadingPlaceholder(bool loading);
    void setTheme(const MaterialPalette& palette);
    void setRequireOpaqueAlpha(bool require);
    void setEnglishUi(bool english);
    void setLimitLineWidth(bool limit);
    void setFontSizePt(int pt);
    void setFonts(const ResolvedFonts& fonts);
    void setScrollCallback(std::function<void()> cb);
    void setScrollMetricsCallback(std::function<void(bool userActivity)> cb);
    void setSourceLineCallback(std::function<void(int)> cb);

    // Normalized vertical scroll position in [0.0, 1.0].
    double scrollRatio() const;
    float scrollYPx() const;
    float maxScrollPx() const;
    float contentHeightPx() const;
    float viewportHeightPx() const;
    void setScrollRatio(double ratio, bool animate = false);
    void resetScroll();

    // Notify after Per-Monitor DPI changes so Direct2D target & layout rescale cleanly.
    void onDpiChanged();
    // 释放离屏后备 DIB 及可选设备相关 Direct2D 渲染目标与文档布局缓存（用于切入纯源码模式、设置页或最小化时降内存）
    void releaseTransientBuffers(bool releaseDeviceTarget = false, bool releaseDocCaches = false);

    // Fast copy from the already-rendered preview backbuffer (returns false if uninitialized/dirty).
    bool blitBackbuffer(HDC destDc, int destX, int destY, int srcX, int srcY, int w, int h) const;
    // Render current preview at the requested size and BitBlt directly into destDc (for atomic single-surface drag compositing).
    bool renderToDc(HDC destDc, int destX, int destY, int width, int height, bool ensureOpaqueAlpha = true);

    // 窗口实际 WM_PAINT 提交像素的递增序号与尺寸确认（用于启动首帧同步呈现校验，不只信 RedrawWindow 返回值）
    uint64_t committedPaintSeq() const;
    bool hasCommittedFrameForSize(int width, int height) const;

private:
    struct Impl;
    friend struct PdfExportHelper;
    std::unique_ptr<Impl> impl_;
};

// A4 分页 PDF 导出配置选项
struct PdfExportOptions {
    std::wstring outputPath;
    std::wstring documentTitle;
    COLORREF accentSeed = RGB(26, 115, 232);
    int baseFontPt = 12;
    ResolvedFonts fonts{};
    bool englishUi = false;
};

// 将 Markdown 导出为浅色主题 A4 分页 PDF（优先调用 Direct2D 1.1 矢量打印，不可用时回退至内置 PDF 1.4 生成器）
// Exports Markdown content as a paginated A4 light-theme PDF document.
// Uses native Direct2D 1.1 vector printing (Microsoft Print to PDF) when available,
// with an automatic zero-dependency high-DPI PDF 1.4 fallback.
bool exportMarkdownToPdf(std::string_view utf8, const PdfExportOptions& options, std::wstring& errorOut);

} // namespace moying
