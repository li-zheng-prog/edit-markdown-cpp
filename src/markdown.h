#pragma once
// Markdown 源码高亮与兼容用 RTF 渲染模块：生成 Scintilla 样式缓冲与传统 RTF 预览文档。
#include <array>
#include <string>
#include <string_view>
#include <vector>

namespace moying {

// Scintilla 样式槽位：
// 0..10 为 Markdown 结构样式，11..26 与 CodeToken（0..15）一一对应；
// 32..39 为 Scintilla 预留区（STYLE_DEFAULT..STYLE_LASTPREDEFINED），不可占用；
// 40..48 为行内/块级 LaTeX 数学公式专用词法高亮样式槽位。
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
    StrongItalic = 27,  // ***bold italic*** / **_bold italic_**
    Strikethrough = 28, // ~~del~~ / ~del~
    Highlight = 29,     // ==highlight==
    Comment = 30,       // <!-- ... --> / %%comment%%
    HtmlTag = 31,       // <tag ...>
    MathDelim = 40,     // $, $$
    MathCommand = 41,   // \int, \frac, \sin, \cos, \alpha, ...
    MathKeyword = 42,   // \begin, \end, \displaystyle, \left, \right, \text, \mathbb, ...
    MathEnv = 43,       // environment / color name inside \begin{aligned}, \textcolor{red}
    MathBracket = 44,   // { } [ ] ( )
    MathOperator = 45,  // &, ^, _, =, +, -, *, /, <, >, |, !, '
    MathEscape = 46,    // \\, \,, \;, \{, \}, \%, \$
    MathNumber = 47,    // numeric literals inside math
    MathComment = 48,   // % line comments inside display math
};

inline constexpr int kSyntaxStyleCount = 32;
inline constexpr int kFirstMathTokenStyle = MathDelim;
inline constexpr int kLastMathTokenStyle = MathComment;

// 预处理阶段用于向 md4c 传递块间额外空行数的内部围栏语言哨兵（类似 kMathBlockFenceLang）
inline constexpr std::string_view kBlankSpacerFenceLang = "__moying_blank_spacer__";

inline constexpr bool isMathSyntax(unsigned char st) {
    return st == Math || (st >= MathDelim && st <= MathComment);
}

// 保留块间超过 1 行的连续空行（k >= 2 个连续空行 -> 额外保留 k - 1 行空白），
// 同时严格保持标准 Markdown 单换行与单空行分段语义，并避开围栏/缩进代码块。
std::string preserveExtraBlankLines(std::string_view markdown);

// 对 UTF-8 Markdown 源码逐字节生成 Scintilla 语法样式数组（支持复用已有 vector 容量）
void highlightInto(std::string_view source, std::vector<unsigned char>& outStyles);
std::vector<unsigned char> highlight(std::string_view source);

// 调色板按 RTF 颜色表顺序传入 Win32 COLORREF：{正文, 强调色, 弱化色, 表面2, 边框, 代码}
// Palette entries are Win32 COLORREF values, in RTF color-table order:
// {text, accent, muted, surface2, border, code}.
using PreviewColors = std::array<unsigned long, 6>;
// 将 Markdown 渲染为 RTF 字符串（保留用于单元测试与旧版兼容）
std::string renderMarkdown(std::string_view source, const PreviewColors& colors, int widthTwips, int baseFontPt = 11);

} // namespace moying
