// ============================================================================
// @file    tests/core.cpp
// @module  tests.core
// @layer   Test
// @brief   Standalone unit and regression test suite for non-UI core, parser, layout, and platform modules.
// @deps    apple_corners.h, document.h, file_assoc.h, flowchart.h, fonts.h, hotkeys.h, markdown.h, math_ast.h, mindmap.h, single_instance.h, syntax.h, tab_bar.h, theme.h, Win32 (User32/Advapi32/GDI), C++17 STL
// @exports main() test runner executable (zero-exit on pass, exception diagnostics and exit 1 on failure)
// @index
//   [SECTION:TEST_HELPERS] Shared luminance and token lookup helpers
//   [SECTION:TEST_MARKDOWN_HIGHLIGHT] Basic Markdown editor highlighting
//   [SECTION:TEST_SYNTAX_TOKENIZER] Code language aliases, tokenization, UTF-16 spans, and palettes
//   [SECTION:TEST_MARKDOWN_MATH_HIGHLIGHT] Rich Markdown, math, table, and callout highlighting
//   [SECTION:TEST_MATH_EXTRACTION_AND_AST] Markdown math extraction and LaTeX AST parser
//   [SECTION:TEST_RTF_AND_BLANK_SPACERS] System defaults, RTF preview rendering, and blank-line spacers
//   [SECTION:TEST_THEME_PALETTE] Material You light/dark palettes and accent presets
//   [SECTION:TEST_APPLE_CORNERS] Concentric radii and continuous squircle corner geometry
//   [SECTION:TEST_DOCUMENT_IO] UTF-8/BOM document read/write round-trip and validation
//   [SECTION:TEST_TAB_BAR] Tab bar layout, scrolling, hit-testing, drag reorder, and labels
//   [SECTION:TEST_HOTKEYS_AND_I18N] Hotkey defaults, conflicts, JSON persistence, and localization
//   [SECTION:TEST_FONTS] System font catalog, presets, cache prewarm, and script-run splitting
//   [SECTION:TEST_MINDMAP] Fenced block scanning, Markdown/Mermaid mindmap parsing, and tree layout
//   [SECTION:TEST_FLOWCHART] Mermaid flowchart parsing, back-edges, subgraphs, and layered layout
//   [SECTION:TEST_LINE_WIDTH_SETTING] Readable line-width default and toggle hotkey wiring
//   [SECTION:TEST_SINGLE_INSTANCE] Launch CLI parsing, IPC payload codec, mutex, and WM_COPYDATA
//   [SECTION:TEST_WORKSPACE_LAYOUT] Split-pane ratios, rail insets, and scrollbar gutter math
//   [SECTION:TEST_FILE_ASSOC] Shell icon/command formatting and isolated HKCU registry registration
//   [SECTION:TEST_REGRESSIONS_MATH] Release-active REQUIRE regressions for LaTeX AST and math extraction
//   [SECTION:TEST_REGRESSIONS_SYNTAX_AND_MD] Release-active REQUIRE regressions for tokenizer and highlighter
//   [SECTION:TEST_REGRESSIONS_DIAGRAMS_AND_CORE] Release-active REQUIRE regressions for diagrams, I/O, and hotkeys
// @invariants
//   - All filesystem and registry side effects use temp or PID-scoped paths/HKCU keys and clean up after themselves.
//   - All test suites use REQUIRE() so assertions remain active under Release (-DNDEBUG) and unwind RAII guards on failure.
//   - Suite runs headless without visible windows (IPC delivery test creates an HWND_MESSAGE receiver only).
// ============================================================================

#include "apple_corners.h"
#include "document.h"
#include "file_assoc.h"
#include "flowchart.h"
#include "fonts.h"
#include "hotkeys.h"
#include "dx_loader.h"
#include "incremental_reflow.h"
#include "large_doc.h"
#include "markdown.h"
#include "math_ast.h"
#include "mindmap.h"
#include "preview_link.h"
#include "scroll_sync.h"
#include "single_instance.h"
#include "spring_value.h"
#include "syntax.h"
#include "tab_bar.h"
#include "theme.h"
#include "vsync_clock.h"
#include "md4c.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <thread>

// ----------------------------------------------------------------------------
// [SECTION:TEST_HELPERS] Shared Luminance, Token Lookup, and Release-Active REQUIRE Helpers
// ----------------------------------------------------------------------------
namespace {
struct RequireFailure : std::runtime_error {
    using std::runtime_error::runtime_error;
};

void requireCheck(bool cond, const char* expr, int line) {
    if (!cond) {
        throw RequireFailure(
            std::string("Test assertion failed at tests/core.cpp:") +
            std::to_string(line) + ": " + expr);
    }
}

#define REQUIRE(expr) requireCheck(static_cast<bool>(expr), #expr, __LINE__)

// RAII cleanup guard for PID-scoped temporary files and directories.
struct TempPathGuard {
    std::filesystem::path path;
    ~TempPathGuard() {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    }
};

// ITU-R BT.601 perceived luminance in [0, 255] for palette contrast checks.
int luminance(COLORREF c) {
    return (299 * GetRValue(c) + 587 * GetGValue(c) + 114 * GetBValue(c)) / 1000;
}

// Returns the syntax token covering a byte or UTF-16 offset, defaulting to Plain.
moying::CodeToken tokenAt(const std::vector<moying::CodeTokenSpan>& spans, size_t offset) {
    for (const auto& sp : spans) {
        if (offset >= sp.start && offset < sp.start + sp.length) return sp.token;
    }
    return moying::CodeToken::Plain;
}
}

