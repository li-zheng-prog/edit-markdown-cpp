// 核心模块单元测试：覆盖 Markdown 高亮、多语言代码分词、LaTeX 数学解析、
// RTF 预览、Material You 调色板、文档原子读写、连续圆角几何、多标签栏布局、
// 快捷键管理、字体枚举与混排切分、思维导图及流程图解析布局等无界面逻辑。
#include "apple_corners.h"
#include "document.h"
#include "file_assoc.h"
#include "flowchart.h"
#include "fonts.h"
#include "hotkeys.h"
#include "markdown.h"
#include "math_ast.h"
#include "mindmap.h"
#include "single_instance.h"
#include "syntax.h"
#include "tab_bar.h"
#include "theme.h"
#include <array>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

namespace {
// 按 BT.601 权重估算 RGB 颜色的感知亮度（0..255），用于校验明暗对比度。
int luminance(COLORREF c) {
    return (299 * GetRValue(c) + 587 * GetGValue(c) + 114 * GetBValue(c)) / 1000;
}

// 查找指定偏移位置命中的代码语法分词类型，未命中则视为普通文本。
moying::CodeToken tokenAt(const std::vector<moying::CodeTokenSpan>& spans, size_t offset) {
    for (const auto& sp : spans) {
        if (offset >= sp.start && offset < sp.start + sp.length) return sp.token;
    }
    return moying::CodeToken::Plain;
}
} // namespace

