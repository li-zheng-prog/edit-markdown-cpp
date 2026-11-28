#pragma once
// Markdown 源码高亮与兼容用 RTF 渲染模块：生成 Scintilla 样式缓冲与传统 RTF 预览文档。
#include <array>
#include <string>
#include <string_view>
#include <vector>

namespace moying {

// Scintilla 样式槽位（0..26，严格低于 Scintilla 预留区间 32..39）；
// 0..10 为 Markdown 结构样式，11..26 与 CodeToken（0..15）一一对应。
// Scintilla style slots (0..26, strictly below Scintilla's reserved 32..39 range).
// Values 0..8 preserve original indices; 11..26 map 1:1 to CodeToken (0..15).
enum Syntax : unsigned char {
    Normal = 0,
    Heading = 1,
    Marker = 2,
    Link = 3,
    Code = 4,
    Quote = 5,
    Strong = 6,
    Italic = 7,
    Fence = 8,
    Math = 9,
    TablePipe = 10,
    CodePlain = 11,
    CodeComment = 12,
    CodeKeyword = 13,
    CodeControl = 14,
    CodeType = 15,
    CodeFunction = 16,
    CodeVariable = 17,
    CodeString = 18,
    CodeEscape = 19,
    CodeNumber = 20,
    CodeConstant = 21,
    CodePreprocessor = 22,
    CodeOperator = 23,
    CodeTag = 24,
    CodeAttribute = 25,
    CodeRegex = 26,
};

inline constexpr int kSyntaxStyleCount = 27;

// 对 UTF-8 Markdown 源码逐字节生成 Scintilla 语法样式数组
std::vector<unsigned char> highlight(std::string_view source);

// 调色板按 RTF 颜色表顺序传入 Win32 COLORREF：{正文, 强调色, 弱化色, 表面2, 边框, 代码}
// Palette entries are Win32 COLORREF values, in RTF color-table order:
// {text, accent, muted, surface2, border, code}.
using PreviewColors = std::array<unsigned long, 6>;
// 将 Markdown 渲染为 RTF 字符串（保留用于单元测试与旧版兼容）
std::string renderMarkdown(std::string_view source, const PreviewColors& colors, int widthTwips, int baseFontPt = 11);

} // namespace moying