int main() try {
    using namespace moying;
    const std::wstring testPid = std::to_wstring(GetCurrentProcessId());

    // ----------------------------------------------------------------------------
    // [SECTION:TEST_MARKDOWN_HIGHLIGHT] Basic Markdown Editor Highlighting
    // ----------------------------------------------------------------------------
    // Verify byte-exact span lengths and core heading, strong, and inline code styles.
    const auto styled = highlight("# title\n\n**bold** and `code`\n");
    REQUIRE(styled.size() == 29);
    REQUIRE(styled[0] == Heading);
    REQUIRE(styled[2] == Heading);
    REQUIRE(styled[9] == Strong);
    REQUIRE(styled[11] == Strong);
    REQUIRE(styled[22] == Code);
    REQUIRE(styled[25] == Code);

    // Verify blockquotes, task list markers, Markdown links, and fenced code blocks.
    const std::string_view multiSrc = "> quote\n- [x] task\n[link](https://example.com)\n```\ncode\n```\n";
    const auto multi = highlight(multiSrc);
    REQUIRE(multi[0] == Quote);
    REQUIRE(multi[8] == Marker);
    REQUIRE(multi[10] == Marker);
    const auto linkPos = multiSrc.find("[link]");
    REQUIRE(multi[linkPos] == Link);
    const auto fencePos = multiSrc.find("```");
    REQUIRE(multi[fencePos] == Fence);
    REQUIRE(multi[fencePos + 4] == Code);

    // ----------------------------------------------------------------------------
    // [SECTION:TEST_SYNTAX_TOKENIZER] Code Language Aliases, Tokenization, UTF-16 Spans, and Palettes
    // ----------------------------------------------------------------------------
    {
        // Language alias normalization, math-fence classification, and UI display labels.
        REQUIRE(normalizeCodeLang("C++") == "cpp");
        REQUIRE(normalizeCodeLang("tsx") == "tsx");
        REQUIRE(normalizeCodeLang("py") == "python");
        REQUIRE(normalizeCodeLang("ps1") == "powershell");
        REQUIRE(isMathFenceLang("math"));
        REQUIRE(isMathFenceLang("KaTeX"));
        REQUIRE(!isMathFenceLang("latex"));
        REQUIRE(displayCodeLang("cpp") == L"C++");
        REQUIRE(displayCodeLang("ts") == L"TypeScript");

        // C++ tokenization: preprocessor includes, multiline comments, keywords, numbers, and escapes.
        const std::string cpp = "#include <vector>\n/* multi\nline */\nint main() {\n    if (true) return 42;\n    const char* s = \"hi\\n\";\n}\n";
        const auto cppSpans = tokenizeCode(cpp, "cpp");
        REQUIRE(tokenAt(cppSpans, cpp.find("#include")) == CodeToken::Preprocessor);
        REQUIRE(tokenAt(cppSpans, cpp.find("<vector>")) == CodeToken::String);
        REQUIRE(tokenAt(cppSpans, cpp.find("multi")) == CodeToken::Comment);
        REQUIRE(tokenAt(cppSpans, cpp.find("line")) == CodeToken::Comment);
        REQUIRE(tokenAt(cppSpans, cpp.find("int ")) == CodeToken::Keyword);
        REQUIRE(tokenAt(cppSpans, cpp.find("main")) == CodeToken::Function);
        REQUIRE(tokenAt(cppSpans, cpp.find("if ")) == CodeToken::Control);
        REQUIRE(tokenAt(cppSpans, cpp.find("true")) == CodeToken::Constant);
        REQUIRE(tokenAt(cppSpans, cpp.find("return")) == CodeToken::Control);
        REQUIRE(tokenAt(cppSpans, cpp.find("42")) == CodeToken::Number);
        REQUIRE(tokenAt(cppSpans, cpp.find("\"hi")) == CodeToken::String);
        REQUIRE(tokenAt(cppSpans, cpp.find("\\n")) == CodeToken::Escape);

        // Python tokenization: decorators, defs, type annotations, comments, and f-strings.
        const std::string py = "@dataclass\ndef foo(x: int) -> str:\n    # note\n    return f\"val={x}\"\n";
        const auto pySpans = tokenizeCode(py, "python");
        REQUIRE(tokenAt(pySpans, py.find("@dataclass")) == CodeToken::Preprocessor);
        REQUIRE(tokenAt(pySpans, py.find("def ")) == CodeToken::Keyword);
        REQUIRE(tokenAt(pySpans, py.find("foo")) == CodeToken::Function);
        REQUIRE(tokenAt(pySpans, py.find("int")) == CodeToken::Type);
        REQUIRE(tokenAt(pySpans, py.find("# note")) == CodeToken::Comment);
        REQUIRE(tokenAt(pySpans, py.find("return")) == CodeToken::Control);

        // JSON tokenization: object keys as attributes vs string values, numbers, and booleans.
        const std::string json = "{\"name\": \"Moying\", \"ver\": 2, \"ok\": true}";
        const auto jsonSpans = tokenizeCode(json, "json");
        REQUIRE(tokenAt(jsonSpans, json.find("\"name\"")) == CodeToken::Attribute);
        REQUIRE(tokenAt(jsonSpans, json.find("\"Moying\"")) == CodeToken::String);
        REQUIRE(tokenAt(jsonSpans, json.find("2")) == CodeToken::Number);
        REQUIRE(tokenAt(jsonSpans, json.find("true")) == CodeToken::Constant);

        // HTML tokenization: element tags, attribute names/values, and comments.
        const std::string html = "<div class=\"card\"><!-- c --></div>";
        const auto htmlSpans = tokenizeCode(html, "html");
        REQUIRE(tokenAt(htmlSpans, html.find("div")) == CodeToken::Tag);
        REQUIRE(tokenAt(htmlSpans, html.find("class")) == CodeToken::Attribute);
        REQUIRE(tokenAt(htmlSpans, html.find("\"card\"")) == CodeToken::String);
        REQUIRE(tokenAt(htmlSpans, html.find("<!--")) == CodeToken::Comment);

        // CSS tokenization: selectors, properties, hex colors, and dimensioned numbers.
        const std::string css = ".card { color: #ff00aa; margin: 12px; }";
        const auto cssSpans = tokenizeCode(css, "css");
        REQUIRE(tokenAt(cssSpans, css.find(".card")) == CodeToken::Tag);
        REQUIRE(tokenAt(cssSpans, css.find("color")) == CodeToken::Attribute);
        REQUIRE(tokenAt(cssSpans, css.find("#ff00aa")) == CodeToken::Constant);
        REQUIRE(tokenAt(cssSpans, css.find("12px")) == CodeToken::Number);

        // UTF-16 span projection must stay aligned after multi-byte UTF-8 CJK comments.
        const std::string cjkCpp = "// 中文注释\nreturn 1;\n";
        const auto u16Spans = tokenizeCodeForUtf16(cjkCpp, "cpp");
        const std::wstring wide = toWide(cjkCpp);
        const size_t retU16 = wide.find(L"return");
        REQUIRE(tokenAt(u16Spans, retU16) == CodeToken::Control);

        // VS Code code palettes: dark/light background luminance and keyword-vs-control contrast.
        const auto vsDark = vscodeCodePalette(true);
        const auto vsLight = vscodeCodePalette(false);
        REQUIRE(luminance(vsDark.bg) < 50);
        REQUIRE(luminance(vsLight.bg) > 220);
        REQUIRE(vsDark.tokens[static_cast<size_t>(CodeToken::Keyword)] != vsDark.tokens[static_cast<size_t>(CodeToken::Control)]);
        REQUIRE(vsLight.tokens[static_cast<size_t>(CodeToken::Keyword)] != vsLight.tokens[static_cast<size_t>(CodeToken::Control)]);
    }

    // ----------------------------------------------------------------------------
    // [SECTION:TEST_MARKDOWN_MATH_HIGHLIGHT] Rich Markdown, Math, Table, and Callout Highlighting
    // ----------------------------------------------------------------------------
    {
        // Combined Markdown highlighting: code tokens, math delimiters/ops, currency exclusion ($5/$10), tables, nested lists, intra-word underscores, and balanced-paren URLs.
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
        REQUIRE(st.size() == md.size());
        REQUIRE(st[md.find("int")] == CodeKeyword);
        REQUIRE(st[md.find("1;")] == CodeNumber);
        REQUIRE(st[md.find("$a_1")] == MathDelim);
        REQUIRE(st[md.find("a_1")] == Math);
        REQUIRE(st[md.find("_1")] == MathOperator);
        REQUIRE(st[md.find("1 +")] == MathNumber);
        REQUIRE(st[md.find("$5")] == Normal);
        REQUIRE(st[md.find("$$\n\\frac")] == MathDelim);
        REQUIRE(st[md.find("\\frac")] == MathCommand);
        REQUIRE(st[md.find("{a}")] == MathBracket);
        REQUIRE(st[md.find("| ---")] == TablePipe);
        REQUIRE(st[md.find("| a")] == TablePipe);
        REQUIRE(st[md.find("- nested")] == Marker);
        REQUIRE(st[md.find("bar")] == Normal);
        REQUIRE(st[md.find("(lang))") + 6] == Link);
        REQUIRE(st[md.find("\n---") + 1] == Marker);

        // Blockquote callouts ([!tip]) containing inline math and multiline aligned display blocks with mixed '>' prefixes.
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
        REQUIRE(cst.size() == calloutDoc.size());
        REQUIRE(cst[calloutDoc.find("[!tip]")] == Heading);
        REQUIRE(cst[calloutDoc.find("\\displaystyle")] == MathKeyword);
        REQUIRE(cst[calloutDoc.find("\\int\\sec")] == MathCommand);
        REQUIRE(cst[calloutDoc.find("\\,dx")] == MathEscape);
        REQUIRE(cst[calloutDoc.find(">$$") + 1] == MathDelim);
        REQUIRE(cst[calloutDoc.find("\\begin{aligned}")] == MathKeyword);
        REQUIRE(cst[calloutDoc.find("{aligned}")] == MathBracket);
        REQUIRE(cst[calloutDoc.find("aligned}")] == MathEnv);
        REQUIRE(cst[calloutDoc.find("&=\\int")] == MathOperator);
        REQUIRE(cst[calloutDoc.find("\\frac")] == MathCommand);
        REQUIRE(cst[calloutDoc.find("\\\\\n")] == MathEscape);
        REQUIRE(cst[calloutDoc.find("2x")] == MathNumber);
        REQUIRE(cst[calloutDoc.find("2x") + 1] == Math);
        REQUIRE(cst[calloutDoc.find("% note")] == MathComment);
        REQUIRE(cst[calloutDoc.find("\\end{aligned}")] == MathKeyword);
        REQUIRE(cst[calloutDoc.find("**例 4**")] == Strong);
        REQUIRE(cst[calloutDoc.find("**解**\n>\n>$$\n\\begin{aligned}\n\\int\\csc")] == Strong);
        REQUIRE(cst[calloutDoc.find("\\csc x-")] == MathCommand);

        // Edge cases: leading '>' inside display math, multiple $$...$$ on one line, trailing text, '\\' before $$, and recovery after an unclosed quoted $$.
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
        REQUIRE(est[edgeMath.find("> 0")] == MathOperator);
        REQUIRE(est[edgeMath.find(" and ")] == Normal);
        REQUIRE(est[edgeMath.find("trailing")] == Normal);
        REQUIRE(est[edgeMath.find("\\\\$$")] == MathEscape);
        REQUIRE(est[edgeMath.find("\\\\$$") + 2] == MathDelim);
        REQUIRE(est[edgeMath.find("E = mc^2")] == Math);
        REQUIRE(est[edgeMath.find("= mc^2")] == MathOperator);
    }

    // ----------------------------------------------------------------------------
    // [SECTION:TEST_MATH_EXTRACTION_AND_AST] Markdown Math Extraction and LaTeX AST Parser
    // ----------------------------------------------------------------------------
    {
        // Math extraction: CJK-adjacent inline math, currency ($5/$10) and inline code exclusion, plus display and quoted matrix blocks.
        const std::string doc =
            "中文$E=mc^2$无空格，价格 $5 和 $10 不是公式，代码 `$x$` 不处理，后续公式 $y+1$ 正常。\n\n"
            "$$\n"
            "\\int_{0}^{\\infty} e^{-x^2}\\,dx = \\frac{\\sqrt{\\pi}}{2}\n"
            "$$\n\n"
            "> $$\n"
            "> \\begin{pmatrix} 1 & 2 \\\\ 3 & 4 \\end{pmatrix}\n"
            "> $$\n";
        const auto pre = extractMarkdownMath(doc);
        REQUIRE(pre.items.size() == 4);
        REQUIRE(!pre.items[0].display && pre.items[0].latex == "E=mc^2");
        REQUIRE(!pre.items[1].display && pre.items[1].latex == "y+1");
        REQUIRE(pre.items[2].display && pre.items[2].latex.find("\\frac{\\sqrt{\\pi}}{2}") != std::string::npos);
        REQUIRE(pre.items[3].display && pre.items[3].latex.find("\\begin{pmatrix}") != std::string::npos);
        REQUIRE(pre.markdown.find("$5") != std::string::npos);
        REQUIRE(pre.markdown.find("$10") != std::string::npos);
        REQUIRE(pre.markdown.find("`$x$`") != std::string::npos);

        // Math extraction inside blockquote callouts preserves '>' quoting around extracted block placeholders.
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
        REQUIRE(cpre.items.size() == 4);
        REQUIRE(!cpre.items[0].display && cpre.items[0].latex == "\\displaystyle\\int\\sec x\\,dx");
        REQUIRE(cpre.items[1].display && cpre.items[1].latex.find("\\sec x+\\tan x") != std::string::npos);
        REQUIRE(!cpre.items[2].display && cpre.items[2].latex == "\\displaystyle\\int\\csc x\\,dx");
        REQUIRE(cpre.items[3].display && cpre.items[3].latex.find("\\csc x-\\cot x") != std::string::npos);
        REQUIRE(cpre.markdown.find(">**例 4**") != std::string::npos);
        REQUIRE(cpre.markdown.find(">```__moying_math_block__\n>1\n>```") != std::string::npos);
        REQUIRE(cpre.markdown.find(">```__moying_math_block__\n>3\n>```") != std::string::npos);

        // Edge-case display extraction: internal '>', multiple blocks per line, trailing text, trailing '\\', and unclosed block recovery.
        const std::string edgeExtract =
            "$$\nx\n> 0\n$$\n\n"
            "$$a$$ and $$b$$\n"
            "$$c$$ text\n"
            "$$\nd\\\\$$\n\n"
            "> $$\n"
            "> still typing\n\n"
            "$$\nE = mc^2\n$$\n";
        const auto epre = extractMarkdownMath(edgeExtract);
        REQUIRE(epre.items.size() == 6);
        REQUIRE(epre.items[0].display && epre.items[0].latex == "x\n> 0");
        REQUIRE(epre.items[1].display && epre.items[1].latex == "a");
        REQUIRE(epre.items[2].display && epre.items[2].latex == "b");
        REQUIRE(epre.items[3].display && epre.items[3].latex == "c");
        REQUIRE(epre.items[4].display && epre.items[4].latex == "d\\\\");
        REQUIRE(epre.items[5].display && epre.items[5].latex == "E = mc^2");
        REQUIRE(epre.markdown.find(" and ") != std::string::npos);
        REQUIRE(epre.markdown.find(" text") != std::string::npos);

        // LaTeX AST: standard braced fraction, unbraced single-token \frac13, and trig exponent \cos^3 x.
        const auto fracAst = parseLatexMath(L"\\frac{a+b}{c}");
        REQUIRE(fracAst.kind == MathNodeKind::Frac && fracAst.hasBar && fracAst.children.size() == 2);

        const auto ex5Ast = parseLatexMath(L"-\\cos x + \\frac13\\cos^3 x + C.");
        REQUIRE(ex5Ast.kind == MathNodeKind::Row);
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
        REQUIRE(sawOneThird && sawCosCubed);

        // Regression: unbraced superscript and \sqrt consume only a single token (x^12 -> (x^1)2, \sqrt2x -> sqrt(2)x).
        const auto supTwoDigits = parseLatexMath(L"x^12");
        REQUIRE(supTwoDigits.kind == MathNodeKind::Row && supTwoDigits.children.size() == 2);
        REQUIRE(supTwoDigits.children[0].kind == MathNodeKind::Scripts &&
               supTwoDigits.children[0].children[2].text == L"1");
        REQUIRE(supTwoDigits.children[1].kind == MathNodeKind::Text && supTwoDigits.children[1].text == L"2");

        const auto sqrtUnbraced = parseLatexMath(L"\\sqrt2x");
        REQUIRE(sqrtUnbraced.kind == MathNodeKind::Row && sqrtUnbraced.children.size() == 2);
        REQUIRE(sqrtUnbraced.children[0].kind == MathNodeKind::Sqrt &&
               sqrtUnbraced.children[0].children[0].text == L"2");

        // Delimited \left(...\right) groups, \displaystyle override, symbol mapping, multiline \\, roots, matrices, cases, and big-op scripts.
        const auto arrowDelim = parseLatexMath(L"\\left( x \\rightarrow y \\right)");
        REQUIRE(arrowDelim.kind == MathNodeKind::Delimited && arrowDelim.leftDelim == L"(" && arrowDelim.rightDelim == L")");
        REQUIRE(arrowDelim.children.size() == 1 && arrowDelim.children[0].kind == MathNodeKind::Row &&
               arrowDelim.children[0].children.size() == 3);
        REQUIRE(arrowDelim.children[0].children[1].text == L"\u2192");

        const auto dispAst = parseLatexMath(L"\\displaystyle\\int\\cot x\\,dx % trailing comment");
        REQUIRE(dispAst.kind == MathNodeKind::Row && dispAst.displayOverride == 1);
        REQUIRE(dispAst.children.size() >= 4);

        const auto mulAst = parseLatexMath(L"\\alpha*x");
        REQUIRE(mulAst.kind == MathNodeKind::Row && mulAst.children.size() == 3);
        REQUIRE(mulAst.children[0].text == L"\u03B1" && mulAst.children[1].text == L"\u2217" && mulAst.children[2].text == L"x");

        const auto multiLineAst = parseLatexMath(L"a = 1 \\\\[4pt] b = 2 \\\\ c = 3 \\\\");
        REQUIRE(multiLineAst.kind == MathNodeKind::Matrix && multiLineAst.rows.size() == 3);

        const auto sqrtAst = parseLatexMath(L"\\sqrt[3]{x^2 + 1}");
        REQUIRE(sqrtAst.kind == MathNodeKind::Sqrt && sqrtAst.children.size() == 2);

        const auto matAst = parseLatexMath(L"\\begin{pmatrix} a & b \\\\ c & d \\end{pmatrix}");
        REQUIRE(matAst.kind == MathNodeKind::Matrix && matAst.rows.size() == 2 && matAst.rows[0].size() == 2);
        REQUIRE(matAst.leftDelim == L"(" && matAst.rightDelim == L")");

        const auto casesAst = parseLatexMath(L"\\begin{cases} x & x \\ge 0 \\\\ -x & x < 0 \\end{cases}");
        REQUIRE(casesAst.kind == MathNodeKind::Matrix && casesAst.isCases && casesAst.rows.size() == 2);

        const auto sumAst = parseLatexMath(L"\\sum_{i=1}^{n} i^2");
        REQUIRE(sumAst.kind == MathNodeKind::Row && !sumAst.children.empty());
        REQUIRE(sumAst.children[0].kind == MathNodeKind::Scripts);

        // Robustness: severely malformed LaTeX must terminate cleanly with bounded depth and preserved recovery text.
        const auto malformed = parseLatexMath(L"\\frac{a}{\\sqrt{\\left( \\begin{matrix} 1 & \\unknowncmd {{{");
        auto inspectAst = [](const auto& self, const MathNode& node, int depth, std::wstring& outText) -> int {
            int maxD = depth;
            if (!node.text.empty()) outText.append(node.text);
            for (const auto& ch : node.children) maxD = std::max(maxD, self(self, ch, depth + 1, outText));
            for (const auto& r : node.rows) {
                for (const auto& cell : r) maxD = std::max(maxD, self(self, cell, depth + 1, outText));
            }
            return maxD;
        };
        std::wstring recoveredText;
        const int malformedDepth = inspectAst(inspectAst, malformed, 0, recoveredText);
        REQUIRE(malformed.kind == MathNodeKind::Frac);
        REQUIRE(malformedDepth <= 64);
        REQUIRE(!recoveredText.empty());
        REQUIRE(recoveredText.find(L"\\unknowncmd") != std::wstring::npos);

        // Regression (L9): \\* row-break suffix, unclosed \left in matrix, list/nested bare \begin, \color+\over, and missing required args.
        const auto starRowAst = parseLatexMath(L"a \\\\* b \\\\*[6pt] c");
        REQUIRE(starRowAst.kind == MathNodeKind::Matrix && starRowAst.rows.size() == 3);
        REQUIRE(starRowAst.rows[1].size() == 1 && starRowAst.rows[1][0].text == L"b");
        REQUIRE(starRowAst.rows[2].size() == 1 && starRowAst.rows[2][0].text == L"c");

        const auto unclosedLeftMat = parseLatexMath(L"\\begin{pmatrix} \\left( a & b \\\\ c & d \\end{pmatrix}");
        REQUIRE(unclosedLeftMat.kind == MathNodeKind::Matrix && unclosedLeftMat.rows.size() == 2);
        REQUIRE(unclosedLeftMat.rows[0].size() == 2 && unclosedLeftMat.rows[1].size() == 2);
        REQUIRE(unclosedLeftMat.rows[0][0].kind == MathNodeKind::Delimited && unclosedLeftMat.rows[0][0].leftDelim == L"(");
        REQUIRE(unclosedLeftMat.rows[0][1].text == L"b");

        const auto listBareMath = extractMarkdownMath("- \\begin{equation}\n  x = 1\n  \\end{equation}\n");
        REQUIRE(listBareMath.items.size() == 1 && listBareMath.items[0].display);
        REQUIRE(listBareMath.items[0].latex.rfind("\\begin{equation}", 0) == 0);

        const auto nestedEnvMath = extractMarkdownMath("\\begin{aligned}\n\\begin{aligned}\na & b\n\\end{aligned}\n\\\\ c & d\n\\end{aligned}\n");
        REQUIRE(nestedEnvMath.items.size() == 1 && nestedEnvMath.items[0].display);
        REQUIRE(nestedEnvMath.items[0].latex.find("\\\\ c & d") != std::string::npos);

        const auto colorOverAst = parseLatexMath(L"\\color{red} a \\over b");
        REQUIRE(colorOverAst.kind == MathNodeKind::Frac && colorOverAst.children.size() == 2);
        REQUIRE(colorOverAst.children[0].kind == MathNodeKind::Color && colorOverAst.children[0].colorName == L"red");
        REQUIRE(colorOverAst.children[1].text == L"b");

        const auto colorSingleArg = parseLatexMath(L"\\frac\\color{red}a{b}");
        REQUIRE(colorSingleArg.kind == MathNodeKind::Frac && colorSingleArg.children.size() == 2);
        REQUIRE(colorSingleArg.children[0].kind == MathNodeKind::Color && colorSingleArg.children[0].colorName == L"red");

        const auto missingArgDelim = parseLatexMath(L"\\left(\\frac{a}\\right)");
        REQUIRE(missingArgDelim.kind == MathNodeKind::Delimited &&
                missingArgDelim.leftDelim == L"(" && missingArgDelim.rightDelim == L")");
        REQUIRE(missingArgDelim.children.size() == 1 && missingArgDelim.children[0].kind == MathNodeKind::Frac);
        REQUIRE(missingArgDelim.children[0].children[1].isEmpty());

        const auto missingArgBrace = parseLatexMath(L"{\\frac{a}}");
        REQUIRE(missingArgBrace.kind == MathNodeKind::Frac && missingArgBrace.children[1].isEmpty());
    }

    // ----------------------------------------------------------------------------
    // [SECTION:TEST_RTF_AND_BLANK_SPACERS] System Defaults, RTF Preview Rendering, and Blank-Line Spacers
    // ----------------------------------------------------------------------------
    const std::wstring sysFont = readSystemDefaultFontFamily();
    REQUIRE(!sysFont.empty());
    const std::wstring sysLocale = readSystemDefaultLocaleName();
    REQUIRE(!sysLocale.empty());
    {
        // Encode the resolved OS default font name into RTF \u escapes to verify font-table injection.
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
        REQUIRE(rtf.rfind("{\\rtf1", 0) == 0);
        REQUIRE(rtf.find("{\\f0\\fnil\\fcharset1 " + sysFontRtf + ";}") != std::string::npos);
        REQUIRE(rtf.find("{\\f1\\fnil\\fcharset1 " + sysFontRtf + ";}") != std::string::npos);
        REQUIRE(rtf.find("Cascadia Mono") == std::string::npos);
        REQUIRE(rtf.find("JetBrains Mono") == std::string::npos);
        REQUIRE(rtf.find("Title") != std::string::npos);
        REQUIRE(rtf.find("\\b ") != std::string::npos);
        REQUIRE(rtf.find("\\highlight4\\cf6 ") != std::string::npos);
        REQUIRE(rtf.find("\\trowd") != std::string::npos);
        REQUIRE(rtf.find("\\u38?") != std::string::npos || rtf.find('&') != std::string::npos);

        const auto emptyRtf = renderMarkdown("", palette, 9000);
        REQUIRE(emptyRtf.rfind("{\\rtf1", 0) == 0);

        // Soft line breaks collapse into spaces; two trailing spaces emit hard \line breaks.
        const auto softRtf = renderMarkdown("Line 1\nLine 2\n", palette, 9000);
        REQUIRE(softRtf.find("Line 1 Line 2") != std::string::npos);
        REQUIRE(softRtf.find("Line 1\\line Line 2") == std::string::npos);
        const auto hardRtf = renderMarkdown("Line 1  \nLine 2\n", palette, 9000);
        REQUIRE(hardRtf.find("Line 1\\line Line 2") != std::string::npos);

        // Single blank lines and leading/trailing blanks must not emit blank-line spacers.
        REQUIRE(preserveExtraBlankLines("A\nB\n").find(kBlankSpacerFenceLang) == std::string::npos);
        REQUIRE(preserveExtraBlankLines("A\n\nB\n").find(kBlankSpacerFenceLang) == std::string::npos);
        REQUIRE(preserveExtraBlankLines("\n\n\nA\n\n\n").find(kBlankSpacerFenceLang) == std::string::npos);

        // Consecutive extra blank lines (including CRLF and whitespace-only lines) emit counted spacer fences.
        const std::string sp1 = preserveExtraBlankLines("A\n\n\nB\n");
        REQUIRE(sp1.find("```__moying_blank_spacer__\n1\n```") != std::string::npos);
        const std::string spShot = preserveExtraBlankLines("测试\n\n测试\n\n\n\n测试");
        REQUIRE(spShot.find("```__moying_blank_spacer__\n2\n```") != std::string::npos);
        REQUIRE(spShot.find("```__moying_blank_spacer__\n1\n```") == std::string::npos);
        const std::string spCrlfWs = preserveExtraBlankLines("A\r\n   \r\n\t\r\nB\r\n");
        REQUIRE(spCrlfWs.find("```__moying_blank_spacer__\n1\n```") != std::string::npos);

        // Extra blanks inside fenced code, indented code, and display math bodies remain untouched.
        REQUIRE(preserveExtraBlankLines("```cpp\nint a;\n\n\nint b;\n```\n").find(kBlankSpacerFenceLang) == std::string::npos);
        REQUIRE(preserveExtraBlankLines("~~~text\na\n\n\nb\n~~~\n").find(kBlankSpacerFenceLang) == std::string::npos);
        REQUIRE(preserveExtraBlankLines("- item\n\n  ```cpp\n  a\n\n\n  b\n  ```\n").find(kBlankSpacerFenceLang) == std::string::npos);
        REQUIRE(preserveExtraBlankLines("    code1\n\n\n    code2\n").find(kBlankSpacerFenceLang) == std::string::npos);
        const auto mathThenBlank = extractMarkdownMath("$$\na = 1\n\n\nb = 2\n$$\n\n\nAfter\n");
        const std::string mathSpaced = preserveExtraBlankLines(mathThenBlank.markdown);
        REQUIRE(mathSpaced.find("```__moying_blank_spacer__\n1\n```") != std::string::npos);
        REQUIRE(mathThenBlank.items.size() == 1 && mathThenBlank.items[0].latex.find("a = 1\n\n\nb = 2") != std::string::npos);

        // Extra blanks inside blockquotes, callouts, and lists preserve their container prefix/indentation.
        REQUIRE(preserveExtraBlankLines("> a\n>\n> b\n").find(kBlankSpacerFenceLang) == std::string::npos);
        const std::string quoteSp = preserveExtraBlankLines("> a\n>\n>\n> b\n");
        REQUIRE(quoteSp.find("> ```__moying_blank_spacer__\n> 1\n> ```") != std::string::npos);
        const std::string calloutSp = preserveExtraBlankLines("> [!NOTE]\n>\n>\n> body\n");
        REQUIRE(calloutSp.find("> ```__moying_blank_spacer__\n> 1\n> ```") != std::string::npos);

        const std::string olSp = preserveExtraBlankLines("1. First\n\n\n1. Second\n");
        REQUIRE(olSp.find("   ```__moying_blank_spacer__\n   1\n   ```") != std::string::npos);
        const auto olRtf = renderMarkdown("1. First\n\n\n1. Second\n", palette, 9000);
        REQUIRE(olRtf.find("1.") != std::string::npos && olRtf.find("2.") != std::string::npos);
        const std::string ulContSp = preserveExtraBlankLines("- First\n\n\n  Second\n");
        REQUIRE(ulContSp.find("  ```__moying_blank_spacer__\n  1\n  ```") != std::string::npos);
    }

    // ----------------------------------------------------------------------------
    // [SECTION:TEST_OBSIDIAN_CALLOUTS] Obsidian Callout Spec: Built-ins, Aliases, Custom Fallback, Folding, Highlighting, Math
    // ----------------------------------------------------------------------------
    {
        // All 13 Obsidian built-in types and their official aliases (case-insensitive).
        REQUIRE(resolveObsidianCalloutKind("") == CalloutKind::None);
        REQUIRE(resolveObsidianCalloutKind("note") == CalloutKind::Note);
        REQUIRE(resolveObsidianCalloutKind("NOTE") == CalloutKind::Note);
        REQUIRE(resolveObsidianCalloutKind("abstract") == CalloutKind::Abstract);
        REQUIRE(resolveObsidianCalloutKind("Summary") == CalloutKind::Abstract);
        REQUIRE(resolveObsidianCalloutKind("TLDR") == CalloutKind::Abstract);
        REQUIRE(resolveObsidianCalloutKind("info") == CalloutKind::Info);
        REQUIRE(resolveObsidianCalloutKind("TODO") == CalloutKind::Todo);
        REQUIRE(resolveObsidianCalloutKind("tip") == CalloutKind::Tip);
        REQUIRE(resolveObsidianCalloutKind("hint") == CalloutKind::Tip);
        REQUIRE(resolveObsidianCalloutKind("IMPORTANT") == CalloutKind::Tip);
        REQUIRE(resolveObsidianCalloutKind("success") == CalloutKind::Success);
        REQUIRE(resolveObsidianCalloutKind("check") == CalloutKind::Success);
        REQUIRE(resolveObsidianCalloutKind("DONE") == CalloutKind::Success);
        REQUIRE(resolveObsidianCalloutKind("question") == CalloutKind::Question);
        REQUIRE(resolveObsidianCalloutKind("help") == CalloutKind::Question);
        REQUIRE(resolveObsidianCalloutKind("FAQ") == CalloutKind::Question);
        REQUIRE(resolveObsidianCalloutKind("warning") == CalloutKind::Warning);
        REQUIRE(resolveObsidianCalloutKind("Caution") == CalloutKind::Warning);
        REQUIRE(resolveObsidianCalloutKind("attention") == CalloutKind::Warning);
        REQUIRE(resolveObsidianCalloutKind("failure") == CalloutKind::Failure);
        REQUIRE(resolveObsidianCalloutKind("fail") == CalloutKind::Failure);
        REQUIRE(resolveObsidianCalloutKind("missing") == CalloutKind::Failure);
        REQUIRE(resolveObsidianCalloutKind("danger") == CalloutKind::Danger);
        REQUIRE(resolveObsidianCalloutKind("error") == CalloutKind::Danger);
        REQUIRE(resolveObsidianCalloutKind("bug") == CalloutKind::Bug);
        REQUIRE(resolveObsidianCalloutKind("example") == CalloutKind::Example);
        REQUIRE(resolveObsidianCalloutKind("quote") == CalloutKind::Quote);
        REQUIRE(resolveObsidianCalloutKind("cite") == CalloutKind::Quote);

        // Unrecognized/custom types (including Notice, Theorem, custom-type, CJK) fall back to Note per Obsidian default.
        REQUIRE(resolveObsidianCalloutKind("Notice") == CalloutKind::Note);
        REQUIRE(resolveObsidianCalloutKind("notice") == CalloutKind::Note);
        REQUIRE(resolveObsidianCalloutKind("Theorem") == CalloutKind::Note);
        REQUIRE(resolveObsidianCalloutKind("custom-type") == CalloutKind::Note);
        REQUIRE(resolveObsidianCalloutKind("\xE6\xB3\xA8\xE6\x84\x8F") == CalloutKind::Note);

        // Default title formatting matches Obsidian (capitalize first ASCII letter, lowercase rest, keep UTF-8).
        REQUIRE(formatObsidianCalloutDefaultTitle("NOTE") == "Note");
        REQUIRE(formatObsidianCalloutDefaultTitle("Notice") == "Notice");
        REQUIRE(formatObsidianCalloutDefaultTitle("tldr") == "Tldr");
        REQUIRE(formatObsidianCalloutDefaultTitle("custom-type") == "Custom-type");
        REQUIRE(formatObsidianCalloutDefaultTitle("\xE6\xB3\xA8\xE6\x84\x8F") == "\xE6\xB3\xA8\xE6\x84\x8F");

        // Header parsing: custom Notice with inline math, foldable +/-, metadata pipe, trailing whitespace before newline.
        const std::string noticeLine = "[!Notice] \xE4\xBE\x8B 5 \xE6\xB1\x82 $\\int \\ln x \\, dx$\xE3\x80\x82";
        const auto hNotice = parseObsidianCalloutHeader(noticeLine);
        REQUIRE(hNotice.valid && hNotice.kind == CalloutKind::Note && hNotice.fold == CalloutFold::None);
        REQUIRE(hNotice.rawType == "Notice" && hNotice.tagEnd == 9 && hNotice.titleStart == 10);
        REQUIRE(noticeLine.substr(hNotice.titleStart).find("\\int \\ln x") != std::string::npos);

        const auto hFoldCollapsed = parseObsidianCalloutHeader("[!faq]- Collapsed title");
        REQUIRE(hFoldCollapsed.valid && hFoldCollapsed.kind == CalloutKind::Question &&
                hFoldCollapsed.fold == CalloutFold::Collapsed && hFoldCollapsed.rawType == "faq" &&
                hFoldCollapsed.tagEnd == 7 && hFoldCollapsed.titleStart == 8);

        const auto hFoldExpanded = parseObsidianCalloutHeader("[!tldr]+");
        REQUIRE(hFoldExpanded.valid && hFoldExpanded.kind == CalloutKind::Abstract &&
                hFoldExpanded.fold == CalloutFold::Expanded && hFoldExpanded.rawType == "tldr" &&
                hFoldExpanded.tagEnd == 8 && hFoldExpanded.titleStart == 8);

        const auto hMeta = parseObsidianCalloutHeader("[!warning|right]- Side warning");
        REQUIRE(hMeta.valid && hMeta.kind == CalloutKind::Warning && hMeta.fold == CalloutFold::Collapsed &&
                hMeta.rawType == "warning");

        const auto hNewline = parseObsidianCalloutHeader("[!Notice]   \nBody");
        REQUIRE(hNewline.valid && hNewline.titleStart == 12 && std::string_view("[!Notice]   \nBody")[hNewline.titleStart] == '\n');

        // Reject invalid/non-callout prefixes (linked images, empty/punctuation types, missing space).
        REQUIRE(!parseObsidianCalloutHeader("[!]").valid);
        REQUIRE(!parseObsidianCalloutHeader("[!-]").valid);
        REQUIRE(!parseObsidianCalloutHeader("[!__]").valid);
        REQUIRE(!parseObsidianCalloutHeader("[!not valid]").valid);
        REQUIRE(!parseObsidianCalloutHeader("[![badge](img.png)](https://example.com)").valid);
        REQUIRE(!parseObsidianCalloutHeader("[!alt](img.png)").valid);
        REQUIRE(!parseObsidianCalloutHeader("[!Notice]NoSpace").valid);
        REQUIRE(!parseObsidianCalloutHeader("[!Notice]+NoSpace").valid);
        REQUIRE(!parseObsidianCalloutHeader("[!Notice]++").valid);
        REQUIRE(!parseObsidianCalloutHeader("[!note|]").valid);

        // Editor syntax highlighting covers [!Notice] and arbitrary Obsidian callout headers + inline math in title.
        const std::string noticeDoc =
            "> [!Notice] \xE4\xBE\x8B 5 \xE6\xB1\x82 $\\int \\ln x \\, dx$\xE3\x80\x82\n"
            "> \xE8\xA7\xA3\n"
            "> $$\n"
            "> \\int \\ln x \\, dx = x \\ln x - x + C.\n"
            "> $$\n"
            "> [!faq]- Collapsed\n"
            "> > [!tldr]+ Nested\n";
        const auto noticeSt = highlight(noticeDoc);
        REQUIRE(noticeSt[noticeDoc.find("[!Notice]")] == Heading);
        REQUIRE(noticeSt[noticeDoc.find("]")] == Heading);
        REQUIRE(isMathSyntax(noticeSt[noticeDoc.find("\\ln")]));
        REQUIRE(noticeSt[noticeDoc.find("[!faq]-")] == Heading);
        REQUIRE(noticeSt[noticeDoc.find("[!tldr]+")] == Heading);

        // Math extraction & blockquote continuation stop cleanly on arbitrary Obsidian callouts like [!Notice].
        const auto noticeMath = extractMarkdownMath(noticeDoc);
        REQUIRE(noticeMath.items.size() == 2);
        REQUIRE(!noticeMath.items[0].display && noticeMath.items[0].latex == "\\int \\ln x \\, dx");
        REQUIRE(noticeMath.items[1].display && noticeMath.items[1].latex.find("x \\ln x - x + C.") != std::string::npos);
        REQUIRE(breaksBlockquoteMathContinuation("> [!Notice] Next example", 1, false));
        REQUIRE(breaksBlockquoteMathContinuation("> [!faq]- Folded", 1, false));
    }

    // ----------------------------------------------------------------------------
    // [SECTION:TEST_THEME_PALETTE] Material You Light/Dark Palettes and Accent Presets
    // ----------------------------------------------------------------------------
    // Light and dark elevation hierarchy and foreground/container contrast bounds.
    const auto lightP = buildMaterialPalette(RGB(26, 115, 232), false);
    REQUIRE(!lightP.dark);
    REQUIRE(luminance(lightP.cardBg) > luminance(lightP.canvasBg));
    REQUIRE(luminance(lightP.cardBg) > 240);
    REQUIRE(lightP.tabActiveBg == lightP.cardBg);
    REQUIRE(luminance(lightP.tabActiveBg) > luminance(lightP.tabBarBg));
    REQUIRE(luminance(lightP.onSurface) < 65);
    REQUIRE(luminance(lightP.primaryContainer) > 190);
    REQUIRE(luminance(lightP.onPrimaryContainer) < 85);

    const auto darkP = buildMaterialPalette(RGB(26, 115, 232), true);
    REQUIRE(darkP.dark);
    REQUIRE(luminance(darkP.cardBg) > luminance(darkP.canvasBg));
    REQUIRE(luminance(darkP.canvasBg) < 40);
    REQUIRE(darkP.tabActiveBg == darkP.cardBg);
    REQUIRE(luminance(darkP.tabActiveBg) > luminance(darkP.tabBarBg));
    REQUIRE(luminance(darkP.tabBarBg) < luminance(darkP.canvasBg));
    REQUIRE(luminance(darkP.onSurface) > 210);
    REQUIRE(luminance(darkP.primary) > 140);
    REQUIRE(luminance(darkP.onPrimary) < 70);

    // Invariant: chromatic presets keep dark-mode neutral surfaces purely achromatic while tinting accents.
    const auto isNeutralGray = [](COLORREF c) {
        return GetRValue(c) == GetGValue(c) && GetGValue(c) == GetBValue(c);
    };
    const auto& presets = accentPresets();
    REQUIRE(presets.size() == kAccentPresetCount);
    for (size_t i = 1; i < presets.size(); ++i) {
        const auto pLight = buildMaterialPalette(presets[i].seed, false);
        const auto pDark = buildMaterialPalette(presets[i].seed, true);
        REQUIRE(pLight.primary != pLight.surface);
        REQUIRE(pDark.primary != pDark.surface);
        REQUIRE(isNeutralGray(pDark.surface));
        REQUIRE(isNeutralGray(pDark.surfaceContainerLowest));
        REQUIRE(isNeutralGray(pDark.surfaceContainerLow));
        REQUIRE(isNeutralGray(pDark.surfaceContainer));
        REQUIRE(isNeutralGray(pDark.surfaceContainerHigh));
        REQUIRE(isNeutralGray(pDark.surfaceContainerHighest));
        REQUIRE(isNeutralGray(pDark.canvasBg));
        REQUIRE(isNeutralGray(pDark.cardBg));
        REQUIRE(isNeutralGray(pDark.toolbarBg));
        REQUIRE(isNeutralGray(pDark.tabBarBg));
        REQUIRE(isNeutralGray(pDark.codeSurface));
        REQUIRE(isNeutralGray(pDark.caretLine));
        REQUIRE(isNeutralGray(pDark.outline));
        REQUIRE(isNeutralGray(pDark.outlineVariant));
        REQUIRE(isNeutralGray(pDark.onSurface));
        REQUIRE(isNeutralGray(pDark.onSurfaceVariant));
        REQUIRE(!isNeutralGray(pDark.primary));
        REQUIRE(!isNeutralGray(pDark.primaryContainer));
        REQUIRE(!isNeutralGray(pDark.secondaryContainer));
    }

    // Fallback: achromatic gray seed defaults to a cool blue primary hue.
    const auto grayP = buildMaterialPalette(RGB(128, 128, 128), false);
    REQUIRE(GetBValue(grayP.primary) > GetRValue(grayP.primary));

    // Win11 22H2+ native system backdrop material defaults and OS build gating.
    {
        const AppSettings defaults{};
        REQUIRE(defaults.backdropMaterial == BackdropMaterial::Acrylic);
        REQUIRE(static_cast<int>(BackdropMaterial::Solid) == 0);
        REQUIRE(static_cast<int>(BackdropMaterial::Mica) == 1);
        REQUIRE(static_cast<int>(BackdropMaterial::Acrylic) == 2);

        REQUIRE(!isSystemBackdropBuild(6, 3, 9600));
        REQUIRE(!isSystemBackdropBuild(10, 0, 19045));
        REQUIRE(!isSystemBackdropBuild(10, 0, 22000));
        REQUIRE(!isSystemBackdropBuild(10, 0, 22620));
        REQUIRE(isSystemBackdropBuild(10, 0, 22621));
        REQUIRE(isSystemBackdropBuild(10, 0, 22631));
        REQUIRE(isSystemBackdropBuild(10, 0, 26100));
        REQUIRE(isSystemBackdropBuild(11, 0, 0));
    }

    // ----------------------------------------------------------------------------
    // [SECTION:TEST_APPLE_CORNERS] Concentric Radii and Continuous Squircle Corner Geometry
    // ----------------------------------------------------------------------------
    {
        using namespace moying::apple;
        auto approxEq = [](float a, float b, float eps = 1e-3f) { return std::abs(a - b) <= eps; };

        // Concentric inner-radius token invariants across toolbars, rails, cards, tabs, and nested quotes.
        REQUIRE(approxEq(concentricRadius(kToolbarRadiusDp, static_cast<float>(kFormatBarPadDp)), 6.0f));
        REQUIRE(approxEq(concentricRadius(kRailIslandRadiusDp, static_cast<float>(kRailIslandPadDp)), 8.0f));
        REQUIRE(approxEq(kIconBadgeRadiusDp, kButtonRadiusDp));
        REQUIRE(approxEq(kNavItemRadiusDp, kButtonRadiusDp));
        REQUIRE(approxEq(concentricRadius(kWorkspaceCardRadiusDp, static_cast<float>(kCardHeaderPadDp)), 6.0f));
        REQUIRE(approxEq(concentricRadius(kSettingsCardRadiusDp, static_cast<float>(kSettingsRowInsetDp)), 8.0f));
        REQUIRE(approxEq(concentricRadius(kDropdownCardRadiusDp, static_cast<float>(kDropdownCardPadDp)), 10.0f));
        REQUIRE(approxEq(concentricRadius(kTabRadiusDp, static_cast<float>(kTabInsetPadDp)), kButtonRadiusDp));
        REQUIRE(approxEq(concentricRadius(kTabCompactRadiusDp, static_cast<float>(kTabCompactInsetPadDp)), kButtonCompactRadiusDp));
        REQUIRE(approxEq(concentricRadius(kTabRadiusDp, static_cast<float>(kTabClosePadDp), kMinControlRadiusDp), 4.0f));
        REQUIRE(approxEq(concentricRadius(kButtonRadiusDp, static_cast<float>(kTabClosePadDp - kTabInsetPadDp), kMinControlRadiusDp), 4.0f));
        REQUIRE(approxEq(concentricRadius(kTabCompactRadiusDp, static_cast<float>(kTabCompactClosePadDp), kMinControlRadiusDp), 3.0f));
        REQUIRE(approxEq(concentricRadius(kSegmentedRadiusDp, static_cast<float>(kSegmentedPadDp)), 6.0f));
        REQUIRE(approxEq(concentricRadius(kSegmentedCompactRadiusDp, static_cast<float>(kSegmentedCompactPadDp)), 6.0f));
        REQUIRE(approxEq(concentricRadius(kPreviewCardRadiusDp, kCodeHeaderPadDp, kMinControlRadiusDp), 6.0f));
        const float q2 = concentricRadius(kPreviewCardRadiusDp, kQuoteInnerPadDp, kMinNestedRadiusDp);
        REQUIRE(approxEq(q2, 6.0f));
        const float q3 = concentricRadius(q2, kQuoteInnerPadDp, kMinNestedRadiusDp);
        REQUIRE(approxEq(q3, kMinNestedRadiusDp));

        // Outer continuous corner geometry: reach, circular arc radius, symmetry, and transition endpoint.
        const CornerSpec outer = computeCornerSpec(14.0f, 100.0f, 100.0f);
        REQUIRE(outer.active && outer.hasTransition);
        REQUIRE(approxEq(outer.radius, 14.0f));
        REQUIRE(approxEq(outer.reach, 14.0f * (1.0f + kCornerSmoothing)));
        const float outerDx = outer.segs[0].end.x - outer.radius;
        const float outerDy = outer.segs[0].end.y - outer.radius;
        REQUIRE(approxEq(std::hypot(outerDx, outerDy), outer.radius, 1e-2f));
        REQUIRE(approxEq(outer.segs[1].end.x, outer.segs[0].end.y));
        REQUIRE(approxEq(outer.segs[1].end.y, outer.segs[0].end.x));
        REQUIRE(approxEq(outer.segs[2].end.x, 0.0f) && approxEq(outer.segs[2].end.y, outer.reach));

        // Concentric inner corner must share the outer circle center once offset by padding.
        const float pad = 6.0f;
        const CornerSpec inner = computeCornerSpec(concentricRadius(14.0f, pad), 94.0f, 94.0f);
        REQUIRE(inner.active && approxEq(inner.radius, 8.0f));
        const float innerWorldX = pad + inner.segs[0].end.x;
        const float innerWorldY = pad + inner.segs[0].end.y;
        REQUIRE(approxEq(std::hypot(innerWorldX - 14.0f, innerWorldY - 14.0f), 8.0f, 1e-2f));

        // Degenerate pill/cap case (radius == half-extent) collapses to a circular quarter-arc without transition.
        const CornerSpec cap = computeCornerSpec(14.0f, 14.0f, 14.0f);
        REQUIRE(cap.active && !cap.hasTransition);
        REQUIRE(approxEq(cap.reach, 14.0f));
        REQUIRE(approxEq(cap.segs[0].end.x, 14.0f) && approxEq(cap.segs[0].end.y, 0.0f));
        REQUIRE(approxEq(cap.segs[1].end.x, 0.0f) && approxEq(cap.segs[1].end.y, 14.0f));

        // Verify cubic segment counts for selective-corner (2 rounded -> 6 cubics) and asymmetric 4-corner (12 cubics) emission.
        int begins = 0, cubics = 0, closes = 0;
        emitContinuousRoundRect(
            0.0f, 0.0f, 200.0f, 32.0f, 12.0f,
            true, true, false, false,
            [&](Point2F) { ++begins; },
            [&](Point2F) {},
            [&](Point2F, Point2F, Point2F) { ++cubics; },
            [&]() { ++closes; });
        REQUIRE(begins == 1 && cubics == 6 && closes == 1);

        int asymBegins = 0, asymCubics = 0, asymCloses = 0;
        emitContinuousRoundRectRadii(
            0.0f, 0.0f, 140.0f, 32.0f,
            10.0f, 3.0f, 3.0f, 10.0f,
            [&](Point2F) { ++asymBegins; },
            [&](Point2F) {},
            [&](Point2F, Point2F, Point2F) { ++asymCubics; },
            [&]() { ++asymCloses; });
        REQUIRE(asymBegins == 1 && asymCubics == 12 && asymCloses == 1);
    }

    // ----------------------------------------------------------------------------
    // [SECTION:TEST_DOCUMENT_IO] UTF-8/BOM Document Read/Write Round-Trip and Validation
    // ----------------------------------------------------------------------------
    // Verify BOM-preserving UTF-8 round-trip via temp file and rejection of invalid UTF-8 bytes.
    const auto temp = std::filesystem::temp_directory_path() /
        (L"moying-core-test-" + testPid + L".md");
    const TempPathGuard tempGuard{temp};
    Document original{"你好\n\n# 标题\n", true};
    std::wstring error;
    REQUIRE(writeDocument(temp.wstring(), original, error));
    Document loaded;
    REQUIRE(readDocument(temp.wstring(), loaded, error));
    REQUIRE(loaded.utf8 == original.utf8);
    REQUIRE(loaded.bom);

    Document invalid{"\xff\xfe", false};
    REQUIRE(!writeDocument(temp.wstring(), invalid, error));

    // ----------------------------------------------------------------------------
    // [SECTION:TEST_TAB_BAR] Tab Bar Layout, Scrolling, Hit-Testing, Drag Reorder, and Labels
    // ----------------------------------------------------------------------------
    {
        TabBarMetrics m{};
        m.bounds = RECT{100, 12, 700, 46};
        m.tabGap = 6;
        m.minTabWidth = 120;
        m.maxTabWidth = 210;
        m.newBtnSize = 34;
        m.scrollBtnWidth = 26;
        m.scrollBtnGap = 4;
        m.closeBtnSize = 20;
        m.closeRightPad = 7;

        // Non-overflowing strip: exact slot geometry, hidden scroll buttons, and hit-testing.
        const auto fit = computeTabBarLayout(m, {140, 180}, 0);
        REQUIRE(!fit.overflowing);
        REQUIRE(fit.tabs.size() == 2);
        REQUIRE(fit.tabs[0].width == 140);
        REQUIRE(fit.tabs[1].width == 180);
        REQUIRE(fit.tabs[0].rect.left == 100 && fit.tabs[0].rect.right == 240);
        REQUIRE(fit.tabs[1].rect.left == 246 && fit.tabs[1].rect.right == 426);
        REQUIRE(fit.newBtnRect.left == 432 && fit.newBtnRect.right == 466);
        REQUIRE(fit.scrollLeftRect.right == fit.scrollLeftRect.left);
        REQUIRE(fit.maxScrollX == 0);

        REQUIRE(hitTestTabBarLayout(fit, 120, 28) == (TabHit{TabHitPart::TabBody, 0}));
        REQUIRE(hitTestTabBarLayout(fit, fit.tabs[0].closeRect.left + 4, 28) == (TabHit{TabHitPart::TabClose, 0}));
        REQUIRE(hitTestTabBarLayout(fit, 260, 28) == (TabHit{TabHitPart::TabBody, 1}));
        REQUIRE(hitTestTabBarLayout(fit, fit.newBtnRect.left + 10, 28) == (TabHit{TabHitPart::NewTabButton, -1}));
        REQUIRE(hitTestTabBarLayout(fit, 650, 28) == (TabHit{TabHitPart::None, -1}));

        // Tight strip shrinks tabs down to minTabWidth without enabling scroll overflow.
        const auto shrunk = computeTabBarLayout(m, {140, 200, 180, 200}, 0);
        REQUIRE(!shrunk.overflowing);
        REQUIRE(shrunk.tabs.size() == 4);
        REQUIRE(shrunk.newBtnRect.right <= m.bounds.right);
        for (const auto& slot : shrunk.tabs) {
            REQUIRE(slot.width >= m.minTabWidth);
        }

        // Overflowing strip shows scroll buttons, clamps scrollX, and scrolls requested tabs into view.
        const auto over = computeTabBarLayout(m, {160, 160, 160, 160, 160, 160}, 99999);
        REQUIRE(over.overflowing);
        REQUIRE(over.scrollLeftRect.right > over.scrollLeftRect.left);
        REQUIRE(over.scrollRightRect.right > over.scrollRightRect.left);
        REQUIRE(over.newBtnRect.right == m.bounds.right);
        REQUIRE(over.maxScrollX > 0);
        REQUIRE(over.scrollX == over.maxScrollX);
        REQUIRE(hitTestTabBarLayout(over, over.scrollLeftRect.left + 5, 28) == (TabHit{TabHitPart::ScrollLeftButton, -1}));
        REQUIRE(hitTestTabBarLayout(over, over.scrollRightRect.left + 5, 28) == (TabHit{TabHitPart::ScrollRightButton, -1}));

        const int backToFirst = ensureTabVisibleScrollX(over, 0);
        REQUIRE(backToFirst == 0);
        const auto atStart = computeTabBarLayout(m, {160, 160, 160, 160, 160, 160}, 0);
        REQUIRE(ensureTabVisibleScrollX(atStart, 5) == atStart.maxScrollX);

        // Drag-reorder midpoint threshold, post-close active tab selection, path normalization, and label disambiguation.
        REQUIRE(computeTabDragTargetIndex(fit, 0, (fit.tabs[1].rect.left + fit.tabs[1].rect.right) / 2 + 1) == 1);
        REQUIRE(computeTabDragTargetIndex(fit, 0, (fit.tabs[1].rect.left + fit.tabs[1].rect.right) / 2 - 1) == 0);
        REQUIRE(computeTabDragTargetIndex(fit, 1, (fit.tabs[0].rect.left + fit.tabs[0].rect.right) / 2 - 1) == 0);

        REQUIRE(nextActiveTabAfterClose(3, 1, 0) == 0);
        REQUIRE(nextActiveTabAfterClose(3, 1, 2) == 1);
        REQUIRE(nextActiveTabAfterClose(3, 1, 1) == 1);
        REQUIRE(nextActiveTabAfterClose(3, 2, 2) == 1);
        REQUIRE(nextActiveTabAfterClose(1, 0, 0) == 0);

        REQUIRE(canonicalFilePathKey(L"C:/Docs/Sub/../Readme.MD") == canonicalFilePathKey(L"c:\\docs\\readme.md"));
        REQUIRE(fileBaseName(L"C:\\Users\\demo\\notes.md") == L"notes.md");

        REQUIRE(allocateUntitledTabName({}) == L"\u672A\u547D\u540D.md");
        REQUIRE(allocateUntitledTabName({L"\u672A\u547D\u540D.md"}) == L"\u672A\u547D\u540D 2.md");
        REQUIRE(allocateUntitledTabName({L"\u672A\u547D\u540D.md", L"\u672A\u547D\u540D 3.md"}) == L"\u672A\u547D\u540D 2.md");

        const auto labels = buildTabDisplayLabels(
            {L"C:\\repo\\docs\\README.md", L"C:\\repo\\api\\README.md", L"C:\\repo\\CHANGELOG.md", L""},
            {L"", L"", L"", L"\u672A\u547D\u540D.md"});
        REQUIRE(labels.size() == 4);
        REQUIRE(labels[0] == L"docs/README.md");
        REQUIRE(labels[1] == L"api/README.md");
        REQUIRE(labels[2] == L"CHANGELOG.md");
        REQUIRE(labels[3] == L"\u672A\u547D\u540D.md");

        // Regression (L5): iterative ancestor disambiguation and drive-root prefixing.
        const auto deepLabels = buildTabDisplayLabels(
            {L"C:\\projA\\src\\README.md", L"C:\\projB\\src\\README.md", L"C:\\ROOT.md", L"D:\\ROOT.md"},
            {L"", L"", L"", L""});
        REQUIRE(deepLabels.size() == 4);
        REQUIRE(deepLabels[0] == L"projA/src/README.md");
        REQUIRE(deepLabels[1] == L"projB/src/README.md");
        REQUIRE(deepLabels[2] == L"C:/ROOT.md");
        REQUIRE(deepLabels[3] == L"D:/ROOT.md");

        // Browser-style strip with leading dropdown button, uniform foot-flare gaps, and coaxial vertical centering.
        TabBarMetrics bm = m;
        bm.bounds = RECT{8, 7, 608, 41};
        bm.dropdownBtnSize = 28;
        bm.dropdownBtnGap = 11;
        bm.tabGap = 2;
        bm.newBtnSize = 28;
        bm.newBtnGap = 10;
        const auto browserFit = computeTabBarLayout(bm, {200, 200}, 0);
        REQUIRE(!browserFit.overflowing);
        REQUIRE(browserFit.dropdownBtnRect.left == 8 && browserFit.dropdownBtnRect.right == 36);
        REQUIRE(browserFit.dropdownBtnRect.top == 10 && browserFit.dropdownBtnRect.bottom == 38);
        REQUIRE(browserFit.tabs[0].rect.left == 47 && browserFit.tabs[0].rect.right == 247);
        REQUIRE(browserFit.tabs[1].rect.left == 249 && browserFit.tabs[1].rect.right == 449);
        REQUIRE(browserFit.newBtnRect.left == 459 && browserFit.newBtnRect.right == 487);
        REQUIRE(browserFit.newBtnRect.top == 10 && browserFit.newBtnRect.bottom == 38);
        REQUIRE(browserFit.stripRect.left == 8 && browserFit.stripRect.right == 487);
        REQUIRE(hitTestTabBarLayout(browserFit, 20, 24) == (TabHit{TabHitPart::DropdownButton, -1}));
        REQUIRE(hitTestTabBarLayout(browserFit, 100, 24) == (TabHit{TabHitPart::TabBody, 0}));
        REQUIRE(hitTestTabBarLayout(browserFit, 470, 24) == (TabHit{TabHitPart::NewTabButton, -1}));

        TabBarMetrics um = m;
        const int g = 8;
        const int btnSz = 28;
        const int footReach = 8;
        um.bounds = RECT{g, g, 608, g + btnSz + g};
        um.dropdownBtnSize = btnSz;
        um.dropdownBtnGap = g + footReach;
        um.tabGap = g;
        um.newBtnSize = btnSz;
        um.newBtnGap = g + footReach;
        um.buttonTopInset = 0;
        um.contentBottomInset = g;
        const auto uniFit = computeTabBarLayout(um, {200}, 0);
        REQUIRE(!uniFit.overflowing);
        REQUIRE(uniFit.dropdownBtnRect.left == g);
        REQUIRE(uniFit.dropdownBtnRect.top == g);
        REQUIRE(um.bounds.bottom - uniFit.dropdownBtnRect.bottom == g);
        REQUIRE((uniFit.tabs[0].rect.left - footReach) - uniFit.dropdownBtnRect.right == g);
        REQUIRE(uniFit.tabs[0].rect.top == g);
        REQUIRE(uniFit.newBtnRect.left - (uniFit.tabs[0].rect.right + footReach) == g);
        REQUIRE(uniFit.newBtnRect.top == g);
        REQUIRE(um.bounds.bottom - uniFit.newBtnRect.bottom == g);
        const int btnCenterY = (uniFit.dropdownBtnRect.top + uniFit.dropdownBtnRect.bottom) / 2;
        const int closeCenterY = (uniFit.tabs[0].closeRect.top + uniFit.tabs[0].closeRect.bottom) / 2;
        REQUIRE(closeCenterY == btnCenterY);

        TabBarMetrics cm = m;
        const int tabTop = 5;
        const int tabInsetV = 4;
        const int th = tabTop + tabInsetV + btnSz + tabInsetV;
        cm.bounds = RECT{g, tabTop, 608, th};
        cm.dropdownBtnSize = btnSz;
        cm.dropdownBtnGap = 6;
        cm.tabGap = 4;
        cm.newBtnSize = btnSz;
        cm.newBtnGap = 6;
        cm.buttonTopInset = tabInsetV;
        cm.contentBottomInset = 0;
        const auto coax = computeTabBarLayout(cm, {200, 180}, 0);
        REQUIRE(!coax.overflowing);
        REQUIRE(coax.dropdownBtnRect.top == tabTop + tabInsetV);
        REQUIRE(coax.dropdownBtnRect.bottom == th - tabInsetV);
        REQUIRE(coax.newBtnRect.top == tabTop + tabInsetV);
        REQUIRE(coax.newBtnRect.bottom == th - tabInsetV);
        REQUIRE(coax.tabs[0].rect.left - coax.dropdownBtnRect.right == 6);
        REQUIRE(coax.tabs[1].rect.left - coax.tabs[0].rect.right == 4);
        REQUIRE(coax.newBtnRect.left - coax.tabs[1].rect.right == 6);
        const int tabMid2 = coax.tabs[0].rect.top + coax.tabs[0].rect.bottom;
        REQUIRE(coax.dropdownBtnRect.top + coax.dropdownBtnRect.bottom == tabMid2);
        REQUIRE(coax.newBtnRect.top + coax.newBtnRect.bottom == tabMid2);
        REQUIRE(coax.tabs[0].closeRect.top + coax.tabs[0].closeRect.bottom == tabMid2);
    }

    // ----------------------------------------------------------------------------
    // [SECTION:TEST_HOTKEYS_AND_I18N] Hotkey Defaults, Conflicts, JSON Persistence, and Localization
    // ----------------------------------------------------------------------------
    {
        HotkeyManager hk;

        // Default bindings must start conflict-free with expected file/tab/view/editor chords.
        REQUIRE(!hk.hasAnyConflict());
        REQUIRE(!hk.hasAnyCustomization());
        REQUIRE(hk.customizedCount() == 0);

        REQUIRE(hk.chordFor(HotkeyAction::NewNote) == (KeyChord{kModCtrl, 'N'}));
        REQUIRE(hk.chordFor(HotkeyAction::OpenFile) == (KeyChord{kModCtrl, 'O'}));
        REQUIRE(hk.chordFor(HotkeyAction::Save) == (KeyChord{kModCtrl, 'S'}));
        REQUIRE(hk.chordFor(HotkeyAction::SaveAs) == (KeyChord{kModCtrl | kModShift, 'S'}));
        REQUIRE(hk.chordFor(HotkeyAction::NewTab) == (KeyChord{kModCtrl, 'T'}));
        REQUIRE(hk.chordFor(HotkeyAction::CloseTab) == (KeyChord{kModCtrl, 'W'}));
        REQUIRE(hk.chordFor(HotkeyAction::ReopenClosedTab) == (KeyChord{kModCtrl | kModShift, 'T'}));
        REQUIRE(hk.chordFor(HotkeyAction::NextTab) == (KeyChord{kModCtrl, VK_TAB}));
        REQUIRE(hk.chordFor(HotkeyAction::PrevTab) == (KeyChord{kModCtrl | kModShift, VK_TAB}));
        REQUIRE(hk.chordFor(HotkeyAction::Tab1) == (KeyChord{kModCtrl, '1'}));
        REQUIRE(hk.chordFor(HotkeyAction::Tab8) == (KeyChord{kModCtrl, '8'}));
        REQUIRE(hk.chordFor(HotkeyAction::TabLast) == (KeyChord{kModCtrl, '9'}));
        REQUIRE(hk.chordFor(HotkeyAction::ToggleReadEdit) == (KeyChord{kModCtrl, 'E'}));
        REQUIRE(hk.chordFor(HotkeyAction::ViewEditor).empty());
        REQUIRE(hk.chordFor(HotkeyAction::ViewSplit).empty());
        REQUIRE(hk.chordFor(HotkeyAction::ViewPreview).empty());
        REQUIRE(hk.chordFor(HotkeyAction::ZoomIn) == (KeyChord{kModCtrl, VK_OEM_PLUS}));
        REQUIRE(hk.chordFor(HotkeyAction::ZoomOut) == (KeyChord{kModCtrl, VK_OEM_MINUS}));
        REQUIRE(hk.chordFor(HotkeyAction::ZoomReset) == (KeyChord{kModCtrl, '0'}));
        REQUIRE(hk.chordFor(HotkeyAction::OpenSettings) == (KeyChord{kModCtrl, VK_OEM_COMMA}));
        REQUIRE(hk.chordFor(HotkeyAction::Redo) == (KeyChord{kModCtrl | kModShift, 'Z'}));
        REQUIRE(hk.chordFor(HotkeyAction::PastePlain) == (KeyChord{kModCtrl | kModShift, 'V'}));
        REQUIRE(hk.chordFor(HotkeyAction::DeleteLine) == (KeyChord{kModCtrl, 'D'}));
        REQUIRE(hk.chordFor(HotkeyAction::Indent) == (KeyChord{kModCtrl, VK_OEM_6}));
        REQUIRE(hk.chordFor(HotkeyAction::Unindent) == (KeyChord{kModCtrl, VK_OEM_4}));
        REQUIRE(hk.chordFor(HotkeyAction::ToggleBold) == (KeyChord{kModCtrl, 'B'}));
        REQUIRE(hk.chordFor(HotkeyAction::ToggleItalic) == (KeyChord{kModCtrl, 'I'}));
        REQUIRE(hk.chordFor(HotkeyAction::InsertLink) == (KeyChord{kModCtrl, 'K'}));
        REQUIRE(hk.chordFor(HotkeyAction::ToggleCheckbox) == (KeyChord{kModCtrl, 'L'}));
        REQUIRE(hk.chordFor(HotkeyAction::ToggleComment) == (KeyChord{kModCtrl, VK_OEM_2}));

        // Numpad +/-/0 keys match ZoomIn, ZoomOut, and ZoomReset chords.
        const auto npPlus = hk.matchChord(KeyChord{kModCtrl, VK_ADD});
        REQUIRE(npPlus.size() == 1 && npPlus[0] == HotkeyAction::ZoomIn);
        const auto npMinus = hk.matchChord(KeyChord{kModCtrl, VK_SUBTRACT});
        REQUIRE(npMinus.size() == 1 && npMinus[0] == HotkeyAction::ZoomOut);
        const auto npZero = hk.matchChord(KeyChord{kModCtrl, VK_NUMPAD0});
        REQUIRE(npZero.size() == 1 && npZero[0] == HotkeyAction::ZoomReset);

        // Chord formatting, alias parsing (Mod, Ctrl++, Numpad+), and invalid chord rejection.
        REQUIRE(HotkeyManager::formatChord(KeyChord{kModCtrl | kModShift, 'T'}) == L"Ctrl+Shift+T");
        REQUIRE(HotkeyManager::formatChord(KeyChord{kModCtrl, VK_OEM_PLUS}) == L"Ctrl+=");
        REQUIRE(HotkeyManager::formatChord(KeyChord{kModCtrl, VK_OEM_2}) == L"Ctrl+/");
        REQUIRE(HotkeyManager::formatChord(KeyChord{kModNone, VK_F2}) == L"F2");

        KeyChord parsed{};
        REQUIRE(HotkeyManager::parseChord("Ctrl+Alt+Shift+K", parsed) &&
               parsed == (KeyChord{kModCtrl | kModAlt | kModShift, 'K'}));
        REQUIRE(HotkeyManager::parseChord("Mod+=", parsed) && parsed == (KeyChord{kModCtrl, VK_OEM_PLUS}));
        REQUIRE(HotkeyManager::parseChord("Ctrl++", parsed) && parsed == (KeyChord{kModCtrl, VK_OEM_PLUS}));
        REQUIRE(HotkeyManager::parseChord("Ctrl+Numpad+", parsed) && parsed == (KeyChord{kModCtrl, VK_ADD}));
        REQUIRE(HotkeyManager::parseChord("F5", parsed) && parsed == (KeyChord{kModNone, VK_F5}));
        REQUIRE(HotkeyManager::parseChord("", parsed) && parsed.empty());
        REQUIRE(!HotkeyManager::parseChord("A", parsed));
        REQUIRE(!HotkeyManager::parseChord("Shift+A", parsed));
        REQUIRE(!HotkeyManager::parseChord("Escape", parsed));
        REQUIRE(HotkeyManager::isModifierVk(VK_CONTROL) && !HotkeyManager::isValidChord(KeyChord{kModCtrl, VK_CONTROL}));

        // Duplicate chord conflict detection and resolution keeping the chosen action.
        hk.setChord(HotkeyAction::ToggleItalic, KeyChord{kModCtrl, 'B'});
        REQUIRE(hk.hasConflict(HotkeyAction::ToggleBold));
        REQUIRE(hk.hasConflict(HotkeyAction::ToggleItalic));
        REQUIRE(hk.conflictActionCount() == 2);
        const auto confs = hk.conflictsFor(HotkeyAction::ToggleItalic);
        REQUIRE(confs.size() == 1 && confs[0] == HotkeyAction::ToggleBold);

        const int cleared = hk.resolveConflictsKeeping(HotkeyAction::ToggleItalic);
        REQUIRE(cleared == 1);
        REQUIRE(!hk.hasAnyConflict());
        REQUIRE(hk.chordFor(HotkeyAction::ToggleItalic) == (KeyChord{kModCtrl, 'B'}));
        REQUIRE(hk.chordFor(HotkeyAction::ToggleBold).empty());
        REQUIRE(hk.isCustomized(HotkeyAction::ToggleBold));
        REQUIRE(hk.isCustomized(HotkeyAction::ToggleItalic));

        // JSON file round-trip (preserving unbound overrides), flat JSON import, and portable/AppData path resolution.
        hk.setChord(HotkeyAction::ToggleHeading1, KeyChord{kModCtrl | kModAlt, '1'});
        hk.setChord(HotkeyAction::ViewSplit, KeyChord{kModNone, VK_F9});
        const auto hkFile = std::filesystem::temp_directory_path() /
            (L"moying-hotkeys-test-" + testPid + L".json");
        const TempPathGuard hkFileGuard{hkFile};
        std::wstring saveErr;
        REQUIRE(hk.saveToFile(hkFile.wstring(), &saveErr));

        HotkeyManager reloaded;
        REQUIRE(reloaded.loadFromFile(hkFile.wstring()));
        REQUIRE(reloaded.chordFor(HotkeyAction::ToggleItalic) == (KeyChord{kModCtrl, 'B'}));
        REQUIRE(reloaded.chordFor(HotkeyAction::ToggleBold).empty());
        REQUIRE(reloaded.chordFor(HotkeyAction::ToggleHeading1) == (KeyChord{kModCtrl | kModAlt, '1'}));
        REQUIRE(reloaded.chordFor(HotkeyAction::ViewSplit) == (KeyChord{kModNone, VK_F9}));
        REQUIRE(reloaded.chordFor(HotkeyAction::ToggleReadEdit) == (KeyChord{kModCtrl, 'E'}));

        HotkeyManager flat;
        REQUIRE(flat.loadFromJson("{\"format.bold\": \"Ctrl+Alt+B\", \"tab.close\": \"\"}"));
        REQUIRE(flat.chordFor(HotkeyAction::ToggleBold) == (KeyChord{kModCtrl | kModAlt, 'B'}));
        REQUIRE(flat.chordFor(HotkeyAction::CloseTab).empty());

        REQUIRE(resolveHotkeysFilePath(L"C:\\Portable\\EditMarkdown", L"C:\\Users\\Alice\\AppData\\Roaming", false) ==
               L"C:\\Portable\\EditMarkdown\\hotkeys.json");
        REQUIRE(resolveHotkeysFilePath(L"C:\\Program Files\\Edit Markdown", L"C:\\Users\\Alice\\AppData\\Roaming", true) ==
               L"C:\\Users\\Alice\\AppData\\Roaming\\Edit Markdown\\hotkeys.json");
        REQUIRE(resolveHotkeysFilePath(L"C:\\Program Files\\Edit Markdown", L"", true) ==
               L"C:\\Program Files\\Edit Markdown\\hotkeys.json");

        const auto nestedDir = std::filesystem::temp_directory_path() /
            (L"moying-hotkeys-nested-test-" + testPid);
        const TempPathGuard nestedDirGuard{nestedDir};
        const auto nestedHkFile = nestedDir / "sub" / "hotkeys.json";
        std::filesystem::remove_all(nestedDir);
        std::wstring nestedErr;
        REQUIRE(hk.saveToFile(nestedHkFile.wstring(), &nestedErr));
        REQUIRE(std::filesystem::exists(nestedHkFile));

        const std::wstring defaultPath = defaultHotkeysFilePath();
        REQUIRE(defaultPath.size() > 12);
        REQUIRE(defaultPath.rfind(L"\\hotkeys.json") == defaultPath.size() - 13);

        // Bilingual Chinese/English localization for accents, hotkey labels/categories, and untitled tabs.
        REQUIRE(resolveUiLanguage(LanguageMode::Chinese) == UiLanguage::Chinese);
        REQUIRE(resolveUiLanguage(LanguageMode::English) == UiLanguage::English);
        const UiLanguage sysLang = resolveUiLanguage(LanguageMode::System);
        REQUIRE(sysLang == UiLanguage::Chinese || sysLang == UiLanguage::English);
        for (const auto& preset : accentPresets()) {
            REQUIRE(std::wstring_view(accentPresetName(preset, UiLanguage::Chinese)).size() > 0);
            REQUIRE(std::wstring_view(accentPresetName(preset, UiLanguage::English)).size() > 0);
        }
        for (const auto& sp : HotkeyManager::specs()) {
            REQUIRE(std::wstring_view(HotkeyManager::actionLabel(sp.action, false)).size() > 0);
            REQUIRE(std::wstring_view(HotkeyManager::actionLabel(sp.action, true)).size() > 0);
        }
        REQUIRE(std::wstring_view(HotkeyManager::categoryLabel(HotkeyCategory::FileAndTabs, true)) == L"File & Tabs");
        REQUIRE(allocateUntitledTabName({}, L"Untitled") == L"Untitled.md");
        REQUIRE(allocateUntitledTabName({L"Untitled.md"}, L"Untitled") == L"Untitled 2.md");
    }

    // ----------------------------------------------------------------------------
    // [SECTION:TEST_FONTS] System Font Catalog, Presets, Cache Prewarm, and Script-Run Splitting
    // ----------------------------------------------------------------------------
    {
        // System font enumeration must exclude vertical '@'-prefixed GDI font families.
        const auto catalog = enumerateSystemFonts();
        REQUIRE(!catalog.empty());
        for (const auto& f : catalog) {
            REQUIRE(!f.familyName.empty());
            REQUIRE(f.familyName[0] != L'@');
        }

        // Category filtering and priority ordering: dedicated code fonts (Consolas first) and OpenType MATH fonts sort first.
        const auto zhFonts = fontsForCategory(catalog, FontCategory::Chinese);
        const auto enFonts = fontsForCategory(catalog, FontCategory::English);
        const auto codeFonts = fontsForCategory(catalog, FontCategory::Code);
        const auto mathFonts = fontsForCategory(catalog, FontCategory::Math);
        REQUIRE(!zhFonts.empty());
        REQUIRE(!enFonts.empty());
        REQUIRE(!codeFonts.empty());
        REQUIRE(!mathFonts.empty());
        for (const auto* f : zhFonts) REQUIRE(f->supportsCjk);
        for (const auto* f : enFonts) REQUIRE(f->supportsLatin);
        for (const auto* f : codeFonts) REQUIRE(f->isMonospace && f->supportsLatin);
        bool seenNonDedicatedCode = false;
        bool hasConsolas = false;
        for (const auto* f : codeFonts) {
            if (f->familyName == L"Consolas") {
                hasConsolas = true;
                REQUIRE(f->isDedicatedCode);
            }
            if (!f->isDedicatedCode) seenNonDedicatedCode = true;
            else REQUIRE(!seenNonDedicatedCode);
        }
        if (hasConsolas) {
            REQUIRE(codeFonts.front()->familyName == L"Consolas");
            REQUIRE(std::wstring_view(defaultCodeFontFamily()) == L"Consolas");
        }
        bool seenNonOtMath = false;
        for (const auto* f : mathFonts) {
            if (!f->isOpenTypeMath) seenNonOtMath = true;
            else REQUIRE(!seenNonOtMath);
        }

        // Font preset localization, matching, fallback on nonexistent families, and async cache prewarm lifecycle.
        const auto& presetInfos = fontPresetInfos();
        REQUIRE(presetInfos.size() == kFontPresetCount);
        for (size_t i = 0; i < kFontPresetCount; ++i) {
            REQUIRE(std::wstring_view(presetInfos[i].nameZh).size() > 0);
            REQUIRE(std::wstring_view(presetInfos[i].nameEn).size() > 0);
            const FontConfig pCfg = buildFontPresetConfig(i, catalog);
            if (i == 0) {
                REQUIRE(pCfg.isAllDefault());
                REQUIRE(matchFontPreset(pCfg, catalog) == 0);
            } else {
                REQUIRE(matchFontPreset(pCfg, catalog) >= 0);
            }
        }
        for (size_t c = 0; c < kFontCategoryCount; ++c) {
            const auto cat = static_cast<FontCategory>(c);
            REQUIRE(std::wstring_view(fontCategoryLabel(cat, false)).size() > 0);
            REQUIRE(std::wstring_view(fontCategoryLabel(cat, true)).size() > 0);
        }

        const ResolvedFonts defRes = resolveFontConfig(FontConfig{}, catalog);
        REQUIRE(!defRes.zh.empty() && !defRes.en.empty() && !defRes.code.empty() && !defRes.math.empty());
        REQUIRE(defRes.code == defaultCodeFontFamily());
        REQUIRE(defRes.math == defaultMathFontFamily());
        FontConfig badCfg{L"NonExistentFont_XYZ_1", L"NonExistentFont_XYZ_2", L"NonExistentFont_XYZ_3", L"NonExistentFont_XYZ_4"};
        REQUIRE(matchFontPreset(badCfg, catalog) == -1);
        const ResolvedFonts fallbackRes = resolveFontConfig(badCfg, catalog);
        REQUIRE(fallbackRes == defRes);

        invalidateSystemFontCache();
        REQUIRE(resolveFontConfig(FontConfig{}) == defRes);
        REQUIRE(resolveFontConfig(badCfg) == defRes);
        if (!catalog.empty()) {
            FontConfig singleCustom{};
            singleCustom.en = catalog.front().familyName;
            REQUIRE(resolveFontConfig(singleCustom) == resolveFontConfig(singleCustom, catalog));
        }
        prewarmSystemFontsAsync();
        shutdownSystemFontPrewarm();
        REQUIRE(!cachedSystemFonts()->empty());

        // Scintilla dual-font spec formatting and CJK/Latin script-run splitting (including UTF-16 surrogate pairs).
        REQUIRE(formatScintillaFontSpec(L"Georgia", L"Noto Serif SC") == "Georgia|Noto Serif SC");
        REQUIRE(formatScintillaFontSpec(L"Segoe UI", L"segoe ui") == "Segoe UI");

        REQUIRE(isCjkCodePoint(0x4E2D));
        REQUIRE(isCjkCodePoint(0xFF0C));
        REQUIRE(isCjkCodePoint(0x20000));
        REQUIRE(!isCjkCodePoint('A'));
        const std::wstring mixed = L"Hello \u4E2D\u6587\u201C\u5F15\u53F7\u201D World 123";
        const auto runs = splitScriptFontRuns(mixed);
        REQUIRE(runs.size() == 3);
        REQUIRE(!runs[0].isCjk && mixed.substr(runs[0].start, runs[0].length) == L"Hello ");
        REQUIRE(runs[1].isCjk && mixed.substr(runs[1].start, runs[1].length) == L"\u4E2D\u6587\u201C\u5F15\u53F7\u201D");
        REQUIRE(!runs[2].isCjk && mixed.substr(runs[2].start, runs[2].length) == L" World 123");

        std::wstring extB;
        extB.push_back(L'A');
        extB.push_back(static_cast<wchar_t>(0xD840));
        extB.push_back(static_cast<wchar_t>(0xDC00));
        extB.push_back(L'B');
        const auto extRuns = splitScriptFontRuns(extB);
        REQUIRE(extRuns.size() == 3);
        REQUIRE(!extRuns[0].isCjk && extRuns[0].length == 1);
        REQUIRE(extRuns[1].isCjk && extRuns[1].start == 1 && extRuns[1].length == 2);
        REQUIRE(!extRuns[2].isCjk && extRuns[2].start == 3 && extRuns[2].length == 1);
    }

    // ----------------------------------------------------------------------------
    // [SECTION:TEST_MINDMAP] Fenced Block Scanning, Markdown/Mermaid Mindmap Parsing, and Tree Layout
    // ----------------------------------------------------------------------------
    {
        // Mindmap/Mermaid language aliases, content sniffing, and 0-based fenced block scanning.
        REQUIRE(normalizeCodeLang("mindmap") == "mindmap");
        REQUIRE(normalizeCodeLang("MarkMap") == "markmap");
        REQUIRE(normalizeCodeLang("mermaid") == "mermaid");
        REQUIRE(normalizeCodeLang("mmd") == "mermaid");
        REQUIRE(displayCodeLang("mindmap") == L"Mind Map");
        REQUIRE(displayCodeLang("mermaid") == L"Mermaid");
        REQUIRE(isMindmapFenceLang("mindmap"));
        REQUIRE(isMindmapFenceLang("markmap"));
        REQUIRE(!isMindmapFenceLang("mermaid"));
        REQUIRE(isMindmapFenceBlock("mindmap", "# Root\n- A"));
        REQUIRE(isMindmapFenceBlock("mermaid", "%% comment\nmindmap\n  root((Center))"));
        REQUIRE(!isMindmapFenceBlock("mermaid", "flowchart TD\n  A --> B"));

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
        REQUIRE(fences.size() == 2);
        REQUIRE(fences[0].normLang == "cpp" && fences[0].openFenceLine == 2 && fences[0].bodyStartLine == 3);
        REQUIRE(fences[1].normLang == "mindmap" && fences[1].openFenceLine == 6 && fences[1].bodyStartLine == 7);

        // Markdown-syntax mindmap parsing: inline formatting stripping, checkboxes, branch indices, and source lines.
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
        REQUIRE(mmMd.valid && !mmMd.isMermaid && !mmMd.syntheticRoot);
        REQUIRE(mmMd.root.text == L"Moying Architecture");
        REQUIRE(mmMd.root.sourceLine == 10);
        REQUIRE(mmMd.root.children.size() == 2);
        REQUIRE(mmMd.root.children[0].text == L"Rendering" && mmMd.root.children[0].sourceLine == 11);
        REQUIRE(mmMd.root.children[0].branchIndex == 0);
        REQUIRE(mmMd.root.children[0].children.size() == 2);
        REQUIRE(mmMd.root.children[0].children[0].text == L"Direct2D canvas" && mmMd.root.children[0].children[0].sourceLine == 12);
        REQUIRE(mmMd.root.children[0].children[0].children.size() == 1);
        REQUIRE(mmMd.root.children[0].children[0].children[0].text == L"DirectWrite text");
        REQUIRE(mmMd.root.children[0].children[0].children[0].sourceLine == 13);
        REQUIRE(mmMd.root.children[0].children[1].text.find(L"\u2611") != std::wstring::npos);
        REQUIRE(mmMd.root.children[1].text == L"Editor" && mmMd.root.children[1].branchIndex == 1);
        REQUIRE(mmMd.root.children[1].children.size() == 2);
        REQUIRE(mmMd.totalNodes == 8);

        // Mermaid mindmap parsing: ::icon directives, <br/> line breaks, all shape delimiters, CJK prose, synthetic root, and empty rejection.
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
        REQUIRE(mmMermaid.valid && mmMermaid.isMermaid && !mmMermaid.syntheticRoot);
        REQUIRE(mmMermaid.root.shape == MindmapNodeShape::Circle);
        REQUIRE(mmMermaid.root.text == L"Project\nPlan");
        REQUIRE(mmMermaid.root.sourceLine == 22);
        REQUIRE(mmMermaid.root.children.size() == 2);
        REQUIRE(mmMermaid.root.children[0].text == L"UI & UX" && mmMermaid.root.children[0].shape == MindmapNodeShape::Rect);
        REQUIRE(mmMermaid.root.children[0].children.size() == 2);
        REQUIRE(mmMermaid.root.children[0].children[0].text == L"Apple Corners" && mmMermaid.root.children[0].children[0].shape == MindmapNodeShape::Rounded);
        REQUIRE(mmMermaid.root.children[0].children[1].text == L"Hexagon Node" && mmMermaid.root.children[0].children[1].shape == MindmapNodeShape::Hexagon);
        REQUIRE(mmMermaid.root.children[1].text == L"Backend");
        REQUIRE(mmMermaid.root.children[1].children.size() == 2);
        REQUIRE(mmMermaid.root.children[1].children[0].text == L"Cloud Service" && mmMermaid.root.children[1].children[0].shape == MindmapNodeShape::Cloud);
        REQUIRE(mmMermaid.root.children[1].children[1].text == L"Core Engine" && mmMermaid.root.children[1].children[1].shape == MindmapNodeShape::DoubleCircle);

        const MindmapDoc cjkMermaid = parseMindmap(
            "mindmap\n  root((中心))\n    \xE8\xAE\xBE\xE8\xAE\xA1[UI \xE4\xB8\x8E\xE4\xBA\xA4\xE4\xBA\x92]\n    \xE5\x90\x8E\xE7\xAB\xAF (Go)\n",
            "mermaid", 0);
        REQUIRE(cjkMermaid.valid && cjkMermaid.root.children.size() == 2);
        REQUIRE(cjkMermaid.root.children[0].shape == MindmapNodeShape::Rect &&
               cjkMermaid.root.children[0].text == L"UI \u4E0E\u4EA4\u4E92");
        REQUIRE(cjkMermaid.root.children[1].shape == MindmapNodeShape::Auto &&
               cjkMermaid.root.children[1].text == L"\u540E\u7AEF (Go)");

        const MindmapDoc multiRoot = parseMindmap("- Branch 1\n- Branch 2\n", "mindmap", 0);
        REQUIRE(multiRoot.valid && multiRoot.syntheticRoot && multiRoot.root.children.size() == 2);

        REQUIRE(!parseMindmap("   \n%% only comment\n", "mermaid", 0).valid);

        // Tree layout invariants: RightTree, Bidirectional, and collapsed subtrees produce zero node overlaps.
        auto fixedMeasure = [](const MindmapNode&) -> MindmapSizeF { return {100.0f, 32.0f}; };
        auto assertNoOverlap = [](const MindmapLayout& ly) {
            for (size_t a = 0; a < ly.nodes.size(); ++a) {
                for (size_t b = a + 1; b < ly.nodes.size(); ++b) {
                    const auto& na = ly.nodes[a];
                    const auto& nb = ly.nodes[b];
                    const bool overlapX = (na.x < nb.x + nb.width - 0.5f) && (nb.x < na.x + na.width - 0.5f);
                    const bool overlapY = (na.y < nb.y + nb.height - 0.5f) && (nb.y < na.y + na.height - 0.5f);
                    REQUIRE(!(overlapX && overlapY));
                }
            }
        };

        std::unordered_set<uint32_t> emptyCollapsed;
        const auto rightLy = layoutMindmap(mmMd, MindmapLayoutMode::RightTree, emptyCollapsed, fixedMeasure);
        REQUIRE(rightLy.nodes.size() == static_cast<size_t>(mmMd.totalNodes));
        REQUIRE(rightLy.edges.size() == static_cast<size_t>(mmMd.totalNodes - 1));
        REQUIRE(rightLy.width() > 200.0f && rightLy.height() > 100.0f);
        assertNoOverlap(rightLy);

        const auto bidirLy = layoutMindmap(mmMd, MindmapLayoutMode::Bidirectional, emptyCollapsed, fixedMeasure);
        REQUIRE(bidirLy.nodes.size() == static_cast<size_t>(mmMd.totalNodes));
        bool hasLeft = false, hasRight = false;
        for (const auto& n : bidirLy.nodes) {
            if (n.side < 0) hasLeft = true;
            if (n.side > 0) hasRight = true;
        }
        REQUIRE(hasLeft && hasRight);
        assertNoOverlap(bidirLy);

        const uint32_t firstBranchId = mmMd.root.children[0].id;
        std::unordered_set<uint32_t> collapsed{firstBranchId};
        const auto colLy = layoutMindmap(mmMd, MindmapLayoutMode::RightTree, collapsed, fixedMeasure);
        REQUIRE(colLy.nodes.size() == static_cast<size_t>(mmMd.totalNodes - 3));
        bool foundCollapsed = false;
        for (const auto& n : colLy.nodes) {
            if (n.id == firstBranchId) {
                REQUIRE(n.collapsed && n.hiddenDescendantCount == 3);
                foundCollapsed = true;
            }
        }
        REQUIRE(foundCollapsed);
        assertNoOverlap(colLy);

        const auto mmTokens = tokenizeCode("%% note\nmindmap\n  root((Hi))\n", "mermaid");
        REQUIRE(tokenAt(mmTokens, 0) == CodeToken::Comment);
        REQUIRE(tokenAt(mmTokens, 8) == CodeToken::Keyword);
    }

    // ----------------------------------------------------------------------------
    // [SECTION:TEST_FLOWCHART] Mermaid Flowchart Parsing, Back-Edges, Subgraphs, and Layered Layout
    // ----------------------------------------------------------------------------
    {
        // LR while-loop flowchart: shape parsing, labeled edges, back-edge detection, and collision-free layered layout.
        const std::string whileFlow =
            "flowchart LR\n"
            "  C{\xE8\xA1\xA8\xE8\xBE\xBE\xE5\xBC\x8F \xE7\x9C\x9F?} -->|\xE7\x9C\x9F| S[\xE5\xBE\xAA\xE7\x8E\xAF\xE4\xBD\x93] --> C\n"
            "  C -->|\xE5\x81\x87| E([\xE5\xBE\xAA\xE7\x8E\xAF\xE7\xBB\x93\xE6\x9D\x9F])\n";
        REQUIRE(isFlowchartFenceBlock("mermaid", whileFlow));
        REQUIRE(!isMindmapFenceBlock("mermaid", whileFlow));
        REQUIRE(isFlowchartFenceBlock("flowchart", whileFlow));
        REQUIRE(isFlowchartFenceBlock("mermaid", "graph TD\n  A --> B"));

        const FlowGraph fg = parseFlowchart(whileFlow, "mermaid", 5);
        REQUIRE(fg.valid && fg.direction == FlowDirection::LR);
        REQUIRE(fg.nodes.size() == 3);
        REQUIRE(fg.edges.size() == 3);
        REQUIRE(fg.nodes[0].id == "C" && fg.nodes[0].shape == FlowNodeShape::Diamond && fg.nodes[0].sourceLine == 6);
        REQUIRE(fg.nodes[1].id == "S" && fg.nodes[1].shape == FlowNodeShape::Rect && fg.nodes[1].sourceLine == 6);
        REQUIRE(fg.nodes[2].id == "E" && fg.nodes[2].shape == FlowNodeShape::Stadium && fg.nodes[2].sourceLine == 7);
        REQUIRE(fg.edges[0].from == 0 && fg.edges[0].to == 1 && fg.edges[0].label == L"\u771F");
        REQUIRE(fg.edges[1].from == 1 && fg.edges[1].to == 0 && fg.edges[1].label.empty());
        REQUIRE(fg.edges[2].from == 0 && fg.edges[2].to == 2 && fg.edges[2].label == L"\u5047");

        auto flowMeasure = [](const FlowNode&) -> FlowSizeF { return {120.0f, 44.0f}; };
        const FlowLayout ly = layoutFlowchart(fg, flowMeasure);
        REQUIRE(ly.nodes.size() == 3 && ly.edges.size() == 3);
        REQUIRE(ly.nodes[0].layer == 0 && ly.nodes[1].layer == 1 && ly.nodes[2].layer == 1);
        REQUIRE(ly.edges[1].isBackEdge);
        REQUIRE(!ly.edges[0].isBackEdge && !ly.edges[2].isBackEdge);
        REQUIRE(ly.nodes[1].x > ly.nodes[0].x + ly.nodes[0].width);
        for (size_t a = 0; a < ly.nodes.size(); ++a) {
            for (size_t b = a + 1; b < ly.nodes.size(); ++b) {
                const auto& na = ly.nodes[a];
                const auto& nb = ly.nodes[b];
                const bool ox = (na.x < nb.x + nb.width - 0.5f) && (nb.x < na.x + na.width - 0.5f);
                const bool oy = (na.y < nb.y + nb.height - 0.5f) && (nb.y < na.y + na.height - 0.5f);
                REQUIRE(!(ox && oy));
            }
        }

        // TD graph with subgraph container, cylinder/hexagon/subroutine shapes, solid/dashed/thick edges, and '&' fan-in.
        const std::string complexFlow =
            "graph TD\n"
            "  subgraph sg1 [Pipeline]\n"
            "    A([Start]) -- init --> B[(DB)]\n"
            "    B -. check .-> C{{Validate}}\n"
            "  end\n"
            "  C & B ==> D[[Done]]\n";
        const FlowGraph cg = parseFlowchart(complexFlow, "mermaid", 0);
        REQUIRE(cg.valid && cg.direction == FlowDirection::TB);
        REQUIRE(cg.subgraphs.size() == 1 && cg.subgraphs[0].title == L"Pipeline");
        REQUIRE(cg.nodes.size() == 4 && cg.edges.size() == 4);
        REQUIRE(cg.nodes[1].shape == FlowNodeShape::Cylinder);
        REQUIRE(cg.nodes[2].shape == FlowNodeShape::Hexagon);
        REQUIRE(cg.nodes[3].shape == FlowNodeShape::Subroutine);
        REQUIRE(cg.edges[0].label == L"init" && cg.edges[0].style == FlowEdgeStyle::Solid);
        REQUIRE(cg.edges[1].label == L"check" && cg.edges[1].style == FlowEdgeStyle::Dashed);
        REQUIRE(cg.edges[2].style == FlowEdgeStyle::Thick);
        const FlowLayout cly = layoutFlowchart(cg, flowMeasure);
        REQUIRE(cly.subgraphs.size() == 1 && cly.subgraphs[0].width > 120.0f);
        REQUIRE(cly.nodes[3].y > cly.nodes[0].y);

        // Regression (L10): >16 nested subgraphs, multiple self-loop offsets, and back-edges avoiding subgraph frames.
        std::string deepSg = "flowchart TB\n";
        for (int i = 0; i < 18; ++i) {
            deepSg += std::string(static_cast<size_t>(i + 1) * 2, ' ') + "subgraph SG" + std::to_string(i) + "\n";
        }
        deepSg += std::string(38, ' ') + "Leaf[Leaf]\n";
        for (int i = 17; i >= 0; --i) {
            deepSg += std::string(static_cast<size_t>(i + 1) * 2, ' ') + "end\n";
        }
        const FlowGraph deepG = parseFlowchart(deepSg, "mermaid", 0);
        REQUIRE(deepG.valid && deepG.subgraphs.size() == 18);
        const FlowLayout deepLy = layoutFlowchart(deepG, flowMeasure);
        REQUIRE(deepLy.subgraphs.size() == 18);
        for (size_t i = 1; i < deepLy.subgraphs.size(); ++i) {
            REQUIRE(deepLy.subgraphs[i - 1].depth < deepLy.subgraphs[i].depth);
            REQUIRE(deepLy.subgraphs[i - 1].width > deepLy.subgraphs[i].width);
            REQUIRE(deepLy.subgraphs[i - 1].height > deepLy.subgraphs[i].height);
        }

        const FlowGraph multiLoopG = parseFlowchart("flowchart LR\n  A -->|one| A\n  A -->|two| A\n", "mermaid", 0);
        const FlowLayout multiLoopLy = layoutFlowchart(multiLoopG, flowMeasure);
        REQUIRE(multiLoopLy.edges.size() == 2 && multiLoopLy.edges[0].isSelfLoop && multiLoopLy.edges[1].isSelfLoop);
        REQUIRE(multiLoopLy.edges[1].labelCenter.y < multiLoopLy.edges[0].labelCenter.y - 5.0f);

        const FlowGraph sgBackG = parseFlowchart(
            "flowchart TB\n  subgraph Box\n    A --> B\n  end\n  B --> A\n", "mermaid", 0);
        const FlowLayout sgBackLy = layoutFlowchart(sgBackG, flowMeasure);
        REQUIRE(sgBackLy.subgraphs.size() == 1 && sgBackLy.edges.size() == 2);
        REQUIRE(sgBackLy.edges[1].isBackEdge && !sgBackLy.edges[1].segments.empty());
        REQUIRE(sgBackLy.edges[1].segments[0].end.x > sgBackLy.subgraphs[0].x + sgBackLy.subgraphs[0].width);
    }

    // ----------------------------------------------------------------------------
    // [SECTION:TEST_LINE_WIDTH_SETTING] Readable Line-Width Default and Toggle Hotkey Wiring
    // ----------------------------------------------------------------------------
    {
        // Verify default readable line-width bounds (720-760 dp) and ToggleLineWidth hotkey JSON round-trip.
        AppSettings defSettings{};
        REQUIRE(defSettings.limitLineWidth);
        REQUIRE(kReadableLineWidthDp >= 720 && kReadableLineWidthDp <= 760);

        HotkeyManager hk;
        REQUIRE(hk.chordFor(HotkeyAction::ToggleLineWidth).empty());
        REQUIRE(HotkeyManager::actionFromId("view.toggle_line_width") == HotkeyAction::ToggleLineWidth);
        REQUIRE(std::wstring_view(HotkeyManager::actionLabel(HotkeyAction::ToggleLineWidth, false)) == L"\u5207\u6362\u9650\u5236\u884C\u5BBD");
        REQUIRE(std::wstring_view(HotkeyManager::actionLabel(HotkeyAction::ToggleLineWidth, true)) == L"Toggle line width limit");
        hk.setChord(HotkeyAction::ToggleLineWidth, KeyChord{kModCtrl | kModAlt, 'L'});
        HotkeyManager reloaded;
        REQUIRE(reloaded.loadFromJson(hk.toJson()));
        REQUIRE(reloaded.chordFor(HotkeyAction::ToggleLineWidth) == (KeyChord{kModCtrl | kModAlt, 'L'}));
    }

    // ----------------------------------------------------------------------------
    // [SECTION:TEST_SINGLE_INSTANCE] Launch CLI Parsing, IPC Payload Codec, Mutex, and WM_COPYDATA
    // ----------------------------------------------------------------------------
    {
        // CLI flag parsing (--new-window, --profile-startup, --profile-frames, '--' option terminator) and relative path resolution.
        const auto req1 = parseLaunchArguments(
            {L"--NEW-WINDOW", L"--profile-startup", L"--PROFILE-FRAMES", L"C:\\docs\\a.md", L"--", L"--new-window", L"--profile-startup", L"--profile-frames"},
            false);
        REQUIRE(req1.forceNewWindow);
        REQUIRE(req1.profileStartup);
        REQUIRE(req1.profileFrames);
        REQUIRE(req1.files.size() == 4);
        REQUIRE(req1.files[0] == L"C:\\docs\\a.md");
        REQUIRE(req1.files[1] == L"--new-window");
        REQUIRE(req1.files[2] == L"--profile-startup");
        REQUIRE(req1.files[3] == L"--profile-frames");

        const auto req2 = parseLaunchArguments({L"", L"note.markdown", L"draft.mkd"}, false);
        REQUIRE(!req2.forceNewWindow);
        REQUIRE(!req2.profileStartup);
        REQUIRE(!req2.profileFrames);
        REQUIRE(req2.files.size() == 2);
        REQUIRE(req2.files[0] == L"note.markdown");
        REQUIRE(req2.files[1] == L"draft.mkd");

        const std::wstring absFast = resolveLaunchFilePath(L"relative-sample.mdown", false);
        const std::wstring absResolved = resolveLaunchFilePath(L"relative-sample.mdown");
        REQUIRE(absFast == absResolved);
        REQUIRE(absResolved.size() > std::wstring_view(L"relative-sample.mdown").size());
        REQUIRE(absResolved.find(L":\\") != std::wstring::npos || absResolved.rfind(L"\\\\", 0) == 0);

        // Open-files IPC binary codec: empty list, Unicode paths, and malformed buffer rejection without clobbering output.
        const auto emptyPayload = encodeOpenFilesPayload({});
        std::vector<std::wstring> decoded{L"sentinel"};
        REQUIRE(decodeOpenFilesPayload(emptyPayload.data(), emptyPayload.size(), decoded));
        REQUIRE(decoded.empty());

        const std::vector<std::wstring> sampleFiles = {
            L"C:\\Users\\\u6D4B\u8BD5\\My Notes\\readme.md",
            L"D:\\docs\\spec.markdown",
            L"D:\\docs\\guide.mdown",
            L"D:\\docs\\index.mkd",
        };
        const auto encoded = encodeOpenFilesPayload(sampleFiles);
        REQUIRE(decodeOpenFilesPayload(encoded.data(), encoded.size(), decoded));
        REQUIRE(decoded == sampleFiles);

        const std::vector<std::wstring> preserved = decoded;
        REQUIRE(!decodeOpenFilesPayload(nullptr, 8, decoded));
        REQUIRE(!decodeOpenFilesPayload(encoded.data(), 4, decoded));
        REQUIRE(!decodeOpenFilesPayload(encoded.data(), encoded.size() - 1, decoded));
        auto trailing = encoded;
        trailing.push_back(0xAA);
        REQUIRE(!decodeOpenFilesPayload(trailing.data(), trailing.size(), decoded));
        auto badVersion = encoded;
        badVersion[0] = 99;
        REQUIRE(!decodeOpenFilesPayload(badVersion.data(), badVersion.size(), decoded));
        std::vector<uint8_t> overflowCount = {1, 0, 0, 0, 1, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF};
        REQUIRE(!decodeOpenFilesPayload(overflowCount.data(), overflowCount.size(), decoded));
        REQUIRE(decoded == preserved);

        // Named mutex SingleInstanceLock acquire, move ownership transfer, and release.
        const std::wstring testMutexName = L"Local\\EditMarkdown.UnitTest.Mutex.v1." + testPid;
        SingleInstanceLock lockA;
        REQUIRE(lockA.acquire(testMutexName.c_str(), 1000));
        REQUIRE(lockA.ownsLock());
        SingleInstanceLock lockB = std::move(lockA);
        REQUIRE(!lockA.ownsLock());
        REQUIRE(lockB.ownsLock());
        lockB.release();
        REQUIRE(!lockB.ownsLock());

        // End-to-end WM_COPYDATA IPC delivery to a headless HWND_MESSAGE receiver testing ACK and rejection.
        struct ReceiverState {
            bool accept = true;
            std::vector<std::wstring> received;
        } receiver{};

        const std::wstring testClassName = L"MoyingUnitTestIpcReceiver_" + testPid;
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
        wc.lpszClassName = testClassName.c_str();
        struct IpcReceiverGuard {
            HINSTANCE hInst = nullptr;
            std::wstring className;
            ATOM atom = 0;
            HWND hwnd = nullptr;
            ~IpcReceiverGuard() {
                if (hwnd) DestroyWindow(hwnd);
                if (atom != 0) UnregisterClassW(className.c_str(), hInst);
            }
        } ipcGuard{wc.hInstance, testClassName};
        ipcGuard.atom = RegisterClassExW(&wc);
        REQUIRE(ipcGuard.atom != 0);

        ipcGuard.hwnd = CreateWindowExW(
            0, testClassName.c_str(), L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, &receiver);
        REQUIRE(ipcGuard.hwnd != nullptr);

        REQUIRE(sendOpenFilesToWindow(ipcGuard.hwnd, sampleFiles, 2000));
        REQUIRE(receiver.received == sampleFiles);

        receiver.accept = false;
        receiver.received.clear();
        REQUIRE(!sendOpenFilesToWindow(ipcGuard.hwnd, sampleFiles, 2000));
        REQUIRE(receiver.received.empty());
    }

    // ----------------------------------------------------------------------------
    // [SECTION:TEST_WORKSPACE_LAYOUT] Split-Pane Ratios, Rail Insets, and Scrollbar Gutter Math
    // ----------------------------------------------------------------------------
    {
        // Split-pane ratio defaults, locked 50/50 split, left/right preview inversion, and [0.20, 0.80] clamping.
        auto approxEq = [](double a, double b) { return std::abs(a - b) < 1e-9; };
        const AppSettings defaults{};
        REQUIRE(defaults.previewPosition == PreviewPosition::Left);
        REQUIRE(defaults.railPosition == RailPosition::Bottom);
        REQUIRE(defaults.splitPercent == 50);

        REQUIRE(approxEq(computeLeftPaneRatio(PreviewPosition::Left, 0.35, true), 0.5));
        REQUIRE(approxEq(computeLeftPaneRatio(PreviewPosition::Right, 0.35, true), 0.5));

        REQUIRE(approxEq(computeLeftPaneRatio(PreviewPosition::Left, 0.40, false), 0.40));
        REQUIRE(approxEq(computeLeftPaneRatio(PreviewPosition::Right, 0.40, false), 0.60));

        const double previewShare = previewRatioFromLeftPaneRatio(PreviewPosition::Right, 0.65);
        REQUIRE(approxEq(previewShare, 0.35));
        REQUIRE(approxEq(computeLeftPaneRatio(PreviewPosition::Left, previewShare, false), 0.35));
        REQUIRE(approxEq(computeLeftPaneRatio(PreviewPosition::Right, previewShare, false), 0.65));

        REQUIRE(approxEq(computeLeftPaneRatio(PreviewPosition::Left, 0.05, false), 0.20));
        REQUIRE(approxEq(computeLeftPaneRatio(PreviewPosition::Right, 0.05, false), 0.80));
        REQUIRE(approxEq(previewRatioFromLeftPaneRatio(PreviewPosition::Right, 0.95), 0.20));

        // Workspace margin insets expand on the edge hosting the navigation rail.
        const auto insRight = computeWorkspaceInsets(RailPosition::Right, 8, 20);
        REQUIRE(insRight.left == 8 && insRight.right == 20 && insRight.bottom == 8);
        const auto insLeft = computeWorkspaceInsets(RailPosition::Left, 8, 20);
        REQUIRE(insLeft.left == 20 && insLeft.right == 8 && insLeft.bottom == 8);
        const auto insBottom = computeWorkspaceInsets(RailPosition::Bottom, 8, 20);
        REQUIRE(insBottom.left == 8 && insBottom.right == 8 && insBottom.bottom == 20);

        // Scrollbar gutter reserves extra right clearance only on a draggable interior pane seam.
        const auto outerGutter = computePaneScrollGutter(1000, 12, 1, 5, false, true);
        REQUIRE(outerGutter.trackLeft == 988 && outerGutter.trackRight == 999 && outerGutter.contentRightPad == 12);

        const auto seamLockedGutter = computePaneScrollGutter(500, 12, 1, 5, true, false);
        REQUIRE(seamLockedGutter.trackLeft == 488 && seamLockedGutter.trackRight == 499 && seamLockedGutter.contentRightPad == 12);

        const auto seamDraggableGutter = computePaneScrollGutter(500, 12, 1, 5, true, true);
        REQUIRE(seamDraggableGutter.trackRight == 495);
        REQUIRE(seamDraggableGutter.trackLeft == 484);
        REQUIRE(seamDraggableGutter.trackRight - seamDraggableGutter.trackLeft == 11);
        REQUIRE(seamDraggableGutter.contentRightPad == 16);

        // Regression: live split drag with limitLineWidth=false must ALWAYS use atomic parent-frame
        // compositing regardless of whether preview/editor use GPU DXGI Flip-Model SwapChains;
        // skipping compositing when both panes are GPU-backed causes broken divider lines and black bands.
        for (bool pvGpu : {false, true}) {
            for (bool edGpu : {false, true}) {
                REQUIRE(shouldUseSplitDragCompositing(ViewMode::Split, false, pvGpu, edGpu));
                REQUIRE(!shouldUseSplitDragCompositing(ViewMode::Split, true, pvGpu, edGpu));
                REQUIRE(!shouldUseSplitDragCompositing(ViewMode::Editor, false, pvGpu, edGpu));
                REQUIRE(!shouldUseSplitDragCompositing(ViewMode::Preview, false, pvGpu, edGpu));
                REQUIRE(!shouldUseSplitDragCompositing(ViewMode::Split, false, pvGpu, edGpu, true));
            }
        }
    }

    // ----------------------------------------------------------------------------
    // [SECTION:TEST_VSYNC_CLOCK] VSync Scheduler Bitmask, Refresh Rate, and Frame Delivery
    // ----------------------------------------------------------------------------
    {
        const double defaultHz = VsyncClock::queryMonitorRefreshHz(nullptr);
        REQUIRE(std::isfinite(defaultHz) && defaultHz >= 30.0 && defaultHz <= 500.0);

        const std::wstring vsyncCls = L"MoyingUnitTestVsync_" + testPid;
        WNDCLASSEXW vc{sizeof(vc)};
        vc.lpfnWndProc = DefWindowProcW;
        vc.hInstance = GetModuleHandleW(nullptr);
        vc.lpszClassName = vsyncCls.c_str();
        struct VsyncWndGuard {
            HINSTANCE hInst = nullptr;
            std::wstring cls;
            ATOM atom = 0;
            HWND hwnd = nullptr;
            ~VsyncWndGuard() {
                if (hwnd) DestroyWindow(hwnd);
                if (atom != 0) UnregisterClassW(cls.c_str(), hInst);
            }
        } wg{vc.hInstance, vsyncCls};
        wg.atom = RegisterClassExW(&vc);
        REQUIRE(wg.atom != 0);
        wg.hwnd = CreateWindowExW(0, vsyncCls.c_str(), L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, vc.hInstance, nullptr);
        REQUIRE(wg.hwnd != nullptr);

        VsyncClock clock;
        constexpr UINT kTestVsyncMsg = WM_APP + 42;
        REQUIRE(clock.start(wg.hwnd, kTestVsyncMsg));
        REQUIRE(!clock.isAnyActive());
        REQUIRE(clock.activeMask() == 0u);

        clock.requestActive(kVsyncPreviewScroll);
        clock.requestActive(kVsyncPreviewScroll);
        clock.requestActive(kVsyncTabAnim);
        REQUIRE(clock.isAnyActive());
        REQUIRE(clock.activeMask() == (kVsyncPreviewScroll | kVsyncTabAnim));
        clock.clearActive(kVsyncPreviewScroll);
        REQUIRE(clock.activeMask() == kVsyncTabAnim);
        clock.clearActive(kVsyncTabAnim);
        REQUIRE(!clock.isAnyActive());

        clock.requestOneShot();
        int gotFrames = 0;
        const auto tStart = std::chrono::steady_clock::now();
        while (gotFrames == 0 &&
               std::chrono::steady_clock::now() - tStart < std::chrono::milliseconds(1000)) {
            MSG m{};
            while (PeekMessageW(&m, wg.hwnd, kTestVsyncMsg, kTestVsyncMsg, PM_REMOVE)) {
                clock.acknowledgeFrame();
                ++gotFrames;
            }
            if (gotFrames == 0) {
                Sleep(2);
            }
        }
        REQUIRE(gotFrames >= 1);

        // Active mask drives continuous ticks until cleared.
        clock.requestActive(kVsyncEditorScroll);
        int activeFrames = 0;
        const auto tAct = std::chrono::steady_clock::now();
        while (activeFrames < 3 &&
               std::chrono::steady_clock::now() - tAct < std::chrono::milliseconds(1000)) {
            MSG m{};
            while (PeekMessageW(&m, wg.hwnd, kTestVsyncMsg, kTestVsyncMsg, PM_REMOVE)) {
                clock.acknowledgeFrame();
                ++activeFrames;
            }
            if (activeFrames < 3) {
                Sleep(2);
            }
        }
        REQUIRE(activeFrames >= 3);
        clock.clearActive(kVsyncEditorScroll);
        clock.stop();
        REQUIRE(!clock.isAnyActive());
    }

    // ----------------------------------------------------------------------------
    // [SECTION:TEST_FILE_ASSOC] Shell Icon/Command Formatting and Isolated HKCU Registry Registration
    // ----------------------------------------------------------------------------
    {
        // Executable basename extraction and shell icon/open-command quoting (including comma-containing paths).
        REQUIRE(extractExecutableFileName(L"C:\\Program Files\\Edit Markdown\\EditMarkdown.exe") == L"EditMarkdown.exe");
        REQUIRE(extractExecutableFileName(L"D:/Tools/EditMarkdown-portable.exe") == L"EditMarkdown-portable.exe");
        REQUIRE(extractExecutableFileName(L"EditMarkdown.exe") == L"EditMarkdown.exe");
        REQUIRE(extractExecutableFileName(L"").empty());

        REQUIRE(formatShellIconLocation(L"C:\\App\\EditMarkdown.exe", 0) == L"C:\\App\\EditMarkdown.exe,0");
        REQUIRE(formatShellIconLocation(L"C:\\App\\EditMarkdown.exe", -kMarkdownFileIconResourceId) ==
               L"C:\\App\\EditMarkdown.exe,-102");
        REQUIRE(formatShellIconLocation(L"C:\\My,App\\EditMarkdown.exe", -kMarkdownFileIconResourceId) ==
               L"\"C:\\My,App\\EditMarkdown.exe\",-102");
        REQUIRE(formatShellOpenCommand(L"C:\\App\\EditMarkdown.exe") == L"\"C:\\App\\EditMarkdown.exe\" \"%1\"");

        // Isolate registry writes under a PID-scoped HKCU subtree with RAII cleanup.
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

        // Verify initial registration keys/types, no-op idempotency on repeat runs, and clean update when exe path changes.
        const std::wstring exe1 = L"D:\\Portable\\EditMarkdown-portable.exe";
        const auto r1 = ensureMarkdownFileAssociations(exe1, opts);
        REQUIRE(r1.ok && r1.changed && !r1.usedMachineRegistration);

        std::wstring val;
        REQUIRE(readTestStr(L"Software\\Classes\\EditMarkdown.Document\\DefaultIcon", nullptr, val));
        REQUIRE(val == L"D:\\Portable\\EditMarkdown-portable.exe,-102");
        REQUIRE(readTestStr(L"Software\\Classes\\EditMarkdown.Document\\Application", L"ApplicationIcon", val));
        REQUIRE(val == L"D:\\Portable\\EditMarkdown-portable.exe,0");
        REQUIRE(readTestStr(L"Software\\Classes\\EditMarkdown.Document\\shell\\open\\command", nullptr, val));
        REQUIRE(val == L"\"D:\\Portable\\EditMarkdown-portable.exe\" \"%1\"");

        REQUIRE(readTestStr(L"Software\\Classes\\Applications\\EditMarkdown-portable.exe\\DefaultIcon", nullptr, val));
        REQUIRE(val == L"D:\\Portable\\EditMarkdown-portable.exe,-102");
        REQUIRE(readTestStr(L"Software\\Classes\\Applications\\EditMarkdown-portable.exe\\shell\\open\\command", nullptr, val));
        REQUIRE(val == L"\"D:\\Portable\\EditMarkdown-portable.exe\" \"%1\"");

        REQUIRE(readTestStr(L"Software\\Edit Markdown\\Capabilities", L"ApplicationIcon", val));
        REQUIRE(val == L"D:\\Portable\\EditMarkdown-portable.exe,0");
        REQUIRE(readTestStr(L"Software\\RegisteredApplications", L"Edit Markdown", val));
        REQUIRE(val == L"Software\\Edit Markdown\\Capabilities");

        for (const wchar_t* ext : kMarkdownFileExtensions) {
            REQUIRE(readTestStr(L"Software\\Classes\\Applications\\EditMarkdown-portable.exe\\SupportedTypes", ext, val));
            REQUIRE(val.empty());
            REQUIRE(readTestStr(L"Software\\Edit Markdown\\Capabilities\\FileAssociations", ext, val));
            REQUIRE(val == L"EditMarkdown.Document");
            DWORD openWithType = 0;
            REQUIRE(readTestType(std::wstring(L"Software\\Classes\\") + ext + L"\\OpenWithProgids", L"EditMarkdown.Document", openWithType));
            REQUIRE(openWithType == REG_NONE);
            REQUIRE(!readTestStr(std::wstring(L"Software\\Classes\\") + ext, nullptr, val));
        }

        const auto r2 = ensureMarkdownFileAssociations(exe1, opts);
        REQUIRE(r2.ok && !r2.changed);

        const std::wstring exe2 = L"E:\\NewDir\\EditMarkdown.exe";
        const auto r3 = ensureMarkdownFileAssociations(exe2, opts);
        REQUIRE(r3.ok && r3.changed);
        REQUIRE(readTestStr(L"Software\\Classes\\EditMarkdown.Document\\DefaultIcon", nullptr, val));
        REQUIRE(val == L"E:\\NewDir\\EditMarkdown.exe,-102");
        REQUIRE(readTestStr(L"Software\\Classes\\Applications\\EditMarkdown.exe\\DefaultIcon", nullptr, val));
        REQUIRE(val == L"E:\\NewDir\\EditMarkdown.exe,-102");
    }

    // ----------------------------------------------------------------------------
    // [SECTION:TEST_REGRESSIONS_MATH] Release-Active REQUIRE Regressions for LaTeX AST and Math Extraction
    // ----------------------------------------------------------------------------

    // Recursive AST traversal helpers for flattened text inspection and node-kind lookup.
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

    {
        // Regression: deeply nested braces and repeated \displaystyle must avoid exponential blowup (< 500 ms).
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

        // Regression: '[a, b]' at start of an aligned row must not be eaten as \\ optional spacing.
        const auto alignedBracket = parseLatexMath(
            L"\\begin{aligned} x &= 1 \\\\\n[a, b] &= [0, 1] \\end{aligned}");
        REQUIRE(alignedBracket.kind == MathNodeKind::Matrix && alignedBracket.rows.size() == 2);
        REQUIRE(!alignedBracket.rows[1].empty());
        const std::wstring row1Col0 = collectMathText(alignedBracket.rows[1][0]);
        REQUIRE(row1Col0.find(L'[') != std::wstring::npos &&
                row1Col0.find(L'a') != std::wstring::npos &&
                row1Col0.find(L'b') != std::wstring::npos &&
                row1Col0.find(L']') != std::wstring::npos);

        // Regression: combined prime+superscript (f'^2) and leading pre-scripts (^{14}_6 C).
        const auto primeSup = parseLatexMath(L"f'^2(x)");
        const MathNode* scPrime = findNodeKind(primeSup, MathNodeKind::Scripts);
        REQUIRE(scPrime != nullptr && scPrime->children.size() >= 3);
        const std::wstring supTxt = collectMathText(scPrime->children[2]);
        REQUIRE(supTxt.find(L'\u2032') != std::wstring::npos && supTxt.find(L'2') != std::wstring::npos);

        const auto leadSc = parseLatexMath(L"^{14}_6 C");
        const MathNode* scLead = findNodeKind(leadSc, MathNodeKind::Scripts);
        REQUIRE(scLead != nullptr && scLead->children.size() >= 3);
        REQUIRE(collectMathText(scLead->children[1]).find(L'6') != std::wstring::npos);
        REQUIRE(collectMathText(scLead->children[2]).find(L"14") != std::wstring::npos);

        // Regression: \bmod text, \operatorname* big-op limits, \mathtt mono style, \color scopes, and '~' space.
        const auto bmodAst = parseLatexMath(L"a \\bmod n");
        const std::wstring bmodTxt = collectMathText(bmodAst);
        REQUIRE(bmodTxt.find(L"mod") != std::wstring::npos && bmodTxt.find(L"bmod") == std::wstring::npos);

        const auto opStar = parseLatexMath(L"\\operatorname*{argmax}_x");
        const MathNode* scOp = findNodeKind(opStar, MathNodeKind::Scripts);
        REQUIRE(scOp != nullptr && !scOp->children.empty());
        REQUIRE(scOp->children[0].style == MathStyle::BigOp && scOp->children[0].isNamedOp);

        const auto ttAst = parseLatexMath(L"\\mathtt{x_1}");
        const MathNode* scTt = findNodeKind(ttAst, MathNodeKind::Scripts);
        REQUIRE(scTt != nullptr && !scTt->children.empty() && scTt->children[0].style == MathStyle::Mono);

        const auto colAst = parseLatexMath(L"{\\color{red} x+y}");
        const MathNode* colNode = findNodeKind(colAst, MathNodeKind::Color);
        REQUIRE(colNode != nullptr && colNode->colorName == L"red");

        const auto tildeAst = parseLatexMath(L"a~b");
        REQUIRE(findNodeKind(tildeAst, MathNodeKind::Space) != nullptr);

        // Regression: TeX infix \over/\choose fractions and extensible arrows \xrightarrow[below]{above}.
        const auto overAst = parseLatexMath(L"{a \\over b}");
        const MathNode* overFrac = findNodeKind(overAst, MathNodeKind::Frac);
        REQUIRE(overFrac != nullptr && overFrac->hasBar);
        const auto chooseAst = parseLatexMath(L"{n \\choose k}");
        const MathNode* chooseFrac = findNodeKind(chooseAst, MathNodeKind::Frac);
        REQUIRE(chooseFrac != nullptr && !chooseFrac->hasBar);

        const auto xarrAst = parseLatexMath(L"\\xrightarrow[g]{f}");
        const MathNode* xarr = findNodeKind(xarrAst, MathNodeKind::ExtArrow);
        REQUIRE(xarr != nullptr && xarr->children.size() >= 2);
        REQUIRE(collectMathText(xarr->children[0]).find(L'f') != std::wstring::npos);
        REQUIRE(collectMathText(xarr->children[1]).find(L'g') != std::wstring::npos);

        // Regression: mathtools starred matrix options, dcases display override, top-level &= alignment, \not\leq, dotless i/j, and unclosed \left(.
        const auto bmatStar = parseLatexMath(L"\\begin{bmatrix*}[r] -1 & 2 \\end{bmatrix*}");
        REQUIRE(bmatStar.kind == MathNodeKind::Matrix && bmatStar.leftDelim == L"[" && bmatStar.rightDelim == L"]");
        REQUIRE(bmatStar.rows.size() == 1 && bmatStar.rows[0].size() == 2);
        const auto dcasesAst = parseLatexMath(L"\\begin{dcases} x & x > 0 \\\\ 0 & x \\le 0 \\end{dcases}");
        REQUIRE(dcasesAst.kind == MathNodeKind::Matrix && dcasesAst.isCases && dcasesAst.displayOverride == 1);

        const auto topAligned = parseLatexMath(L"a &= 1 \\\\ b &= 2");
        REQUIRE(topAligned.kind == MathNodeKind::Matrix && topAligned.rows.size() == 2);
        REQUIRE(topAligned.rows[0].size() == 2 && topAligned.rows[1].size() == 2);

        REQUIRE(collectMathText(parseLatexMath(L"\\not\\leq")).find(L'\u2270') != std::wstring::npos);
        REQUIRE(collectMathText(parseLatexMath(L"\\imath + \\jmath")).find(L'\u0131') != std::wstring::npos);
        REQUIRE(collectMathText(parseLatexMath(L"\\imath + \\jmath")).find(L'\u0237') != std::wstring::npos);

        const auto unclosedLeft = parseLatexMath(L"{\\left( x+y} + z");
        const std::wstring unclosedTxt = collectMathText(unclosedLeft);
        REQUIRE(unclosedTxt.find(L'z') != std::wstring::npos);
        REQUIRE(unclosedLeft.kind == MathNodeKind::Row && unclosedLeft.children.size() >= 3);
    }

    {
        // Regression: ignore $ inside multiline inline code spans and Markdown link URLs.
        const auto mlCode = extractMarkdownMath("`code $x$\n$y$`");
        REQUIRE(mlCode.items.empty());
        REQUIRE(mlCode.markdown.find("\xEE\x80\x80") == std::string::npos);

        const auto linkUrl = extractMarkdownMath("[a](https://ex.com/$a/$b)");
        REQUIRE(linkUrl.items.empty());
        REQUIRE(linkUrl.markdown.find("https://ex.com/$a/$b") != std::string::npos);

        // Regression: distinguish table math containing '|' from currency pairs ($5|$10) and CJK-adjacent currency.
        const auto tblAbs = extractMarkdownMath("| $|a| = |b|$ |");
        REQUIRE(tblAbs.items.size() == 1 && tblAbs.items[0].latex == "|a| = |b|");
        const auto tblCurr = extractMarkdownMath("| $5|$10 |");
        REQUIRE(tblCurr.items.empty() && tblCurr.markdown.find("| $5|$10 |") != std::string::npos);

        const auto cjkCurr = extractMarkdownMath("\xE4\xBB\xB7\xE6\xA0\xBC$5\xEF\xBC\x8C\xE5\x85\xAC\xE5\xBC\x8F$x+1$");
        REQUIRE(cjkCurr.items.size() == 1 && cjkCurr.items[0].latex == "x+1");
        REQUIRE(cjkCurr.markdown.find("$5") != std::string::npos);

        // Regression: fence scoping across blockquotes, fake quoted fences inside top-level code blocks, and nested list math.
        const auto qUnclosed = extractMarkdownMath("> ```cpp\n> int a = 1;\n$E=mc^2$\n");
        REQUIRE(qUnclosed.items.size() == 1 && qUnclosed.items[0].latex == "E=mc^2");

        const auto topFence = extractMarkdownMath("```text\n> ```\n$not_math$\n```\n");
        REQUIRE(topFence.items.empty());

        const auto nestedList = extractMarkdownMath("- outer\n  - inner\n    $x^2$\n\n    $$\n    y^2\n    $$\n");
        REQUIRE(nestedList.items.size() == 2);
        REQUIRE(nestedList.items[0].latex == "x^2" && nestedList.items[1].latex == "y^2");

        // Regression: ignore $$$ delimiters, keep trailing text after $$, and extract \(...\), \[...\], and \begin{align}.
        const auto tripleDollar = extractMarkdownMath("$$$\nnot math\n$$$\n");
        REQUIRE(tripleDollar.items.empty());

        const auto trailingClose = extractMarkdownMath("$$\na + b\n$$ where $x>0$.\n");
        REQUIRE(trailingClose.items.size() == 2);
        REQUIRE(trailingClose.items[0].display && trailingClose.items[0].latex == "a + b");
        REQUIRE(!trailingClose.items[1].display && trailingClose.items[1].latex == "x>0");

        const auto stdLatex = extractMarkdownMath(
            "Inline \\(a+b\\)\n\n\\[c^2 = a^2 + b^2\\]\n\n\\begin{align}\nx &= 1 \\\\\ny &= 2\n\\end{align}\n");
        REQUIRE(stdLatex.items.size() == 3);
        REQUIRE(!stdLatex.items[0].display && stdLatex.items[0].latex == "a+b");
        REQUIRE(stdLatex.items[1].display && stdLatex.items[1].latex == "c^2 = a^2 + b^2");
        REQUIRE(stdLatex.items[2].display && stdLatex.items[2].latex.find("\\begin{align}") != std::string::npos);
    }

    // ----------------------------------------------------------------------------
    // [SECTION:TEST_REGRESSIONS_SYNTAX_AND_MD] Release-Active REQUIRE Regressions for Tokenizer and Highlighter
    // ----------------------------------------------------------------------------
    {
        // Regression: shell quote-escape quirks in PowerShell, Batch, and POSIX single-quoted strings.
        const std::string ps = "$p = \"C:\\a\\\"; if ($true) { Write-Output 1 }";
        const auto psSp = tokenizeCode(ps, "powershell");
        REQUIRE(tokenAt(psSp, ps.find("if")) == CodeToken::Control);

        const std::string bat = "set P=\"C:\\a\\\"\nif exist a echo ok";
        const auto batSp = tokenizeCode(bat, "bat");
        REQUIRE(tokenAt(batSp, bat.find("if")) == CodeToken::Control);

        const std::string sh = "x='\\'; if true; then echo 1; fi";
        const auto shSp = tokenizeCode(sh, "bash");
        REQUIRE(tokenAt(shSp, sh.find("if")) == CodeToken::Control);

        // Regression: Rust UTF-8 char/raw strings, C++ wide raw strings, JS division vs regex, and nested JS template literals.
        const std::string rs = "let c = '\xE4\xB8\xAD'; let s = r#\"{\"k\":\"v\"}\"#; fn f() {}";
        const auto rsSp = tokenizeCode(rs, "rust");
        REQUIRE(tokenAt(rsSp, rs.find("'\xE4\xB8\xAD'")) == CodeToken::String);
        REQUIRE(tokenAt(rsSp, rs.find("r#\"")) == CodeToken::String);
        REQUIRE(tokenAt(rsSp, rs.find("fn")) == CodeToken::Keyword);

        const std::string cppRaw = "const wchar_t* w = LR\"(a\\nb)\"; auto s = R\"abc\"; foo(1);";
        const auto cppRawSp = tokenizeCode(cppRaw, "cpp");
        REQUIRE(tokenAt(cppRawSp, cppRaw.find("LR\"(")) == CodeToken::String);
        REQUIRE(tokenAt(cppRawSp, cppRaw.find("foo")) == CodeToken::Function);

        const std::string jsDiv = "const r = a\n / b / c;";
        const auto jsDivSp = tokenizeCode(jsDiv, "js");
        REQUIRE(tokenAt(jsDivSp, jsDiv.find("/ b")) != CodeToken::Regex);

        const std::string jsTpl = "const s = `a ${`b`} ${x || \"}\"}`; return 1;";
        const auto jsTplSp = tokenizeCode(jsTpl, "js");
        REQUIRE(tokenAt(jsTplSp, jsTpl.find("return")) == CodeToken::Control);

        // Regression: CSS url(https://...) not misread as comment, @media selectors, and HTML <script> closing recovery.
        const std::string css = "a { background: url(https://a.com); } @media screen { .card { color: red; } }";
        const auto cssSp = tokenizeCode(css, "css");
        REQUIRE(tokenAt(cssSp, css.find("//a.com")) != CodeToken::Comment);
        const CodeToken cardTok = tokenAt(cssSp, css.find(".card"));
        REQUIRE(cardTok == CodeToken::Tag || cardTok == CodeToken::Function);
        REQUIRE(tokenAt(cssSp, css.find("color")) == CodeToken::Attribute);

        const std::string html = "<script>for(i=0;i<len;i++){}</script><div class=\"ok\"></div>";
        const auto htmlSp = tokenizeCode(html, "html");
        REQUIRE(tokenAt(htmlSp, html.find("script>")) == CodeToken::Tag);
        REQUIRE(tokenAt(htmlSp, html.find("div")) == CodeToken::Tag);
        REQUIRE(tokenAt(htmlSp, html.find("class")) == CodeToken::Attribute);

        // Regression: math fence tokenization, extra language aliases (php/ruby/lua/md/zig), and UTF-16 offset after 4-byte emoji.
        const auto mathSp = tokenizeCode("\\frac{1}{2}", "math");
        REQUIRE(tokenAt(mathSp, 0) == CodeToken::Keyword || tokenAt(mathSp, 0) == CodeToken::Function);
        REQUIRE(normalizeCodeLang("php") == "php");
        REQUIRE(normalizeCodeLang("rb") == "ruby");
        REQUIRE(normalizeCodeLang("lua") == "lua");
        REQUIRE(normalizeCodeLang("md") == "markdown");
        REQUIRE(normalizeCodeLang("zig") == "zig");
        const std::string luaSrc = "-- lua comment\nlocal x = 1";
        const auto luaSp = tokenizeCode(luaSrc, "lua");
        REQUIRE(tokenAt(luaSp, luaSrc.find("--")) == CodeToken::Comment);
        REQUIRE(tokenAt(luaSp, luaSrc.find("local")) == CodeToken::Keyword);
        REQUIRE(tokenAt(luaSp, luaSrc.find("1")) == CodeToken::Number);

        const std::string zigSrc = "const x: i32 = 42;";
        const auto zigSp = tokenizeCode(zigSrc, "zig");
        REQUIRE(tokenAt(zigSp, zigSrc.find("const")) == CodeToken::Keyword);
        REQUIRE(tokenAt(zigSp, zigSrc.find("i32")) == CodeToken::Type);
        REQUIRE(tokenAt(zigSp, zigSrc.find("42")) == CodeToken::Number);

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

        // Regression: Python '>>>' prompt not Quote, unclosed backtick recovery, nested inline code/math in bold, rich inline markers, bare table pipes, heading/callout math, and list-indented fences.
        const std::string fPy = "```python\n>>> print(1)\n```\n";
        const auto fPySt = highlight(fPy);
        REQUIRE(fPySt[fPy.find(">>>")] != Quote);
        REQUIRE(fPySt[fPy.find("print")] == CodeFunction);
        REQUIRE(fPySt[fPy.find("1")] == CodeNumber);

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

    // ----------------------------------------------------------------------------
    // [SECTION:TEST_REGRESSIONS_DIAGRAMS_AND_CORE] Release-Active REQUIRE Regressions for Diagrams, I/O, and Hotkeys
    // ----------------------------------------------------------------------------
    {
        // Regression: flowchart trapezoid/parallelogram shapes, ';' statement splits, dashed arrows, and nested brackets in labels.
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

        const FlowGraph gLinks = parseFlowchart("flowchart LR\n  A---B\n  C===D\n  E-.-F\n", "mermaid", 0);
        REQUIRE(gLinks.valid && gLinks.nodes.size() == 6 && gLinks.edges.size() == 3);
        REQUIRE(gLinks.edges[0].style == FlowEdgeStyle::Solid && !gLinks.edges[0].arrowEnd);
        REQUIRE(gLinks.edges[1].style == FlowEdgeStyle::Thick && !gLinks.edges[1].arrowEnd);
        REQUIRE(gLinks.edges[2].style == FlowEdgeStyle::Dashed && !gLinks.edges[2].arrowEnd);

        // Regression: mindmap parenthesized expressions, trailing %% comments, Windows backslashes, __init__, and 4-space indented fence exclusion.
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

    {
        // Regression: zero-copy string_view writeDocument round-trip with and without UTF-8 BOM (PID-scoped temp file with RAII cleanup).
        const auto tmpPath = std::filesystem::temp_directory_path() /
            (L"moying_sv_write_" + testPid + L".md");
        const TempPathGuard tmpGuard{tmpPath};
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

        // Regression: allocation-free HotkeyManager::matchChordInto matches matchChord on single, numpad-aliased, and conflicting chords.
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
        const KeyChord sharedChord{kModCtrl | kModAlt, 'J'};
        hk.setChord(HotkeyAction::ToggleBold, sharedChord);
        hk.setChord(HotkeyAction::ToggleItalic, sharedChord);
        const auto conflictVec = hk.matchChord(sharedChord);
        std::array<HotkeyAction, 4> conflictArr{};
        const size_t cn = hk.matchChordInto(sharedChord, conflictArr);
        REQUIRE(cn == 2 && conflictVec.size() == 2);
        REQUIRE(conflictArr[0] == conflictVec[0] && conflictArr[1] == conflictVec[1]);
    }

    {
        // Regression (C1): CSS quoted string inside block must not infinite-loop in cssSelectorPrecedesBrace.
        const std::string cssQuoted = "body { font-family: \"Segoe UI\"; color: #fff; }";
        const auto cssQSp = tokenizeCode(cssQuoted, "css");
        REQUIRE(tokenAt(cssQSp, cssQuoted.find("body")) == CodeToken::Tag);
        REQUIRE(tokenAt(cssQSp, cssQuoted.find("\"Segoe UI\"")) == CodeToken::String);
        REQUIRE(tokenAt(cssQSp, cssQuoted.find("color")) == CodeToken::Attribute);

        // Regression (H12): 100-layer nested TSX must return quickly without stack overflow or O(N^2) rescanning.
        std::string deepTsx;
        for (int d = 0; d < 100; ++d) deepTsx += "<A x={";
        deepTsx += "1";
        for (int d = 0; d < 100; ++d) deepTsx += "}/>";
        const auto tTsx0 = std::chrono::steady_clock::now();
        const auto tsxSp = tokenizeCode(deepTsx, "tsx");
        const auto tsxMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - tTsx0).count();
        REQUIRE(!tsxSp.empty());
        REQUIRE(tsxMs < 500);

        // Regression (M22): LaTeX backslash-UTF-8 escape and invalid UTF-8 bytes align UTF-16 offsets with utf8ToWideStrict.
        const std::string latexUtf8 = "\\\xE4\xB8\xAD + 1";
        const auto latexU16 = tokenizeCodeForUtf16(latexUtf8, "latex");
        REQUIRE(tokenAt(latexU16, 0) == CodeToken::Escape);
        REQUIRE(tokenAt(latexU16, 3) == CodeToken::Operator);
        REQUIRE(tokenAt(latexU16, 5) == CodeToken::Number);

        const std::string invalidUtf8 = "\xFF + 1";
        const auto invalidU16 = tokenizeCodeForUtf16(invalidUtf8, "cpp");
        REQUIRE(tokenAt(invalidU16, 2) == CodeToken::Operator);
        REQUIRE(tokenAt(invalidU16, 4) == CodeToken::Number);

        // Regression (H26): Comparison expressions like x<y && z>w must not paint as HtmlTag; valid tags still do.
        const std::string cmpExpr = "x<y && z>w and <span class=\"ok\">hi</span>\n";
        const auto cmpSt = highlight(cmpExpr);
        REQUIRE(cmpSt[cmpExpr.find("<y")] == Normal);
        REQUIRE(cmpSt[cmpExpr.find("<span")] == HtmlTag);
        REQUIRE(cmpSt[cmpExpr.find("</span>")] == HtmlTag);

        // Regression (H26): Unclosed fenced code block inside list terminates when non-blank line unindents below containerCols.
        const std::string listUnclosedFence = "- item\n  ```cpp\n  int a = 1;\noutside **bold**\n";
        const auto lufSt = highlight(listUnclosedFence);
        REQUIRE(lufSt[listUnclosedFence.find("int")] == CodeKeyword || lufSt[listUnclosedFence.find("int")] == CodeType);
        REQUIRE(lufSt[listUnclosedFence.find("outside")] == Normal);
        REQUIRE(lufSt[listUnclosedFence.find("bold")] == Strong);
    }

    {
        // Regression (C3): Concurrent resolveFontConfig(nonDefaultCfg) vs invalidateSystemFontCache/trimSystemFontCache.
        REQUIRE(!cachedSystemFonts()->empty());
        FontConfig nonDefaultCfg{};
        nonDefaultCfg.zh = L"Microsoft YaHei";
        nonDefaultCfg.en = L"Segoe UI";
        nonDefaultCfg.code = L"Consolas";
        nonDefaultCfg.math = L"Cambria Math";

        std::atomic<bool> stop{false};
        std::atomic<bool> ok{true};
        std::thread worker([&]() {
            for (int i = 0; i < 80 && !stop.load(std::memory_order_relaxed); ++i) {
                const ResolvedFonts rf = resolveFontConfig(nonDefaultCfg);
                if (rf.zh.empty() || rf.en.empty() || rf.code.empty() || rf.math.empty()) {
                    ok.store(false, std::memory_order_relaxed);
                    break;
                }
            }
        });
        for (int i = 0; i < 40; ++i) {
            if (i % 5 == 0) {
                auto snap = cachedSystemFonts();
                REQUIRE(snap && !snap->empty());
            }
            invalidateSystemFontCache();
            trimSystemFontCache();
        }
        stop.store(true, std::memory_order_relaxed);
        worker.join();
        REQUIRE(ok.load());
        shutdownSystemFontPrewarm();

        // Regression (H10): Reject 5,000-layer nested JSON array, trailing garbage, and mouse VK codes.
        HotkeyManager hk;
        std::string deepJson = "{\"meta\": ";
        deepJson.append(5000, '[');
        deepJson += "1";
        deepJson.append(5000, ']');
        deepJson += "}";
        REQUIRE(!hk.loadFromJson(deepJson));
        REQUIRE(!hk.loadFromJson("{\"bindings\": {}} trailing"));
        KeyChord mouseChord{};
        REQUIRE(!HotkeyManager::parseChord("Ctrl+VK_01", mouseChord));
    }

    // ----------------------------------------------------------------------------
    // [SECTION:TEST_SCROLL_SYNC_AND_LINE_MAP] Source-Line Tracking, md4c block_range, and Anchor Sync
    // ----------------------------------------------------------------------------
    {
        auto splitOutputLines = [](std::string_view s) {
            std::vector<std::string_view> lines;
            size_t pos = 0;
            while (pos < s.size()) {
                const size_t nl = s.find('\n', pos);
                if (nl == std::string_view::npos) {
                    lines.push_back(s.substr(pos));
                    break;
                }
                lines.push_back(s.substr(pos, nl - pos));
                pos = nl + 1;
            }
            return lines;
        };

        // 1. extractMarkdownMath lineMap & ExtractedMath [sourceStartLine, sourceEndLine) coverage.
        const std::string mathDoc =
            "Intro line\n"                                  // 0
            "$$x = 1$$\n"                                   // 1: single-line $$
            "$$\n"                                          // 2: multi-line $$ start
            "a + b\n"                                       // 3
            "$$\n"                                          // 4: multi-line $$ end
            "\\[\n"                                         // 5: \[...\] start
            "c + d\n"                                       // 6
            "\\]\n"                                         // 7: \[...\] end
            "\\begin{align}\n"                              // 8: \begin{align} start
            "y &= z\n"                                      // 9
            "\\end{align}\n"                                // 10: \end{align} end
            "Inline $p +\n"                                 // 11: cross-line inline $
            "q$ tail\n"                                     // 12
            "Unclosed `code\n"                              // 13: unclosed backtick rollback
            "\n"                                            // 14: paragraph break triggers rollback
            "After rollback line\n";                        // 15

        const MathPreprocessResult mathPre = extractMarkdownMath(mathDoc);
        const auto mathOutLines = splitOutputLines(mathPre.markdown);
        REQUIRE(mathOutLines.size() == mathPre.lineMap.size());
        REQUIRE(mathPre.items.size() == 5);
        REQUIRE(mathPre.items[0].display && mathPre.items[0].sourceStartLine == 1 && mathPre.items[0].sourceEndLine == 2);
        REQUIRE(mathPre.items[1].display && mathPre.items[1].sourceStartLine == 2 && mathPre.items[1].sourceEndLine == 5);
        REQUIRE(mathPre.items[2].display && mathPre.items[2].sourceStartLine == 5 && mathPre.items[2].sourceEndLine == 8);
        REQUIRE(mathPre.items[3].display && mathPre.items[3].sourceStartLine == 8 && mathPre.items[3].sourceEndLine == 11);
        REQUIRE(!mathPre.items[4].display && mathPre.items[4].sourceStartLine == 11 && mathPre.items[4].sourceEndLine == 13);

        auto findOutLine = [&](std::string_view needle) -> size_t {
            for (size_t i = 0; i < mathOutLines.size(); ++i) {
                if (mathOutLines[i].find(needle) != std::string_view::npos) return i;
            }
            return mathOutLines.size();
        };
        const size_t introOut = findOutLine("Intro line");
        const size_t inlineOut = findOutLine(" tail");
        const size_t rollbackOut = findOutLine("Unclosed `code");
        const size_t afterOut = findOutLine("After rollback line");
        REQUIRE(introOut < mathPre.lineMap.size() && mathPre.lineMap[introOut] == 0);
        REQUIRE(inlineOut < mathPre.lineMap.size() && mathPre.lineMap[inlineOut] == 11);
        REQUIRE(rollbackOut < mathPre.lineMap.size() && mathPre.lineMap[rollbackOut] == 13);
        REQUIRE(afterOut < mathPre.lineMap.size() && mathPre.lineMap[afterOut] == 15);
        for (size_t i = 1; i < mathPre.lineMap.size(); ++i) {
            REQUIRE(mathPre.lineMap[i] >= mathPre.lineMap[i - 1]);
            REQUIRE(mathPre.lineMap[i] >= 0 && mathPre.lineMap[i] < 16);
        }

        // 2. preserveExtraBlankLines lineMap coverage (normal paragraphs, 3/5 blank spacers, fenced code).
        const std::string spacerDoc =
            "Para 1\n"   // 0
            "\n"         // 1
            "\n"         // 2
            "\n"         // 3 (3 blanks -> spacer)
            "Para 2\n"   // 4
            "\n"         // 5
            "\n"         // 6
            "\n"         // 7
            "\n"         // 8
            "\n"         // 9 (5 blanks -> spacer)
            "```txt\n"   // 10
            "a\n"        // 11
            "\n"         // 12
            "\n"         // 13
            "b\n"        // 14
            "```\n"      // 15
            "Tail\n";    // 16
        std::vector<int> spacerMap;
        const std::string withSpacers = preserveExtraBlankLines(spacerDoc, &spacerMap);
        const auto spacerOutLines = splitOutputLines(withSpacers);
        REQUIRE(spacerOutLines.size() == spacerMap.size());
        auto findSpacerLine = [&](std::string_view exact) -> size_t {
            for (size_t i = 0; i < spacerOutLines.size(); ++i) {
                if (spacerOutLines[i] == exact) return i;
            }
            return spacerOutLines.size();
        };
        REQUIRE(spacerMap[findSpacerLine("Para 1")] == 0);
        REQUIRE(spacerMap[findSpacerLine("Para 2")] == 4);
        REQUIRE(spacerMap[findSpacerLine("b")] == 14);
        REQUIRE(spacerMap[findSpacerLine("Tail")] == 16);

        // 3. md4c block_range callback coverage (heading, paragraph, tight list, fenced code, hr, table & TR).
        const std::string mdDoc =
            "# Title\n"        // 0
            "\n"               // 1
            "Body line 1\n"    // 2
            "Body line 2\n"    // 3
            "\n"               // 4
            "- item A\n"       // 5
            "- item B\n"       // 6
            "\n"               // 7
            "```cpp\n"         // 8
            "int x = 1;\n"     // 9
            "```\n"            // 10
            "\n"               // 11
            "---\n"            // 12
            "\n"               // 13
            "| H1 | H2 |\n"    // 14
            "| --- | --- |\n"  // 15
            "| R1 | V1 |\n"    // 16
            "| R2 | V2 |\n";   // 17

        std::vector<size_t> mdLineStarts;
        {
            size_t p = 0;
            while (p < mdDoc.size()) {
                mdLineStarts.push_back(p);
                const size_t nl = mdDoc.find('\n', p);
                if (nl == std::string::npos) break;
                p = nl + 1;
            }
        }
        auto offsetToLine = [&](MD_OFFSET off) -> int {
            const auto it = std::upper_bound(mdLineStarts.begin(), mdLineStarts.end(), static_cast<size_t>(off));
            const size_t idx = (it == mdLineStarts.begin()) ? 0u : static_cast<size_t>((it - mdLineStarts.begin()) - 1);
            return static_cast<int>(idx);
        };
        struct RecordedRange {
            MD_BLOCKTYPE type;
            int startLine;
            int endLine;
        };
        std::vector<RecordedRange> recorded;
        MD_PARSER mdParser{};
        mdParser.flags = MD_DIALECT_GITHUB | MD_FLAG_NOHTMLBLOCKS;
        mdParser.enter_block = [](MD_BLOCKTYPE, void*, void*) -> int { return 0; };
        mdParser.leave_block = [](MD_BLOCKTYPE, void*, void*) -> int { return 0; };
        mdParser.enter_span = [](MD_SPANTYPE, void*, void*) -> int { return 0; };
        mdParser.leave_span = [](MD_SPANTYPE, void*, void*) -> int { return 0; };
        mdParser.text = [](MD_TEXTTYPE, const MD_CHAR*, MD_SIZE, void*) -> int { return 0; };
        mdParser.block_range = [](MD_BLOCKTYPE type, MD_OFFSET beg, MD_OFFSET end, void* ud) {
            auto* vec = static_cast<std::vector<RecordedRange>*>(ud);
            vec->push_back({type, static_cast<int>(beg), static_cast<int>(end)});
        };
        REQUIRE(md_parse(mdDoc.data(), static_cast<MD_SIZE>(mdDoc.size()), &mdParser, &recorded) == 0);
        for (auto& r : recorded) {
            r.startLine = offsetToLine(static_cast<MD_OFFSET>(r.startLine));
            r.endLine = offsetToLine(static_cast<MD_OFFSET>(r.endLine));
        }
        auto hasRange = [&](MD_BLOCKTYPE type, int sLine, int eLine) {
            for (const auto& r : recorded) {
                if (r.type == type && r.startLine == sLine && r.endLine == eLine) return true;
            }
            return false;
        };
        REQUIRE(hasRange(MD_BLOCK_H, 0, 0));
        REQUIRE(hasRange(MD_BLOCK_P, 2, 3));
        REQUIRE(hasRange(MD_BLOCK_P, 5, 5));
        REQUIRE(hasRange(MD_BLOCK_P, 6, 6));
        REQUIRE(hasRange(MD_BLOCK_CODE, 8, 9));
        REQUIRE(hasRange(MD_BLOCK_HR, 12, 12));
        REQUIRE(hasRange(MD_BLOCK_TABLE, 14, 17));
        REQUIRE(hasRange(MD_BLOCK_TR, 14, 14));
        REQUIRE(hasRange(MD_BLOCK_TR, 16, 16));
        REQUIRE(hasRange(MD_BLOCK_TR, 17, 17));

        // 4. scroll_sync.h piecewise-linear normalization, plateau safety, and tail bijective blend.
        {
            const std::vector<ScrollAnchor> raw{
                {0.0, 0.0},
                {10.0, 200.0},
                {10.0, 180.0},   // duplicate docLine: monotonic envelope keeps 200.0
                {20.0, 1500.0},  // tall table/diagram jump
                {25.0, 1500.0},  // horizontal plateau (zero Y delta)
                {50.0, 2500.0},
                {100.0, 4000.0},
            };
            const auto norm = normalizeScrollAnchors(raw, 100, 4000.0);
            REQUIRE(norm.size() == 6);
            REQUIRE(norm.front().docLine == 0.0 && norm.front().previewY == 0.0);
            REQUIRE(norm.back().docLine == 100.0 && norm.back().previewY == 4000.0);
            for (size_t i = 1; i < norm.size(); ++i) {
                REQUIRE(norm[i].docLine > norm[i - 1].docLine);
                REQUIRE(norm[i].previewY >= norm[i - 1].previewY);
            }
            REQUIRE(std::abs(interpLineToY(norm, 10.0) - 200.0) < 1e-4);
            REQUIRE(std::abs(interpLineToY(norm, 15.0) - 850.0) < 1e-4);
            REQUIRE(std::abs(interpLineToY(norm, 20.0) - 1500.0) < 1e-4);
            REQUIRE(std::abs(interpLineToY(norm, 50.0) - 2500.0) < 1e-4);
            const double plateauLine = interpYToLine(norm, 1500.0);
            REQUIRE(std::isfinite(plateauLine) && std::abs(plateauLine - 20.0) < 1e-4);

            // Case A: edMaxTopDocLine < pvMaxTopDocLine (editor hits bottom earlier in docLine).
            const double pvMaxY_A = 3200.0;
            const double edMaxL_A = 70.0;
            REQUIRE(std::abs(previewYForSourceLine(norm, 0.0, edMaxL_A, pvMaxY_A)) < 1e-4);
            REQUIRE(std::abs(previewYForSourceLine(norm, edMaxL_A, edMaxL_A, pvMaxY_A) - pvMaxY_A) < 1e-4);
            REQUIRE(std::abs(sourceLineForPreviewY(norm, pvMaxY_A, edMaxL_A, pvMaxY_A) - edMaxL_A) < 1e-4);
            double prevY = -1.0;
            for (int step = 0; step <= 140; ++step) {
                const double line = (edMaxL_A * step) / 140.0;
                const double y = previewYForSourceLine(norm, line, edMaxL_A, pvMaxY_A);
                const double back = sourceLineForPreviewY(norm, y, edMaxL_A, pvMaxY_A);
                REQUIRE(std::isfinite(y) && std::isfinite(back));
                REQUIRE(y >= prevY - 1e-9);
                if (std::abs(y - 1500.0) > 1e-4) {
                    REQUIRE(std::abs(back - line) < 1e-4);
                }
                prevY = y;
            }

            // Case B: edMaxTopDocLine > pvMaxTopDocLine (preview hits bottom earlier in docLine).
            const double pvMaxY_B = 2800.0;
            const double edMaxL_B = 88.0;
            REQUIRE(std::abs(previewYForSourceLine(norm, 0.0, edMaxL_B, pvMaxY_B)) < 1e-4);
            REQUIRE(std::abs(previewYForSourceLine(norm, edMaxL_B, edMaxL_B, pvMaxY_B) - pvMaxY_B) < 1e-4);
            REQUIRE(std::abs(sourceLineForPreviewY(norm, pvMaxY_B, edMaxL_B, pvMaxY_B) - edMaxL_B) < 1e-4);
            prevY = -1.0;
            for (int step = 0; step <= 176; ++step) {
                const double line = (edMaxL_B * step) / 176.0;
                const double y = previewYForSourceLine(norm, line, edMaxL_B, pvMaxY_B);
                const double back = sourceLineForPreviewY(norm, y, edMaxL_B, pvMaxY_B);
                REQUIRE(std::isfinite(y) && std::isfinite(back));
                REQUIRE(y >= prevY - 1e-9);
                if (std::abs(y - 1500.0) > 1e-4) {
                    REQUIRE(std::abs(back - line) < 1e-4);
                }
                prevY = y;
            }

            // Boundary safety: empty/single-line/unscrollable documents.
            const auto emptyNorm = normalizeScrollAnchors({}, 1, 0.0);
            REQUIRE(emptyNorm.size() == 2);
            REQUIRE(previewYForSourceLine(emptyNorm, 0.5, 0.0, 0.0) == 0.0);
            REQUIRE(sourceLineForPreviewY(emptyNorm, 10.0, 0.0, 0.0) == 0.0);
            REQUIRE(previewYForSourceLine({}, 1.0, 10.0, 500.0) == 0.0);
            REQUIRE(sourceLineForPreviewY({}, 100.0, 10.0, 500.0) == 0.0);
        }

        // 5. incremental_reflow.h reading-anchor locking, O(1) height estimation, and exact window bounds.
        {
            const std::vector<ReflowBlockSpan> emptySpans;
            const auto emptyAnchor = captureResizeAnchor(emptySpans, 120.0f, 8.0f);
            REQUIRE(!emptyAnchor.valid);
            REQUIRE(resolveAnchoredScrollY(emptyAnchor, 8.0f, 100.0f, 500.0f) == 0.0f);

            const std::vector<ReflowBlockSpan> spans{
                {8.0f, 90.0f, false},
                {108.0f, 120.0f, false},
                {238.0f, 50.0f, false},
                {300.0f, 80.0f, false},
                {390.0f, 140.0f, false},
            };

            const auto topAnchor = captureResizeAnchor(spans, 0.0f, 8.0f);
            REQUIRE(topAnchor.valid && topAnchor.pinnedToTop && topAnchor.blockIndex == 0u);
            REQUIRE(resolveAnchoredScrollY(topAnchor, 8.0f, 180.0f, 1000.0f) == 0.0f);

            const auto padTopAnchor = captureResizeAnchor(spans, 8.0f, 8.0f);
            REQUIRE(padTopAnchor.valid && padTopAnchor.pinnedToTop);
            REQUIRE(resolveAnchoredScrollY(padTopAnchor, 8.0f, 180.0f, 1000.0f) == 0.0f);

            const auto midAnchor = captureResizeAnchor(spans, 340.0f, 8.0f);
            REQUIRE(midAnchor.valid && !midAnchor.pinnedToTop && midAnchor.blockIndex == 3u);
            REQUIRE(std::abs(midAnchor.frac - 0.5f) < 1e-4f);
            REQUIRE(std::abs(resolveAnchoredScrollY(midAnchor, 500.0f, 120.0f, 2000.0f) - 560.0f) < 1e-4f);
            REQUIRE(std::abs(resolveAnchoredScrollY(midAnchor, 500.0f, 120.0f, 520.0f) - 520.0f) < 1e-4f);

            const auto gapAnchor = captureResizeAnchor(spans, 294.0f, 8.0f);
            REQUIRE(gapAnchor.valid && gapAnchor.blockIndex == 2u && std::abs(gapAnchor.frac - 1.0f) < 1e-4f);

            const auto pastEndAnchor = captureResizeAnchor(spans, 900.0f, 8.0f);
            REQUIRE(pastEndAnchor.valid && pastEndAnchor.blockIndex == 4u && std::abs(pastEndAnchor.frac - 1.0f) < 1e-4f);

            // Height scaling clamps ratio to [0.5, 2.2] and respects minHeight floor.
            REQUIRE(std::abs(estimateScaledBlockHeight(800.0f, 100.0f, 400.0f, 24.0f) - 200.0f) < 1e-4f);
            REQUIRE(std::abs(estimateScaledBlockHeight(800.0f, 100.0f, 100.0f, 24.0f) - 220.0f) < 1e-4f);
            REQUIRE(std::abs(estimateScaledBlockHeight(400.0f, 100.0f, 1600.0f, 24.0f) - 50.0f) < 1e-4f);
            REQUIRE(std::abs(estimateScaledBlockHeight(400.0f, 40.0f, 1600.0f, 28.0f) - 28.0f) < 1e-4f);
            REQUIRE(std::abs(estimateScaledBlockHeight(-1.0f, 100.0f, 500.0f, 24.0f) - 24.0f) < 1e-4f);

            // Exact window selection around anchorIdx.
            const auto emptyWin = computeExactReflowWindow({}, 0u, 800.0f);
            REQUIRE(emptyWin.start == 0u && emptyWin.end == 0u);

            const std::vector<float> largeHeights(200u, 80.0f);
            const auto midWin = computeExactReflowWindow(largeHeights, 100u, 800.0f);
            REQUIRE(midWin.start <= 100u && midWin.end > 100u && midWin.end <= 200u);
            REQUIRE(100u - midWin.start >= 6u);
            REQUIRE(midWin.end - 100u >= 24u);
            float upSum = 0.0f;
            for (size_t k = midWin.start; k < 100u; ++k) upSum += largeHeights[k];
            float downSum = 0.0f;
            for (size_t k = 100u; k < midWin.end; ++k) downSum += largeHeights[k];
            REQUIRE(upSum >= 800.0f * 0.75f);
            REQUIRE(downSum >= 800.0f * 2.25f);

            const std::vector<float> tinyHeights(240u, 20.0f);
            const auto tinyWin = computeExactReflowWindow(tinyHeights, 120u, 800.0f);
            REQUIRE(tinyWin.start <= 120u && tinyWin.end > 120u);
            float tinyDownSum = 0.0f;
            for (size_t k = 120u; k < tinyWin.end; ++k) tinyDownSum += tinyHeights[k];
            REQUIRE(tinyDownSum >= 800.0f * 1.5f);
        }

        // 6. Unbounded large-document UTF-8 validation, > 4 MiB disk round-trip, and large_doc.h policies.
        {
            // Strict RFC 3629 UTF-8 + NUL validation (including 8-byte SWAR ASCII fast path).
            REQUIRE(isValidStrictUtf8(""));
            REQUIRE(isValidStrictUtf8("0123456789abcdef0123456789abcdef"));
            REQUIRE(isValidStrictUtf8("Hello \xE4\xB8\xAD\xE6\x96\x87 \xF0\x9F\x9A\x80!"));
            REQUIRE(!isValidStrictUtf8(std::string_view("01234567\0abcdef", 15)));
            REQUIRE(!isValidStrictUtf8(std::string_view("abc\0def", 7)));
            REQUIRE(!isValidStrictUtf8("\xC0\xAF"));             // Overlong 2-byte
            REQUIRE(!isValidStrictUtf8("\xE0\x80\xAF"));         // Overlong 3-byte
            REQUIRE(!isValidStrictUtf8("\xED\xA0\x80"));         // UTF-16 surrogate U+D800
            REQUIRE(!isValidStrictUtf8("\xF4\x90\x80\x80"));     // Above U+10FFFF
            REQUIRE(!isValidStrictUtf8("\xE4\xB8"));             // Truncated trailing bytes

            // Round-trip a > 5 MiB Markdown document (exceeding the legacy 4 MiB hard cap) with and without BOM.
            const std::filesystem::path largeTmp =
                std::filesystem::temp_directory_path() / (L"moying_large_doc_test_" + testPid + L".md");
            struct LargeFileGuard {
                std::filesystem::path p;
                ~LargeFileGuard() {
                    std::error_code ec;
                    std::filesystem::remove(p, ec);
                }
            } largeGuard{largeTmp};

            std::string largePayload;
            const std::string line = "## Heading 标题\nThis is a large markdown paragraph line for >4MiB I/O test.\n\n";
            largePayload.reserve(6u * 1024u * 1024u);
            while (largePayload.size() < 5u * 1024u * 1024u + 131072u) {
                largePayload.append(line);
            }
            std::wstring ioErr;
            REQUIRE(writeDocument(largeTmp.wstring(), std::string_view(largePayload), true, ioErr));
            Document loadedBom{};
            REQUIRE(readDocument(largeTmp.wstring(), loadedBom, ioErr));
            REQUIRE(loadedBom.bom);
            REQUIRE(loadedBom.utf8.size() == largePayload.size());
            REQUIRE(loadedBom.utf8 == largePayload);

            REQUIRE(writeDocument(largeTmp.wstring(), std::string_view(largePayload), false, ioErr));
            Document loadedNoBom{};
            REQUIRE(readDocument(largeTmp.wstring(), loadedNoBom, ioErr));
            REQUIRE(!loadedNoBom.bom);
            REQUIRE(loadedNoBom.utf8.size() == largePayload.size());
            REQUIRE(loadedNoBom.utf8 == largePayload);

            // Large-document protection tier thresholds and adaptive debounce.
            REQUIRE(!shouldUseWindowedSyntax(1024u * 1024u));
            REQUIRE(shouldUseWindowedSyntax(kLargeSyntaxWindowThresholdBytes + 1u));
            REQUIRE(!shouldForceAsyncPreview(1024u * 1024u));
            REQUIRE(shouldForceAsyncPreview(kLargePreviewAsyncThresholdBytes + 1u));
            REQUIRE(!shouldUseWindowedPreview(4u * 1024u * 1024u));
            REQUIRE(shouldUseWindowedPreview(kWindowedPreviewThresholdBytes + 1u));
            REQUIRE(computeRestyleDebounceMs(1024u) == 0u);
            REQUIRE(computeRestyleDebounceMs(50u * 1024u * 1024u) >= 75u);
            REQUIRE(computePreviewDebounceMs(50u * 1024u * 1024u, 5.0, true) >= 250u);

            // UTF-8 safe byte clamping never splits multi-byte code points.
            const std::string utf8Sample = "A\xE4\xB8\xAD\xF0\x9F\x9A\x80Z"; // A (1) + 中 (3) + 🚀 (4) + Z (1)
            size_t cs = 2u; // inside '中'
            size_t ce = 6u; // inside '🚀'
            clampUtf8ByteRange(utf8Sample, cs, ce);
            REQUIRE(cs == 4u && ce == 4u);
            size_t cs2 = 1u;
            size_t ce2 = 5u; // inside '🚀' -> backs up to 4
            clampUtf8ByteRange(utf8Sample, cs2, ce2);
            REQUIRE(cs2 == 1u && ce2 == 4u);
            REQUIRE(isValidStrictUtf8(std::string_view(utf8Sample.data() + cs2, ce2 - cs2)));

            // Fence-safe and budget-bounded preview window slicing.
            std::vector<std::string> docLines;
            std::vector<size_t> lineStarts;
            size_t curOff = 0;
            for (int i = 0; i < 600; ++i) {
                std::string ln;
                if (i == 280) ln = "```cpp\n";
                else if (i == 350) ln = "```\n";
                else if (i % 50 == 0) ln = "# Section " + std::to_string(i) + "\n";
                else ln = "Paragraph line " + std::to_string(i) + " content here.\n";
                lineStarts.push_back(curOff);
                curOff += ln.size();
                docLines.push_back(std::move(ln));
            }
            const PreviewWindowSlice win = computePreviewWindowSlice(
                static_cast<int>(docLines.size()), curOff, 260,
                [&](int idx) -> size_t { return lineStarts[static_cast<size_t>(idx)]; },
                [&](int idx) -> std::string { return docLines[static_cast<size_t>(idx)]; },
                40, 50, 64u * 1024u, 128u * 1024u);
            REQUIRE(win.startLine <= 260 && win.endLine > 350); // Extended past line 350 to close fenced block!
            REQUIRE(win.truncatedTop && win.truncatedBottom);
            REQUIRE(!win.partialLine);
            REQUIRE(win.byteEnd - win.byteStart <= 128u * 1024u);
            REQUIRE(previewWindowNeedsRecenter(10.0, win.startLine, win.endLine, static_cast<int>(docLines.size())));
            REQUIRE(!previewWindowNeedsRecenter(260.0, win.startLine, win.endLine, static_cast<int>(docLines.size())));

            // Single giant minified line (50 MiB) is strictly capped to maxBytes without blowing up.
            constexpr size_t kGiantLineBytes = 50u * 1024u * 1024u;
            const PreviewWindowSlice giantWin = computePreviewWindowSlice(
                1, kGiantLineBytes, 0,
                [](int) -> size_t { return 0u; },
                [](int) -> std::string { return "minified"; },
                110, 230, 160u * 1024u, 256u * 1024u);
            REQUIRE(giantWin.partialLine);
            REQUIRE(giantWin.byteStart == 0u && giantWin.byteEnd == 256u * 1024u);
            REQUIRE(giantWin.truncatedBottom && !giantWin.truncatedTop);

            const EditorStyleWindow giantStyleWin = computeEditorStyleWindow(
                1, kGiantLineBytes, 0, 0,
                [](int) -> size_t { return 0u; },
                120, 256u * 1024u);
            REQUIRE(giantStyleWin.partialLine);
            REQUIRE(giantStyleWin.byteStart == 0u && giantStyleWin.byteEnd == 256u * 1024u);

            // Dynamic DirectComposition loader validates null out-pointer cleanly.
            REQUIRE(createDCompositionDeviceDynamic(nullptr, __uuidof(IUnknown), nullptr) == E_INVALIDARG);
        }

        // 7. v2.9.0 audit regressions: windowed preview scrollbars, fence/math parity checkpoints,
        //    JS/flowchart DoS hardening, link sanitization & anchors, NSIS icon quoting & portable mode,
        //    TOML/C#/Markdown-math/LaTeX-matrix/hotkeys fixes, NaN/Inf guards, and SpringValue.
        {
            // (a) Windowed preview global scrollbar coordinates (P0 #1).
            const WindowedScrollbarMetrics wmMid = computeWindowedPreviewScrollbarMetrics(
                8500.0, 8390, 8730, 10000, 1200.0, 3600.0, 900.0, true, true);
            REQUIRE(std::isfinite(wmMid.ratio) && wmMid.ratio > 0.80 && wmMid.ratio < 0.90);
            REQUIRE(std::isfinite(wmMid.thumbFrac) && wmMid.thumbFrac >= 0.02 && wmMid.thumbFrac <= 0.10);
            const WindowedScrollbarMetrics wmTop = computeWindowedPreviewScrollbarMetrics(
                0.0, 0, 340, 10000, 0.0, 3600.0, 900.0, false, true);
            REQUIRE(wmTop.ratio == 0.0);
            const WindowedScrollbarMetrics wmBot = computeWindowedPreviewScrollbarMetrics(
                9999.0, 9660, 10000, 10000, 3600.0, 3600.0, 900.0, true, false);
            REQUIRE(wmBot.ratio == 1.0);
            const WindowedScrollbarMetrics wmNan = computeWindowedPreviewScrollbarMetrics(
                std::numeric_limits<double>::quiet_NaN(), 0, 100, 1000,
                std::numeric_limits<double>::infinity(), -5.0, 0.0, true, true);
            REQUIRE(std::isfinite(wmNan.ratio) && std::isfinite(wmNan.thumbFrac));

            // (b) CommonMark fence opener/closer rules + BlockStateCheckpointCache + mid-fence synthetic prefix (P0 #2).
            char fc = 0;
            size_t fl = 0;
            REQUIRE(!detail::isFenceOpenerLine("```inline``` prose", fc, fl));
            REQUIRE(detail::isFenceOpenerLine("```cpp", fc, fl) && fc == '`' && fl == 3u);
            REQUIRE(detail::isFenceOpenerLine("~~~tilde~~~ info", fc, fl) && fc == '~' && fl == 3u);
            REQUIRE(!detail::isFenceCloserLine("``` trailing text", '`', 3u));
            REQUIRE(!detail::isFenceCloserLine("``", '`', 3u));
            REQUIRE(detail::isFenceCloserLine("````   \t\r\n", '`', 3u));

            std::vector<std::string> bigFenceDoc;
            std::vector<size_t> bigStarts;
            size_t bigOff = 0;
            for (int i = 0; i < 2400; ++i) {
                std::string ln;
                if (i == 100) ln = "```cpp\n";
                else if (i == 500) ln = "```\n";
                else if (i == 505) ln = "# Real Heading After Code\n";
                else if (i == 1400) ln = "$$\n";
                else if (i == 1700) ln = "$$\n";
                else if (i == 1705) ln = "Normal prose after math.\n";
                else ln = "int line_" + std::to_string(i) + " = " + std::to_string(i) + "; // padding text for byte budget\n";
                bigStarts.push_back(bigOff);
                bigOff += ln.size();
                bigFenceDoc.push_back(std::move(ln));
            }
            auto readBig = [&](int ln) -> std::string { return bigFenceDoc[static_cast<size_t>(ln)]; };
            auto startBig = [&](int ln) -> size_t { return bigStarts[static_cast<size_t>(ln)]; };

            BlockStateCheckpointCache cache;
            cache.bindTab(42);
            const BlockScanState stInCode = cache.stateBeforeLine(350, static_cast<int>(bigFenceDoc.size()), readBig);
            REQUIRE(stInCode.inFence && stInCode.fenceChar == '`' && stInCode.fenceLen == 3u &&
                    stInCode.fenceInfo == "cpp" && stInCode.openStartLine == 100);
            const BlockScanState stAfterCode = cache.stateBeforeLine(505, static_cast<int>(bigFenceDoc.size()), readBig);
            REQUIRE(!stAfterCode.inFence && !stAfterCode.inMath);
            const BlockScanState stInMath = cache.stateBeforeLine(1550, static_cast<int>(bigFenceDoc.size()), readBig);
            REQUIRE(!stInMath.inFence && stInMath.inMath && stInMath.openStartLine == 1400);
            const BlockScanState stAfterMath = cache.stateBeforeLine(1705, static_cast<int>(bigFenceDoc.size()), readBig);
            REQUIRE(!stAfterMath.inFence && !stAfterMath.inMath);
            cache.invalidateFromLine(1200);
            const BlockScanState stRequery = cache.stateBeforeLine(1550, static_cast<int>(bigFenceDoc.size()), readBig);
            REQUIRE(stRequery.inMath && stRequery.openStartLine == 1400);

            // Center deep inside the 400-line code block with tight maxBytes so sLine cannot expand to line 100:
            // must synthesize ```cpp opener and NOT invert parity at line 500 closing fence.
            const PreviewWindowSlice midFenceWin = computePreviewWindowSlice(
                static_cast<int>(bigFenceDoc.size()), bigOff, 460, startBig, readBig,
                40, 60, 4u * 1024u, 8u * 1024u, &cache);
            REQUIRE(midFenceWin.startLine > 100);
            REQUIRE(midFenceWin.syntheticPrefix == "```cpp\n");
            REQUIRE(midFenceWin.syntheticPrefixLines == 1);
            REQUIRE(midFenceWin.endLine <= 540); // Did not falsely extend +96 lines after line 500 closer!

            // (c) Adversarial 240-byte JS template DoS and 1000-subgraph flowchart O(S) cap (P0 #4).
            {
                std::string evilJs = "const s = `";
                for (int k = 0; k < 48; ++k) evilJs += "${`${";
                const auto t0 = std::chrono::steady_clock::now();
                const auto jsToks = tokenizeCode(evilJs, "js");
                const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                REQUIRE(!jsToks.empty());
                REQUIRE(elapsedMs < 500);
            }
            {
                std::string deepFlow = "flowchart TD\n";
                for (int k = 0; k < 900; ++k) {
                    deepFlow += "subgraph G" + std::to_string(k) + "\n";
                }
                deepFlow += "A --> B\n";
                for (int k = 0; k < 900; ++k) {
                    deepFlow += "end\n";
                }
                const auto t0 = std::chrono::steady_clock::now();
                const FlowGraph fg = parseFlowchart(deepFlow, "mermaid", 0);
                REQUIRE(fg.subgraphs.size() == 512u);
                const FlowLayout lf = layoutFlowchart(fg,
                    [](const FlowNode&) -> FlowSizeF { return {80.0f, 32.0f}; });
                const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                REQUIRE(lf.nodes.size() == 2u);
                REQUIRE(elapsedMs < 500);
            }

            // (d) Preview link sanitization, heading anchors, and relative Markdown links (P0 #5 + P3.3).
            REQUIRE(classifyPreviewLink(L"javascript:alert(1)").kind == PreviewLinkKind::Invalid);
            REQUIRE(classifyPreviewLink(L"file:///C:/Windows/win.ini").kind == PreviewLinkKind::Invalid);
            REQUIRE(classifyPreviewLink(L"https://example.com\" --arg").kind == PreviewLinkKind::Invalid);
            REQUIRE(classifyPreviewLink(L"https://example.com/a b").kind == PreviewLinkKind::Invalid);
            REQUIRE(classifyPreviewLink(L"https://example.com\\path").kind == PreviewLinkKind::Invalid);
            REQUIRE(classifyPreviewLink(L"https://example.com/\r\n").kind == PreviewLinkKind::Invalid);
            REQUIRE(classifyPreviewLink(L"mailto:a@b.com%0d%0abcc:evil@x").kind == PreviewLinkKind::Invalid);
            REQUIRE(classifyPreviewLink(L"https://").kind == PreviewLinkKind::Invalid);
            REQUIRE(classifyPreviewLink(L"./evil.exe").kind == PreviewLinkKind::Invalid);
            REQUIRE(classifyPreviewLink(L"\\\\server\\share\\doc.md").kind == PreviewLinkKind::Invalid);
            REQUIRE(classifyPreviewLink(L"/etc/passwd.md").kind == PreviewLinkKind::Invalid);
            {
                const auto okUrl = classifyPreviewLink(L"  https://example.com/docs?q=1#top  ");
                REQUIRE(okUrl.kind == PreviewLinkKind::ExternalUrl && okUrl.target == L"https://example.com/docs?q=1#top");
                const auto wwwUrl = classifyPreviewLink(L"www.example.com");
                REQUIRE(wwwUrl.kind == PreviewLinkKind::ExternalUrl && wwwUrl.target == L"https://www.example.com");
                const auto mailUrl = classifyPreviewLink(L"user@example.com");
                REQUIRE(mailUrl.kind == PreviewLinkKind::ExternalUrl && mailUrl.target == L"mailto:user@example.com");
                const auto anchor = classifyPreviewLink(L"#%E4%B8%AD%E6%96%87-%E6%A0%87%E9%A2%98");
                REQUIRE(anchor.kind == PreviewLinkKind::HeadingAnchor);
                REQUIRE(headingMatchesAnchor(L"\u4E2D\u6587 \u6807\u9898", anchor.target, 0));
                REQUIRE(headingMatchesAnchor(L"Overview & Goals", L"overview--goals", 0));
                REQUIRE(headingMatchesAnchor(L"Section", L"section-1", 1));
                const auto relMd = classifyPreviewLink(L"./docs/guide.markdown#install");
                REQUIRE(relMd.kind == PreviewLinkKind::RelativeMarkdown);
                REQUIRE(relMd.target == L"./docs/guide.markdown" && relMd.fragment == L"install");
            }

            // (e) NSIS quoted HKLM icon matching & portable HKCU skip (P1 #9).
            REQUIRE(shellIconLocationsMatch(
                L"\"C:\\Program Files\\Edit Markdown\\EditMarkdown.exe\",-102",
                L"C:\\Program Files\\Edit Markdown\\EditMarkdown.exe,-102"));
            REQUIRE(shellIconLocationsMatch(
                L"\"c:\\program files\\edit markdown\\editmarkdown.exe\",0",
                L"C:\\Program Files\\Edit Markdown\\EditMarkdown.exe,0"));
            REQUIRE(!shellIconLocationsMatch(
                L"\"C:\\Program Files\\Edit Markdown\\EditMarkdown.exe\",-102",
                L"C:\\Program Files\\Edit Markdown\\EditMarkdown.exe,0"));
            {
                const std::wstring mockRoot = L"Software\\EditMarkdownNsisTest_" + testPid;
                const std::wstring mockMachine = mockRoot + L"\\Machine";
                const std::wstring mockUser = mockRoot + L"\\User";
                struct MockRegGuard {
                    std::wstring prefix;
                    ~MockRegGuard() {
                        if (!prefix.empty()) RegDeleteTreeW(HKEY_CURRENT_USER, prefix.c_str());
                    }
                } mockGuard{mockRoot};
                RegDeleteTreeW(HKEY_CURRENT_USER, mockRoot.c_str());

                const std::wstring instExe = L"C:\\Program Files\\Edit Markdown\\EditMarkdown.exe";
                FileAssociationOptions seedOpts{};
                seedOpts.targetRoot = HKEY_CURRENT_USER;
                seedOpts.rootPrefix = mockMachine;
                seedOpts.skipIfMachineUpToDate = false;
                seedOpts.notifyShell = false;
                const auto seeded = ensureMarkdownFileAssociations(instExe, seedOpts);
                REQUIRE(seeded.ok && seeded.changed);

                // Overwrite DefaultIcon / ApplicationIcon with NSIS-style quoted strings.
                auto writeQuotedIcon = [&](const std::wstring& relKey, const wchar_t* valName, const std::wstring& val) {
                    HKEY k = nullptr;
                    const std::wstring full = mockMachine + L"\\" + relKey;
                    REQUIRE(RegOpenKeyExW(HKEY_CURRENT_USER, full.c_str(), 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &k) == ERROR_SUCCESS);
                    REQUIRE(RegSetValueExW(k, valName, 0, REG_SZ,
                        reinterpret_cast<const BYTE*>(val.c_str()),
                        static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS);
                    RegCloseKey(k);
                };
                const std::wstring qFileIcon = L"\"" + instExe + L"\",-102";
                const std::wstring qAppIcon = L"\"" + instExe + L"\",0";
                writeQuotedIcon(L"Software\\Classes\\EditMarkdown.Document\\DefaultIcon", nullptr, qFileIcon);
                writeQuotedIcon(L"Software\\Classes\\EditMarkdown.Document\\Application", L"ApplicationIcon", qAppIcon);
                writeQuotedIcon(L"Software\\Classes\\Applications\\EditMarkdown.exe\\DefaultIcon", nullptr, qFileIcon);
                writeQuotedIcon(L"Software\\Edit Markdown\\Capabilities", L"ApplicationIcon", qAppIcon);

                FileAssociationOptions checkOpts{};
                checkOpts.targetRoot = HKEY_CURRENT_USER;
                checkOpts.rootPrefix = mockUser;
                checkOpts.machineRoot = HKEY_CURRENT_USER;
                checkOpts.machineRootPrefix = mockMachine;
                checkOpts.skipIfMachineUpToDate = true;
                checkOpts.notifyShell = false;
                const auto skipped = ensureMarkdownFileAssociations(instExe, checkOpts);
                REQUIRE(skipped.ok && !skipped.changed && skipped.usedMachineRegistration);

                // Portable path skips HKCU auto-registration when skipInPortableMode is enabled.
                const std::filesystem::path portableDir = std::filesystem::temp_directory_path() / (L"moying-port-" + testPid);
                const TempPathGuard portGuard{portableDir};
                std::filesystem::create_directories(portableDir);
                const std::wstring portExe = (portableDir / L"EditMarkdown.exe").wstring();
                REQUIRE(isPortableExecutablePath(portExe));
                FileAssociationOptions portOpts{};
                portOpts.targetRoot = HKEY_CURRENT_USER;
                portOpts.rootPrefix = mockUser;
                portOpts.skipIfMachineUpToDate = false;
                portOpts.skipInPortableMode = true;
                portOpts.notifyShell = false;
                const auto portRes = ensureMarkdownFileAssociations(portExe, portOpts);
                REQUIRE(portRes.ok && !portRes.changed);
            }

            // (f) TOML multiline non-overlapping tokens & C# verbatim/interpolated strings (P2 #16).
            {
                const std::string tomlSrc = "k = \"\"\"\n    indented\n    line\"\"\"\n";
                const auto toks = tokenizeCode(tomlSrc, "toml");
                REQUIRE(!toks.empty());
                uint32_t prevEnd = 0;
                for (const auto& sp : toks) {
                    REQUIRE(sp.start >= prevEnd);
                    prevEnd = sp.start + sp.length;
                }
                const size_t indPos = tomlSrc.find("    indented");
                REQUIRE(tokenAt(toks, indPos) == CodeToken::String);
            }
            {
                const std::string csSrc = "var a = @\"a \"\"b\"\" @@\";\nvar b = $\"x={a == \"y\"}\";\n";
                const auto toks = tokenizeCode(csSrc, "csharp");
                const size_t dqPos = csSrc.find("\"\"b");
                const size_t atAtPos = csSrc.find("@@");
                const size_t lastBrace = csSrc.rfind('}');
                const size_t lastQuote = csSrc.rfind('"');
                REQUIRE(tokenAt(toks, dqPos) == CodeToken::Escape);
                REQUIRE(tokenAt(toks, atAtPos) == CodeToken::String);
                REQUIRE(tokenAt(toks, lastBrace) == CodeToken::Escape);
                REQUIRE(tokenAt(toks, lastQuote) == CodeToken::String);
            }

            // (g) Editor Markdown math highlighting parity (\(...\), \[...\], bare \begin{align}, $$ trailing text) (P2 #16).
            {
                const std::string mdMath =
                    "Inline \\(x^2 + 1\\) text\n\n"
                    "\\[\n\\frac{a}{b}\n\\]\n\n"
                    "\\begin{align}\na &= b\n\\end{align}\n\n"
                    "$$\ny = 1\n$$ trailing **bold**\n";
                const auto st = highlight(mdMath);
                REQUIRE(st.size() == mdMath.size());
                const size_t lpPos = mdMath.find("\\(");
                const size_t rpPos = mdMath.find("\\)");
                REQUIRE(st[lpPos] == MathDelim && st[rpPos] == MathDelim);
                REQUIRE(isMathSyntax(st[lpPos + 2]));

                const size_t lbPos = mdMath.find("\\[");
                const size_t fracPos = mdMath.find("\\frac");
                const size_t rbPos = mdMath.find("\\]");
                REQUIRE(st[lbPos] == MathDelim && st[rbPos] == MathDelim);
                REQUIRE(st[fracPos] == MathCommand);

                const size_t alignPos = mdMath.find("\\begin{align}");
                REQUIRE(isMathSyntax(st[alignPos]));
                REQUIRE(isMathSyntax(st[mdMath.find("a &= b")]));

                const size_t boldPos = mdMath.find("bold");
                REQUIRE(st[boldPos] == Strong);
            }

            // (h) LaTeX matrix missing argument does not swallow '&', '\\', or '\end' (P2 #16).
            {
                const MathNode mat = parseLatexMath(
                    L"\\begin{pmatrix} \\hat & \\mathbf \\\\ \\overset{a} & b \\end{pmatrix}");
                REQUIRE(mat.kind == MathNodeKind::Matrix);
                REQUIRE(mat.rows.size() == 2u);
                REQUIRE(mat.rows[0].size() == 2u);
                REQUIRE(mat.rows[1].size() == 2u);
            }

            // (i) Hotkeys JSON surrogate pairs and strict rejection of null/array bindings (P2 #16).
            {
                HotkeyManager hk;
                const KeyChord custom{kModCtrl | kModAlt, 'K'};
                hk.setChord(HotkeyAction::Save, custom);
                REQUIRE(hk.chordFor(HotkeyAction::Save) == custom);
                REQUIRE(!hk.loadFromJson("{\"version\":1,\"bindings\":null}"));
                REQUIRE(hk.chordFor(HotkeyAction::Save) == custom);
                REQUIRE(!hk.loadFromJson("{\"version\":1,\"bindings\":[]}"));
                REQUIRE(hk.chordFor(HotkeyAction::Save) == custom);
                REQUIRE(hk.loadFromJson("{\"version\":1,\"note\":\"\\uD83D\\uDE00\",\"bindings\":{\"file.save\":\"Ctrl+Alt+J\"}}"));
                REQUIRE(hk.chordFor(HotkeyAction::Save) == (KeyChord{kModCtrl | kModAlt, 'J'}));
            }

            // (j) Non-finite guards in scroll_sync.h / incremental_reflow.h and SpringValue convergence (P2 #17 + P3.1).
            {
                const double dNan = std::numeric_limits<double>::quiet_NaN();
                const float fNan = std::numeric_limits<float>::quiet_NaN();
                const auto anchors = normalizeScrollAnchors({{dNan, 10.0}, {5.0, 50.0}}, 10, dNan);
                REQUIRE(anchors.size() >= 2u);
                REQUIRE(std::isfinite(interpLineToY(anchors, dNan)));
                REQUIRE(std::isfinite(interpYToLine(anchors, dNan)));
                REQUIRE(std::isfinite(previewYForSourceLine(anchors, 2.0, 10.0, dNan)));
                REQUIRE(std::isfinite(sourceLineForPreviewY(anchors, 20.0, 10.0, dNan)));

                const ResizeAnchor ra = captureResizeAnchor({{fNan, fNan, false}, {100.0f, 50.0f, false}}, fNan, fNan);
                REQUIRE(ra.valid && std::isfinite(ra.frac));
                REQUIRE(std::isfinite(resolveAnchoredScrollY(ra, fNan, fNan, fNan)));
                REQUIRE(std::isfinite(estimateScaledBlockHeight(100.0f, 50.0f, fNan, fNan)));
                const ExactReflowWindow ew = computeExactReflowWindow({fNan, 40.0f, 60.0f}, 1u, fNan);
                REQUIRE(ew.start <= ew.end && ew.end <= 3u);

                SpringValue sp;
                sp.snap(0.0);
                REQUIRE(sp.setTarget(1.0));
                int steps = 0;
                while (sp.active && steps < 200) {
                    sp.step(0.016);
                    ++steps;
                }
                REQUIRE(!sp.active && std::abs(sp.pos - 1.0) < 1e-6);
                sp.pos = dNan;
                sp.active = true;
                REQUIRE(!sp.step(0.016));
                REQUIRE(sp.pos == 1.0 && sp.vel == 0.0);
            }

            // (k) Large-doc continuous scroll non-starvation, tall-viewport pixel recenter,
            // chunked block-state checkpoint scan, and sync-scroll-OFF edit impact isolation.
            {
                // 1. WindowedSlideScheduler: continuous 125 Hz scroll stream for 2 seconds across 50,000 lines
                // must continuously dispatch slices (~28 Hz) without SetTimer reset starvation or parse preemption.
                WindowedSlideScheduler sched;
                int dispatches = 0;
                double parseEndMs = -1.0;
                double lastDispatchedAnchor = -1.0;
                for (int tick = 0; tick < 250; ++tick) {
                    const double nowMs = tick * 8.0; // 125 Hz wheel/VSync stream
                    if (parseEndMs >= 0.0 && nowMs >= parseEndMs) {
                        parseEndMs = -1.0;
                        const auto follow = sched.onParseCompleted(nowMs, sched.hasPending());
                        if (follow.action == WindowedSlideAction::DispatchNow) {
                            WindowedSlideRequest r{};
                            REQUIRE(sched.consumePendingForDispatch(nowMs, r));
                            ++dispatches;
                            lastDispatchedAnchor = r.anchorLine;
                            parseEndMs = nowMs + 12.0;
                        }
                    }
                    WindowedSlideRequest req{};
                    req.anchorLine = static_cast<double>(tick * 200);
                    req.outOfBounds = true;
                    const auto dec = sched.request(req, nowMs);
                    if (dec.action == WindowedSlideAction::DispatchNow) {
                        WindowedSlideRequest r{};
                        REQUIRE(sched.consumePendingForDispatch(nowMs, r));
                        ++dispatches;
                        lastDispatchedAnchor = r.anchorLine;
                        parseEndMs = nowMs + 12.0;
                    }
                }
                // Even without any WM_TIMER firing during the entire 2-second burst, leading-edge
                // cadence dispatches continuously (>= 45 slices in 2000 ms at 35 ms throttle).
                REQUIRE(dispatches >= 45);
                REQUIRE(lastDispatchedAnchor >= 48000.0);

                // Verify timer is NOT reset/extended when rapid ticks arrive before throttle deadline.
                sched.resetAll();
                auto d0 = sched.request({1000.0, false, false, true}, 0.0);
                REQUIRE(d0.action == WindowedSlideAction::DispatchNow);
                WindowedSlideRequest consumed{};
                REQUIRE(sched.consumePendingForDispatch(0.0, consumed));
                REQUIRE(sched.inFlight());
                // Incoming ticks while in-flight coalesce without preemption.
                REQUIRE(sched.request({1200.0, false, false, true}, 8.0).action == WindowedSlideAction::None);
                REQUIRE(sched.request({1400.0, false, false, true}, 14.0).action == WindowedSlideAction::None);
                // Parse finishes at 15 ms -> arms timer for remaining 20 ms (deadline 35 ms).
                const auto dDone = sched.onParseCompleted(15.0, true);
                REQUIRE(dDone.action == WindowedSlideAction::ArmTimer && dDone.timerDelayMs == 20u);
                // Further ticks at 22 ms and 30 ms update anchor but MUST NOT re-arm/reset timer!
                REQUIRE(sched.request({1600.0, false, false, true}, 22.0).action == WindowedSlideAction::None);
                REQUIRE(sched.request({1800.0, false, false, true}, 30.0).action == WindowedSlideAction::None);
                REQUIRE(sched.timerArmed());
                REQUIRE(sched.onTimerFired(35.0, consumed));
                REQUIRE(consumed.anchorLine == 1800.0);
                // Slow parse (> 35 ms) immediately dispatches pending work on completion.
                REQUIRE(sched.request({2500.0, false, false, true}, 55.0).action == WindowedSlideAction::None);
                const auto dSlow = sched.onParseCompleted(95.0, true);
                REQUIRE(dSlow.action == WindowedSlideAction::DispatchNow);

                // 2. Pixel-aware previewWindowNeedsRecenter prevents tall-viewport deadlock at slice edges
                // without oscillating on freshly centered slices (~32% scroll pos).
                REQUIRE(!previewWindowNeedsRecenter(5270.0, 5000, 5340, 50000, 45)); // Line-only misses tall viewport
                REQUIRE(previewWindowNeedsRecenter(5270.0, 5000, 5340, 50000, 2200.0, 2200.0, 1800.0, true, true, 45));
                REQUIRE(!previewWindowNeedsRecenter(5110.0, 5000, 5340, 50000, 700.0, 2200.0, 1800.0, true, true, 45));
                REQUIRE(previewWindowNeedsRecenter(5060.0, 5000, 5340, 50000, 100.0, 2200.0, 1800.0, true, true, 45));
                REQUIRE(!previewWindowNeedsRecenter(10.0, 0, 340, 50000, 0.0, 2200.0, 1800.0, false, true, 45));
                REQUIRE(!previewWindowNeedsRecenter(49930.0, 49660, 50000, 50000, 2200.0, 2200.0, 1800.0, true, false, 45));

                // 3. Chunked BlockStateCheckpointCache matches per-line scan across 4,500 lines with CRLF/LF fences & math.
                std::string bigDoc;
                std::vector<size_t> lineStarts;
                std::vector<std::string> lineTexts;
                auto appendLine = [&](std::string text, const char* eol) {
                    lineStarts.push_back(bigDoc.size());
                    lineTexts.push_back(text);
                    bigDoc.append(text);
                    bigDoc.append(eol);
                };
                for (int i = 0; i < 4500; ++i) {
                    if (i == 500) appendLine("```cpp", "\r\n");
                    else if (i == 1600) appendLine("```", "\r\n");
                    else if (i == 2200) appendLine("> $$", "\n");
                    else if (i > 2200 && i < 3100) appendLine("> x_" + std::to_string(i) + " = 1", "\n");
                    else if (i == 3100) appendLine("> $$", "\n");
                    else if (i == 4000) appendLine("~~~~python", "\n");
                    else appendLine("plain line " + std::to_string(i), (i % 2 == 0) ? "\r\n" : "\n");
                }
                const int totalLines = static_cast<int>(lineTexts.size());
                BlockStateCheckpointCache refCache;
                BlockStateCheckpointCache chunkCache;
                refCache.bindTab(1);
                chunkCache.bindTab(1);
                int chunkCalls = 0;
                int fallbackLineCalls = 0;
                for (int probe : {0, 501, 1024, 1599, 1601, 2500, 3101, 4499}) {
                    const BlockScanState sRef = refCache.stateBeforeLine(
                        probe, totalLines, [&](int ln) { return lineTexts[static_cast<size_t>(ln)]; });
                    const BlockScanState sChunk = chunkCache.stateBeforeLineChunked(
                        probe, totalLines, bigDoc.size(),
                        [&](int ln) -> size_t {
                            return (ln < totalLines) ? lineStarts[static_cast<size_t>(ln)] : bigDoc.size();
                        },
                        [&](size_t b0, size_t b1) -> std::string {
                            ++chunkCalls;
                            return bigDoc.substr(b0, b1 - b0);
                        },
                        [&](int ln) -> std::string {
                            ++fallbackLineCalls;
                            return lineTexts[static_cast<size_t>(ln)];
                        });
                    REQUIRE(sameBlockContext(sRef, sChunk));
                    REQUIRE(sRef.openStartLine == sChunk.openStartLine);
                }
                REQUIRE(fallbackLineCalls == 0);
                REQUIRE(chunkCalls <= 16);
                REQUIRE(chunkCache.stateBeforeLine(1200, totalLines,
                    [&](int ln) { return lineTexts[static_cast<size_t>(ln)]; }).inFence);
                REQUIRE(chunkCache.stateBeforeLine(2500, totalLines,
                    [&](int ln) { return lineTexts[static_cast<size_t>(ln)]; }).inMath);
                REQUIRE(chunkCache.stateBeforeLine(4499, totalLines,
                    [&](int ln) { return lineTexts[static_cast<size_t>(ln)]; }).fenceInfo == "python");

                // 4. classifyWindowedEditImpact & sameBlockContext (Sync-Scroll-OFF isolation).
                REQUIRE(classifyWindowedEditImpact(1500, 0, 1000, 1340) == WindowedEditImpact::AfterWindow);
                REQUIRE(classifyWindowedEditImpact(1341, 5, 1000, 1340) == WindowedEditImpact::AfterWindow);
                REQUIRE(classifyWindowedEditImpact(1340, 0, 1000, 1340) == WindowedEditImpact::OverlapsWindow);
                REQUIRE(classifyWindowedEditImpact(500, 10, 1000, 1340) == WindowedEditImpact::BeforeWindow);
                REQUIRE(classifyWindowedEditImpact(990, -5, 1000, 1340) == WindowedEditImpact::BeforeWindow);
                REQUIRE(classifyWindowedEditImpact(999, 0, 1000, 1340) == WindowedEditImpact::OverlapsWindow);
                REQUIRE(classifyWindowedEditImpact(995, -10, 1000, 1340) == WindowedEditImpact::OverlapsWindow);
                REQUIRE(classifyWindowedEditImpact(1100, 1, 1000, 1340) == WindowedEditImpact::OverlapsWindow);

                BlockScanState ctxA{};
                ctxA.inFence = true; ctxA.fenceChar = '`'; ctxA.fenceLen = 3; ctxA.fenceInfo = "cpp"; ctxA.openStartLine = 500;
                BlockScanState ctxB = ctxA;
                ctxB.openStartLine = 510; // Shifted by +10 lines inserted above; entering context unchanged!
                REQUIRE(sameBlockContext(ctxA, ctxB));
                ctxB.fenceInfo = "rust";
                REQUIRE(!sameBlockContext(ctxA, ctxB));

                // 5. Truncated mid-doc slice exact 1:1 anchor mapping when edMaxTopDocLine == 0.0 (no tail-blend warp).
                const auto midAnchors = normalizeScrollAnchors(
                    {{0.0, 0.0}, {100.0, 2000.0}, {200.0, 4000.0}, {340.0, 6800.0}},
                    340, 6800.0);
                const double pvMaxMid = 5900.0; // 900 px viewport -> bottom of scroll is line 295, NOT 340!
                const double y250 = previewYForSourceLine(midAnchors, 250.0, 0.0, pvMaxMid);
                REQUIRE(std::abs(y250 - 5000.0) < 1e-6);
                const double rt250 = sourceLineForPreviewY(midAnchors, y250, 0.0, pvMaxMid);
                REQUIRE(std::abs(rt250 - 250.0) < 1e-6);
                const double rtBottom = sourceLineForPreviewY(midAnchors, pvMaxMid, 0.0, pvMaxMid);
                REQUIRE(std::abs(rtBottom - 295.0) < 1e-6);

                // 6. Bounded checkpoint scanning never blocks on full-prefix scans and converges cleanly.
                BlockStateCheckpointCache boundedCache;
                boundedCache.bindTab(99);
                int boundedChunkReads = 0;
                const auto step1 = boundedCache.stateBeforeLineChunkedBounded(
                    4150, totalLines, bigDoc.size(),
                    [&](int ln) -> size_t {
                        return (ln < totalLines) ? lineStarts[static_cast<size_t>(ln)] : bigDoc.size();
                    },
                    [&](size_t b0, size_t b1) -> std::string {
                        ++boundedChunkReads;
                        return bigDoc.substr(b0, b1 - b0);
                    },
                    [&](int ln) -> std::string { return lineTexts[static_cast<size_t>(ln)]; },
                    2u,
                    256);
                REQUIRE(!step1.complete);
                REQUIRE(boundedChunkReads <= 3); // 2 new checkpoint chunks + 1 local lookback chunk
                REQUIRE(step1.state.inFence && step1.state.fenceInfo == "python");
                REQUIRE(!boundedCache.hasCheckpointForLine(4150));

                const auto step2 = boundedCache.stateBeforeLineChunkedBounded(
                    4150, totalLines, bigDoc.size(),
                    [&](int ln) -> size_t {
                        return (ln < totalLines) ? lineStarts[static_cast<size_t>(ln)] : bigDoc.size();
                    },
                    [&](size_t b0, size_t b1) -> std::string { return bigDoc.substr(b0, b1 - b0); },
                    [&](int ln) -> std::string { return lineTexts[static_cast<size_t>(ln)]; },
                    4u,
                    256);
                REQUIRE(step2.complete);
                REQUIRE(boundedCache.hasCheckpointForLine(4150));
                REQUIRE(step2.state.inFence && step2.state.fenceInfo == "python" && step2.state.openStartLine == 4000);

                // Passing overrideEnterState avoids rescanning from line 0 when building a preview slice.
                // Use a 2 KiB maxBytes cap so the slice cannot pull back to line 4000 and must emit syntheticPrefix.
                int sliceLineReads = 0;
                const PreviewWindowSlice overrideSlice = computePreviewWindowSlice(
                    totalLines, bigDoc.size(), 4150,
                    [&](int ln) -> size_t {
                        return (ln < totalLines) ? lineStarts[static_cast<size_t>(ln)] : bigDoc.size();
                    },
                    [&](int ln) -> std::string {
                        ++sliceLineReads;
                        return lineTexts[static_cast<size_t>(ln)];
                    },
                    40, 60, 1500u, 2048u, nullptr, &step1.state);
                REQUIRE(sliceLineReads < 250);
                REQUIRE(overrideSlice.syntheticPrefix == "~~~~python\n");

                // 7. Clamped floating-rail anchor math stays strictly inside window bounds across Snap/tile sizes.
                const std::pair<int, int> snapSizes[] = {
                    {1920, 1040}, // Maximized
                    {960, 1040},  // Half-screen Snap
                    {640, 520},   // Quarter-screen Snap
                    {420, 320},   // Narrow 3-column / minimum window
                    {140, 100},   // Ultra-tiny degenerate clamp check
                };
                for (const auto [w, h] : snapSizes) {
                    const int topH = 44;
                    const int gap = 8;
                    const int sidePad = 7;
                    const int botPad = 5;
                    const int shadowL = 12;
                    const int shadowT = 10;
                    for (RailPosition pos : {RailPosition::Bottom, RailPosition::Left, RailPosition::Right}) {
                        const int expW = (pos == RailPosition::Bottom) ? 184 : 46;
                        const int expH = (pos == RailPosition::Bottom) ? 48 : 176;
                        const RailAnchorPlacement p = computeRailAnchorPlacement(
                            pos, w, h, topH, gap, sidePad, botPad, expW, expH, shadowL, shadowT);
                        REQUIRE(p.overlayX == p.cardLeft - shadowL);
                        REQUIRE(p.overlayY == p.cardTop - shadowT);
                        REQUIRE(p.cardLeft >= 0);
                        REQUIRE(p.cardTop >= std::min(topH, h));
                        if (w >= expW) {
                            REQUIRE(p.cardLeft + expW <= w);
                        }
                        if (h - topH >= expH) {
                            REQUIRE(p.cardTop + expH <= h);
                        }
                    }
                }
            }
        }
    }
#undef REQUIRE
    return 0;
} catch (const std::exception& ex) {
    std::fprintf(stderr, "%s\n", ex.what());
    return 1;
} catch (...) {
    std::fprintf(stderr, "Unknown test failure in tests/core.cpp\n");
    return 1;
}