int main() {
    using namespace moying;

    // 1. Existing Markdown highlighting tests
    // [测试组 1] 基础 Markdown 语法高亮：标题、粗体、行内代码、引用、任务列表、链接及无语言围栏代码块。
    const auto styled = highlight("# title\n\n**bold** and `code`\n");
    assert(styled.size() == 29);
    assert(styled[0] == Heading);
    assert(styled[2] == Heading);
    assert(styled[9] == Strong);
    assert(styled[11] == Strong);
    assert(styled[22] == Code);
    assert(styled[25] == Code);

    const std::string_view multiSrc = "> quote\n- [x] task\n[link](https://example.com)\n```\ncode\n```\n";
    const auto multi = highlight(multiSrc);
    assert(multi[0] == Quote);
    assert(multi[8] == Marker);
    assert(multi[10] == Marker);
    const auto linkPos = multiSrc.find("[link]");
    assert(multi[linkPos] == Link);
    const auto fencePos = multiSrc.find("```");
    assert(multi[fencePos] == Fence);
    assert(multi[fencePos + 4] == Code); // untagged fence stays plain Code

    // 2. VS Code syntax highlighter tests across languages
    // [测试组 2] 多语言代码分词高亮：语言名归一、C++/Python/JSON/HTML/CSS 词法分类、UTF-16 偏移对齐与深浅色板。
    {
        assert(normalizeCodeLang("C++") == "cpp");
        assert(normalizeCodeLang("tsx") == "tsx");
        assert(normalizeCodeLang("py") == "python");
        assert(normalizeCodeLang("ps1") == "powershell");
        assert(isMathFenceLang("math"));
        assert(isMathFenceLang("KaTeX"));
        assert(!isMathFenceLang("latex"));
        assert(displayCodeLang("cpp") == L"C++");
        assert(displayCodeLang("ts") == L"TypeScript");

        // C++ highlighting: preprocessor, comments, control vs declaration keywords, types, functions, strings, escapes, numbers
        const std::string cpp = "#include <vector>\n/* multi\nline */\nint main() {\n    if (true) return 42;\n    const char* s = \"hi\\n\";\n}\n";
        const auto cppSpans = tokenizeCode(cpp, "cpp");
        assert(tokenAt(cppSpans, cpp.find("#include")) == CodeToken::Preprocessor);
        assert(tokenAt(cppSpans, cpp.find("<vector>")) == CodeToken::String);
        assert(tokenAt(cppSpans, cpp.find("multi")) == CodeToken::Comment);
        assert(tokenAt(cppSpans, cpp.find("line")) == CodeToken::Comment);
        assert(tokenAt(cppSpans, cpp.find("int ")) == CodeToken::Keyword);
        assert(tokenAt(cppSpans, cpp.find("main")) == CodeToken::Function);
        assert(tokenAt(cppSpans, cpp.find("if ")) == CodeToken::Control);
        assert(tokenAt(cppSpans, cpp.find("true")) == CodeToken::Constant);
        assert(tokenAt(cppSpans, cpp.find("return")) == CodeToken::Control);
        assert(tokenAt(cppSpans, cpp.find("42")) == CodeToken::Number);
        assert(tokenAt(cppSpans, cpp.find("\"hi")) == CodeToken::String);
        assert(tokenAt(cppSpans, cpp.find("\\n")) == CodeToken::Escape);

        // Python highlighting: decorator, def, triple-quoted string, f-string, comment
        const std::string py = "@dataclass\ndef foo(x: int) -> str:\n    # note\n    return f\"val={x}\"\n";
        const auto pySpans = tokenizeCode(py, "python");
        assert(tokenAt(pySpans, py.find("@dataclass")) == CodeToken::Preprocessor);
        assert(tokenAt(pySpans, py.find("def ")) == CodeToken::Keyword);
        assert(tokenAt(pySpans, py.find("foo")) == CodeToken::Function);
        assert(tokenAt(pySpans, py.find("int")) == CodeToken::Type);
        assert(tokenAt(pySpans, py.find("# note")) == CodeToken::Comment);
        assert(tokenAt(pySpans, py.find("return")) == CodeToken::Control);

        // JSON highlighting: property keys as Attribute vs values as String/Number/Constant
        const std::string json = "{\"name\": \"Moying\", \"ver\": 2, \"ok\": true}";
        const auto jsonSpans = tokenizeCode(json, "json");
        assert(tokenAt(jsonSpans, json.find("\"name\"")) == CodeToken::Attribute);
        assert(tokenAt(jsonSpans, json.find("\"Moying\"")) == CodeToken::String);
        assert(tokenAt(jsonSpans, json.find("2")) == CodeToken::Number);
        assert(tokenAt(jsonSpans, json.find("true")) == CodeToken::Constant);

        // HTML & CSS highlighting
        const std::string html = "<div class=\"card\"><!-- c --></div>";
        const auto htmlSpans = tokenizeCode(html, "html");
        assert(tokenAt(htmlSpans, html.find("div")) == CodeToken::Tag);
        assert(tokenAt(htmlSpans, html.find("class")) == CodeToken::Attribute);
        assert(tokenAt(htmlSpans, html.find("\"card\"")) == CodeToken::String);
        assert(tokenAt(htmlSpans, html.find("<!--")) == CodeToken::Comment);

        const std::string css = ".card { color: #ff00aa; margin: 12px; }";
        const auto cssSpans = tokenizeCode(css, "css");
        assert(tokenAt(cssSpans, css.find(".card")) == CodeToken::Tag);
        assert(tokenAt(cssSpans, css.find("color")) == CodeToken::Attribute);
        assert(tokenAt(cssSpans, css.find("#ff00aa")) == CodeToken::Constant);
        assert(tokenAt(cssSpans, css.find("12px")) == CodeToken::Number);

        // UTF-8 -> UTF-16 offset conversion with CJK characters before token
        const std::string cjkCpp = "// 中文注释\nreturn 1;\n";
        const auto u16Spans = tokenizeCodeForUtf16(cjkCpp, "cpp");
        const std::wstring wide = toWide(cjkCpp);
        const size_t retU16 = wide.find(L"return");
        assert(tokenAt(u16Spans, retU16) == CodeToken::Control);

        // VS Code palette Dark+ vs Light+ sanity
        const auto vsDark = vscodeCodePalette(true);
        const auto vsLight = vscodeCodePalette(false);
        assert(luminance(vsDark.bg) < 50);
        assert(luminance(vsLight.bg) > 220);
        assert(vsDark.tokens[static_cast<size_t>(CodeToken::Keyword)] != vsDark.tokens[static_cast<size_t>(CodeToken::Control)]);
        assert(vsLight.tokens[static_cast<size_t>(CodeToken::Keyword)] != vsLight.tokens[static_cast<size_t>(CodeToken::Control)]);
    }

    // 3. Upgraded Markdown source highlighter tests (tagged code, math, tables, quotes, intraword _, nested lists, HR, parens link)
    // [测试组 3] 增强版 Markdown 源码高亮：带语言代码块、公式防斜体误判、货币 $ 防公式误判、表格、嵌套列表与含括号链接。
    {
        const std::string md =
            "```cpp\n"
            "int x = 1;\n"
            "```\n"
            "公式$a_1 + b_2$结束，价格 $5 到 $10。\n"
            "$$\n"
            "\\frac{a}{b}\n"
            "$$\n"
            "| Col1 | Col2 |\n"
            "| --- | :---: |\n"
            "| a | b |\n"
            "- item\n"
            "    - nested\n"
            "foo_bar_baz and [C](https://en.wikipedia.org/wiki/C_(lang))\n"
            "\n---\n";
        const auto st = highlight(md);
        assert(st.size() == md.size());
        assert(st[md.find("int")] == CodeKeyword);
        assert(st[md.find("1;")] == CodeNumber);
        assert(st[md.find("$a_1")] == MathDelim);
        assert(st[md.find("a_1")] == Math);
        assert(st[md.find("_1")] == MathOperator); // underscore inside math must be MathOperator, NOT Italic!
        assert(st[md.find("1 +")] == MathNumber);
        assert(st[md.find("$5")] == Normal); // currency must NOT become Math!
        assert(st[md.find("$$\n\\frac")] == MathDelim);
        assert(st[md.find("\\frac")] == MathCommand);
        assert(st[md.find("{a}")] == MathBracket);
        assert(st[md.find("| ---")] == TablePipe);
        assert(st[md.find("| a")] == TablePipe);
        assert(st[md.find("- nested")] == Marker); // 4-space nested list must NOT become Code!
        assert(st[md.find("bar")] == Normal); // intraword underscore must NOT become Italic!
        assert(st[md.find("(lang))") + 6] == Link); // balanced parens in URL stay Link!
        assert(st[md.find("\n---") + 1] == Marker); // standalone HR highlighted as Marker!

        // Obsidian-style Callout/blockquote with lazy-continuation multi-line $$ (no '>' on interior lines)
        // must keep exact $$ pairing and full LaTeX syntax highlighting in both highlight() and extractMarkdownMath().
        const std::string calloutDoc =
            ">[!tip]\n"
            ">**例 3** 求 $\\displaystyle\\int\\sec x\\,dx$.\n"
            ">\n"
            ">**解**\n"
            ">\n"
            ">$$\n"
            "\\begin{aligned}\n"
            "\\int\\sec x\\,dx\n"
            "&=\\int\\frac{\\sec x(\\sec x+\\tan x)}{\\sec x+\\tan x}\\,dx\\\\\n"
            "&=\\ln|\\sec x+\\tan x|+2x+C. % note\n"
            "\\end{aligned}\n"
            ">$$\n"
            ">\n"
            ">**例 4** 求 $\\displaystyle\\int\\csc x\\,dx$.\n"
            ">\n"
            ">**解**\n"
            ">\n"
            ">$$\n"
            "\\begin{aligned}\n"
            "\\int\\csc x\\,dx &= \\ln|\\csc x-\\cot x|+C.\n"
            "\\end{aligned}\n"
            "$$\n";
        const auto cst = highlight(calloutDoc);
        assert(cst.size() == calloutDoc.size());
        assert(cst[calloutDoc.find("[!tip]")] == Heading);
        assert(cst[calloutDoc.find("\\displaystyle")] == MathKeyword);
        assert(cst[calloutDoc.find("\\int\\sec")] == MathCommand);
        assert(cst[calloutDoc.find("\\,dx")] == MathEscape);
        assert(cst[calloutDoc.find(">$$") + 1] == MathDelim);
        assert(cst[calloutDoc.find("\\begin{aligned}")] == MathKeyword);
        assert(cst[calloutDoc.find("{aligned}")] == MathBracket);
        assert(cst[calloutDoc.find("aligned}")] == MathEnv);
        assert(cst[calloutDoc.find("&=\\int")] == MathOperator);
        assert(cst[calloutDoc.find("\\frac")] == MathCommand);
        assert(cst[calloutDoc.find("\\\\\n")] == MathEscape);
        assert(cst[calloutDoc.find("2x")] == MathNumber);
        assert(cst[calloutDoc.find("2x") + 1] == Math); // 'x' after '2' must stay Math, NOT swallowed as numeric suffix!
        assert(cst[calloutDoc.find("% note")] == MathComment);
        assert(cst[calloutDoc.find("\\end{aligned}")] == MathKeyword);
        assert(cst[calloutDoc.find("**例 4**")] == Strong); // must NOT be swallowed as math!
        assert(cst[calloutDoc.find("**解**\n>\n>$$\n\\begin{aligned}\n\\int\\csc")] == Strong);
        assert(cst[calloutDoc.find("\\csc x-")] == MathCommand);

        // Edge cases: top-level math starting with `> 0`, single-line `$$a$$ and $$b$$`,
        // `$$a$$ trailing` before another block, `\\$$` closing, and unclosed `>$$` stopped by blank line.
        const std::string edgeMath =
            "$$\n"
            "x + y\n"
            "> 0\n"
            "$$\n\n"
            "$$a$$ and $$b$$\n"
            "$$c$$ trailing\n"
            "$$\n"
            "d\\\\$$\n\n"
            "> $$\n"
            "> unclosed\n\n"
            "$$\n"
            "E = mc^2\n"
            "$$\n";
        const auto est = highlight(edgeMath);
        assert(est[edgeMath.find("> 0")] == MathOperator); // NOT Quote!
        assert(est[edgeMath.find(" and ")] == Normal);
        assert(est[edgeMath.find("trailing")] == Normal);
        assert(est[edgeMath.find("\\\\$$")] == MathEscape);
        assert(est[edgeMath.find("\\\\$$") + 2] == MathDelim);
        assert(est[edgeMath.find("E = mc^2")] == Math);
        assert(est[edgeMath.find("= mc^2")] == MathOperator);
    }

    // 4. LaTeX Math preprocessor & AST parser tests
    // [测试组 4] LaTeX 数学公式预处理提取（含引用块内块级公式与货币/代码排除）及 AST 解析容错。
    {
        const std::string doc =
            "中文$E=mc^2$无空格，价格 $5 和 $10 不是公式，代码 `$x$` 不处理，后续公式 $y+1$ 正常。\n\n"
            "$$\n"
            "\\int_{0}^{\\infty} e^{-x^2}\\,dx = \\frac{\\sqrt{\\pi}}{2}\n"
            "$$\n\n"
            "> $$\n"
            "> \\begin{pmatrix} 1 & 2 \\\\ 3 & 4 \\end{pmatrix}\n"
            "> $$\n";
        const auto pre = extractMarkdownMath(doc);
        assert(pre.items.size() == 4);
        assert(!pre.items[0].display && pre.items[0].latex == "E=mc^2");
        assert(!pre.items[1].display && pre.items[1].latex == "y+1");
        assert(pre.items[2].display && pre.items[2].latex.find("\\frac{\\sqrt{\\pi}}{2}") != std::string::npos);
        assert(pre.items[3].display && pre.items[3].latex.find("\\begin{pmatrix}") != std::string::npos);
        assert(pre.markdown.find("$5") != std::string::npos);
        assert(pre.markdown.find("$10") != std::string::npos);
        assert(pre.markdown.find("`$x$`") != std::string::npos);

        // Obsidian Callout/blockquote lazy-continuation display math extraction (both `>$$` and `$$` closers)
        const std::string calloutExtract =
            ">[!tip]\n"
            ">**例 3** 求 $\\displaystyle\\int\\sec x\\,dx$.\n"
            ">\n"
            ">$$\n"
            "\\begin{aligned}\n"
            "\\int\\sec x\\,dx &= \\ln|\\sec x+\\tan x|+C.\n"
            "\\end{aligned}\n"
            ">$$\n"
            ">\n"
            ">**例 4** 求 $\\displaystyle\\int\\csc x\\,dx$.\n"
            ">\n"
            ">$$\n"
            "\\begin{aligned}\n"
            "\\int\\csc x\\,dx &= \\ln|\\csc x-\\cot x|+C.\n"
            "\\end{aligned}\n"
            "$$\n";
        const auto cpre = extractMarkdownMath(calloutExtract);
        assert(cpre.items.size() == 4);
        assert(!cpre.items[0].display && cpre.items[0].latex == "\\displaystyle\\int\\sec x\\,dx");
        assert(cpre.items[1].display && cpre.items[1].latex.find("\\sec x+\\tan x") != std::string::npos);
        assert(!cpre.items[2].display && cpre.items[2].latex == "\\displaystyle\\int\\csc x\\,dx");
        assert(cpre.items[3].display && cpre.items[3].latex.find("\\csc x-\\cot x") != std::string::npos);
        assert(cpre.markdown.find(">**例 4**") != std::string::npos);
        assert(cpre.markdown.find(">```__moying_math_block__\n>1\n>```") != std::string::npos);
        assert(cpre.markdown.find(">```__moying_math_block__\n>3\n>```") != std::string::npos);

        // Edge extraction checks: `> 0` inside top-level `$$`, `$$a$$ and $$b$$`, `\\$$`, unclosed `>$$`
        const std::string edgeExtract =
            "$$\nx\n> 0\n$$\n\n"
            "$$a$$ and $$b$$\n"
            "$$c$$ text\n"
            "$$\nd\\\\$$\n\n"
            "> $$\n"
            "> still typing\n\n"
            "$$\nE = mc^2\n$$\n";
        const auto epre = extractMarkdownMath(edgeExtract);
        assert(epre.items.size() == 6);
        assert(epre.items[0].display && epre.items[0].latex == "x\n> 0");
        assert(epre.items[1].display && epre.items[1].latex == "a");
        assert(epre.items[2].display && epre.items[2].latex == "b");
        assert(epre.items[3].display && epre.items[3].latex == "c");
        assert(epre.items[4].display && epre.items[4].latex == "d\\\\");
        assert(epre.items[5].display && epre.items[5].latex == "E = mc^2");
        assert(epre.markdown.find(" and ") != std::string::npos);
        assert(epre.markdown.find(" text") != std::string::npos);

        // AST structural checks
        const auto fracAst = parseLatexMath(L"\\frac{a+b}{c}");
        assert(fracAst.kind == MathNodeKind::Frac && fracAst.hasBar && fracAst.children.size() == 2);

        // Single-token unbraced arguments: `\frac13\cos^3 x`, `x^12`, `\sqrt2x` (regression for 例 5)
        const auto ex5Ast = parseLatexMath(L"-\\cos x + \\frac13\\cos^3 x + C.");
        assert(ex5Ast.kind == MathNodeKind::Row);
        bool sawOneThird = false;
        bool sawCosCubed = false;
        for (const auto& ch : ex5Ast.children) {
            if (ch.kind == MathNodeKind::Frac && ch.children.size() == 2 &&
                ch.children[0].kind == MathNodeKind::Text && ch.children[0].text == L"1" &&
                ch.children[1].kind == MathNodeKind::Text && ch.children[1].text == L"3") {
                sawOneThird = true;
            }
            if (ch.kind == MathNodeKind::Scripts && ch.children.size() == 3 &&
                ch.children[0].kind == MathNodeKind::Text && ch.children[0].text == L"cos" &&
                ch.children[2].kind == MathNodeKind::Text && ch.children[2].text == L"3") {
                sawCosCubed = true;
            }
        }
        assert(sawOneThird && sawCosCubed);

        const auto supTwoDigits = parseLatexMath(L"x^12");
        assert(supTwoDigits.kind == MathNodeKind::Row && supTwoDigits.children.size() == 2);
        assert(supTwoDigits.children[0].kind == MathNodeKind::Scripts &&
               supTwoDigits.children[0].children[2].text == L"1");
        assert(supTwoDigits.children[1].kind == MathNodeKind::Text && supTwoDigits.children[1].text == L"2");

        const auto sqrtUnbraced = parseLatexMath(L"\\sqrt2x");
        assert(sqrtUnbraced.kind == MathNodeKind::Row && sqrtUnbraced.children.size() == 2);
        assert(sqrtUnbraced.children[0].kind == MathNodeKind::Sqrt &&
               sqrtUnbraced.children[0].children[0].text == L"2");

        // `\rightarrow` / `\rightleftharpoons` inside `\left(...\right)` must NOT prematurely close `\left`
        const auto arrowDelim = parseLatexMath(L"\\left( x \\rightarrow y \\right)");
        assert(arrowDelim.kind == MathNodeKind::Delimited && arrowDelim.leftDelim == L"(" && arrowDelim.rightDelim == L")");
        assert(arrowDelim.children.size() == 1 && arrowDelim.children[0].kind == MathNodeKind::Row &&
               arrowDelim.children[0].children.size() == 3);
        assert(arrowDelim.children[0].children[1].text == L"\u2192");

        // `\displaystyle` propagation & `\alpha*x` star boundary & `%` comment skipping
        const auto dispAst = parseLatexMath(L"\\displaystyle\\int\\cot x\\,dx % trailing comment");
        assert(dispAst.kind == MathNodeKind::Row && dispAst.displayOverride == 1);
        assert(dispAst.children.size() >= 4);

        const auto mulAst = parseLatexMath(L"\\alpha*x");
        assert(mulAst.kind == MathNodeKind::Row && mulAst.children.size() == 3);
        assert(mulAst.children[0].text == L"\u03B1" && mulAst.children[1].text == L"\u2217" && mulAst.children[2].text == L"x");

        // Top-level `\\` line breaks with optional `[4pt]` and trailing `\\`
        const auto multiLineAst = parseLatexMath(L"a = 1 \\\\[4pt] b = 2 \\\\ c = 3 \\\\");
        assert(multiLineAst.kind == MathNodeKind::Matrix && multiLineAst.rows.size() == 3);

        const auto sqrtAst = parseLatexMath(L"\\sqrt[3]{x^2 + 1}");
        assert(sqrtAst.kind == MathNodeKind::Sqrt && sqrtAst.children.size() == 2);

        const auto matAst = parseLatexMath(L"\\begin{pmatrix} a & b \\\\ c & d \\end{pmatrix}");
        assert(matAst.kind == MathNodeKind::Matrix && matAst.rows.size() == 2 && matAst.rows[0].size() == 2);
        assert(matAst.leftDelim == L"(" && matAst.rightDelim == L")");

        const auto casesAst = parseLatexMath(L"\\begin{cases} x & x \\ge 0 \\\\ -x & x < 0 \\end{cases}");
        assert(casesAst.kind == MathNodeKind::Matrix && casesAst.isCases && casesAst.rows.size() == 2);

        const auto sumAst = parseLatexMath(L"\\sum_{i=1}^{n} i^2");
        assert(sumAst.kind == MathNodeKind::Row && !sumAst.children.empty());
        assert(sumAst.children[0].kind == MathNodeKind::Scripts);

        // Malformed / unbalanced LaTeX must never crash or hang
        const auto malformed = parseLatexMath(L"\\frac{a}{\\sqrt{\\left( \\begin{matrix} 1 & \\unknowncmd {{{");
        (void)malformed;
    }

    // 5. System default font & Legacy Markdown to RTF tests
    // [测试组 5] 系统默认字体/区域探测与传统 Markdown -> RTF 渲染器校验（字体表、加粗、高亮、表格及空输入）。
    const std::wstring sysFont = readSystemDefaultFontFamily();
    assert(!sysFont.empty());
    const std::wstring sysLocale = readSystemDefaultLocaleName();
    assert(!sysLocale.empty());
    {
        std::string sysFontRtf;
        for (wchar_t ch : sysFont) {
            const unsigned cp = static_cast<unsigned>(ch);
            if (cp < 0x80) {
                if (cp >= 32) sysFontRtf.push_back(static_cast<char>(cp));
            } else {
                const int signedUnit = cp > 32767 ? static_cast<int>(cp) - 65536 : static_cast<int>(cp);
                sysFontRtf += "\\u" + std::to_string(signedUnit) + '?';
            }
        }
        const PreviewColors palette{0x00111111, 0x00222222, 0x00333333, 0x00444444, 0x00555555, 0x00666666};
        const auto rtf = renderMarkdown("# Title\n\nHello **world** &amp; `code`\n\n| A | B |\n|---|---|\n| 1 | 2 |\n", palette, 9000);
        assert(rtf.rfind("{\\rtf1", 0) == 0);
        assert(rtf.find("{\\f0\\fnil\\fcharset1 " + sysFontRtf + ";}") != std::string::npos);
        assert(rtf.find("{\\f1\\fnil\\fcharset1 " + sysFontRtf + ";}") != std::string::npos);
        assert(rtf.find("Cascadia Mono") == std::string::npos);
        assert(rtf.find("JetBrains Mono") == std::string::npos);
        assert(rtf.find("Title") != std::string::npos);
        assert(rtf.find("\\b ") != std::string::npos);
        assert(rtf.find("\\highlight4\\cf6 ") != std::string::npos);
        assert(rtf.find("\\trowd") != std::string::npos);
        assert(rtf.find("\\u38?") != std::string::npos || rtf.find('&') != std::string::npos);

        const auto emptyRtf = renderMarkdown("", palette, 9000);
        assert(emptyRtf.rfind("{\\rtf1", 0) == 0);

        // Strict Markdown line breaks + Obsidian-style extra blank lines (k >= 2 blank lines -> k - 1 extra blank lines)
        const auto softRtf = renderMarkdown("Line 1\nLine 2\n", palette, 9000);
        assert(softRtf.find("Line 1 Line 2") != std::string::npos);
        assert(softRtf.find("Line 1\\line Line 2") == std::string::npos);
        const auto hardRtf = renderMarkdown("Line 1  \nLine 2\n", palette, 9000);
        assert(hardRtf.find("Line 1\\line Line 2") != std::string::npos);

        // preserveExtraBlankLines: 0 or 1 blank line produces no spacer; 2 -> 1 extra; 3 -> 2 extra
        assert(preserveExtraBlankLines("A\nB\n").find(kBlankSpacerFenceLang) == std::string::npos);
        assert(preserveExtraBlankLines("A\n\nB\n").find(kBlankSpacerFenceLang) == std::string::npos);
        assert(preserveExtraBlankLines("\n\n\nA\n\n\n").find(kBlankSpacerFenceLang) == std::string::npos);

        const std::string sp1 = preserveExtraBlankLines("A\n\n\nB\n");
        assert(sp1.find("```__moying_blank_spacer__\n1\n```") != std::string::npos);
        const std::string spShot = preserveExtraBlankLines("测试\n\n测试\n\n\n\n测试");
        assert(spShot.find("```__moying_blank_spacer__\n2\n```") != std::string::npos);
        assert(spShot.find("```__moying_blank_spacer__\n1\n```") == std::string::npos);
        const std::string spCrlfWs = preserveExtraBlankLines("A\r\n   \r\n\t\r\nB\r\n");
        assert(spCrlfWs.find("```__moying_blank_spacer__\n1\n```") != std::string::npos);

        // Fenced code blocks (``` / ~~~ / inside list), display math, and indented code blocks stay untouched inside
        assert(preserveExtraBlankLines("```cpp\nint a;\n\n\nint b;\n```\n").find(kBlankSpacerFenceLang) == std::string::npos);
        assert(preserveExtraBlankLines("~~~text\na\n\n\nb\n~~~\n").find(kBlankSpacerFenceLang) == std::string::npos);
        assert(preserveExtraBlankLines("- item\n\n  ```cpp\n  a\n\n\n  b\n  ```\n").find(kBlankSpacerFenceLang) == std::string::npos);
        assert(preserveExtraBlankLines("    code1\n\n\n    code2\n").find(kBlankSpacerFenceLang) == std::string::npos);
        const auto mathThenBlank = extractMarkdownMath("$$\na = 1\n\n\nb = 2\n$$\n\n\nAfter\n");
        const std::string mathSpaced = preserveExtraBlankLines(mathThenBlank.markdown);
        assert(mathSpaced.find("```__moying_blank_spacer__\n1\n```") != std::string::npos);
        assert(mathThenBlank.items.size() == 1 && mathThenBlank.items[0].latex.find("a = 1\n\n\nb = 2") != std::string::npos);

        // Blockquotes & Callouts keep spacer inside the same '>' container; single empty '>' adds no spacer
        assert(preserveExtraBlankLines("> a\n>\n> b\n").find(kBlankSpacerFenceLang) == std::string::npos);
        const std::string quoteSp = preserveExtraBlankLines("> a\n>\n>\n> b\n");
        assert(quoteSp.find("> ```__moying_blank_spacer__\n> 1\n> ```") != std::string::npos);
        const std::string calloutSp = preserveExtraBlankLines("> [!NOTE]\n>\n>\n> body\n");
        assert(calloutSp.find("> ```__moying_blank_spacer__\n> 1\n> ```") != std::string::npos);

        // Lists indent the spacer to list content column so numbering & continuation stay intact
        const std::string olSp = preserveExtraBlankLines("1. First\n\n\n1. Second\n");
        assert(olSp.find("   ```__moying_blank_spacer__\n   1\n   ```") != std::string::npos);
        const auto olRtf = renderMarkdown("1. First\n\n\n1. Second\n", palette, 9000);
        assert(olRtf.find("1.") != std::string::npos && olRtf.find("2.") != std::string::npos);
        const std::string ulContSp = preserveExtraBlankLines("- First\n\n\n  Second\n");
        assert(ulContSp.find("  ```__moying_blank_spacer__\n  1\n  ```") != std::string::npos);
    }

    // 6. Material You palette generation tests
    // [测试组 6] Material You 动态色板：明暗层次对比度、全部预设种子色及低彩度灰种子回退蓝色相校验。
    const auto lightP = buildMaterialPalette(RGB(26, 115, 232), false);
    assert(!lightP.dark);
    assert(luminance(lightP.cardBg) > luminance(lightP.canvasBg));
    assert(luminance(lightP.cardBg) > 240);
    assert(lightP.tabActiveBg == lightP.cardBg);
    assert(luminance(lightP.tabActiveBg) > luminance(lightP.tabBarBg));
    assert(luminance(lightP.onSurface) < 65);
    assert(luminance(lightP.primaryContainer) > 190);
    assert(luminance(lightP.onPrimaryContainer) < 85);

    const auto darkP = buildMaterialPalette(RGB(26, 115, 232), true);
    assert(darkP.dark);
    assert(luminance(darkP.cardBg) > luminance(darkP.canvasBg));
    assert(luminance(darkP.canvasBg) < 40);
    assert(darkP.tabActiveBg == darkP.cardBg);
    assert(luminance(darkP.tabActiveBg) > luminance(darkP.tabBarBg));
    assert(luminance(darkP.tabBarBg) < luminance(darkP.canvasBg));
    assert(luminance(darkP.onSurface) > 210);
    assert(luminance(darkP.primary) > 140);
    assert(luminance(darkP.onPrimary) < 70);

    const auto isNeutralGray = [](COLORREF c) {
        return GetRValue(c) == GetGValue(c) && GetGValue(c) == GetBValue(c);
    };
    const auto& presets = accentPresets();
    assert(presets.size() == kAccentPresetCount);
    for (size_t i = 1; i < presets.size(); ++i) {
        const auto pLight = buildMaterialPalette(presets[i].seed, false);
        const auto pDark = buildMaterialPalette(presets[i].seed, true);
        assert(pLight.primary != pLight.surface);
        assert(pDark.primary != pDark.surface);
        // Dark mode base surfaces, cards, tracks, outlines & text stay strictly pure neutral gray
        assert(isNeutralGray(pDark.surface));
        assert(isNeutralGray(pDark.surfaceContainerLowest));
        assert(isNeutralGray(pDark.surfaceContainerLow));
        assert(isNeutralGray(pDark.surfaceContainer));
        assert(isNeutralGray(pDark.surfaceContainerHigh));
        assert(isNeutralGray(pDark.surfaceContainerHighest));
        assert(isNeutralGray(pDark.canvasBg));
        assert(isNeutralGray(pDark.cardBg));
        assert(isNeutralGray(pDark.toolbarBg));
        assert(isNeutralGray(pDark.tabBarBg));
        assert(isNeutralGray(pDark.codeSurface));
        assert(isNeutralGray(pDark.caretLine));
        assert(isNeutralGray(pDark.outline));
        assert(isNeutralGray(pDark.outlineVariant));
        assert(isNeutralGray(pDark.onSurface));
        assert(isNeutralGray(pDark.onSurfaceVariant));
        // Interactive accent roles retain the selected theme color
        assert(!isNeutralGray(pDark.primary));
        assert(!isNeutralGray(pDark.primaryContainer));
        assert(!isNeutralGray(pDark.secondaryContainer));
    }

    const auto grayP = buildMaterialPalette(RGB(128, 128, 128), false);
    assert(GetBValue(grayP.primary) > GetRValue(grayP.primary));

    // 8. Apple continuous corner geometry & concentricity invariants
    // [测试组 8] Apple 连续圆角几何不变量：嵌套同心圆角半径公式、60% 平滑过渡圆心一致、胶囊退化与选择性圆角路径。
    {
        using namespace moying::apple;
        auto approxEq = [](float a, float b, float eps = 1e-3f) { return std::abs(a - b) <= eps; };

        // Concentricity formulas across all UI containers
        assert(approxEq(concentricRadius(kToolbarRadiusDp, static_cast<float>(kFormatBarPadDp)), 6.0f));
        assert(approxEq(concentricRadius(kRailIslandRadiusDp, static_cast<float>(kRailIslandPadDp)), 8.0f));
        assert(approxEq(kIconBadgeRadiusDp, kButtonRadiusDp));
        assert(approxEq(kNavItemRadiusDp, kButtonRadiusDp));
        assert(approxEq(concentricRadius(kWorkspaceCardRadiusDp, static_cast<float>(kCardHeaderPadDp)), 6.0f));
        assert(approxEq(concentricRadius(kSettingsCardRadiusDp, static_cast<float>(kSettingsRowInsetDp)), 8.0f));
        assert(approxEq(concentricRadius(kDropdownCardRadiusDp, static_cast<float>(kDropdownCardPadDp)), 10.0f));
        assert(approxEq(concentricRadius(kTabRadiusDp, static_cast<float>(kTabInsetPadDp)), kButtonRadiusDp));
        assert(approxEq(concentricRadius(kTabCompactRadiusDp, static_cast<float>(kTabCompactInsetPadDp)), kButtonCompactRadiusDp));
        assert(approxEq(concentricRadius(kTabRadiusDp, static_cast<float>(kTabClosePadDp), kMinControlRadiusDp), 4.0f));
        assert(approxEq(concentricRadius(kButtonRadiusDp, static_cast<float>(kTabClosePadDp - kTabInsetPadDp), kMinControlRadiusDp), 4.0f));
        assert(approxEq(concentricRadius(kTabCompactRadiusDp, static_cast<float>(kTabCompactClosePadDp), kMinControlRadiusDp), 3.0f));
        assert(approxEq(concentricRadius(kSegmentedRadiusDp, static_cast<float>(kSegmentedPadDp)), 6.0f));
        assert(approxEq(concentricRadius(kSegmentedCompactRadiusDp, static_cast<float>(kSegmentedCompactPadDp)), 6.0f));
        assert(approxEq(concentricRadius(kPreviewCardRadiusDp, kCodeHeaderPadDp, kMinControlRadiusDp), 6.0f));
        const float q2 = concentricRadius(kPreviewCardRadiusDp, kQuoteInnerPadDp, kMinNestedRadiusDp);
        assert(approxEq(q2, 6.0f));
        const float q3 = concentricRadius(q2, kQuoteInnerPadDp, kMinNestedRadiusDp);
        assert(approxEq(q3, kMinNestedRadiusDp)); // floors cleanly at 4dp

        // Full continuous corner (60% smoothing) preserves exact arc center at (r, r)
        const CornerSpec outer = computeCornerSpec(14.0f, 100.0f, 100.0f);
        assert(outer.active && outer.hasTransition);
        assert(approxEq(outer.radius, 14.0f));
        assert(approxEq(outer.reach, 14.0f * (1.0f + kCornerSmoothing)));
        const float outerDx = outer.segs[0].end.x - outer.radius;
        const float outerDy = outer.segs[0].end.y - outer.radius;
        assert(approxEq(std::hypot(outerDx, outerDy), outer.radius, 1e-2f));
        assert(approxEq(outer.segs[1].end.x, outer.segs[0].end.y));
        assert(approxEq(outer.segs[1].end.y, outer.segs[0].end.x));
        assert(approxEq(outer.segs[2].end.x, 0.0f) && approxEq(outer.segs[2].end.y, outer.reach));

        // Inner concentric corner inset by 6dp shares the EXACT same circular arc center (14, 14)
        const float pad = 6.0f;
        const CornerSpec inner = computeCornerSpec(concentricRadius(14.0f, pad), 94.0f, 94.0f);
        assert(inner.active && approxEq(inner.radius, 8.0f));
        const float innerWorldX = pad + inner.segs[0].end.x;
        const float innerWorldY = pad + inner.segs[0].end.y;
        assert(approxEq(std::hypot(innerWorldX - 14.0f, innerWorldY - 14.0f), 8.0f, 1e-2f));

        // Full capsule gracefully degrades to pure circular arc without transition Beziers
        const CornerSpec cap = computeCornerSpec(14.0f, 14.0f, 14.0f);
        assert(cap.active && !cap.hasTransition);
        assert(approxEq(cap.reach, 14.0f));
        assert(approxEq(cap.segs[0].end.x, 14.0f) && approxEq(cap.segs[0].end.y, 0.0f));
        assert(approxEq(cap.segs[1].end.x, 0.0f) && approxEq(cap.segs[1].end.y, 14.0f));

        // Selective top-only corners emit exact 6 cubics (3 per rounded corner) and close cleanly
        int begins = 0, cubics = 0, closes = 0;
        emitContinuousRoundRect(
            0.0f, 0.0f, 200.0f, 32.0f, 12.0f,
            true, true, false, false,
            [&](Point2F) { ++begins; },
            [&](Point2F) {},
            [&](Point2F, Point2F, Point2F) { ++cubics; },
            [&]() { ++closes; });
        assert(begins == 1 && cubics == 6 && closes == 1);

        // Asymmetric per-corner radii (Android 16 slider active segment: 10dp left, 3dp right) emit 12 cubics cleanly
        int asymBegins = 0, asymCubics = 0, asymCloses = 0;
        emitContinuousRoundRectRadii(
            0.0f, 0.0f, 140.0f, 32.0f,
            10.0f, 3.0f, 3.0f, 10.0f,
            [&](Point2F) { ++asymBegins; },
            [&](Point2F) {},
            [&](Point2F, Point2F, Point2F) { ++asymCubics; },
            [&]() { ++asymCloses; });
        assert(asymBegins == 1 && asymCubics == 12 && asymCloses == 1);
    }

    // 7. Document read/write tests
    // [测试组 7] 文档原子读写往返校验：UTF-8 BOM 保留与非法字节序列拦截。
    const auto temp = std::filesystem::temp_directory_path() / "moying-core-test.md";
    Document original{"你好\n\n# 标题\n", true};
    std::wstring error;
    assert(writeDocument(temp.wstring(), original, error));
    Document loaded;
    assert(readDocument(temp.wstring(), loaded, error));
    assert(loaded.utf8 == original.utf8);
    assert(loaded.bom);

    Document invalid{"\xff\xfe", false};
    assert(!writeDocument(temp.wstring(), invalid, error));
    std::filesystem::remove(temp);

    // 9. Multi-tab layout, overflow scrolling, drag reorder, and path deduplication tests
    // [测试组 9] 多标签栏核心逻辑：自然排版、等比压缩、溢出滚动、命中测试、拖拽滞回、关闭切焦、路径归一与重名消歧。
    {
        TabBarMetrics m{};
        m.bounds = RECT{100, 12, 700, 46}; // 600px available width
        m.tabGap = 6;
        m.minTabWidth = 120;
        m.maxTabWidth = 210;
        m.newBtnSize = 34;
        m.scrollBtnWidth = 26;
        m.scrollBtnGap = 4;
        m.closeBtnSize = 20;
        m.closeRightPad = 7;

        // Natural widths fit cleanly without shrinking or overflow
        const auto fit = computeTabBarLayout(m, {140, 180}, 0);
        assert(!fit.overflowing);
        assert(fit.tabs.size() == 2);
        assert(fit.tabs[0].width == 140);
        assert(fit.tabs[1].width == 180);
        assert(fit.tabs[0].rect.left == 100 && fit.tabs[0].rect.right == 240);
        assert(fit.tabs[1].rect.left == 246 && fit.tabs[1].rect.right == 426);
        assert(fit.newBtnRect.left == 432 && fit.newBtnRect.right == 466);
        assert(fit.scrollLeftRect.right == fit.scrollLeftRect.left);
        assert(fit.maxScrollX == 0);

        // Hit testing tab body, close button, '+' button, and trailing caption gap
        assert(hitTestTabBarLayout(fit, 120, 28) == (TabHit{TabHitPart::TabBody, 0}));
        assert(hitTestTabBarLayout(fit, fit.tabs[0].closeRect.left + 4, 28) == (TabHit{TabHitPart::TabClose, 0}));
        assert(hitTestTabBarLayout(fit, 260, 28) == (TabHit{TabHitPart::TabBody, 1}));
        assert(hitTestTabBarLayout(fit, fit.newBtnRect.left + 10, 28) == (TabHit{TabHitPart::NewTabButton, -1}));
        assert(hitTestTabBarLayout(fit, 650, 28) == (TabHit{TabHitPart::None, -1}));

        // Proportional shrink before overflow (4 tabs * 180 natural = 738 > 560, but 4 * 120 + 18 = 498 <= 560)
        const auto shrunk = computeTabBarLayout(m, {140, 200, 180, 200}, 0);
        assert(!shrunk.overflowing);
        assert(shrunk.tabs.size() == 4);
        assert(shrunk.newBtnRect.right <= m.bounds.right);
        for (const auto& slot : shrunk.tabs) {
            assert(slot.width >= m.minTabWidth);
        }

        // Overflow mode activates scroll buttons and clamps scrollX (6 tabs * 120 + 30 = 750 > 560)
        const auto over = computeTabBarLayout(m, {160, 160, 160, 160, 160, 160}, 99999);
        assert(over.overflowing);
        assert(over.scrollLeftRect.right > over.scrollLeftRect.left);
        assert(over.scrollRightRect.right > over.scrollRightRect.left);
        assert(over.newBtnRect.right == m.bounds.right);
        assert(over.maxScrollX > 0);
        assert(over.scrollX == over.maxScrollX);
        assert(hitTestTabBarLayout(over, over.scrollLeftRect.left + 5, 28) == (TabHit{TabHitPart::ScrollLeftButton, -1}));
        assert(hitTestTabBarLayout(over, over.scrollRightRect.left + 5, 28) == (TabHit{TabHitPart::ScrollRightButton, -1}));

        // Ensure hidden leftmost tab scrolls cleanly back into view
        const int backToFirst = ensureTabVisibleScrollX(over, 0);
        assert(backToFirst == 0);
        const auto atStart = computeTabBarLayout(m, {160, 160, 160, 160, 160, 160}, 0);
        assert(ensureTabVisibleScrollX(atStart, 5) == atStart.maxScrollX);

        // Drag reorder hysteresis check across uneven tab widths
        assert(computeTabDragTargetIndex(fit, 0, (fit.tabs[1].rect.left + fit.tabs[1].rect.right) / 2 + 1) == 1);
        assert(computeTabDragTargetIndex(fit, 0, (fit.tabs[1].rect.left + fit.tabs[1].rect.right) / 2 - 1) == 0);
        assert(computeTabDragTargetIndex(fit, 1, (fit.tabs[0].rect.left + fit.tabs[0].rect.right) / 2 - 1) == 0);

        // Next active tab index after close
        assert(nextActiveTabAfterClose(3, 1, 0) == 0); // closed left of active
        assert(nextActiveTabAfterClose(3, 1, 2) == 1); // closed right of active
        assert(nextActiveTabAfterClose(3, 1, 1) == 1); // closed active middle -> right neighbor slides into index 1
        assert(nextActiveTabAfterClose(3, 2, 2) == 1); // closed active rightmost -> selects left neighbor
        assert(nextActiveTabAfterClose(1, 0, 0) == 0); // last tab resets to 0

        // Windows path canonicalization (case & slash insensitive)
        assert(canonicalFilePathKey(L"C:/Docs/Sub/../Readme.MD") == canonicalFilePathKey(L"c:\\docs\\readme.md"));
        assert(fileBaseName(L"C:\\Users\\demo\\notes.md") == L"notes.md");

        // Untitled sequential allocation fills lowest unused gap
        assert(allocateUntitledTabName({}) == L"\u672A\u547D\u540D.md");
        assert(allocateUntitledTabName({L"\u672A\u547D\u540D.md"}) == L"\u672A\u547D\u540D 2.md");
        assert(allocateUntitledTabName({L"\u672A\u547D\u540D.md", L"\u672A\u547D\u540D 3.md"}) == L"\u672A\u547D\u540D 2.md");

        // Duplicate filename disambiguation uses parent folder
        const auto labels = buildTabDisplayLabels(
            {L"C:\\repo\\docs\\README.md", L"C:\\repo\\api\\README.md", L"C:\\repo\\CHANGELOG.md", L""},
            {L"", L"", L"", L"\u672A\u547D\u540D.md"});
        assert(labels.size() == 4);
        assert(labels[0] == L"docs/README.md");
        assert(labels[1] == L"api/README.md");
        assert(labels[2] == L"CHANGELOG.md");
        assert(labels[3] == L"\u672A\u547D\u540D.md");

        // Browser-style leading dropdown button ('v') and independent '+' button gap
        TabBarMetrics bm = m;
        bm.bounds = RECT{8, 7, 608, 41};
        bm.dropdownBtnSize = 28;
        bm.dropdownBtnGap = 11;
        bm.tabGap = 2;
        bm.newBtnSize = 28;
        bm.newBtnGap = 10;
        const auto browserFit = computeTabBarLayout(bm, {200, 200}, 0);
        assert(!browserFit.overflowing);
        assert(browserFit.dropdownBtnRect.left == 8 && browserFit.dropdownBtnRect.right == 36);
        assert(browserFit.dropdownBtnRect.top == 10 && browserFit.dropdownBtnRect.bottom == 38);
        assert(browserFit.tabs[0].rect.left == 47 && browserFit.tabs[0].rect.right == 247);
        assert(browserFit.tabs[1].rect.left == 249 && browserFit.tabs[1].rect.right == 449);
        assert(browserFit.newBtnRect.left == 459 && browserFit.newBtnRect.right == 487);
        assert(browserFit.newBtnRect.top == 10 && browserFit.newBtnRect.bottom == 38);
        assert(browserFit.stripRect.left == 8 && browserFit.stripRect.right == 487);
        assert(hitTestTabBarLayout(browserFit, 20, 24) == (TabHit{TabHitPart::DropdownButton, -1}));
        assert(hitTestTabBarLayout(browserFit, 100, 24) == (TabHit{TabHitPart::TabBody, 0}));
        assert(hitTestTabBarLayout(browserFit, 470, 24) == (TabHit{TabHitPart::NewTabButton, -1}));

        // Uniform top/bottom/left/right top-bar spacing (buttonTopInset = 0, contentBottomInset = gap)
        TabBarMetrics um = m;
        const int g = 8;
        const int btnSz = 28;
        const int footReach = 8;
        um.bounds = RECT{g, g, 608, g + btnSz + g}; // top=8, bottom=44
        um.dropdownBtnSize = btnSz;
        um.dropdownBtnGap = g + footReach;
        um.tabGap = g;
        um.newBtnSize = btnSz;
        um.newBtnGap = g + footReach;
        um.buttonTopInset = 0;
        um.contentBottomInset = g;
        const auto uniFit = computeTabBarLayout(um, {200}, 0);
        assert(!uniFit.overflowing);
        // Top gap == bottom gap == left gap == foot-to-button gap == g (8px)
        assert(uniFit.dropdownBtnRect.left == g);
        assert(uniFit.dropdownBtnRect.top == g);
        assert(um.bounds.bottom - uniFit.dropdownBtnRect.bottom == g);
        assert((uniFit.tabs[0].rect.left - footReach) - uniFit.dropdownBtnRect.right == g);
        assert(uniFit.tabs[0].rect.top == g);
        assert(uniFit.newBtnRect.left - (uniFit.tabs[0].rect.right + footReach) == g);
        assert(uniFit.newBtnRect.top == g);
        assert(um.bounds.bottom - uniFit.newBtnRect.bottom == g);
        // Tab close button centered in [g, g + btnSz], dead level with dropdown & '+' buttons
        const int btnCenterY = (uniFit.dropdownBtnRect.top + uniFit.dropdownBtnRect.bottom) / 2;
        const int closeCenterY = (uniFit.tabs[0].closeRect.top + uniFit.tabs[0].closeRect.bottom) / 2;
        assert(closeCenterY == btnCenterY);

        // Coaxial full-tab centering: attached tab [tabTop, th] shares exact vertical midpoint with 'v', close 'x', and '+'
        TabBarMetrics cm = m;
        const int tabTop = 5;
        const int tabInsetV = 4;
        const int th = tabTop + tabInsetV + btnSz + tabInsetV; // 5 + 4 + 28 + 4 = 41
        cm.bounds = RECT{g, tabTop, 608, th};
        cm.dropdownBtnSize = btnSz;
        cm.dropdownBtnGap = 6;
        cm.tabGap = 4;
        cm.newBtnSize = btnSz;
        cm.newBtnGap = 6;
        cm.buttonTopInset = tabInsetV;
        cm.contentBottomInset = 0;
        const auto coax = computeTabBarLayout(cm, {200, 180}, 0);
        assert(!coax.overflowing);
        assert(coax.dropdownBtnRect.top == tabTop + tabInsetV);
        assert(coax.dropdownBtnRect.bottom == th - tabInsetV);
        assert(coax.newBtnRect.top == tabTop + tabInsetV);
        assert(coax.newBtnRect.bottom == th - tabInsetV);
        assert(coax.tabs[0].rect.left - coax.dropdownBtnRect.right == 6);
        assert(coax.tabs[1].rect.left - coax.tabs[0].rect.right == 4);
        assert(coax.newBtnRect.left - coax.tabs[1].rect.right == 6);
        const int tabMid2 = coax.tabs[0].rect.top + coax.tabs[0].rect.bottom;
        assert(coax.dropdownBtnRect.top + coax.dropdownBtnRect.bottom == tabMid2);
        assert(coax.newBtnRect.top + coax.newBtnRect.bottom == tabMid2);
        assert(coax.tabs[0].closeRect.top + coax.tabs[0].closeRect.bottom == tabMid2);
    }

    // 10. Obsidian default hotkeys, customization, conflict resolution, and install-dir JSON persistence
    // [测试组 10] 快捷键管理：Obsidian 默认映射、小键盘缩放回退、解析校验、冲突解决、JSON 原子持久化及双语标签。
    {
        HotkeyManager hk;

        // Every Obsidian default must be conflict-free and unmodified initially
        assert(!hk.hasAnyConflict());
        assert(!hk.hasAnyCustomization());
        assert(hk.customizedCount() == 0);

        // Verify key Obsidian Windows defaults
        assert(hk.chordFor(HotkeyAction::NewNote) == (KeyChord{kModCtrl, 'N'}));
        assert(hk.chordFor(HotkeyAction::OpenFile) == (KeyChord{kModCtrl, 'O'}));
        assert(hk.chordFor(HotkeyAction::Save) == (KeyChord{kModCtrl, 'S'}));
        assert(hk.chordFor(HotkeyAction::SaveAs) == (KeyChord{kModCtrl | kModShift, 'S'}));
        assert(hk.chordFor(HotkeyAction::NewTab) == (KeyChord{kModCtrl, 'T'}));
        assert(hk.chordFor(HotkeyAction::CloseTab) == (KeyChord{kModCtrl, 'W'}));
        assert(hk.chordFor(HotkeyAction::ReopenClosedTab) == (KeyChord{kModCtrl | kModShift, 'T'}));
        assert(hk.chordFor(HotkeyAction::NextTab) == (KeyChord{kModCtrl, VK_TAB}));
        assert(hk.chordFor(HotkeyAction::PrevTab) == (KeyChord{kModCtrl | kModShift, VK_TAB}));
        assert(hk.chordFor(HotkeyAction::Tab1) == (KeyChord{kModCtrl, '1'}));
        assert(hk.chordFor(HotkeyAction::Tab8) == (KeyChord{kModCtrl, '8'}));
        assert(hk.chordFor(HotkeyAction::TabLast) == (KeyChord{kModCtrl, '9'}));
        assert(hk.chordFor(HotkeyAction::ToggleReadEdit) == (KeyChord{kModCtrl, 'E'}));
        assert(hk.chordFor(HotkeyAction::ViewEditor).empty());
        assert(hk.chordFor(HotkeyAction::ViewSplit).empty());
        assert(hk.chordFor(HotkeyAction::ViewPreview).empty());
        assert(hk.chordFor(HotkeyAction::ZoomIn) == (KeyChord{kModCtrl, VK_OEM_PLUS}));
        assert(hk.chordFor(HotkeyAction::ZoomOut) == (KeyChord{kModCtrl, VK_OEM_MINUS}));
        assert(hk.chordFor(HotkeyAction::ZoomReset) == (KeyChord{kModCtrl, '0'}));
        assert(hk.chordFor(HotkeyAction::OpenSettings) == (KeyChord{kModCtrl, VK_OEM_COMMA}));
        assert(hk.chordFor(HotkeyAction::Redo) == (KeyChord{kModCtrl | kModShift, 'Z'}));
        assert(hk.chordFor(HotkeyAction::PastePlain) == (KeyChord{kModCtrl | kModShift, 'V'}));
        assert(hk.chordFor(HotkeyAction::DeleteLine) == (KeyChord{kModCtrl, 'D'}));
        assert(hk.chordFor(HotkeyAction::Indent) == (KeyChord{kModCtrl, VK_OEM_6}));
        assert(hk.chordFor(HotkeyAction::Unindent) == (KeyChord{kModCtrl, VK_OEM_4}));
        assert(hk.chordFor(HotkeyAction::ToggleBold) == (KeyChord{kModCtrl, 'B'}));
        assert(hk.chordFor(HotkeyAction::ToggleItalic) == (KeyChord{kModCtrl, 'I'}));
        assert(hk.chordFor(HotkeyAction::InsertLink) == (KeyChord{kModCtrl, 'K'}));
        assert(hk.chordFor(HotkeyAction::ToggleCheckbox) == (KeyChord{kModCtrl, 'L'}));
        assert(hk.chordFor(HotkeyAction::ToggleComment) == (KeyChord{kModCtrl, VK_OEM_2}));

        // Numpad fallback matching for zoom shortcuts
        const auto npPlus = hk.matchChord(KeyChord{kModCtrl, VK_ADD});
        assert(npPlus.size() == 1 && npPlus[0] == HotkeyAction::ZoomIn);
        const auto npMinus = hk.matchChord(KeyChord{kModCtrl, VK_SUBTRACT});
        assert(npMinus.size() == 1 && npMinus[0] == HotkeyAction::ZoomOut);
        const auto npZero = hk.matchChord(KeyChord{kModCtrl, VK_NUMPAD0});
        assert(npZero.size() == 1 && npZero[0] == HotkeyAction::ZoomReset);

        // Chord formatting, serialization, parsing & validation
        assert(HotkeyManager::formatChord(KeyChord{kModCtrl | kModShift, 'T'}) == L"Ctrl+Shift+T");
        assert(HotkeyManager::formatChord(KeyChord{kModCtrl, VK_OEM_PLUS}) == L"Ctrl+=");
        assert(HotkeyManager::formatChord(KeyChord{kModCtrl, VK_OEM_2}) == L"Ctrl+/");
        assert(HotkeyManager::formatChord(KeyChord{kModNone, VK_F2}) == L"F2");

        KeyChord parsed{};
        assert(HotkeyManager::parseChord("Ctrl+Alt+Shift+K", parsed) &&
               parsed == (KeyChord{kModCtrl | kModAlt | kModShift, 'K'}));
        assert(HotkeyManager::parseChord("Mod+=", parsed) && parsed == (KeyChord{kModCtrl, VK_OEM_PLUS}));
        assert(HotkeyManager::parseChord("Ctrl++", parsed) && parsed == (KeyChord{kModCtrl, VK_OEM_PLUS}));
        assert(HotkeyManager::parseChord("Ctrl+Numpad+", parsed) && parsed == (KeyChord{kModCtrl, VK_ADD}));
        assert(HotkeyManager::parseChord("F5", parsed) && parsed == (KeyChord{kModNone, VK_F5}));
        assert(HotkeyManager::parseChord("", parsed) && parsed.empty());
        assert(!HotkeyManager::parseChord("A", parsed));       // bare printable key rejected
        assert(!HotkeyManager::parseChord("Shift+A", parsed)); // Shift-only printable rejected
        assert(!HotkeyManager::parseChord("Escape", parsed));  // bare Escape rejected
        assert(HotkeyManager::isModifierVk(VK_CONTROL) && !HotkeyManager::isValidChord(KeyChord{kModCtrl, VK_CONTROL}));

        // Conflict detection and "keep this action" resolution
        hk.setChord(HotkeyAction::ToggleItalic, KeyChord{kModCtrl, 'B'});
        assert(hk.hasConflict(HotkeyAction::ToggleBold));
        assert(hk.hasConflict(HotkeyAction::ToggleItalic));
        assert(hk.conflictActionCount() == 2);
        const auto confs = hk.conflictsFor(HotkeyAction::ToggleItalic);
        assert(confs.size() == 1 && confs[0] == HotkeyAction::ToggleBold);

        const int cleared = hk.resolveConflictsKeeping(HotkeyAction::ToggleItalic);
        assert(cleared == 1);
        assert(!hk.hasAnyConflict());
        assert(hk.chordFor(HotkeyAction::ToggleItalic) == (KeyChord{kModCtrl, 'B'}));
        assert(hk.chordFor(HotkeyAction::ToggleBold).empty());
        assert(hk.isCustomized(HotkeyAction::ToggleBold));
        assert(hk.isCustomized(HotkeyAction::ToggleItalic));

        // Assign an unassigned command and test JSON & atomic file persistence round-trip
        hk.setChord(HotkeyAction::ToggleHeading1, KeyChord{kModCtrl | kModAlt, '1'});
        hk.setChord(HotkeyAction::ViewSplit, KeyChord{kModNone, VK_F9});
        const auto hkFile = std::filesystem::temp_directory_path() / "moying-hotkeys-test.json";
        std::wstring saveErr;
        assert(hk.saveToFile(hkFile.wstring(), &saveErr));

        HotkeyManager reloaded;
        assert(reloaded.loadFromFile(hkFile.wstring()));
        assert(reloaded.chordFor(HotkeyAction::ToggleItalic) == (KeyChord{kModCtrl, 'B'}));
        assert(reloaded.chordFor(HotkeyAction::ToggleBold).empty());
        assert(reloaded.chordFor(HotkeyAction::ToggleHeading1) == (KeyChord{kModCtrl | kModAlt, '1'}));
        assert(reloaded.chordFor(HotkeyAction::ViewSplit) == (KeyChord{kModNone, VK_F9}));
        assert(reloaded.chordFor(HotkeyAction::ToggleReadEdit) == (KeyChord{kModCtrl, 'E'}));
        std::filesystem::remove(hkFile);

        // Flat user-edited JSON compatibility
        HotkeyManager flat;
        assert(flat.loadFromJson("{\"format.bold\": \"Ctrl+Alt+B\", \"tab.close\": \"\"}"));
        assert(flat.chordFor(HotkeyAction::ToggleBold) == (KeyChord{kModCtrl | kModAlt, 'B'}));
        assert(flat.chordFor(HotkeyAction::CloseTab).empty());

        // Portable vs installed hotkeys.json path resolution and nested parent-dir creation
        assert(resolveHotkeysFilePath(L"C:\\Portable\\EditMarkdown", L"C:\\Users\\Alice\\AppData\\Roaming", false) ==
               L"C:\\Portable\\EditMarkdown\\hotkeys.json");
        assert(resolveHotkeysFilePath(L"C:\\Program Files\\Edit Markdown", L"C:\\Users\\Alice\\AppData\\Roaming", true) ==
               L"C:\\Users\\Alice\\AppData\\Roaming\\Edit Markdown\\hotkeys.json");
        assert(resolveHotkeysFilePath(L"C:\\Program Files\\Edit Markdown", L"", true) ==
               L"C:\\Program Files\\Edit Markdown\\hotkeys.json");

        const auto nestedDir = std::filesystem::temp_directory_path() / "moying-hotkeys-nested-test";
        const auto nestedHkFile = nestedDir / "sub" / "hotkeys.json";
        std::filesystem::remove_all(nestedDir);
        std::wstring nestedErr;
        assert(hk.saveToFile(nestedHkFile.wstring(), &nestedErr));
        assert(std::filesystem::exists(nestedHkFile));
        std::filesystem::remove_all(nestedDir);

        // Active process default path always resolves to `...\hotkeys.json`
        const std::wstring defaultPath = defaultHotkeysFilePath();
        assert(defaultPath.size() > 12);
        assert(defaultPath.rfind(L"\\hotkeys.json") == defaultPath.size() - 13);

        // Bilingual localization coverage for language resolution, accent presets, hotkeys, and untitled tabs
        assert(resolveUiLanguage(LanguageMode::Chinese) == UiLanguage::Chinese);
        assert(resolveUiLanguage(LanguageMode::English) == UiLanguage::English);
        const UiLanguage sysLang = resolveUiLanguage(LanguageMode::System);
        assert(sysLang == UiLanguage::Chinese || sysLang == UiLanguage::English);
        for (const auto& preset : accentPresets()) {
            assert(std::wstring_view(accentPresetName(preset, UiLanguage::Chinese)).size() > 0);
            assert(std::wstring_view(accentPresetName(preset, UiLanguage::English)).size() > 0);
        }
        for (const auto& sp : HotkeyManager::specs()) {
            assert(std::wstring_view(HotkeyManager::actionLabel(sp.action, false)).size() > 0);
            assert(std::wstring_view(HotkeyManager::actionLabel(sp.action, true)).size() > 0);
        }
        assert(std::wstring_view(HotkeyManager::categoryLabel(HotkeyCategory::FileAndTabs, true)) == L"File & Tabs");
        assert(allocateUntitledTabName({}, L"Untitled") == L"Untitled.md");
        assert(allocateUntitledTabName({L"Untitled.md"}, L"Untitled") == L"Untitled 2.md");
    }

    // 11. System font enumeration, adaptive presets, fallback resolution, and mixed-script splitting
    // [测试组 11] 系统字体管理：四类字体筛选排序、自适应预设匹配、缺失字体回退、复合字体规格及中英混排/代理对切分。
    {
        const auto catalog = enumerateSystemFonts();
        assert(!catalog.empty());
        for (const auto& f : catalog) {
            assert(!f.familyName.empty());
            assert(f.familyName[0] != L'@');
        }

        const auto zhFonts = fontsForCategory(catalog, FontCategory::Chinese);
        const auto enFonts = fontsForCategory(catalog, FontCategory::English);
        const auto codeFonts = fontsForCategory(catalog, FontCategory::Code);
        const auto mathFonts = fontsForCategory(catalog, FontCategory::Math);
        assert(!zhFonts.empty());
        assert(!enFonts.empty());
        assert(!codeFonts.empty());
        assert(!mathFonts.empty());
        for (const auto* f : zhFonts) assert(f->supportsCjk);
        for (const auto* f : enFonts) assert(f->supportsLatin);
        for (const auto* f : codeFonts) assert(f->isMonospace && f->supportsLatin);
        // Dedicated code fonts must always rank ahead of general/CJK monospace fonts
        bool seenNonDedicatedCode = false;
        bool hasConsolas = false;
        for (const auto* f : codeFonts) {
            if (f->familyName == L"Consolas") {
                hasConsolas = true;
                assert(f->isDedicatedCode);
            }
            if (!f->isDedicatedCode) seenNonDedicatedCode = true;
            else assert(!seenNonDedicatedCode);
        }
        if (hasConsolas) {
            assert(codeFonts.front()->familyName == L"Consolas");
            assert(std::wstring_view(defaultCodeFontFamily()) == L"Consolas");
        }
        // OpenType Math fonts must always rank ahead of fallback serif fonts
        bool seenNonOtMath = false;
        for (const auto* f : mathFonts) {
            if (!f->isOpenTypeMath) seenNonOtMath = true;
            else assert(!seenNonOtMath);
        }

        // Preset infos & adaptive preset matching
        const auto& presetInfos = fontPresetInfos();
        assert(presetInfos.size() == kFontPresetCount);
        for (size_t i = 0; i < kFontPresetCount; ++i) {
            assert(std::wstring_view(presetInfos[i].nameZh).size() > 0);
            assert(std::wstring_view(presetInfos[i].nameEn).size() > 0);
            const FontConfig pCfg = buildFontPresetConfig(i, catalog);
            if (i == 0) {
                assert(pCfg.isAllDefault());
                assert(matchFontPreset(pCfg, catalog) == 0);
            } else {
                assert(matchFontPreset(pCfg, catalog) >= 0);
            }
        }
        for (size_t c = 0; c < kFontCategoryCount; ++c) {
            const auto cat = static_cast<FontCategory>(c);
            assert(std::wstring_view(fontCategoryLabel(cat, false)).size() > 0);
            assert(std::wstring_view(fontCategoryLabel(cat, true)).size() > 0);
        }

        // Resolution falls back safely for empty or uninstalled family names
        const ResolvedFonts defRes = resolveFontConfig(FontConfig{}, catalog);
        assert(!defRes.zh.empty() && !defRes.en.empty() && !defRes.code.empty() && !defRes.math.empty());
        assert(defRes.code == defaultCodeFontFamily());
        assert(defRes.math == defaultMathFontFamily());
        FontConfig badCfg{L"NonExistentFont_XYZ_1", L"NonExistentFont_XYZ_2", L"NonExistentFont_XYZ_3", L"NonExistentFont_XYZ_4"};
        assert(matchFontPreset(badCfg, catalog) == -1);
        const ResolvedFonts fallbackRes = resolveFontConfig(badCfg, catalog);
        assert(fallbackRes == defRes);

        // Fast direct-lookup overload (used on cold start) must match full-catalog results without scanning
        invalidateSystemFontCache();
        assert(resolveFontConfig(FontConfig{}) == defRes);
        assert(resolveFontConfig(badCfg) == defRes);
        if (!catalog.empty()) {
            FontConfig singleCustom{};
            singleCustom.en = catalog.front().familyName;
            assert(resolveFontConfig(singleCustom) == resolveFontConfig(singleCustom, catalog));
        }
        prewarmSystemFontsAsync();
        shutdownSystemFontPrewarm();
        assert(!cachedSystemFonts().empty());

        // Scintilla composite font spec
        assert(formatScintillaFontSpec(L"Georgia", L"Noto Serif SC") == "Georgia|Noto Serif SC");
        assert(formatScintillaFontSpec(L"Segoe UI", L"segoe ui") == "Segoe UI");

        // Mixed-script CJK/Latin segmentation (including contextual smart quotes & surrogate pairs)
        assert(isCjkCodePoint(0x4E2D));  // 中
        assert(isCjkCodePoint(0xFF0C));  // ，
        assert(isCjkCodePoint(0x20000)); // CJK Ext B
        assert(!isCjkCodePoint('A'));
        const std::wstring mixed = L"Hello \u4E2D\u6587\u201C\u5F15\u53F7\u201D World 123";
        const auto runs = splitScriptFontRuns(mixed);
        assert(runs.size() == 3);
        assert(!runs[0].isCjk && mixed.substr(runs[0].start, runs[0].length) == L"Hello ");
        assert(runs[1].isCjk && mixed.substr(runs[1].start, runs[1].length) == L"\u4E2D\u6587\u201C\u5F15\u53F7\u201D");
        assert(!runs[2].isCjk && mixed.substr(runs[2].start, runs[2].length) == L" World 123");

        // Surrogate pair handling (U+20000 = 0xD840 0xDC00)
        std::wstring extB;
        extB.push_back(L'A');
        extB.push_back(static_cast<wchar_t>(0xD840));
        extB.push_back(static_cast<wchar_t>(0xDC00));
        extB.push_back(L'B');
        const auto extRuns = splitScriptFontRuns(extB);
        assert(extRuns.size() == 3);
        assert(!extRuns[0].isCjk && extRuns[0].length == 1);
        assert(extRuns[1].isCjk && extRuns[1].start == 1 && extRuns[1].length == 2);
        assert(!extRuns[2].isCjk && extRuns[2].start == 3 && extRuns[2].length == 1);
    }

    // 12. Mind Map fence detection, dual-syntax parser (Markdown/Markmap & Mermaid), layout, and collapse tests
    // [测试组 12] 思维导图模块：围栏识别、Markmap/Mermaid 双语法解析、单向/双向无重叠布局与分支折叠统计。
    {
        // Language normalization & fence detection
        assert(normalizeCodeLang("mindmap") == "mindmap");
        assert(normalizeCodeLang("MarkMap") == "markmap");
        assert(normalizeCodeLang("mermaid") == "mermaid");
        assert(normalizeCodeLang("mmd") == "mermaid");
        assert(displayCodeLang("mindmap") == L"Mind Map");
        assert(displayCodeLang("mermaid") == L"Mermaid");
        assert(isMindmapFenceLang("mindmap"));
        assert(isMindmapFenceLang("markmap"));
        assert(!isMindmapFenceLang("mermaid"));
        assert(isMindmapFenceBlock("mindmap", "# Root\n- A"));
        assert(isMindmapFenceBlock("mermaid", "%% comment\nmindmap\n  root((Center))"));
        assert(!isMindmapFenceBlock("mermaid", "flowchart TD\n  A --> B"));

        // Exact 0-based line scanner for fenced code blocks
        const std::string mdDoc =
            "# Title\n"
            "\n"
            "```cpp\n"
            "int a = 1;\n"
            "```\n"
            "\n"
            "```mindmap\n"
            "# Core\n"
            "## Branch A\n"
            "- Leaf 1\n"
            "```\n";
        const auto fences = scanFencedCodeBlocks(mdDoc);
        assert(fences.size() == 2);
        assert(fences[0].normLang == "cpp" && fences[0].openFenceLine == 2 && fences[0].bodyStartLine == 3);
        assert(fences[1].normLang == "mindmap" && fences[1].openFenceLine == 6 && fences[1].bodyStartLine == 7);

        // Markdown / Markmap syntax parsing + inline cleanup + exact source line mapping
        const std::string mdTree =
            "# **Moying** Architecture\n"
            "## Rendering\n"
            "- `Direct2D` canvas\n"
            "  - [DirectWrite](https://example.com) text\n"
            "- [x] Mind Map support\n"
            "## Editor\n"
            "1. Scintilla\n"
            "2. Multi-tab\n";
        const MindmapDoc mmMd = parseMindmap(mdTree, "mindmap", 10);
        assert(mmMd.valid && !mmMd.isMermaid && !mmMd.syntheticRoot);
        assert(mmMd.root.text == L"Moying Architecture");
        assert(mmMd.root.sourceLine == 10);
        assert(mmMd.root.children.size() == 2);
        assert(mmMd.root.children[0].text == L"Rendering" && mmMd.root.children[0].sourceLine == 11);
        assert(mmMd.root.children[0].branchIndex == 0);
        assert(mmMd.root.children[0].children.size() == 2);
        assert(mmMd.root.children[0].children[0].text == L"Direct2D canvas" && mmMd.root.children[0].children[0].sourceLine == 12);
        assert(mmMd.root.children[0].children[0].children.size() == 1);
        assert(mmMd.root.children[0].children[0].children[0].text == L"DirectWrite text");
        assert(mmMd.root.children[0].children[0].children[0].sourceLine == 13);
        assert(mmMd.root.children[0].children[1].text.find(L"\u2611") != std::wstring::npos);
        assert(mmMd.root.children[1].text == L"Editor" && mmMd.root.children[1].branchIndex == 1);
        assert(mmMd.root.children[1].children.size() == 2);
        assert(mmMd.totalNodes == 8);

        // Mermaid mindmap syntax parsing (all shapes, comments, icon/class directives, line breaks)
        const std::string mmdSrc =
            "%% Mermaid sample\n"
            "mindmap\n"
            "  root((Project<br/>Plan))\n"
            "    ::icon(fa fa-book)\n"
            "    Design[UI & UX]\n"
            "      (Apple Corners)\n"
            "      {{Hexagon Node}}\n"
            "    Backend\n"
            "      cloud)Cloud Service(\n"
            "      bang(((Core Engine)))\n";
        const MindmapDoc mmMermaid = parseMindmap(mmdSrc, "mermaid", 20);
        assert(mmMermaid.valid && mmMermaid.isMermaid && !mmMermaid.syntheticRoot);
        assert(mmMermaid.root.shape == MindmapNodeShape::Circle);
        assert(mmMermaid.root.text == L"Project\nPlan");
        assert(mmMermaid.root.sourceLine == 22);
        assert(mmMermaid.root.children.size() == 2);
        assert(mmMermaid.root.children[0].text == L"UI & UX" && mmMermaid.root.children[0].shape == MindmapNodeShape::Rect);
        assert(mmMermaid.root.children[0].children.size() == 2);
        assert(mmMermaid.root.children[0].children[0].text == L"Apple Corners" && mmMermaid.root.children[0].children[0].shape == MindmapNodeShape::Rounded);
        assert(mmMermaid.root.children[0].children[1].text == L"Hexagon Node" && mmMermaid.root.children[0].children[1].shape == MindmapNodeShape::Hexagon);
        assert(mmMermaid.root.children[1].text == L"Backend");
        assert(mmMermaid.root.children[1].children.size() == 2);
        assert(mmMermaid.root.children[1].children[0].text == L"Cloud Service" && mmMermaid.root.children[1].children[0].shape == MindmapNodeShape::Cloud);
        assert(mmMermaid.root.children[1].children[1].text == L"Core Engine" && mmMermaid.root.children[1].children[1].shape == MindmapNodeShape::DoubleCircle);

        // Mermaid CJK ID prefix (`设计[UI]`) parses as Rect, while spaced remark (`后端 (Go)`) stays Auto plain text
        const MindmapDoc cjkMermaid = parseMindmap(
            "mindmap\n  root((中心))\n    \xE8\xAE\xBE\xE8\xAE\xA1[UI \xE4\xB8\x8E\xE4\xBA\xA4\xE4\xBA\x92]\n    \xE5\x90\x8E\xE7\xAB\xAF (Go)\n",
            "mermaid", 0);
        assert(cjkMermaid.valid && cjkMermaid.root.children.size() == 2);
        assert(cjkMermaid.root.children[0].shape == MindmapNodeShape::Rect &&
               cjkMermaid.root.children[0].text == L"UI \u4E0E\u4EA4\u4E92");
        assert(cjkMermaid.root.children[1].shape == MindmapNodeShape::Auto &&
               cjkMermaid.root.children[1].text == L"\u540E\u7AEF (Go)");

        // Multiple top-level roots wrap safely into synthetic root
        const MindmapDoc multiRoot = parseMindmap("- Branch 1\n- Branch 2\n", "mindmap", 0);
        assert(multiRoot.valid && multiRoot.syntheticRoot && multiRoot.root.children.size() == 2);

        // Empty mindmap returns valid=false safely
        assert(!parseMindmap("   \n%% only comment\n", "mermaid", 0).valid);

        // Layout invariant checks: RightTree, Bidirectional, and Collapse
        auto fixedMeasure = [](const MindmapNode&) -> MindmapSizeF { return {100.0f, 32.0f}; };
        auto assertNoOverlap = [](const MindmapLayout& ly) {
            for (size_t a = 0; a < ly.nodes.size(); ++a) {
                for (size_t b = a + 1; b < ly.nodes.size(); ++b) {
                    const auto& na = ly.nodes[a];
                    const auto& nb = ly.nodes[b];
                    const bool overlapX = (na.x < nb.x + nb.width - 0.5f) && (nb.x < na.x + na.width - 0.5f);
                    const bool overlapY = (na.y < nb.y + nb.height - 0.5f) && (nb.y < na.y + na.height - 0.5f);
                    assert(!(overlapX && overlapY));
                }
            }
        };

        std::unordered_set<uint32_t> emptyCollapsed;
        const auto rightLy = layoutMindmap(mmMd, MindmapLayoutMode::RightTree, emptyCollapsed, fixedMeasure);
        assert(rightLy.nodes.size() == static_cast<size_t>(mmMd.totalNodes));
        assert(rightLy.edges.size() == static_cast<size_t>(mmMd.totalNodes - 1));
        assert(rightLy.width() > 200.0f && rightLy.height() > 100.0f);
        assertNoOverlap(rightLy);

        const auto bidirLy = layoutMindmap(mmMd, MindmapLayoutMode::Bidirectional, emptyCollapsed, fixedMeasure);
        assert(bidirLy.nodes.size() == static_cast<size_t>(mmMd.totalNodes));
        bool hasLeft = false, hasRight = false;
        for (const auto& n : bidirLy.nodes) {
            if (n.side < 0) hasLeft = true;
            if (n.side > 0) hasRight = true;
        }
        assert(hasLeft && hasRight);
        assertNoOverlap(bidirLy);

        // Collapsing first primary branch hides its 3 descendants
        const uint32_t firstBranchId = mmMd.root.children[0].id;
        std::unordered_set<uint32_t> collapsed{firstBranchId};
        const auto colLy = layoutMindmap(mmMd, MindmapLayoutMode::RightTree, collapsed, fixedMeasure);
        assert(colLy.nodes.size() == static_cast<size_t>(mmMd.totalNodes - 3));
        bool foundCollapsed = false;
        for (const auto& n : colLy.nodes) {
            if (n.id == firstBranchId) {
                assert(n.collapsed && n.hiddenDescendantCount == 3);
                foundCollapsed = true;
            }
        }
        assert(foundCollapsed);
        assertNoOverlap(colLy);

        // Syntax tokenizer coverage for mindmap / mermaid
        const auto mmTokens = tokenizeCode("%% note\nmindmap\n  root((Hi))\n", "mermaid");
        assert(tokenAt(mmTokens, 0) == CodeToken::Comment);
        assert(tokenAt(mmTokens, 8) == CodeToken::Keyword);
    }

    // 13. Mermaid Flowchart parser, cycle/loop detection, subgraph, and layered layout tests
    // [测试组 13] Mermaid 流程图模块：节点形状与边样式解析、循环回边检测、子图嵌套及无重叠分层布局。
    {
        // User's exact while-loop flowchart LR sample!
        const std::string whileFlow =
            "flowchart LR\n"
            "  C{\xE8\xA1\xA8\xE8\xBE\xBE\xE5\xBC\x8F \xE7\x9C\x9F?} -->|\xE7\x9C\x9F| S[\xE5\xBE\xAA\xE7\x8E\xAF\xE4\xBD\x93] --> C\n"
            "  C -->|\xE5\x81\x87| E([\xE5\xBE\xAA\xE7\x8E\xAF\xE7\xBB\x93\xE6\x9D\x9F])\n";
        assert(isFlowchartFenceBlock("mermaid", whileFlow));
        assert(!isMindmapFenceBlock("mermaid", whileFlow));
        assert(isFlowchartFenceBlock("flowchart", whileFlow));
        assert(isFlowchartFenceBlock("mermaid", "graph TD\n  A --> B"));

        const FlowGraph fg = parseFlowchart(whileFlow, "mermaid", 5);
        assert(fg.valid && fg.direction == FlowDirection::LR);
        assert(fg.nodes.size() == 3);
        assert(fg.edges.size() == 3);
        assert(fg.nodes[0].id == "C" && fg.nodes[0].shape == FlowNodeShape::Diamond && fg.nodes[0].sourceLine == 6);
        assert(fg.nodes[1].id == "S" && fg.nodes[1].shape == FlowNodeShape::Rect && fg.nodes[1].sourceLine == 6);
        assert(fg.nodes[2].id == "E" && fg.nodes[2].shape == FlowNodeShape::Stadium && fg.nodes[2].sourceLine == 7);
        assert(fg.edges[0].from == 0 && fg.edges[0].to == 1 && fg.edges[0].label == L"\u771F");
        assert(fg.edges[1].from == 1 && fg.edges[1].to == 0 && fg.edges[1].label.empty());
        assert(fg.edges[2].from == 0 && fg.edges[2].to == 2 && fg.edges[2].label == L"\u5047");

        auto flowMeasure = [](const FlowNode&) -> FlowSizeF { return {120.0f, 44.0f}; };
        const FlowLayout ly = layoutFlowchart(fg, flowMeasure);
        assert(ly.nodes.size() == 3 && ly.edges.size() == 3);
        assert(ly.nodes[0].layer == 0 && ly.nodes[1].layer == 1 && ly.nodes[2].layer == 1);
        assert(ly.edges[1].isBackEdge);
        assert(!ly.edges[0].isBackEdge && !ly.edges[2].isBackEdge);
        assert(ly.nodes[1].x > ly.nodes[0].x + ly.nodes[0].width);
        // Zero node overlap invariant
        for (size_t a = 0; a < ly.nodes.size(); ++a) {
            for (size_t b = a + 1; b < ly.nodes.size(); ++b) {
                const auto& na = ly.nodes[a];
                const auto& nb = ly.nodes[b];
                const bool ox = (na.x < nb.x + nb.width - 0.5f) && (nb.x < na.x + na.width - 0.5f);
                const bool oy = (na.y < nb.y + nb.height - 0.5f) && (nb.y < na.y + na.height - 0.5f);
                assert(!(ox && oy));
            }
        }

        // Complex flowchart TD with subgraphs, inline arrow labels, dashed/thick arrows, and & fan-in
        const std::string complexFlow =
            "graph TD\n"
            "  subgraph sg1 [Pipeline]\n"
            "    A([Start]) -- init --> B[(DB)]\n"
            "    B -. check .-> C{{Validate}}\n"
            "  end\n"
            "  C & B ==> D[[Done]]\n";
        const FlowGraph cg = parseFlowchart(complexFlow, "mermaid", 0);
        assert(cg.valid && cg.direction == FlowDirection::TB);
        assert(cg.subgraphs.size() == 1 && cg.subgraphs[0].title == L"Pipeline");
        assert(cg.nodes.size() == 4 && cg.edges.size() == 4);
        assert(cg.nodes[1].shape == FlowNodeShape::Cylinder);
        assert(cg.nodes[2].shape == FlowNodeShape::Hexagon);
        assert(cg.nodes[3].shape == FlowNodeShape::Subroutine);
        assert(cg.edges[0].label == L"init" && cg.edges[0].style == FlowEdgeStyle::Solid);
        assert(cg.edges[1].label == L"check" && cg.edges[1].style == FlowEdgeStyle::Dashed);
        assert(cg.edges[2].style == FlowEdgeStyle::Thick);
        const FlowLayout cly = layoutFlowchart(cg, flowMeasure);
        assert(cly.subgraphs.size() == 1 && cly.subgraphs[0].width > 120.0f);
        assert(cly.nodes[3].y > cly.nodes[0].y);
    }

    // 14. Default readable line width setting & toggle hotkey
    // [测试组 14] 限制行宽默认开启配置及对应快捷键元数据校验。
    {
        AppSettings defSettings{};
        assert(defSettings.limitLineWidth);
        assert(kReadableLineWidthDp >= 720 && kReadableLineWidthDp <= 760);

        HotkeyManager hk;
        assert(hk.chordFor(HotkeyAction::ToggleLineWidth).empty());
        assert(HotkeyManager::actionFromId("view.toggle_line_width") == HotkeyAction::ToggleLineWidth);
        assert(std::wstring_view(HotkeyManager::actionLabel(HotkeyAction::ToggleLineWidth, false)) == L"\u5207\u6362\u9650\u5236\u884C\u5BBD");
        assert(std::wstring_view(HotkeyManager::actionLabel(HotkeyAction::ToggleLineWidth, true)) == L"Toggle line width limit");
        hk.setChord(HotkeyAction::ToggleLineWidth, KeyChord{kModCtrl | kModAlt, 'L'});
        HotkeyManager reloaded;
        assert(reloaded.loadFromJson(hk.toJson()));
        assert(reloaded.chordFor(HotkeyAction::ToggleLineWidth) == (KeyChord{kModCtrl | kModAlt, 'L'}));
    }

    // 15. Single-instance CLI argument parsing, WM_COPYDATA payload codec, mutex lock & live window IPC tests
    // [测试组 15] 单实例启动协调：参数解析与相对路径归一化、WM_COPYDATA 负载编解码/异常拦截、互斥锁及窗口消息往返。
    {
        // Argument parsing: --new-window, --profile-startup, -- separator, and literal dashed file names
        const auto req1 = parseLaunchArguments(
            {L"--NEW-WINDOW", L"--profile-startup", L"C:\\docs\\a.md", L"--", L"--new-window", L"--profile-startup"},
            /*resolveFullPaths=*/false);
        assert(req1.forceNewWindow);
        assert(req1.profileStartup);
        assert(req1.files.size() == 3);
        assert(req1.files[0] == L"C:\\docs\\a.md");
        assert(req1.files[1] == L"--new-window");
        assert(req1.files[2] == L"--profile-startup");

        const auto req2 = parseLaunchArguments({L"", L"note.markdown", L"draft.mkd"}, /*resolveFullPaths=*/false);
        assert(!req2.forceNewWindow);
        assert(!req2.profileStartup);
        assert(req2.files.size() == 2);
        assert(req2.files[0] == L"note.markdown");
        assert(req2.files[1] == L"draft.mkd");

        // Relative path normalization produces an absolute path (both fast and expanded modes)
        const std::wstring absFast = resolveLaunchFilePath(L"relative-sample.mdown", /*expandLongPath=*/false);
        const std::wstring absResolved = resolveLaunchFilePath(L"relative-sample.mdown");
        assert(absFast == absResolved);
        assert(absResolved.size() > std::wstring_view(L"relative-sample.mdown").size());
        assert(absResolved.find(L":\\") != std::wstring::npos || absResolved.rfind(L"\\\\", 0) == 0);

        // Empty list round-trip (activate-only signal)
        const auto emptyPayload = encodeOpenFilesPayload({});
        std::vector<std::wstring> decoded{L"sentinel"};
        assert(decodeOpenFilesPayload(emptyPayload.data(), emptyPayload.size(), decoded));
        assert(decoded.empty());

        // Unicode / CJK / spaces multi-file round-trip
        const std::vector<std::wstring> sampleFiles = {
            L"C:\\Users\\\u6D4B\u8BD5\\My Notes\\readme.md",
            L"D:\\docs\\spec.markdown",
            L"D:\\docs\\guide.mdown",
            L"D:\\docs\\index.mkd",
        };
        const auto encoded = encodeOpenFilesPayload(sampleFiles);
        assert(decodeOpenFilesPayload(encoded.data(), encoded.size(), decoded));
        assert(decoded == sampleFiles);

        // Malformed payloads must be rejected without clobbering outFiles
        const std::vector<std::wstring> preserved = decoded;
        assert(!decodeOpenFilesPayload(nullptr, 8, decoded));
        assert(!decodeOpenFilesPayload(encoded.data(), 4, decoded)); // truncated header
        assert(!decodeOpenFilesPayload(encoded.data(), encoded.size() - 1, decoded)); // truncated body
        auto trailing = encoded;
        trailing.push_back(0xAA);
        assert(!decodeOpenFilesPayload(trailing.data(), trailing.size(), decoded)); // trailing garbage
        auto badVersion = encoded;
        badVersion[0] = 99;
        assert(!decodeOpenFilesPayload(badVersion.data(), badVersion.size(), decoded)); // unsupported version
        std::vector<uint8_t> overflowCount = {1, 0, 0, 0, 1, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF};
        assert(!decodeOpenFilesPayload(overflowCount.data(), overflowCount.size(), decoded)); // charCount overflow
        assert(decoded == preserved);

        // RAII mutex acquisition, move transfer, and release
        SingleInstanceLock lockA;
        assert(lockA.acquire(L"Local\\EditMarkdown.UnitTest.Mutex.v1", 1000));
        assert(lockA.ownsLock());
        SingleInstanceLock lockB = std::move(lockA);
        assert(!lockA.ownsLock());
        assert(lockB.ownsLock());
        lockB.release();
        assert(!lockB.ownsLock());

        // Live Win32 WM_COPYDATA delivery to a message-only receiver window
        struct ReceiverState {
            bool accept = true;
            std::vector<std::wstring> received;
        } receiver{};

        const wchar_t* testClass = L"MoyingUnitTestIpcReceiver";
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = [](HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) -> LRESULT {
            if (msg == WM_NCCREATE) {
                auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
                return TRUE;
            }
            if (msg == WM_COPYDATA) {
                auto* st = reinterpret_cast<ReceiverState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
                const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lParam);
                if (!st || !st->accept || !cds || cds->dwData != kSingleInstanceCopyDataMagic) {
                    return 0;
                }
                if (!decodeOpenFilesPayload(cds->lpData, cds->cbData, st->received)) {
                    return 0;
                }
                return kSingleInstanceAck;
            }
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        };
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = testClass;
        const ATOM atom = RegisterClassExW(&wc);
        assert(atom != 0);

        HWND recvHwnd = CreateWindowExW(
            0, testClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, &receiver);
        assert(recvHwnd != nullptr);

        assert(sendOpenFilesToWindow(recvHwnd, sampleFiles, 2000));
        assert(receiver.received == sampleFiles);

        // When target window rejects (e.g. closing), sendOpenFilesToWindow returns false
        receiver.accept = false;
        receiver.received.clear();
        assert(!sendOpenFilesToWindow(recvHwnd, sampleFiles, 2000));
        assert(receiver.received.empty());

        DestroyWindow(recvHwnd);
        UnregisterClassW(testClass, wc.hInstance);
    }

    // [测试组 14] 预览模块与悬浮栏位置默认配置、分栏比例翻转及三边对称留白校验
    {
        auto approxEq = [](double a, double b) { return std::abs(a - b) < 1e-9; };
        const AppSettings defaults{};
        assert(defaults.previewPosition == PreviewPosition::Left);
        assert(defaults.railPosition == RailPosition::Bottom);
        assert(defaults.splitPercent == 50);

        // 限制行宽开启时，无论预览居左或居右均锁定 50% / 50%
        assert(approxEq(computeLeftPaneRatio(PreviewPosition::Left, 0.35, true), 0.5));
        assert(approxEq(computeLeftPaneRatio(PreviewPosition::Right, 0.35, true), 0.5));

        // 预览占 40%（编辑占 60%）：居左时左栏占 40%，切换居右后左栏（编辑）自动翻转为 60%
        assert(approxEq(computeLeftPaneRatio(PreviewPosition::Left, 0.40, false), 0.40));
        assert(approxEq(computeLeftPaneRatio(PreviewPosition::Right, 0.40, false), 0.60));

        // 拖拽反算与往返一致：预览居右时左栏拖至 65%（编辑 65%），反算预览占比 35%，再切回居左后预览仍占 35%
        const double previewShare = previewRatioFromLeftPaneRatio(PreviewPosition::Right, 0.65);
        assert(approxEq(previewShare, 0.35));
        assert(approxEq(computeLeftPaneRatio(PreviewPosition::Left, previewShare, false), 0.35));
        assert(approxEq(computeLeftPaneRatio(PreviewPosition::Right, previewShare, false), 0.65));

        // 越界比例钳制到 [0.20, 0.80]
        assert(approxEq(computeLeftPaneRatio(PreviewPosition::Left, 0.05, false), 0.20));
        assert(approxEq(computeLeftPaneRatio(PreviewPosition::Right, 0.05, false), 0.80));
        assert(approxEq(previewRatioFromLeftPaneRatio(PreviewPosition::Right, 0.95), 0.20));

        // 悬浮栏三边停靠外留白对称转移：仅停靠边预留 railGutter(20)，其余边保持 panelGap(8)
        const auto insRight = computeWorkspaceInsets(RailPosition::Right, 8, 20);
        assert(insRight.left == 8 && insRight.right == 20 && insRight.bottom == 8);
        const auto insLeft = computeWorkspaceInsets(RailPosition::Left, 8, 20);
        assert(insLeft.left == 20 && insLeft.right == 8 && insLeft.bottom == 8);
        const auto insBottom = computeWorkspaceInsets(RailPosition::Bottom, 8, 20);
        assert(insBottom.left == 8 && insBottom.right == 8 && insBottom.bottom == 20);

        // 双栏滚动条轨道区间：贴外边时与卡片右缘保留 1px，轨道宽 11px，内容右留白 12px
        const auto outerGutter = computePaneScrollGutter(1000, 12, 1, 5, false, true);
        assert(outerGutter.trackLeft == 988 && outerGutter.trackRight == 999 && outerGutter.contentRightPad == 12);

        // 双栏中缝且限制行宽（不可拖拽分栏）：轨道紧邻分割线 1px，与外侧滚动条完全对称
        const auto seamLockedGutter = computePaneScrollGutter(500, 12, 1, 5, true, false);
        assert(seamLockedGutter.trackLeft == 488 && seamLockedGutter.trackRight == 499 && seamLockedGutter.contentRightPad == 12);

        // 双栏中缝且可拖拽分栏：轨道右缘止于 splitX - splitHitHalf(5)，与分栏手柄热区零重叠且保持同宽 11px
        const auto seamDraggableGutter = computePaneScrollGutter(500, 12, 1, 5, true, true);
        assert(seamDraggableGutter.trackRight == 495);
        assert(seamDraggableGutter.trackLeft == 484);
        assert(seamDraggableGutter.trackRight - seamDraggableGutter.trackLeft == 11);
        assert(seamDraggableGutter.contentRightPad == 16);
    }

    // [测试组 15] Windows Markdown 文件图标与打开方式（HKCU）隔离注册测试
    {
        assert(extractExecutableFileName(L"C:\\Program Files\\Edit Markdown\\EditMarkdown.exe") == L"EditMarkdown.exe");
        assert(extractExecutableFileName(L"D:/Tools/EditMarkdown-portable.exe") == L"EditMarkdown-portable.exe");
        assert(extractExecutableFileName(L"EditMarkdown.exe") == L"EditMarkdown.exe");
        assert(extractExecutableFileName(L"").empty());

        assert(formatShellIconLocation(L"C:\\App\\EditMarkdown.exe", 0) == L"C:\\App\\EditMarkdown.exe,0");
        assert(formatShellIconLocation(L"C:\\App\\EditMarkdown.exe", -kMarkdownFileIconResourceId) ==
               L"C:\\App\\EditMarkdown.exe,-102");
        assert(formatShellIconLocation(L"C:\\My,App\\EditMarkdown.exe", -kMarkdownFileIconResourceId) ==
               L"\"C:\\My,App\\EditMarkdown.exe\",-102");
        assert(formatShellOpenCommand(L"C:\\App\\EditMarkdown.exe") == L"\"C:\\App\\EditMarkdown.exe\" \"%1\"");

        const std::wstring testPrefix = L"Software\\EditMarkdownUnitTest_" + std::to_wstring(GetCurrentProcessId());
        struct RegTreeGuard {
            std::wstring prefix;
            ~RegTreeGuard() {
                if (!prefix.empty()) {
                    RegDeleteTreeW(HKEY_CURRENT_USER, prefix.c_str());
                }
            }
        } regGuard{testPrefix};
        RegDeleteTreeW(HKEY_CURRENT_USER, testPrefix.c_str());

        auto readTestStr = [&](const std::wstring& relKey, const wchar_t* valName, std::wstring& out) -> bool {
            out.clear();
            HKEY k = nullptr;
            const std::wstring fullKey = testPrefix + L"\\" + relKey;
            if (RegOpenKeyExW(HKEY_CURRENT_USER, fullKey.c_str(), 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) {
                return false;
            }
            DWORD type = 0;
            DWORD bytes = 0;
            LONG rc = RegQueryValueExW(k, valName, nullptr, &type, nullptr, &bytes);
            if (rc != ERROR_SUCCESS || type != REG_SZ) {
                RegCloseKey(k);
                return false;
            }
            if (bytes >= sizeof(wchar_t)) {
                out.resize(bytes / sizeof(wchar_t), L'\0');
                rc = RegQueryValueExW(k, valName, nullptr, &type, reinterpret_cast<BYTE*>(out.data()), &bytes);
                while (!out.empty() && out.back() == L'\0') out.pop_back();
            }
            RegCloseKey(k);
            return rc == ERROR_SUCCESS;
        };

        auto readTestType = [&](const std::wstring& relKey, const wchar_t* valName, DWORD& outType) -> bool {
            HKEY k = nullptr;
            const std::wstring fullKey = testPrefix + L"\\" + relKey;
            if (RegOpenKeyExW(HKEY_CURRENT_USER, fullKey.c_str(), 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) {
                return false;
            }
            const LONG rc = RegQueryValueExW(k, valName, nullptr, &outType, nullptr, nullptr);
            RegCloseKey(k);
            return rc == ERROR_SUCCESS;
        };

        FileAssociationOptions opts{};
        opts.targetRoot = HKEY_CURRENT_USER;
        opts.rootPrefix = testPrefix;
        opts.skipIfMachineUpToDate = false;
        opts.notifyShell = false;
        opts.englishUi = false;

        const std::wstring exe1 = L"D:\\Portable\\EditMarkdown-portable.exe";
        const auto r1 = ensureMarkdownFileAssociations(exe1, opts);
        assert(r1.ok && r1.changed && !r1.usedMachineRegistration);

        std::wstring val;
        assert(readTestStr(L"Software\\Classes\\EditMarkdown.Document\\DefaultIcon", nullptr, val));
        assert(val == L"D:\\Portable\\EditMarkdown-portable.exe,-102");
        assert(readTestStr(L"Software\\Classes\\EditMarkdown.Document\\Application", L"ApplicationIcon", val));
        assert(val == L"D:\\Portable\\EditMarkdown-portable.exe,0");
        assert(readTestStr(L"Software\\Classes\\EditMarkdown.Document\\shell\\open\\command", nullptr, val));
        assert(val == L"\"D:\\Portable\\EditMarkdown-portable.exe\" \"%1\"");

        assert(readTestStr(L"Software\\Classes\\Applications\\EditMarkdown-portable.exe\\DefaultIcon", nullptr, val));
        assert(val == L"D:\\Portable\\EditMarkdown-portable.exe,-102");
        assert(readTestStr(L"Software\\Classes\\Applications\\EditMarkdown-portable.exe\\shell\\open\\command", nullptr, val));
        assert(val == L"\"D:\\Portable\\EditMarkdown-portable.exe\" \"%1\"");

        assert(readTestStr(L"Software\\Edit Markdown\\Capabilities", L"ApplicationIcon", val));
        assert(val == L"D:\\Portable\\EditMarkdown-portable.exe,0");
        assert(readTestStr(L"Software\\RegisteredApplications", L"Edit Markdown", val));
        assert(val == L"Software\\Edit Markdown\\Capabilities");

        for (const wchar_t* ext : kMarkdownFileExtensions) {
            assert(readTestStr(L"Software\\Classes\\Applications\\EditMarkdown-portable.exe\\SupportedTypes", ext, val));
            assert(val.empty());
            assert(readTestStr(L"Software\\Edit Markdown\\Capabilities\\FileAssociations", ext, val));
            assert(val == L"EditMarkdown.Document");
            DWORD openWithType = 0;
            assert(readTestType(std::wstring(L"Software\\Classes\\") + ext + L"\\OpenWithProgids", L"EditMarkdown.Document", openWithType));
            assert(openWithType == REG_NONE);
            // 绝不覆写扩展名默认 ProgID
            assert(!readTestStr(std::wstring(L"Software\\Classes\\") + ext, nullptr, val));
        }

        // 幂等性校验：相同参数再次执行不产生变更
        const auto r2 = ensureMarkdownFileAssociations(exe1, opts);
        assert(r2.ok && !r2.changed);

        // 路径变更校验：可执行文件移动后同步更新 DefaultIcon 与 command
        const std::wstring exe2 = L"E:\\NewDir\\EditMarkdown.exe";
        const auto r3 = ensureMarkdownFileAssociations(exe2, opts);
        assert(r3.ok && r3.changed);
        assert(readTestStr(L"Software\\Classes\\EditMarkdown.Document\\DefaultIcon", nullptr, val));
        assert(val == L"E:\\NewDir\\EditMarkdown.exe,-102");
        assert(readTestStr(L"Software\\Classes\\Applications\\EditMarkdown.exe\\DefaultIcon", nullptr, val));
        assert(val == L"E:\\NewDir\\EditMarkdown.exe,-102");
    }

    auto requireCheck = [](bool cond, const char* expr, int line) {
        if (!cond) {
            std::fprintf(stderr, "Regression test failed at tests/core.cpp:%d: %s\n", line, expr);
            std::abort();
        }
    };
#define REQUIRE(expr) requireCheck(static_cast<bool>(expr), #expr, __LINE__)

    // Helper: collect all text leaves in a MathNode subtree
    auto collectMathText = [](const MathNode& root) -> std::wstring {
        std::wstring out;
        auto walk = [&](auto&& self, const MathNode& n) -> void {
            out += n.text;
            for (const auto& c : n.children) self(self, c);
            for (const auto& r : n.rows) {
                for (const auto& cell : r) self(self, cell);
            }
        };
        walk(walk, root);
        return out;
    };
    auto findNodeKind = [](const MathNode& root, MathNodeKind target) -> const MathNode* {
        const MathNode* found = nullptr;
        auto walk = [&](auto&& self, const MathNode& n) -> void {
            if (found) return;
            if (n.kind == target) {
                found = &n;
                return;
            }
            for (const auto& c : n.children) self(self, c);
            for (const auto& r : n.rows) {
                for (const auto& cell : r) self(self, cell);
            }
        };
        walk(walk, root);
        return found;
    };

    // [测试组 16] 数学解析与防死循环回归（深度压力、行距校验、撇号上标合并、前导脚本、算子/颜色/中缀分式/箭头/星号矩阵）
    {
        // 深度压力与防死循环（必须在毫秒级返回）
        const auto t0 = std::chrono::steady_clock::now();
        const auto deepBrace = parseLatexMath(L"\\frac{{{{{{{{{{{{{{{{{{{{a}}}}}}}}}}}}}}}}}}}}{b}");
        std::wstring manyDisp;
        for (int i = 0; i < 40; ++i) manyDisp += L"\\displaystyle ";
        manyDisp += L"x";
        const auto deepDisp = parseLatexMath(manyDisp);
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        REQUIRE(elapsedMs < 500);
        REQUIRE(deepBrace.kind == MathNodeKind::Frac || findNodeKind(deepBrace, MathNodeKind::Frac) != nullptr);
        REQUIRE(collectMathText(deepDisp).find(L'x') != std::wstring::npos);

        // skipOptionalRowSpacing 绝不误删下一行 [a, b]
        const auto alignedBracket = parseLatexMath(
            L"\\begin{aligned} x &= 1 \\\\\n[a, b] &= [0, 1] \\end{aligned}");
        REQUIRE(alignedBracket.kind == MathNodeKind::Matrix && alignedBracket.rows.size() == 2);
        REQUIRE(!alignedBracket.rows[1].empty());
        const std::wstring row1Col0 = collectMathText(alignedBracket.rows[1][0]);
        REQUIRE(row1Col0.find(L'[') != std::wstring::npos &&
                row1Col0.find(L'a') != std::wstring::npos &&
                row1Col0.find(L'b') != std::wstring::npos &&
                row1Col0.find(L']') != std::wstring::npos);

        // f'^2(x) 同时保留撇号 \u2032 与上标 2
        const auto primeSup = parseLatexMath(L"f'^2(x)");
        const MathNode* scPrime = findNodeKind(primeSup, MathNodeKind::Scripts);
        REQUIRE(scPrime != nullptr && scPrime->children.size() >= 3);
        const std::wstring supTxt = collectMathText(scPrime->children[2]);
        REQUIRE(supTxt.find(L'\u2032') != std::wstring::npos && supTxt.find(L'2') != std::wstring::npos);

        // 前导无基底上下标 ^{14}_6 C
        const auto leadSc = parseLatexMath(L"^{14}_6 C");
        const MathNode* scLead = findNodeKind(leadSc, MathNodeKind::Scripts);
        REQUIRE(scLead != nullptr && scLead->children.size() >= 3);
        REQUIRE(collectMathText(scLead->children[1]).find(L'6') != std::wstring::npos);
        REQUIRE(collectMathText(scLead->children[2]).find(L"14") != std::wstring::npos);

        // \bmod 输出 mod（不含 bmod）
        const auto bmodAst = parseLatexMath(L"a \\bmod n");
        const std::wstring bmodTxt = collectMathText(bmodAst);
        REQUIRE(bmodTxt.find(L"mod") != std::wstring::npos && bmodTxt.find(L"bmod") == std::wstring::npos);

        // \operatorname*{argmax}_x 底座为 BigOp
        const auto opStar = parseLatexMath(L"\\operatorname*{argmax}_x");
        const MathNode* scOp = findNodeKind(opStar, MathNodeKind::Scripts);
        REQUIRE(scOp != nullptr && !scOp->children.empty());
        REQUIRE(scOp->children[0].style == MathStyle::BigOp && scOp->children[0].isNamedOp);

        // \mathtt{x_1} 生成 Scripts（非裸字符串）
        const auto ttAst = parseLatexMath(L"\\mathtt{x_1}");
        const MathNode* scTt = findNodeKind(ttAst, MathNodeKind::Scripts);
        REQUIRE(scTt != nullptr && !scTt->children.empty() && scTt->children[0].style == MathStyle::Mono);

        // {\color{red} x+y} 生成 Color
        const auto colAst = parseLatexMath(L"{\\color{red} x+y}");
        const MathNode* colNode = findNodeKind(colAst, MathNodeKind::Color);
        REQUIRE(colNode != nullptr && colNode->colorName == L"red");

        // ~ 生成 Space
        const auto tildeAst = parseLatexMath(L"a~b");
        REQUIRE(findNodeKind(tildeAst, MathNodeKind::Space) != nullptr);

        // {a \over b} 与 {n \choose k} 生成 Frac
        const auto overAst = parseLatexMath(L"{a \\over b}");
        const MathNode* overFrac = findNodeKind(overAst, MathNodeKind::Frac);
        REQUIRE(overFrac != nullptr && overFrac->hasBar);
        const auto chooseAst = parseLatexMath(L"{n \\choose k}");
        const MathNode* chooseFrac = findNodeKind(chooseAst, MathNodeKind::Frac);
        REQUIRE(chooseFrac != nullptr && !chooseFrac->hasBar);

        // \xrightarrow[g]{f} 生成 ExtArrow
        const auto xarrAst = parseLatexMath(L"\\xrightarrow[g]{f}");
        const MathNode* xarr = findNodeKind(xarrAst, MathNodeKind::ExtArrow);
        REQUIRE(xarr != nullptr && xarr->children.size() >= 2);
        REQUIRE(collectMathText(xarr->children[0]).find(L'f') != std::wstring::npos);
        REQUIRE(collectMathText(xarr->children[1]).find(L'g') != std::wstring::npos);

        // \begin{bmatrix*}[r] -1 & 2 \end{bmatrix*} 与 \begin{dcases}
        const auto bmatStar = parseLatexMath(L"\\begin{bmatrix*}[r] -1 & 2 \\end{bmatrix*}");
        REQUIRE(bmatStar.kind == MathNodeKind::Matrix && bmatStar.leftDelim == L"[" && bmatStar.rightDelim == L"]");
        REQUIRE(bmatStar.rows.size() == 1 && bmatStar.rows[0].size() == 2);
        const auto dcasesAst = parseLatexMath(L"\\begin{dcases} x & x > 0 \\\\ 0 & x \\le 0 \\end{dcases}");
        REQUIRE(dcasesAst.kind == MathNodeKind::Matrix && dcasesAst.isCases && dcasesAst.displayOverride == 1);

        // 顶层 a &= 1 \\ b &= 2 第 0 行正确按 & 拆列
        const auto topAligned = parseLatexMath(L"a &= 1 \\\\ b &= 2");
        REQUIRE(topAligned.kind == MathNodeKind::Matrix && topAligned.rows.size() == 2);
        REQUIRE(topAligned.rows[0].size() == 2 && topAligned.rows[1].size() == 2);

        // \not\leq -> ≰，\imath / \jmath
        REQUIRE(collectMathText(parseLatexMath(L"\\not\\leq")).find(L'\u2270') != std::wstring::npos);
        REQUIRE(collectMathText(parseLatexMath(L"\\imath + \\jmath")).find(L'\u0131') != std::wstring::npos);
        REQUIRE(collectMathText(parseLatexMath(L"\\imath + \\jmath")).find(L'\u0237') != std::wstring::npos);

        // 未闭合 {\left( x+y} + z 不吞掉外层 } 与 + z
        const auto unclosedLeft = parseLatexMath(L"{\\left( x+y} + z");
        const std::wstring unclosedTxt = collectMathText(unclosedLeft);
        REQUIRE(unclosedTxt.find(L'z') != std::wstring::npos);
        REQUIRE(unclosedLeft.kind == MathNodeKind::Row && unclosedLeft.children.size() >= 3);
    }

    // [测试组 17] Markdown 数学提取器回归（跨行代码、URL、表格、CJK 货币、围栏、嵌套列表、$$$、标准 LaTeX 定界符）
    {
        // 多行行内代码零提取且无哨兵泄漏
        const auto mlCode = extractMarkdownMath("`code $x$\n$y$`");
        REQUIRE(mlCode.items.empty());
        REQUIRE(mlCode.markdown.find("\xEE\x80\x80") == std::string::npos);

        // 链接 URL 中的 $ 保持原样
        const auto linkUrl = extractMarkdownMath("[a](https://ex.com/$a/$b)");
        REQUIRE(linkUrl.items.empty());
        REQUIRE(linkUrl.markdown.find("https://ex.com/$a/$b") != std::string::npos);

        // 表格单元格内绝对值与货币
        const auto tblAbs = extractMarkdownMath("| $|a| = |b|$ |");
        REQUIRE(tblAbs.items.size() == 1 && tblAbs.items[0].latex == "|a| = |b|");
        const auto tblCurr = extractMarkdownMath("| $5|$10 |");
        REQUIRE(tblCurr.items.empty() && tblCurr.markdown.find("| $5|$10 |") != std::string::npos);

        // CJK + 货币 $5 不吞噬后续公式
        const auto cjkCurr = extractMarkdownMath("\xE4\xBB\xB7\xE6\xA0\xBC$5\xEF\xBC\x8C\xE5\x85\xAC\xE5\xBC\x8F$x+1$");
        REQUIRE(cjkCurr.items.size() == 1 && cjkCurr.items[0].latex == "x+1");
        REQUIRE(cjkCurr.markdown.find("$5") != std::string::npos);

        // 引用块未闭合围栏退出引用后紧跟 $E=mc^2$ 正常提取
        const auto qUnclosed = extractMarkdownMath("> ```cpp\n> int a = 1;\n$E=mc^2$\n");
        REQUIRE(qUnclosed.items.size() == 1 && qUnclosed.items[0].latex == "E=mc^2");

        // 顶层围栏内 `> ``` ` 不提前关闭围栏
        const auto topFence = extractMarkdownMath("```text\n> ```\n$not_math$\n```\n");
        REQUIRE(topFence.items.empty());

        // 4 空格嵌套列表内 $x^2$ 与 $$ 正常提取
        const auto nestedList = extractMarkdownMath("- outer\n  - inner\n    $x^2$\n\n    $$\n    y^2\n    $$\n");
        REQUIRE(nestedList.items.size() == 2);
        REQUIRE(nestedList.items[0].latex == "x^2" && nestedList.items[1].latex == "y^2");

        // $$$ 不误判为块级公式
        const auto tripleDollar = extractMarkdownMath("$$$\nnot math\n$$$\n");
        REQUIRE(tripleDollar.items.empty());

        // 多行 $$ 闭合行尾部跟随文本与行内公式
        const auto trailingClose = extractMarkdownMath("$$\na + b\n$$ where $x>0$.\n");
        REQUIRE(trailingClose.items.size() == 2);
        REQUIRE(trailingClose.items[0].display && trailingClose.items[0].latex == "a + b");
        REQUIRE(!trailingClose.items[1].display && trailingClose.items[1].latex == "x>0");

        // 标准 LaTeX \(...\)、\[...\] 与裸 \begin{align}...\end{align}
        const auto stdLatex = extractMarkdownMath(
            "Inline \\(a+b\\)\n\n\\[c^2 = a^2 + b^2\\]\n\n\\begin{align}\nx &= 1 \\\\\ny &= 2\n\\end{align}\n");
        REQUIRE(stdLatex.items.size() == 3);
        REQUIRE(!stdLatex.items[0].display && stdLatex.items[0].latex == "a+b");
        REQUIRE(stdLatex.items[1].display && stdLatex.items[1].latex == "c^2 = a^2 + b^2");
        REQUIRE(stdLatex.items[2].display && stdLatex.items[2].latex.find("\\begin{align}") != std::string::npos);
    }

    // [测试组 18] 代码词法与 Markdown 高亮回归
    {
        // PowerShell / Batch / Bash 反斜杠不吞后续代码
        const std::string ps = "$p = \"C:\\a\\\"; if ($true) { Write-Output 1 }";
        const auto psSp = tokenizeCode(ps, "powershell");
        REQUIRE(tokenAt(psSp, ps.find("if")) == CodeToken::Control);

        const std::string bat = "set P=\"C:\\a\\\"\nif exist a echo ok";
        const auto batSp = tokenizeCode(bat, "bat");
        REQUIRE(tokenAt(batSp, bat.find("if")) == CodeToken::Control);

        const std::string sh = "x='\\'; if true; then echo 1; fi";
        const auto shSp = tokenizeCode(sh, "bash");
        REQUIRE(tokenAt(shSp, sh.find("if")) == CodeToken::Control);

        // Rust 多字节字符字面量 '中' 与原始字符串 r#"..."#
        const std::string rs = "let c = '\xE4\xB8\xAD'; let s = r#\"{\"k\":\"v\"}\"#; fn f() {}";
        const auto rsSp = tokenizeCode(rs, "rust");
        REQUIRE(tokenAt(rsSp, rs.find("'\xE4\xB8\xAD'")) == CodeToken::String);
        REQUIRE(tokenAt(rsSp, rs.find("r#\"")) == CodeToken::String);
        REQUIRE(tokenAt(rsSp, rs.find("fn")) == CodeToken::Keyword);

        // C++ LR"(a\nb)" 与非法分隔符 R"abc"; foo(1);
        const std::string cppRaw = "const wchar_t* w = LR\"(a\\nb)\"; auto s = R\"abc\"; foo(1);";
        const auto cppRawSp = tokenizeCode(cppRaw, "cpp");
        REQUIRE(tokenAt(cppRawSp, cppRaw.find("LR\"(")) == CodeToken::String);
        REQUIRE(tokenAt(cppRawSp, cppRaw.find("foo")) == CodeToken::Function);

        // JS 多行除法不误判正则 & 嵌套模板字符串
        const std::string jsDiv = "const r = a\n / b / c;";
        const auto jsDivSp = tokenizeCode(jsDiv, "js");
        REQUIRE(tokenAt(jsDivSp, jsDiv.find("/ b")) != CodeToken::Regex);

        const std::string jsTpl = "const s = `a ${`b`} ${x || \"}\"}`; return 1;";
        const auto jsTplSp = tokenizeCode(jsTpl, "js");
        REQUIRE(tokenAt(jsTplSp, jsTpl.find("return")) == CodeToken::Control);

        // CSS url(https://...) 与 @media 嵌套选择器
        const std::string css = "a { background: url(https://a.com); } @media screen { .card { color: red; } }";
        const auto cssSp = tokenizeCode(css, "css");
        REQUIRE(tokenAt(cssSp, css.find("//a.com")) != CodeToken::Comment);
        const CodeToken cardTok = tokenAt(cssSp, css.find(".card"));
        REQUIRE(cardTok == CodeToken::Tag || cardTok == CodeToken::Function);
        REQUIRE(tokenAt(cssSp, css.find("color")) == CodeToken::Attribute);

        // HTML <script> 内 `<len` 不吞 `</script>`
        const std::string html = "<script>for(i=0;i<len;i++){}</script><div class=\"ok\"></div>";
        const auto htmlSp = tokenizeCode(html, "html");
        REQUIRE(tokenAt(htmlSp, html.find("script>")) == CodeToken::Tag);
        REQUIRE(tokenAt(htmlSp, html.find("div")) == CodeToken::Tag);
        REQUIRE(tokenAt(htmlSp, html.find("class")) == CodeToken::Attribute);

        // math 语言分发命中 LaTeX 词法 + 新语言归一化与分词
        const auto mathSp = tokenizeCode("\\frac{1}{2}", "math");
        REQUIRE(tokenAt(mathSp, 0) == CodeToken::Keyword || tokenAt(mathSp, 0) == CodeToken::Function);
        REQUIRE(normalizeCodeLang("php") == "php");
        REQUIRE(normalizeCodeLang("rb") == "ruby");
        REQUIRE(normalizeCodeLang("lua") == "lua");
        REQUIRE(normalizeCodeLang("md") == "markdown");
        REQUIRE(normalizeCodeLang("zig") == "zig");
        REQUIRE(!tokenizeCode("-- lua comment\nlocal x = 1", "lua").empty());
        REQUIRE(!tokenizeCode("const x: i32 = 42;", "zig").empty());

        // tokenizeCodeForUtf16 含中文与 4 字节 Emoji 偏移精确对齐
        // "const s = \"中😀\"; int n = 42;"
        // UTF-16: "const s = \"" (11) + '中'(1) + '😀'(2) + "\"; int n = " (11) => '42' starts at 25, len 2
        const std::string u16Src = "const s = \"\xE4\xB8\xAD\xF0\x9F\x98\x80\"; int n = 42;";
        const auto u16Sp = tokenizeCodeForUtf16(u16Src, "cpp");
        bool found42At25 = false;
        for (const auto& sp : u16Sp) {
            if (sp.token == CodeToken::Number && sp.start == 25 && sp.length == 2) {
                found42At25 = true;
                break;
            }
        }
        REQUIRE(found42At25);

        // Markdown highlight() 回归
        const std::string fPy = "```python\n>>> print(1)\n```\n";
        const auto fPySt = highlight(fPy);
        REQUIRE(fPySt[fPy.find(">>>")] != Quote);

        const std::string unclosedTick = "a `unclosed **bold** $x^2$\n";
        const auto unclosedTickSt = highlight(unclosedTick);
        REQUIRE(unclosedTickSt[unclosedTick.find("bold")] == Strong);
        REQUIRE(isMathSyntax(unclosedTickSt[unclosedTick.find("x^2")]));

        const std::string nestedBold = "**bold `code` $x^2$**\n";
        const auto nestedBoldSt = highlight(nestedBold);
        REQUIRE(nestedBoldSt[nestedBold.find("bold")] == Strong);
        REQUIRE(nestedBoldSt[nestedBold.find("code")] == Code);
        REQUIRE(isMathSyntax(nestedBoldSt[nestedBold.find("x^2")]));

        const std::string richInline = "***bi*** ==hi== %%note%% \xE4\xB8\xAD\xE6\x96\x87_\xE6\xB5\x8B\xE8\xAF\x95_\xE6\x96\x87\xE5\xAD\x97\n";
        const auto richSt = highlight(richInline);
        REQUIRE(richSt[richInline.find("bi")] == StrongItalic);
        REQUIRE(richSt[richInline.find("hi")] == Highlight);
        REQUIRE(richSt[richInline.find("note")] == Comment);
        REQUIRE(richSt[richInline.find("\xE6\xB5\x8B\xE8\xAF\x95")] == Normal);

        const std::string tblBody = "| A | B |\n|---|---|\na | b\n";
        const auto tblBodySt = highlight(tblBody);
        REQUIRE(tblBodySt[tblBody.find("a | b") + 2] == TablePipe);

        const std::string headingCallout = "# Title $x$\n> [!NOTE] $y$\n";
        const auto hcSt = highlight(headingCallout);
        REQUIRE(isMathSyntax(hcSt[headingCallout.find("x")]));
        REQUIRE(isMathSyntax(hcSt[headingCallout.find("y")]));

        const std::string listFence = "- a\n  - b\n    ```cpp\n    int x = 1;\n    ```\n";
        const auto lfSt = highlight(listFence);
        REQUIRE(lfSt[listFence.find("int")] == CodeKeyword || lfSt[listFence.find("int")] == CodeType);
        REQUIRE(lfSt[listFence.find("1")] == CodeNumber);
    }

    // [测试组 19] Flowchart 与 Mindmap 解析回归
    {
        const std::string flowShapes =
            "flowchart LR\n"
            "  A[/Trap\\] --> B[\\ParaAlt\\] --> C[/Para/]; D --> E\n";
        const FlowGraph g1 = parseFlowchart(flowShapes, "mermaid", 0);
        REQUIRE(g1.valid && g1.nodes.size() == 5 && g1.edges.size() == 3);
        REQUIRE(g1.nodes[0].id == "A" && g1.nodes[0].shape == FlowNodeShape::Trapezoid && g1.nodes[0].label == L"Trap");
        REQUIRE(g1.nodes[1].id == "B" && g1.nodes[1].shape == FlowNodeShape::ParallelogramAlt && g1.nodes[1].label == L"ParaAlt");
        REQUIRE(g1.nodes[2].id == "C" && g1.nodes[2].shape == FlowNodeShape::Parallelogram && g1.nodes[2].label == L"Para");

        const std::string flowArrows =
            "flowchart TD\n"
            "  A-.->B\n"
            "  C-.-D\n"
            "  E-. yes .->F\n"
            "  A -.- B -.-> C\n"
            "  G(Step (1)) --> H[arr[0]]\n";
        const FlowGraph g2 = parseFlowchart(flowArrows, "mermaid", 0);
        REQUIRE(g2.valid && g2.nodes.size() == 8 && g2.edges.size() == 6);
        REQUIRE(g2.edges[0].style == FlowEdgeStyle::Dashed && g2.edges[0].arrowEnd);
        REQUIRE(g2.edges[1].style == FlowEdgeStyle::Dashed && !g2.edges[1].arrowEnd);
        REQUIRE(g2.edges[2].style == FlowEdgeStyle::Dashed && g2.edges[2].label == L"yes");
        REQUIRE(g2.edges[3].style == FlowEdgeStyle::Dashed && !g2.edges[3].arrowEnd);
        REQUIRE(g2.edges[4].style == FlowEdgeStyle::Dashed && g2.edges[4].arrowEnd);
        REQUIRE(g2.nodes[6].label == L"Step (1)" && g2.nodes[7].label == L"arr[0]");

        // Mindmap 回归：括号平衡、行尾注释、路径反斜杠、__init__ 与 4 空格缩进围栏隔离
        const std::string mmSrc =
            "mindmap\n"
            "  root((Main))\n"
            "    (a + b) * (c + d)\n"
            "    node[Title] %% note\n"
            "    C:\\\\new\\\\node\n"
            "    __init__\n";
        const MindmapDoc mm = parseMindmap(mmSrc, "mermaid", 0);
        REQUIRE(mm.valid && mm.root.children.size() == 4);
        REQUIRE(mm.root.children[0].text == L"(a + b) * (c + d)");
        REQUIRE(mm.root.children[1].shape == MindmapNodeShape::Rect && mm.root.children[1].text == L"Title");
        REQUIRE(mm.root.children[2].text == L"C:\\new\\node");
        REQUIRE(mm.root.children[3].text == L"__init__");

        const std::string indentedFenceDoc =
            "Example:\n\n"
            "    ```mermaid\n"
            "    mindmap\n"
            "      ignored\n"
            "    ```\n\n"
            "```mermaid\n"
            "mindmap\n"
            "  real\n"
            "```\n";
        const auto fences = scanFencedCodeBlocks(indentedFenceDoc);
        REQUIRE(fences.size() == 1 && fences[0].normLang == "mermaid" && fences[0].openFenceLine == 7);
    }

    // [测试组 20] 零拷贝写盘重载与栈数组快捷键匹配回归
    {
        const auto tmpPath = std::filesystem::current_path() /
            (L"moying_sv_write_" + std::to_wstring(GetCurrentProcessId()) + L".md");
        struct TempFileGuard {
            std::filesystem::path p;
            ~TempFileGuard() {
                std::error_code ec;
                std::filesystem::remove(p, ec);
            }
        } tmpGuard{tmpPath};
        const std::string payload = "# Zero-Copy Write\n\n\xE4\xB8\xAD\xE6\x96\x87\xE5\x86\x85\xE5\xAE\xB9 $x^2$\n";
        std::wstring err;
        REQUIRE(writeDocument(tmpPath.wstring(), std::string_view(payload), true, err));
        Document loaded{};
        REQUIRE(readDocument(tmpPath.wstring(), loaded, err));
        REQUIRE(loaded.bom && loaded.utf8 == payload);

        REQUIRE(writeDocument(tmpPath.wstring(), std::string_view(payload), false, err));
        Document loadedNoBom{};
        REQUIRE(readDocument(tmpPath.wstring(), loadedNoBom, err));
        REQUIRE(!loadedNoBom.bom && loadedNoBom.utf8 == payload);

        // HotkeyManager::matchChordInto 与 matchChord 完全一致
        HotkeyManager hk;
        const std::vector<KeyChord> probeChords = {
            hk.chordFor(HotkeyAction::Save),
            hk.chordFor(HotkeyAction::ToggleBold),
            KeyChord{kModCtrl, VK_ADD},
            KeyChord{kModCtrl, VK_SUBTRACT},
            KeyChord{kModCtrl, VK_NUMPAD0},
            KeyChord{kModCtrl | kModAlt | kModShift, 'Q'},
        };
        for (const KeyChord& ch : probeChords) {
            const auto vecMatches = hk.matchChord(ch);
            std::array<HotkeyAction, 4> arrMatches{};
            const size_t n = hk.matchChordInto(ch, arrMatches);
            REQUIRE(n == std::min(vecMatches.size(), arrMatches.size()));
            for (size_t i = 0; i < n; ++i) {
                REQUIRE(arrMatches[i] == vecMatches[i]);
            }
        }
        // 多重冲突匹配校验
        const KeyChord sharedChord{kModCtrl | kModAlt, 'J'};
        hk.setChord(HotkeyAction::ToggleBold, sharedChord);
        hk.setChord(HotkeyAction::ToggleItalic, sharedChord);
        const auto conflictVec = hk.matchChord(sharedChord);
        std::array<HotkeyAction, 4> conflictArr{};
        const size_t cn = hk.matchChordInto(sharedChord, conflictArr);
        REQUIRE(cn == 2 && conflictVec.size() == 2);
        REQUIRE(conflictArr[0] == conflictVec[0] && conflictArr[1] == conflictVec[1]);
    }
#undef REQUIRE
    return 0;
}
