// ===========================================================================
// 多语言代码语法高亮词法引擎与调色板
//
// 职责：
// 1. 语言画像与别名归一化（LangProfile / normalizeCodeLang / displayCodeLang）：
//    覆盖 30+ 常见编程语言、标记语言、配置文件与图表 DSL，集中描述注释语法、
//    字符串形态、变量/预处理特性与词表。
// 2. 分语族词法状态机：提供通用编程语族、Diff、LaTeX、HTML/XML、CSS、
//    YAML/TOML/INI 以及 Mindmap/Flowchart 专用分词器，并自动合并相邻同类片段。
// 3. 编码偏移转换与主题配色：提供 UTF-8 字节偏移到 UTF-16 码元偏移的线性映射
//    （供 DirectWrite 渲染），以及 VS Code Dark+/Light+ 调色板定义。
// ===========================================================================

#include "syntax.h"
#include "document.h"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <unordered_set>

namespace moying {
namespace {

// ---------------------------------------------------------------------------
// 语言家族定义、语言画像（LangProfile）与词表辅助
// ---------------------------------------------------------------------------

// 词法分发语族：决定选用哪一套专用分词器或通用状态机
enum class LangFamily {
    PlainText,
    CLike,       // C, C++, Java, C#, Kotlin, Swift, Objective-C
    Python,
    JsTs,        // JS, TS, JSX, TSX
    Rust,
    Go,
    Json,
    Markup,      // HTML, XML, SVG
    Css,         // CSS, SCSS, Less
    Shell,       // Bash, sh, zsh, PowerShell, Batch
    Sql,
    YamlTomlIni,
    CMakeMake,
    Diff,
    Latex,
    Mindmap,
    Generic,
};

// 单种语言的词法特性开关与关键字/控制流/类型/常量词表
struct LangProfile {
    LangFamily family = LangFamily::Generic;
    bool caseInsensitive = false;
    bool hashLineComment = false;
    bool slashLineComment = false;
    bool dashLineComment = false;
    bool semiLineComment = false;
    bool percentLineComment = false;
    bool blockCommentSlashStar = false;
    bool backtickString = false;
    bool singleQuoteString = true;
    bool tripleQuoteString = false;
    bool preprocessorHash = false;
    bool decoratorAt = false;
    bool dollarVariables = false;
    bool regexSlash = false;
    bool cppRawString = false;
    bool isPowerShell = false;
    bool isBatch = false;
    bool isJsx = false;
    bool isYaml = false;
    bool isIni = false;
    bool isToml = false;
    std::unordered_set<std::string_view> keywords;
    std::unordered_set<std::string_view> controls;
    std::unordered_set<std::string_view> types;
    std::unordered_set<std::string_view> constants;
};

char asciiLower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool isAlpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool isDigit(char c) {
    return c >= '0' && c <= '9';
}

bool isHexDigit(char c) {
    return isDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool isIdentStart(char c) {
    return isAlpha(c) || c == '_' || static_cast<unsigned char>(c) >= 0x80;
}

bool isIdentChar(char c) {
    return isIdentStart(c) || isDigit(c);
}

// 启发式判定全大写宏/常量名（至少 2 字符且包含大写字母，仅由大写、数字与下划线组成）
bool isAllCapsConstant(std::string_view s) {
    if (s.size() < 2) return false;
    bool hasUpper = false;
    for (char c : s) {
        if (c >= 'A' && c <= 'Z') hasUpper = true;
        else if (isDigit(c) || c == '_') continue;
        else return false;
    }
    return hasUpper;
}

// 启发式判定大驼峰类型名（首字母大写且后续至少含一个小写字母）
bool isPascalCaseType(std::string_view s) {
    if (s.size() < 2) return false;
    if (!(s[0] >= 'A' && s[0] <= 'Z')) return false;
    bool hasLower = false;
    for (size_t i = 1; i < s.size(); ++i) {
        if (s[i] >= 'a' && s[i] <= 'z') hasLower = true;
        else if (!(isDigit(s[i]) || (s[i] >= 'A' && s[i] <= 'Z') || s[i] == '_')) return false;
    }
    return hasLower;
}

bool endsWith(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// 词表查询：在不区分大小写模式下使用栈缓冲转小写，避免词法热路径堆分配
bool lookupWord(const std::unordered_set<std::string_view>& set, std::string_view word, bool ci) {
    if (set.empty()) return false;
    if (!ci) return set.find(word) != set.end();
    if (word.size() > 64) return false;
    char buf[64];
    for (size_t i = 0; i < word.size(); ++i) buf[i] = asciiLower(word[i]);
    return set.find(std::string_view(buf, word.size())) != set.end();
}

// 根据归一化语言标识返回对应的静态只读 LangProfile（首次调用时懒初始化）
const LangProfile& getProfile(const std::string& lang) {
    static const LangProfile kPlain = [] {
        LangProfile p;
        p.family = LangFamily::PlainText;
        return p;
    }();

    static const LangProfile kCpp = [] {
        LangProfile p;
        p.family = LangFamily::CLike;
        p.slashLineComment = true;
        p.blockCommentSlashStar = true;
        p.preprocessorHash = true;
        p.cppRawString = true;
        p.keywords = {
            "alignas", "alignof", "asm", "auto", "bool", "char", "char8_t", "char16_t", "char32_t",
            "class", "concept", "const", "consteval", "constexpr", "constinit", "const_cast",
            "decltype", "delete", "double", "dynamic_cast", "enum", "explicit", "export", "extern",
            "float", "friend", "inline", "int", "long", "mutable", "namespace", "new", "noexcept",
            "operator", "private", "protected", "public", "register", "reinterpret_cast", "requires",
            "short", "signed", "sizeof", "static", "static_assert", "static_cast", "struct",
            "template", "this", "thread_local", "typedef", "typeid", "typename", "union", "unsigned",
            "using", "virtual", "void", "volatile", "wchar_t", "final", "override", "module", "import"
        };
        p.controls = {
            "break", "case", "catch", "co_await", "co_return", "co_yield", "continue", "default",
            "do", "else", "for", "goto", "if", "return", "switch", "throw", "try", "while"
        };
        p.types = {
            "size_t", "ptrdiff_t", "int8_t", "int16_t", "int32_t", "int64_t",
            "uint8_t", "uint16_t", "uint32_t", "uint64_t", "uintptr_t", "intptr_t",
            "string", "wstring", "string_view", "wstring_view", "vector", "array", "map",
            "unordered_map", "set", "unordered_set", "pair", "tuple", "optional", "variant",
            "unique_ptr", "shared_ptr", "weak_ptr", "function", "span", "std", "HWND", "HDC",
            "RECT", "POINT", "COLORREF", "DWORD", "WORD", "BYTE", "BOOL", "HRESULT", "LRESULT",
            "WPARAM", "LPARAM", "UINT", "INT", "FLOAT", "HINSTANCE", "HFONT", "HBITMAP", "HICON"
        };
        p.constants = {"true", "false", "nullptr", "NULL", "TRUE", "FALSE", "S_OK", "E_FAIL"};
        return p;
    }();

    static const LangProfile kJavaCs = [] {
        LangProfile p;
        p.family = LangFamily::CLike;
        p.slashLineComment = true;
        p.blockCommentSlashStar = true;
        p.decoratorAt = true;
        p.preprocessorHash = true;
        p.keywords = {
            "abstract", "as", "async", "base", "bool", "boolean", "byte", "char", "checked",
            "class", "const", "decimal", "delegate", "double", "enum", "event", "explicit",
            "extends", "extern", "final", "fixed", "float", "fun", "get", "implements", "implicit",
            "in", "init", "int", "interface", "internal", "is", "lateinit", "let", "lock", "long",
            "native", "new", "object", "open", "operator", "out", "override", "package", "params",
            "partial", "private", "protected", "public", "readonly", "record", "ref", "sbyte",
            "sealed", "set", "short", "sizeof", "stackalloc", "static", "string", "struct", "super",
            "synchronized", "this", "transient", "typeof", "uint", "ulong", "unchecked", "unsafe",
            "ushort", "using", "val", "var", "virtual", "void", "volatile", "where", "with", "func", "protocol"
        };
        p.controls = {
            "await", "break", "case", "catch", "continue", "default", "defer", "do", "else",
            "finally", "for", "foreach", "goto", "guard", "if", "import", "return", "switch",
            "throw", "throws", "try", "when", "while", "yield"
        };
        p.types = {
            "String", "Object", "Integer", "Long", "Double", "Float", "Boolean", "List", "Map",
            "Set", "ArrayList", "HashMap", "Task", "IEnumerable", "Dictionary", "Guid", "DateTime",
            "Console", "System", "Math", "Exception", "Optional", "Stream"
        };
        p.constants = {"true", "false", "null", "nil", "NaN", "Infinity"};
        return p;
    }();

    static const LangProfile kPython = [] {
        LangProfile p;
        p.family = LangFamily::Python;
        p.hashLineComment = true;
        p.tripleQuoteString = true;
        p.decoratorAt = true;
        p.keywords = {
            "and", "async", "class", "def", "del", "global", "in", "is", "lambda", "nonlocal",
            "not", "or", "self", "cls"
        };
        p.controls = {
            "as", "assert", "await", "break", "case", "continue", "elif", "else", "except",
            "finally", "for", "from", "if", "import", "match", "pass", "raise", "return",
            "try", "while", "with", "yield"
        };
        p.types = {
            "int", "float", "str", "bool", "bytes", "bytearray", "list", "tuple", "dict",
            "set", "frozenset", "object", "type", "range", "slice", "complex", "memoryview",
            "Any", "Optional", "Union", "List", "Dict", "Tuple", "Set", "Callable", "Sequence",
            "Iterable", "Mapping", "Protocol", "TypeVar", "Exception", "ValueError", "TypeError",
            "KeyError", "RuntimeError", "IndexError", "AttributeError"
        };
        p.constants = {"True", "False", "None", "Ellipsis", "NotImplemented", "__name__", "__main__"};
        return p;
    }();

    static const LangProfile kJsTs = [] {
        LangProfile p;
        p.family = LangFamily::JsTs;
        p.slashLineComment = true;
        p.blockCommentSlashStar = true;
        p.backtickString = true;
        p.decoratorAt = true;
        p.regexSlash = true;
        p.keywords = {
            "abstract", "accessor", "async", "class", "const", "constructor", "declare", "delete",
            "enum", "extends", "function", "get", "implements", "in", "infer", "instanceof",
            "interface", "is", "keyof", "let", "module", "namespace", "new", "of", "override",
            "private", "protected", "public", "readonly", "satisfies", "set", "static", "super",
            "this", "type", "typeof", "var", "void"
        };
        p.controls = {
            "as", "asserts", "await", "break", "case", "catch", "continue", "debugger", "default",
            "do", "else", "export", "finally", "for", "from", "if", "import", "return", "switch",
            "throw", "try", "while", "with", "yield"
        };
        p.types = {
            "any", "bigint", "boolean", "never", "number", "object", "string", "symbol", "unknown",
            "Array", "Date", "Error", "Function", "Map", "Object", "Promise", "Record", "RegExp",
            "Set", "WeakMap", "WeakSet", "Partial", "Required", "Readonly", "Pick", "Omit",
            "HTMLElement", "Document", "Window", "Response", "Request", "Uint8Array", "console", "Math", "JSON"
        };
        p.constants = {"true", "false", "null", "undefined", "NaN", "Infinity", "globalThis"};
        return p;
    }();

    static const LangProfile kJsxTsx = [] {
        LangProfile p = kJsTs;
        p.isJsx = true;
        return p;
    }();

    static const LangProfile kRust = [] {
        LangProfile p;
        p.family = LangFamily::Rust;
        p.slashLineComment = true;
        p.blockCommentSlashStar = true;
        p.preprocessorHash = true;
        p.keywords = {
            "as", "async", "const", "crate", "dyn", "enum", "extern", "fn", "impl", "let",
            "mod", "move", "mut", "pub", "ref", "self", "Self", "static", "struct", "super",
            "trait", "type", "unsafe", "use", "where"
        };
        p.controls = {
            "await", "break", "continue", "else", "for", "if", "in", "loop", "match", "return", "while"
        };
        p.types = {
            "bool", "char", "str", "i8", "i16", "i32", "i64", "i128", "isize",
            "u8", "u16", "u32", "u64", "u128", "usize", "f32", "f64",
            "String", "Vec", "Option", "Result", "Box", "Rc", "Arc", "Cell", "RefCell",
            "HashMap", "HashSet", "BTreeMap", "BTreeSet", "Path", "PathBuf", "Cow", "Pin", "Future"
        };
        p.constants = {"true", "false", "Some", "None", "Ok", "Err"};
        return p;
    }();

    static const LangProfile kGo = [] {
        LangProfile p;
        p.family = LangFamily::Go;
        p.slashLineComment = true;
        p.blockCommentSlashStar = true;
        p.backtickString = true;
        p.keywords = {
            "chan", "const", "func", "interface", "map", "package", "struct", "type", "var"
        };
        p.controls = {
            "break", "case", "continue", "default", "defer", "else", "fallthrough", "for",
            "go", "goto", "if", "import", "range", "return", "select", "switch"
        };
        p.types = {
            "any", "bool", "byte", "comparable", "complex64", "complex128", "error",
            "float32", "float64", "int", "int8", "int16", "int32", "int64", "rune",
            "string", "uint", "uint8", "uint16", "uint32", "uint64", "uintptr"
        };
        p.constants = {"true", "false", "nil", "iota"};
        return p;
    }();

    static const LangProfile kJson = [] {
        LangProfile p;
        p.family = LangFamily::Json;
        p.slashLineComment = true;
        p.blockCommentSlashStar = true;
        p.singleQuoteString = false;
        p.constants = {"true", "false", "null"};
        return p;
    }();

    static const LangProfile kMarkup = [] {
        LangProfile p;
        p.family = LangFamily::Markup;
        return p;
    }();

    static const LangProfile kCss = [] {
        LangProfile p;
        p.family = LangFamily::Css;
        p.slashLineComment = true;
        p.blockCommentSlashStar = true;
        return p;
    }();

    static const LangProfile kBash = [] {
        LangProfile p;
        p.family = LangFamily::Shell;
        p.hashLineComment = true;
        p.backtickString = true;
        p.dollarVariables = true;
        p.keywords = {
            "declare", "export", "function", "local", "readonly", "set", "typeset", "unset", "alias"
        };
        p.controls = {
            "break", "case", "continue", "do", "done", "elif", "else", "esac", "exit", "fi",
            "for", "if", "in", "return", "select", "then", "until", "while", "source"
        };
        p.types = {
            "cd", "echo", "printf", "pwd", "ls", "cp", "mv", "rm", "mkdir", "cat", "grep",
            "sed", "awk", "find", "xargs", "chmod", "chown", "curl", "wget", "git", "cmake",
            "ninja", "make", "ctest", "npm", "npx", "node", "python", "python3", "pip", "cargo",
            "go", "docker", "sudo", "test", "eval", "exec", "read", "shift", "trap"
        };
        p.constants = {"true", "false"};
        return p;
    }();

    static const LangProfile kPowerShell = [] {
        LangProfile p;
        p.family = LangFamily::Shell;
        p.caseInsensitive = true;
        p.hashLineComment = true;
        p.dollarVariables = true;
        p.isPowerShell = true;
        p.keywords = {
            "class", "enum", "filter", "function", "param", "begin", "process", "end", "using", "workflow"
        };
        p.controls = {
            "break", "catch", "continue", "do", "else", "elseif", "exit", "finally", "for",
            "foreach", "if", "in", "return", "switch", "throw", "trap", "try", "until", "while"
        };
        p.constants = {"$true", "$false", "$null", "true", "false", "null"};
        return p;
    }();

    static const LangProfile kBatch = [] {
        LangProfile p;
        p.family = LangFamily::Shell;
        p.caseInsensitive = true;
        p.isBatch = true;
        p.keywords = {"set", "setlocal", "endlocal", "echo", "title", "color", "cd", "pushd", "popd"};
        p.controls = {"if", "else", "for", "in", "do", "goto", "call", "exit", "not", "exist", "defined"};
        p.constants = {"on", "off", "nul"};
        return p;
    }();

    static const LangProfile kSql = [] {
        LangProfile p;
        p.family = LangFamily::Sql;
        p.caseInsensitive = true;
        p.dashLineComment = true;
        p.blockCommentSlashStar = true;
        p.backtickString = true;
        p.keywords = {
            "add", "all", "alter", "and", "as", "asc", "between", "by", "check", "column",
            "constraint", "create", "cross", "database", "default", "delete", "desc", "distinct",
            "drop", "exists", "explain", "foreign", "from", "full", "group", "having", "in",
            "index", "inner", "insert", "into", "is", "join", "key", "left", "like", "limit",
            "not", "offset", "on", "or", "order", "outer", "primary", "references", "replace",
            "right", "schema", "select", "set", "table", "temp", "temporary", "top", "truncate",
            "union", "unique", "update", "using", "values", "view", "where", "with"
        };
        p.controls = {
            "begin", "case", "commit", "declare", "else", "end", "exec", "execute", "fetch",
            "grant", "if", "loop", "open", "over", "partition", "procedure", "return", "revoke",
            "rollback", "savepoint", "then", "transaction", "trigger", "when", "while"
        };
        p.types = {
            "bigint", "binary", "bit", "blob", "bool", "boolean", "char", "clob", "date",
            "datetime", "decimal", "double", "float", "int", "integer", "json", "jsonb",
            "nchar", "numeric", "nvarchar", "real", "serial", "smallint", "text", "time",
            "timestamp", "tinyint", "uuid", "varbinary", "varchar"
        };
        p.constants = {"true", "false", "null", "current_timestamp", "current_date", "current_time"};
        return p;
    }();

    static const LangProfile kYaml = [] {
        LangProfile p;
        p.family = LangFamily::YamlTomlIni;
        p.hashLineComment = true;
        p.isYaml = true;
        p.constants = {"true", "false", "True", "False", "TRUE", "FALSE", "null", "Null", "NULL", "yes", "no", "~"};
        return p;
    }();

    static const LangProfile kToml = [] {
        LangProfile p;
        p.family = LangFamily::YamlTomlIni;
        p.hashLineComment = true;
        p.isToml = true;
        p.constants = {"true", "false", "inf", "nan"};
        return p;
    }();

    static const LangProfile kIni = [] {
        LangProfile p;
        p.family = LangFamily::YamlTomlIni;
        p.hashLineComment = true;
        p.semiLineComment = true;
        p.isIni = true;
        p.constants = {"true", "false", "yes", "no", "on", "off"};
        return p;
    }();

    static const LangProfile kCMake = [] {
        LangProfile p;
        p.family = LangFamily::CMakeMake;
        p.caseInsensitive = true;
        p.hashLineComment = true;
        p.dollarVariables = true;
        p.keywords = {
            "cmake_minimum_required", "project", "add_executable", "add_library", "set", "unset",
            "option", "find_package", "include", "include_directories", "target_include_directories",
            "target_link_libraries", "target_compile_definitions", "target_compile_options",
            "target_link_options", "add_compile_definitions", "add_subdirectory", "add_test",
            "file", "string", "list", "message", "install", "execute_process", "configure_file",
            "function", "endfunction", "macro", "endmacro", "from", "run", "cmd", "entrypoint",
            "workdir", "copy", "add", "env", "arg", "expose", "label", "volume", "user"
        };
        p.controls = {
            "if", "elseif", "else", "endif", "foreach", "endforeach", "while", "endwhile",
            "break", "continue", "return"
        };
        p.constants = {
            "on", "off", "true", "false", "public", "private", "interface", "static", "shared",
            "win32", "msvc", "mingw", "required", "fatal_error", "status", "warning", "configure_depends"
        };
        return p;
    }();

    static const LangProfile kDiff = [] {
        LangProfile p;
        p.family = LangFamily::Diff;
        return p;
    }();

    static const LangProfile kLatex = [] {
        LangProfile p;
        p.family = LangFamily::Latex;
        p.percentLineComment = true;
        return p;
    }();

    static const LangProfile kGeneric = [] {
        LangProfile p;
        p.family = LangFamily::Generic;
        p.slashLineComment = true;
        p.hashLineComment = true;
        p.blockCommentSlashStar = true;
        p.keywords = {
            "class", "struct", "enum", "def", "fn", "func", "function", "const", "let", "var",
            "auto", "static", "public", "private", "protected", "void", "int", "float", "double",
            "bool", "string", "type", "interface", "namespace", "using", "new", "async"
        };
        p.controls = {
            "if", "else", "elif", "for", "while", "do", "switch", "case", "break", "continue",
            "return", "try", "catch", "throw", "finally", "import", "export", "from", "await", "yield", "match"
        };
        p.constants = {"true", "false", "null", "nullptr", "None", "nil", "undefined", "True", "False"};
        return p;
    }();

    if (lang == "text") return kPlain;
    if (lang == "cpp" || lang == "c") return kCpp;
    if (lang == "java" || lang == "csharp" || lang == "kotlin" || lang == "swift") return kJavaCs;
    if (lang == "python") return kPython;
    if (lang == "javascript" || lang == "typescript") return kJsTs;
    if (lang == "jsx" || lang == "tsx") return kJsxTsx;
    if (lang == "rust") return kRust;
    if (lang == "go") return kGo;
    if (lang == "json") return kJson;
    if (lang == "html" || lang == "xml") return kMarkup;
    if (lang == "css") return kCss;
    if (lang == "bash") return kBash;
    if (lang == "powershell") return kPowerShell;
    if (lang == "batch") return kBatch;
    if (lang == "sql") return kSql;
    if (lang == "yaml") return kYaml;
    if (lang == "toml") return kToml;
    if (lang == "ini") return kIni;
    if (lang == "cmake" || lang == "makefile" || lang == "dockerfile") return kCMake;
    if (lang == "diff") return kDiff;
    if (lang == "latex") return kLatex;
    if (lang == "mindmap" || lang == "markmap" || lang == "mermaid" || lang == "flowchart") {
        static const LangProfile kMindmap = [] {
            LangProfile p;
            p.family = LangFamily::Mindmap;
            return p;
        }();
        return kMindmap;
    }
    return kGeneric;
}

// ---------------------------------------------------------------------------
// 词法片段构建器与通用字面量（转义字符串、数值）扫描辅助
// ---------------------------------------------------------------------------

// 紧凑型 Token 收集器：自动合并类型相同且字节区间首尾相接的连续片段，减少渲染段数
class TokenBuilder {
public:
    void push(size_t start, size_t len, CodeToken tok) {
        if (len == 0) return;
        const uint32_t s = static_cast<uint32_t>(start);
        const uint32_t l = static_cast<uint32_t>(len);
        if (!spans_.empty()) {
            auto& back = spans_.back();
            if (back.token == tok && back.start + back.length == s) {
                back.length += l;
                return;
            }
        }
        spans_.push_back({s, l, tok});
    }

    std::vector<CodeTokenSpan> take() { return std::move(spans_); }

private:
    std::vector<CodeTokenSpan> spans_;
};

// Emits string literal content with VS Code Escape highlighting for \n, \uXXXX, etc.
// 细粒度输出字符串内容：拆分反斜杠转义（\xHH / \uXXXX / \u{...} / \U...）、JS/Shell ${...} 模板插值及 Python f-string {...}
void emitStringWithEscapes(
    TokenBuilder& out,
    std::string_view code,
    size_t start,
    size_t end,
    bool allowBackslashEscape,
    bool allowTemplateInterp,
    bool allowFormatBraces) {
    size_t seg = start;
    for (size_t i = start; i < end;) {
        if (allowBackslashEscape && code[i] == '\\' && i + 1 < end) {
            out.push(seg, i - seg, CodeToken::String);
            size_t escEnd = i + 2;
            const char next = code[i + 1];
            if (next == 'x' && i + 4 <= end && isHexDigit(code[i + 2]) && isHexDigit(code[i + 3])) {
                escEnd = i + 4;
            } else if (next == 'u') {
                if (i + 2 < end && code[i + 2] == '{') {
                    size_t close = code.find('}', i + 3);
                    if (close != std::string_view::npos && close < end) escEnd = close + 1;
                } else if (i + 6 <= end) {
                    bool ok = true;
                    for (size_t k = 2; k < 6; ++k) ok = ok && isHexDigit(code[i + k]);
                    if (ok) escEnd = i + 6;
                }
            } else if (next == 'U' && i + 10 <= end) {
                bool ok = true;
                for (size_t k = 2; k < 10; ++k) ok = ok && isHexDigit(code[i + k]);
                if (ok) escEnd = i + 10;
            }
            out.push(i, escEnd - i, CodeToken::Escape);
            i = escEnd;
            seg = i;
            continue;
        }
        if (allowTemplateInterp && code[i] == '$' && i + 1 < end && code[i + 1] == '{') {
            int depth = 1;
            size_t j = i + 2;
            while (j < end && depth > 0) {
                if (code[j] == '{') ++depth;
                else if (code[j] == '}') --depth;
                ++j;
            }
            if (depth == 0) {
                out.push(seg, i - seg, CodeToken::String);
                out.push(i, 2, CodeToken::Keyword);
                out.push(i + 2, j - i - 3, CodeToken::Variable);
                out.push(j - 1, 1, CodeToken::Keyword);
                i = j;
                seg = i;
                continue;
            }
        }
        if (allowFormatBraces && code[i] == '{') {
            if (i + 1 < end && code[i + 1] == '{') {
                out.push(seg, i - seg, CodeToken::String);
                out.push(i, 2, CodeToken::Escape);
                i += 2;
                seg = i;
                continue;
            }
            size_t close = code.find('}', i + 1);
            if (close != std::string_view::npos && close < end && close - i <= 48) {
                out.push(seg, i - seg, CodeToken::String);
                out.push(i, 1, CodeToken::Escape);
                if (close > i + 1) out.push(i + 1, close - i - 1, CodeToken::Variable);
                out.push(close, 1, CodeToken::Escape);
                i = close + 1;
                seg = i;
                continue;
            }
        }
        ++i;
    }
    if (seg < end) out.push(seg, end - seg, CodeToken::String);
}

// 扫描数值字面量：支持 0x/0b/0o 进制、下划线/单引号分隔符、小数、科学计数法及语言后缀或 CSS 单位
size_t scanNumber(std::string_view code, size_t pos, bool allowCssUnits) {
    const size_t n = code.size();
    size_t i = pos;
    if (code[i] == '0' && i + 1 < n && (code[i + 1] == 'x' || code[i + 1] == 'X')) {
        i += 2;
        while (i < n && (isHexDigit(code[i]) || code[i] == '_' || code[i] == '\'')) ++i;
    } else if (code[i] == '0' && i + 1 < n && (code[i + 1] == 'b' || code[i + 1] == 'B')) {
        i += 2;
        while (i < n && (code[i] == '0' || code[i] == '1' || code[i] == '_' || code[i] == '\'')) ++i;
    } else if (code[i] == '0' && i + 1 < n && (code[i + 1] == 'o' || code[i + 1] == 'O')) {
        i += 2;
        while (i < n && ((code[i] >= '0' && code[i] <= '7') || code[i] == '_' || code[i] == '\'')) ++i;
    } else {
        while (i < n && (isDigit(code[i]) || code[i] == '_' || code[i] == '\'')) ++i;
        if (i < n && code[i] == '.' && (i + 1 >= n || code[i + 1] != '.')) {
            ++i;
            while (i < n && (isDigit(code[i]) || code[i] == '_' || code[i] == '\'')) ++i;
        }
        if (i < n && (code[i] == 'e' || code[i] == 'E')) {
            size_t j = i + 1;
            if (j < n && (code[j] == '+' || code[j] == '-')) ++j;
            if (j < n && isDigit(code[j])) {
                i = j;
                while (i < n && (isDigit(code[i]) || code[i] == '_' || code[i] == '\'')) ++i;
            }
        }
    }
    if (allowCssUnits) {
        if (i < n && code[i] == '%') {
            ++i;
        } else {
            size_t u = i;
            while (u < n && isAlpha(code[u])) ++u;
            if (u > i && u - i <= 4) i = u;
        }
    } else {
        // Language numeric suffixes: u, l, ll, ull, f, d, i32, u64, f64, n, j
        size_t u = i;
        while (u < n && (isAlpha(code[u]) || isDigit(code[u]))) ++u;
        if (u > i && u - i <= 5) i = u;
    }
    return i;
}

// ---------------------------------------------------------------------------
// 专用语族分词器（Diff / LaTeX / Markup / CSS / YAML-TOML-INI）
// ---------------------------------------------------------------------------

// Diff/Patch 按行前缀分类（@@ 区块头、+++/--- 文件头、+/- 增删行）
void tokenizeDiff(std::string_view code, TokenBuilder& out) {
    const size_t n = code.size();
    for (size_t i = 0; i < n;) {
        size_t eol = code.find('\n', i);
        if (eol == std::string_view::npos) eol = n;
        else ++eol;
        const std::string_view line = code.substr(i, eol - i);
        CodeToken tok = CodeToken::Plain;
        if (line.rfind("@@", 0) == 0) tok = CodeToken::Control;
        else if (line.rfind("+++", 0) == 0 || line.rfind("---", 0) == 0 || line.rfind("diff ", 0) == 0 ||
                 line.rfind("index ", 0) == 0) tok = CodeToken::Keyword;
        else if (!line.empty() && line[0] == '+') tok = CodeToken::Comment;
        else if (!line.empty() && line[0] == '-') tok = CodeToken::String;
        out.push(i, eol - i, tok);
        i = eol;
    }
}

// LaTeX 源码分词：识别 % 注释、\begin/\end 环境名、结构/样式指令、普通 \命令、转义/换行符、
// 分组括号、数学运算符、纯数字字面量及 \text{...} 文本块（避免把 2x 误吃成带后缀数字）
void tokenizeLatex(std::string_view code, TokenBuilder& out) {
    static const std::unordered_set<std::string_view> kControlCmds = {
        "begin", "end",
        "left", "right", "middle",
        "big", "Big", "bigg", "Bigg",
        "bigl", "bigr", "Bigl", "Bigr",
        "biggl", "biggr", "Biggl", "Biggr",
        "displaystyle", "textstyle", "scriptstyle", "scriptscriptstyle",
        "limits", "nolimits",
        "text", "textrm", "textbf", "textit", "texttt", "mbox",
        "mathrm", "mathbf", "mathit", "mathsf", "mathtt",
        "mathbb", "mathcal", "mathscr", "mathfrak", "boldsymbol", "bm", "rm", "bf",
        "operatorname", "operatorname*", "phantom",
        "color", "textcolor",
        "tag", "tag*", "label", "nonumber", "notag", "hline", "hdashline",
        "documentclass", "usepackage", "newcommand", "renewcommand",
        "section", "subsection", "subsubsection", "DeclareMathOperator"
    };
    static const std::unordered_set<std::string_view> kStarredCmds = {
        "operatorname", "hspace", "vspace", "tag",
        "section", "subsection", "subsubsection",
        "newcommand", "renewcommand", "DeclareMathOperator"
    };
    static const std::unordered_set<std::string_view> kRawTextCmds = {
        "text", "textrm", "textbf", "textit", "texttt", "mbox"
    };

    const size_t n = code.size();
    for (size_t i = 0; i < n;) {
        const char c = code[i];
        if (c == '%') {
            size_t eol = code.find('\n', i);
            if (eol == std::string_view::npos) eol = n;
            out.push(i, eol - i, CodeToken::Comment);
            i = eol;
            continue;
        }
        if (c == '\\') {
            if (i + 1 < n && isAlpha(code[i + 1])) {
                size_t j = i + 2;
                while (j < n && isAlpha(code[j])) ++j;
                const std::string_view baseCmd = code.substr(i + 1, j - i - 1);
                if (j < n && code[j] == '*' && kStarredCmds.find(baseCmd) != kStarredCmds.end()) {
                    ++j;
                }
                const std::string_view cmd = code.substr(i + 1, j - i - 1);
                const bool isCtrl = kControlCmds.find(cmd) != kControlCmds.end();
                out.push(i, j - i, isCtrl ? CodeToken::Control : CodeToken::Keyword);
                i = j;

                // Highlight `{envName}` after \begin / \end and `{colorName}` after \color / \textcolor as Type
                if (cmd == "begin" || cmd == "end" || cmd == "color" || cmd == "textcolor") {
                    size_t ws = i;
                    while (ws < n && (code[ws] == ' ' || code[ws] == '\t')) ++ws;
                    if (ws < n && code[ws] == '{') {
                        if (ws > i) out.push(i, ws - i, CodeToken::Plain);
                        out.push(ws, 1, CodeToken::Function);
                        size_t nameStart = ws + 1;
                        size_t nameEnd = nameStart;
                        while (nameEnd < n && code[nameEnd] != '}' && code[nameEnd] != '\n' && code[nameEnd] != '{') {
                            ++nameEnd;
                        }
                        if (nameEnd > nameStart) {
                            out.push(nameStart, nameEnd - nameStart, CodeToken::Type);
                        }
                        if (nameEnd < n && code[nameEnd] == '}') {
                            out.push(nameEnd, 1, CodeToken::Function);
                            i = nameEnd + 1;
                        } else {
                            i = nameEnd;
                        }
                    }
                    continue;
                }

                // Keep literal prose inside \text{...} / \textrm{...} / \mbox{...} cleanly Plain
                if (kRawTextCmds.find(cmd) != kRawTextCmds.end()) {
                    size_t ws = i;
                    while (ws < n && (code[ws] == ' ' || code[ws] == '\t')) ++ws;
                    if (ws < n && code[ws] == '{') {
                        if (ws > i) out.push(i, ws - i, CodeToken::Plain);
                        out.push(ws, 1, CodeToken::Function);
                        size_t k = ws + 1;
                        int braceDepth = 1;
                        size_t segStart = k;
                        while (k < n && braceDepth > 0) {
                            if (code[k] == '\\' && k + 1 < n) {
                                if (k > segStart) out.push(segStart, k - segStart, CodeToken::Plain);
                                out.push(k, 2, CodeToken::Escape);
                                k += 2;
                                segStart = k;
                                continue;
                            }
                            if (code[k] == '{') {
                                ++braceDepth;
                                ++k;
                            } else if (code[k] == '}') {
                                --braceDepth;
                                if (braceDepth == 0) {
                                    if (k > segStart) out.push(segStart, k - segStart, CodeToken::Plain);
                                    out.push(k, 1, CodeToken::Function);
                                    ++k;
                                    break;
                                }
                                ++k;
                            } else {
                                ++k;
                            }
                        }
                        if (braceDepth > 0 && k > segStart) {
                            out.push(segStart, k - segStart, CodeToken::Plain);
                        }
                        i = k;
                    }
                    continue;
                }
                continue;
            }
            if (i + 1 < n) {
                out.push(i, 2, CodeToken::Escape);
                i += 2;
                continue;
            }
            out.push(i, 1, CodeToken::Escape);
            ++i;
            continue;
        }
        if (c == '$' || c == '&' || c == '^' || c == '_' ||
            c == '=' || c == '+' || c == '-' || c == '*' || c == '/' ||
            c == '<' || c == '>' || c == '|' || c == '!' || c == '\'') {
            out.push(i, 1, CodeToken::Operator);
            ++i;
            continue;
        }
        if (c == '{' || c == '}' || c == '[' || c == ']' || c == '(' || c == ')') {
            out.push(i, 1, CodeToken::Function);
            ++i;
            continue;
        }
        if (isDigit(c)) {
            size_t j = i + 1;
            while (j < n && isDigit(code[j])) ++j;
            if (j + 1 < n && code[j] == '.' && isDigit(code[j + 1])) {
                ++j;
                while (j < n && isDigit(code[j])) ++j;
            }
            out.push(i, j - i, CodeToken::Number);
            i = j;
            continue;
        }
        out.push(i, 1, CodeToken::Plain);
        ++i;
    }
}

// HTML/XML/SVG 分词：识别注释、CDATA、开闭标签名、属性名/属性值与 &entity; 实体
void tokenizeMarkup(std::string_view code, TokenBuilder& out) {
    const size_t n = code.size();
    for (size_t i = 0; i < n;) {
        if (code.compare(i, 4, "<!--") == 0) {
            size_t end = code.find("-->", i + 4);
            end = (end == std::string_view::npos) ? n : end + 3;
            out.push(i, end - i, CodeToken::Comment);
            i = end;
            continue;
        }
        if (code.compare(i, 9, "<![CDATA[") == 0) {
            size_t end = code.find("]]>", i + 9);
            end = (end == std::string_view::npos) ? n : end + 3;
            out.push(i, end - i, CodeToken::String);
            i = end;
            continue;
        }
        if (code[i] == '<' && i + 1 < n &&
            (isAlpha(code[i + 1]) || code[i + 1] == '/' || code[i + 1] == '!' || code[i + 1] == '?')) {
            size_t j = i + 1;
            if (code[j] == '/' || code[j] == '!' || code[j] == '?') ++j;
            out.push(i, j - i, CodeToken::Operator);
            const size_t tagStart = j;
            while (j < n && (isIdentChar(code[j]) || code[j] == '-' || code[j] == ':')) ++j;
            if (j > tagStart) out.push(tagStart, j - tagStart, CodeToken::Tag);

            // Scan tag attributes until '>'
            while (j < n) {
                if (code[j] == '>') {
                    out.push(j, 1, CodeToken::Operator);
                    ++j;
                    break;
                }
                if ((code[j] == '/' || code[j] == '?') && j + 1 < n && code[j + 1] == '>') {
                    out.push(j, 2, CodeToken::Operator);
                    j += 2;
                    break;
                }
                if (code[j] == '"' || code[j] == '\'') {
                    const char q = code[j];
                    size_t k = j + 1;
                    while (k < n && code[k] != q) ++k;
                    if (k < n) ++k;
                    out.push(j, k - j, CodeToken::String);
                    j = k;
                    continue;
                }
                if (isIdentStart(code[j])) {
                    size_t k = j + 1;
                    while (k < n && (isIdentChar(code[k]) || code[k] == '-' || code[k] == ':')) ++k;
                    out.push(j, k - j, CodeToken::Attribute);
                    j = k;
                    continue;
                }
                if (code[j] == '=') {
                    out.push(j, 1, CodeToken::Operator);
                    ++j;
                    continue;
                }
                out.push(j, 1, CodeToken::Plain);
                ++j;
            }
            i = j;
            continue;
        }
        if (code[i] == '&') {
            size_t semi = i + 1;
            while (semi < n && semi - i < 16 && (isAlpha(code[semi]) || isDigit(code[semi]) || code[semi] == '#')) ++semi;
            if (semi < n && code[semi] == ';') {
                out.push(i, semi - i + 1, CodeToken::Constant);
                i = semi + 1;
                continue;
            }
        }
        out.push(i, 1, CodeToken::Plain);
        ++i;
    }
}

// CSS/SCSS/Less 分词：通过 braceDepth 区分声明块外的选择器（Tag/伪类）与块内的属性/色值/自定义变量
void tokenizeCss(std::string_view code, TokenBuilder& out) {
    const size_t n = code.size();
    int braceDepth = 0;
    for (size_t i = 0; i < n;) {
        const char c = code[i];
        if (c == '/' && i + 1 < n && code[i + 1] == '*') {
            size_t end = code.find("*/", i + 2);
            end = (end == std::string_view::npos) ? n : end + 2;
            out.push(i, end - i, CodeToken::Comment);
            i = end;
            continue;
        }
        if (c == '/' && i + 1 < n && code[i + 1] == '/') {
            size_t end = code.find('\n', i + 2);
            if (end == std::string_view::npos) end = n;
            out.push(i, end - i, CodeToken::Comment);
            i = end;
            continue;
        }
        if (c == '"' || c == '\'') {
            const char q = c;
            size_t j = i + 1;
            while (j < n && code[j] != q) {
                if (code[j] == '\\' && j + 1 < n) j += 2;
                else ++j;
            }
            if (j < n) ++j;
            emitStringWithEscapes(out, code, i, j, true, false, false);
            i = j;
            continue;
        }
        if (c == '{') {
            ++braceDepth;
            out.push(i, 1, CodeToken::Operator);
            ++i;
            continue;
        }
        if (c == '}') {
            if (braceDepth > 0) --braceDepth;
            out.push(i, 1, CodeToken::Operator);
            ++i;
            continue;
        }
        if (c == '@') {
            size_t j = i + 1;
            while (j < n && (isIdentChar(code[j]) || code[j] == '-')) ++j;
            out.push(i, j - i, CodeToken::Control);
            i = j;
            continue;
        }
        if (c == '!') {
            size_t j = i + 1;
            while (j < n && isAlpha(code[j])) ++j;
            out.push(i, j - i, CodeToken::Keyword);
            i = j;
            continue;
        }
        if (c == '#' && i + 1 < n && isHexDigit(code[i + 1]) && braceDepth > 0) {
            size_t j = i + 1;
            while (j < n && isHexDigit(code[j])) ++j;
            out.push(i, j - i, CodeToken::Constant);
            i = j;
            continue;
        }
        if (isDigit(c) || (c == '.' && i + 1 < n && isDigit(code[i + 1]))) {
            size_t j = scanNumber(code, i, true);
            out.push(i, j - i, CodeToken::Number);
            i = j;
            continue;
        }
        if (c == '.' || c == '#' || c == ':') {
            if (braceDepth == 0 && i + 1 < n && (isIdentStart(code[i + 1]) || code[i + 1] == '-' || code[i + 1] == ':')) {
                size_t j = i + 1;
                while (j < n && (isIdentChar(code[j]) || code[j] == '-' || code[j] == ':')) ++j;
                out.push(i, j - i, c == ':' ? CodeToken::Function : CodeToken::Tag);
                i = j;
                continue;
            }
        }
        if (c == '-' && i + 1 < n && code[i + 1] == '-') {
            size_t j = i + 2;
            while (j < n && (isIdentChar(code[j]) || code[j] == '-')) ++j;
            out.push(i, j - i, CodeToken::Variable);
            i = j;
            continue;
        }
        if (isIdentStart(c) || (c == '-' && i + 1 < n && isAlpha(code[i + 1]))) {
            size_t j = i + 1;
            while (j < n && (isIdentChar(code[j]) || code[j] == '-')) ++j;
            size_t k = j;
            while (k < n && (code[k] == ' ' || code[k] == '\t')) ++k;
            if (k < n && code[k] == '(') {
                out.push(i, j - i, CodeToken::Function);
            } else if (braceDepth > 0 && k < n && code[k] == ':') {
                out.push(i, j - i, CodeToken::Attribute);
            } else if (braceDepth == 0) {
                out.push(i, j - i, CodeToken::Tag);
            } else {
                out.push(i, j - i, CodeToken::String);
            }
            i = j;
            continue;
        }
        if (std::strchr(":;,>+~*=", c)) {
            out.push(i, 1, CodeToken::Operator);
            ++i;
            continue;
        }
        out.push(i, 1, CodeToken::Plain);
        ++i;
    }
}

// YAML / TOML / INI 逐行分词：识别节头 [section]、文档分隔线、列表短横线、键值分隔符及值侧标量
void tokenizeYamlTomlIni(std::string_view code, const LangProfile& profile, TokenBuilder& out) {
    const size_t n = code.size();
    for (size_t lineStart = 0; lineStart < n;) {
        size_t lineEnd = code.find('\n', lineStart);
        const bool hasNl = (lineEnd != std::string_view::npos);
        if (!hasNl) lineEnd = n;

        size_t i = lineStart;
        while (i < lineEnd && (code[i] == ' ' || code[i] == '\t')) {
            out.push(i, 1, CodeToken::Plain);
            ++i;
        }
        if (i < lineEnd) {
            if ((profile.hashLineComment && code[i] == '#') || (profile.semiLineComment && code[i] == ';')) {
                out.push(i, lineEnd - i, CodeToken::Comment);
                i = lineEnd;
            } else if ((profile.isIni || profile.isToml) && code[i] == '[') {
                size_t close = code.find(']', i + 1);
                if (close != std::string_view::npos && close < lineEnd) {
                    if (close + 1 < lineEnd && code[close + 1] == ']') ++close;
                    out.push(i, close - i + 1, CodeToken::Tag);
                    i = close + 1;
                }
            } else if (profile.isYaml &&
                       (code.compare(i, 3, "---") == 0 || code.compare(i, 3, "...") == 0) &&
                       (i + 3 == lineEnd || code[i + 3] == ' ' || code[i + 3] == '\r')) {
                out.push(i, 3, CodeToken::Control);
                i += 3;
            } else {
                if (profile.isYaml && code[i] == '-' && (i + 1 == lineEnd || code[i + 1] == ' ')) {
                    out.push(i, 1, CodeToken::Operator);
                    ++i;
                    while (i < lineEnd && code[i] == ' ') {
                        out.push(i, 1, CodeToken::Plain);
                        ++i;
                    }
                }
                // Detect key before ':' (YAML) or '=' (TOML/INI)
                const char sep = profile.isYaml ? ':' : '=';
                size_t sepPos = std::string_view::npos;
                bool inQ = false;
                char qCh = 0;
                for (size_t k = i; k < lineEnd; ++k) {
                    if (inQ) {
                        if (code[k] == '\\' && k + 1 < lineEnd) { ++k; continue; }
                        if (code[k] == qCh) inQ = false;
                        continue;
                    }
                    if (code[k] == '"' || code[k] == '\'') { inQ = true; qCh = code[k]; continue; }
                    if (code[k] == '#' && (k == i || code[k - 1] == ' ')) break;
                    if (code[k] == sep && (!profile.isYaml || k + 1 == lineEnd || code[k + 1] == ' ' || code[k + 1] == '\r')) {
                        sepPos = k;
                        break;
                    }
                }
                if (sepPos != std::string_view::npos && sepPos > i) {
                    out.push(i, sepPos - i, CodeToken::Attribute);
                    out.push(sepPos, 1, CodeToken::Operator);
                    i = sepPos + 1;
                }
            }
        }

        // Tokenize value remainder on line
        while (i < lineEnd) {
            const char c = code[i];
            if ((profile.hashLineComment && c == '#' && (i == lineStart || code[i - 1] == ' ' || code[i - 1] == '\t')) ||
                (profile.semiLineComment && c == ';')) {
                out.push(i, lineEnd - i, CodeToken::Comment);
                i = lineEnd;
                break;
            }
            if (c == '"' || c == '\'') {
                const char q = c;
                size_t j = i + 1;
                while (j < lineEnd && code[j] != q) {
                    if (code[j] == '\\' && q == '"' && j + 1 < lineEnd) j += 2;
                    else ++j;
                }
                if (j < lineEnd) ++j;
                emitStringWithEscapes(out, code, i, j, q == '"', false, false);
                i = j;
                continue;
            }
            if (isDigit(c) || ((c == '-' || c == '+') && i + 1 < lineEnd && isDigit(code[i + 1]))) {
                size_t j = (c == '-' || c == '+') ? scanNumber(code, i + 1, false) : scanNumber(code, i, false);
                if (j > lineEnd) j = lineEnd;
                out.push(i, j - i, CodeToken::Number);
                i = j;
                continue;
            }
            if (isIdentStart(c)) {
                size_t j = i + 1;
                while (j < lineEnd && (isIdentChar(code[j]) || code[j] == '-' || code[j] == '.')) ++j;
                const std::string_view w = code.substr(i, j - i);
                if (lookupWord(profile.constants, w, false)) {
                    out.push(i, j - i, CodeToken::Constant);
                } else {
                    out.push(i, j - i, CodeToken::String);
                }
                i = j;
                continue;
            }
            if (std::strchr("[]{},:=", c)) {
                out.push(i, 1, CodeToken::Operator);
                ++i;
                continue;
            }
            out.push(i, 1, CodeToken::Plain);
            ++i;
        }

        if (hasNl) {
            out.push(lineEnd, 1, CodeToken::Plain);
            lineStart = lineEnd + 1;
        } else {
            break;
        }
    }
}

// ---------------------------------------------------------------------------
// 通用编程语言词法状态机与图表 DSL 分词器
// ---------------------------------------------------------------------------

// 通用编程语族单遍词法状态机：
// 维护行首状态、成员访问（./->）、类型/函数声明后继上下文及正则字面量允许标志，
// 统一覆盖 C/C++、Java/C#、Python、JS/TS/JSX、Rust、Go、JSON、Shell/PowerShell/Batch、SQL、CMake 等语言。
void tokenizeGeneral(std::string_view code, const LangProfile& profile, TokenBuilder& out) {
    const size_t n = code.size();
    bool atLineStart = true;
    bool prevWasDotOrArrow = false;
    bool prevWasTypeDecl = false;
    bool prevWasFuncDecl = false;
    bool regexCanFollow = true;

    for (size_t i = 0; i < n;) {
        const char c = code[i];

        if (c == '\n') {
            out.push(i, 1, CodeToken::Plain);
            ++i;
            atLineStart = true;
            regexCanFollow = true;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r') {
            out.push(i, 1, CodeToken::Plain);
            ++i;
            continue;
        }

        // Batch REM / :: comments
        if (profile.isBatch && atLineStart) {
            if (c == ':' && i + 1 < n && code[i + 1] == ':') {
                size_t eol = code.find('\n', i);
                if (eol == std::string_view::npos) eol = n;
                out.push(i, eol - i, CodeToken::Comment);
                i = eol;
                continue;
            }
            if (i + 3 <= n && asciiLower(code[i]) == 'r' && asciiLower(code[i + 1]) == 'e' &&
                asciiLower(code[i + 2]) == 'm' && (i + 3 == n || code[i + 3] == ' ' || code[i + 3] == '\t' || code[i + 3] == '\r' || code[i + 3] == '\n')) {
                size_t eol = code.find('\n', i);
                if (eol == std::string_view::npos) eol = n;
                out.push(i, eol - i, CodeToken::Comment);
                i = eol;
                continue;
            }
        }

        // Block comments /* ... */ (also PowerShell <# ... #>)
        if (profile.blockCommentSlashStar && c == '/' && i + 1 < n && code[i + 1] == '*') {
            size_t end = code.find("*/", i + 2);
            end = (end == std::string_view::npos) ? n : end + 2;
            out.push(i, end - i, CodeToken::Comment);
            i = end;
            atLineStart = false;
            continue;
        }
        if (profile.isPowerShell && c == '<' && i + 1 < n && code[i + 1] == '#') {
            size_t end = code.find("#>", i + 2);
            end = (end == std::string_view::npos) ? n : end + 2;
            out.push(i, end - i, CodeToken::Comment);
            i = end;
            atLineStart = false;
            continue;
        }

        // Line comments
        if ((profile.slashLineComment && c == '/' && i + 1 < n && code[i + 1] == '/') ||
            (profile.hashLineComment && c == '#') ||
            (profile.dashLineComment && c == '-' && i + 1 < n && code[i + 1] == '-') ||
            (profile.semiLineComment && c == ';') ||
            (profile.percentLineComment && c == '%')) {
            size_t eol = code.find('\n', i);
            if (eol == std::string_view::npos) eol = n;
            out.push(i, eol - i, CodeToken::Comment);
            i = eol;
            continue;
        }

        // Rust attributes #[...] or #![...]
        if (profile.family == LangFamily::Rust && c == '#' && i + 1 < n &&
            (code[i + 1] == '[' || (code[i + 1] == '!' && i + 2 < n && code[i + 2] == '['))) {
            size_t j = i + (code[i + 1] == '!' ? 3 : 2);
            int depth = 1;
            while (j < n && depth > 0) {
                if (code[j] == '[') ++depth;
                else if (code[j] == ']') --depth;
                ++j;
            }
            out.push(i, j - i, CodeToken::Preprocessor);
            i = j;
            atLineStart = false;
            continue;
        }

        // C/C++/C# preprocessor directives (#include, #define, #pragma, etc.)
        if (profile.preprocessorHash && c == '#' && atLineStart) {
            size_t j = i + 1;
            while (j < n && (code[j] == ' ' || code[j] == '\t')) ++j;
            const size_t dirStart = j;
            while (j < n && isIdentChar(code[j])) ++j;
            const std::string_view dir = code.substr(dirStart, j - dirStart);
            out.push(i, j - i, CodeToken::Preprocessor);
            i = j;
            atLineStart = false;
            if (dir == "include" || dir == "import") {
                while (i < n && (code[i] == ' ' || code[i] == '\t')) {
                    out.push(i, 1, CodeToken::Plain);
                    ++i;
                }
                if (i < n && code[i] == '<') {
                    size_t gt = code.find('>', i + 1);
                    size_t eol = code.find('\n', i + 1);
                    if (gt != std::string_view::npos && (eol == std::string_view::npos || gt < eol)) {
                        out.push(i, gt - i + 1, CodeToken::String);
                        i = gt + 1;
                    }
                }
            }
            continue;
        }

        // Decorators / Annotations (@decorator, @Override)
        if (profile.decoratorAt && c == '@' && i + 1 < n && isIdentStart(code[i + 1])) {
            size_t j = i + 2;
            while (j < n && (isIdentChar(code[j]) || code[j] == '.')) ++j;
            out.push(i, j - i, CodeToken::Preprocessor);
            i = j;
            atLineStart = false;
            continue;
        }

        // C++ raw string literals R"delim(...)delim"
        if (profile.cppRawString && c == 'R' && i + 1 < n && code[i + 1] == '"') {
            size_t lparen = code.find('(', i + 2);
            if (lparen != std::string_view::npos && lparen - (i + 2) <= 16) {
                std::string closeSeq = ")";
                closeSeq.append(code.substr(i + 2, lparen - (i + 2)));
                closeSeq.push_back('"');
                size_t closePos = code.find(closeSeq, lparen + 1);
                size_t end = (closePos == std::string_view::npos) ? n : closePos + closeSeq.size();
                out.push(i, end - i, CodeToken::String);
                i = end;
                atLineStart = false;
                regexCanFollow = false;
                continue;
            }
        }

        // Python string prefixes (r"...", f"...", b"...", u"...", fr"...")
        if (profile.family == LangFamily::Python &&
            (c == 'r' || c == 'R' || c == 'f' || c == 'F' || c == 'b' || c == 'B' || c == 'u' || c == 'U')) {
            size_t pfxEnd = i + 1;
            if (pfxEnd < n && (code[pfxEnd] == 'r' || code[pfxEnd] == 'R' || code[pfxEnd] == 'f' || code[pfxEnd] == 'F' || code[pfxEnd] == 'b' || code[pfxEnd] == 'B')) {
                ++pfxEnd;
            }
            if (pfxEnd < n && (code[pfxEnd] == '"' || code[pfxEnd] == '\'')) {
                const bool isRaw = code.substr(i, pfxEnd - i).find_first_of("rR") != std::string_view::npos;
                const bool isFmt = code.substr(i, pfxEnd - i).find_first_of("fF") != std::string_view::npos;
                const char q = code[pfxEnd];
                const bool isTriple = (pfxEnd + 2 < n && code[pfxEnd + 1] == q && code[pfxEnd + 2] == q);
                out.push(i, pfxEnd - i, CodeToken::Keyword);
                size_t j = pfxEnd + (isTriple ? 3 : 1);
                if (isTriple) {
                    while (j < n) {
                        if (!isRaw && code[j] == '\\' && j + 1 < n) { j += 2; continue; }
                        if (j + 2 < n && code[j] == q && code[j + 1] == q && code[j + 2] == q) {
                            j += 3;
                            break;
                        }
                        ++j;
                    }
                } else {
                    while (j < n && code[j] != '\n') {
                        if (!isRaw && code[j] == '\\' && j + 1 < n) { j += 2; continue; }
                        if (code[j] == q) { ++j; break; }
                        ++j;
                    }
                }
                emitStringWithEscapes(out, code, pfxEnd, j, !isRaw, false, isFmt);
                i = j;
                atLineStart = false;
                regexCanFollow = false;
                continue;
            }
        }

        // Triple-quoted strings (Python)
        if (profile.tripleQuoteString && (c == '"' || c == '\'') &&
            i + 2 < n && code[i + 1] == c && code[i + 2] == c) {
            size_t j = i + 3;
            while (j < n) {
                if (code[j] == '\\' && j + 1 < n) { j += 2; continue; }
                if (j + 2 < n && code[j] == c && code[j + 1] == c && code[j + 2] == c) {
                    j += 3;
                    break;
                }
                ++j;
            }
            emitStringWithEscapes(out, code, i, j, true, false, false);
            i = j;
            atLineStart = false;
            regexCanFollow = false;
            continue;
        }

        // Backtick strings / template literals
        if (profile.backtickString && c == '`') {
            size_t j = i + 1;
            while (j < n && code[j] != '`') {
                if (code[j] == '\\' && profile.family != LangFamily::Go && j + 1 < n) j += 2;
                else ++j;
            }
            if (j < n) ++j;
            const bool interp = (profile.family == LangFamily::JsTs);
            emitStringWithEscapes(out, code, i, j, profile.family != LangFamily::Go, interp, false);
            i = j;
            atLineStart = false;
            regexCanFollow = false;
            continue;
        }

        // Double/single-quoted strings (note: Rust lifetimes like 'a shouldn't swallow strings!)
        if (c == '"' || (c == '\'' && profile.singleQuoteString)) {
            if (c == '\'' && profile.family == LangFamily::Rust) {
                // Check if it's a Rust lifetime ('a, 'static) vs char literal ('x', '\n')
                if (i + 1 < n && isIdentStart(code[i + 1]) &&
                    (i + 2 >= n || code[i + 2] != '\'')) {
                    size_t j = i + 2;
                    while (j < n && isIdentChar(code[j])) ++j;
                    out.push(i, j - i, CodeToken::Type);
                    i = j;
                    atLineStart = false;
                    regexCanFollow = false;
                    continue;
                }
            }
            const char q = c;
            size_t j = i + 1;
            const bool allowMultiline = (profile.family == LangFamily::Shell || profile.family == LangFamily::Sql);
            while (j < n && (allowMultiline || code[j] != '\n')) {
                if (code[j] == '\\' && !(profile.family == LangFamily::Sql) && j + 1 < n) {
                    j += 2;
                    continue;
                }
                if (code[j] == q) {
                    if (profile.family == LangFamily::Sql && j + 1 < n && code[j + 1] == q) {
                        j += 2;
                        continue;
                    }
                    ++j;
                    break;
                }
                ++j;
            }

            // JSON property keys: `"key" :`
            if (profile.family == LangFamily::Json && q == '"') {
                size_t k = j;
                while (k < n && (code[k] == ' ' || code[k] == '\t' || code[k] == '\r' || code[k] == '\n')) ++k;
                if (k < n && code[k] == ':') {
                    out.push(i, j - i, CodeToken::Attribute);
                    i = j;
                    atLineStart = false;
                    regexCanFollow = false;
                    continue;
                }
            }

            emitStringWithEscapes(out, code, i, j, profile.family != LangFamily::Sql && !profile.isBatch,
                profile.family == LangFamily::Shell && q == '"', false);
            i = j;
            atLineStart = false;
            regexCanFollow = false;
            continue;
        }

        // JS/TS regex literal `/pattern/flags`
        if (profile.regexSlash && regexCanFollow && c == '/' && i + 1 < n && code[i + 1] != '/' && code[i + 1] != '*') {
            size_t j = i + 1;
            bool inBracket = false;
            bool closed = false;
            while (j < n && code[j] != '\n') {
                if (code[j] == '\\' && j + 1 < n) { j += 2; continue; }
                if (code[j] == '[') inBracket = true;
                else if (code[j] == ']') inBracket = false;
                else if (code[j] == '/' && !inBracket) { closed = true; ++j; break; }
                ++j;
            }
            if (closed) {
                while (j < n && isAlpha(code[j])) ++j;
                out.push(i, j - i, CodeToken::Regex);
                i = j;
                atLineStart = false;
                regexCanFollow = false;
                continue;
            }
        }

        // Shell / CMake / PowerShell variables ($var, ${var}, $1, %VAR%)
        if (profile.dollarVariables && c == '$') {
            if (i + 1 < n && code[i + 1] == '{') {
                size_t close = code.find('}', i + 2);
                if (close != std::string_view::npos && close - i <= 64) {
                    out.push(i, close - i + 1, CodeToken::Variable);
                    i = close + 1;
                    atLineStart = false;
                    continue;
                }
            } else if (i + 1 < n && (isIdentStart(code[i + 1]) || isDigit(code[i + 1]) ||
                       std::strchr("?*@#$-!", code[i + 1]))) {
                size_t j = i + 2;
                if (isIdentStart(code[i + 1])) {
                    while (j < n && (isIdentChar(code[j]) || (profile.isPowerShell && code[j] == ':'))) ++j;
                }
                const std::string_view var = code.substr(i, j - i);
                out.push(i, j - i, lookupWord(profile.constants, var, profile.caseInsensitive)
                    ? CodeToken::Constant : CodeToken::Variable);
                i = j;
                atLineStart = false;
                continue;
            }
        }
        if (profile.isBatch && c == '%') {
            size_t close = code.find('%', i + 1);
            size_t eol = code.find('\n', i + 1);
            if (close != std::string_view::npos && (eol == std::string_view::npos || close < eol) && close > i + 1) {
                out.push(i, close - i + 1, CodeToken::Variable);
                i = close + 1;
                atLineStart = false;
                continue;
            }
        }

        // Shell CLI flags (--flag, -f)
        if (profile.family == LangFamily::Shell && c == '-' && i + 1 < n &&
            (isAlpha(code[i + 1]) || code[i + 1] == '-') &&
            (i == 0 || code[i - 1] == ' ' || code[i - 1] == '\t')) {
            size_t j = i + 1;
            while (j < n && (isIdentChar(code[j]) || code[j] == '-')) ++j;
            out.push(i, j - i, CodeToken::Attribute);
            i = j;
            atLineStart = false;
            continue;
        }

        // JSX tag opener (<Component or <div>)
        if (profile.isJsx && c == '<' && i + 1 < n && (isAlpha(code[i + 1]) || code[i + 1] == '/')) {
            size_t j = i + 1;
            if (code[j] == '/') ++j;
            if (j < n && isAlpha(code[j])) {
                size_t tagEnd = j + 1;
                while (tagEnd < n && (isIdentChar(code[tagEnd]) || code[tagEnd] == '-' || code[tagEnd] == '.')) ++tagEnd;
                const bool looksTag = (tagEnd < n && (code[tagEnd] == '>' || code[tagEnd] == '/' ||
                    code[tagEnd] == ' ' || code[tagEnd] == '\t' || code[tagEnd] == '\n'));
                if (looksTag) {
                    out.push(i, j - i, CodeToken::Operator);
                    const std::string_view tag = code.substr(j, tagEnd - j);
                    out.push(j, tagEnd - j, isPascalCaseType(tag) ? CodeToken::Type : CodeToken::Tag);
                    i = tagEnd;
                    atLineStart = false;
                    regexCanFollow = false;
                    continue;
                }
            }
        }

        // Numbers
        if (isDigit(c) || (c == '.' && i + 1 < n && isDigit(code[i + 1]))) {
            size_t j = scanNumber(code, i, false);
            out.push(i, j - i, CodeToken::Number);
            i = j;
            atLineStart = false;
            prevWasDotOrArrow = false;
            prevWasTypeDecl = false;
            prevWasFuncDecl = false;
            regexCanFollow = false;
            continue;
        }

        // Identifiers, keywords, types, functions, constants
        if (isIdentStart(c)) {
            size_t j = i + 1;
            while (j < n && (isIdentChar(code[j]) || (profile.isPowerShell && code[j] == '-'))) ++j;
            const std::string_view word = code.substr(i, j - i);

            // Lookahead past spaces for '(' or '::' or '!' (Rust macro)
            size_t k = j;
            while (k < n && (code[k] == ' ' || code[k] == '\t')) ++k;
            const bool followedByParen = (k < n && code[k] == '(');
            const bool followedByScope = (j + 1 < n && code[j] == ':' && code[j + 1] == ':');
            const bool isRustMacro = (profile.family == LangFamily::Rust && j < n && code[j] == '!');

            // 按优先级与上下文启发式归类标识符：
            // Rust 宏 -> 控制流/关键字/常量/内置类型 -> 声明后继或函数调用 -> 作用域/大驼峰/_t 类型 -> 全大写常量 -> 变量
            CodeToken tok = CodeToken::Plain;
            if (isRustMacro) {
                tok = CodeToken::Function;
                ++j;
            } else if (lookupWord(profile.controls, word, profile.caseInsensitive)) {
                tok = CodeToken::Control;
            } else if (lookupWord(profile.keywords, word, profile.caseInsensitive)) {
                tok = CodeToken::Keyword;
            } else if (lookupWord(profile.constants, word, profile.caseInsensitive)) {
                tok = CodeToken::Constant;
            } else if (lookupWord(profile.types, word, profile.caseInsensitive)) {
                tok = CodeToken::Type;
            } else if (prevWasTypeDecl) {
                tok = CodeToken::Type;
            } else if (prevWasFuncDecl || followedByParen) {
                tok = CodeToken::Function;
            } else if (followedByScope || isPascalCaseType(word) || endsWith(word, "_t")) {
                tok = CodeToken::Type;
            } else if (isAllCapsConstant(word)) {
                tok = CodeToken::Constant;
            } else if (prevWasDotOrArrow) {
                tok = CodeToken::Variable;
            } else if (profile.isPowerShell && word.find('-') != std::string_view::npos) {
                tok = CodeToken::Function; // PowerShell Verb-Noun cmdlets
            } else {
                tok = CodeToken::Variable;
            }

            out.push(i, j - i, tok);
            prevWasDotOrArrow = false;
            prevWasTypeDecl = (word == "class" || word == "struct" || word == "enum" || word == "interface" ||
                               word == "trait" || word == "type" || word == "namespace" || word == "typename");
            prevWasFuncDecl = (word == "def" || word == "fn" || word == "func" || word == "function");
            regexCanFollow = (tok == CodeToken::Control || tok == CodeToken::Keyword);
            i = j;
            atLineStart = false;
            continue;
        }

        // Operators and punctuation
        atLineStart = false;
        if (c == '.' || (c == '-' && i + 1 < n && code[i + 1] == '>')) {
            const size_t len = (c == '-') ? 2 : 1;
            out.push(i, len, CodeToken::Operator);
            i += len;
            prevWasDotOrArrow = true;
            prevWasTypeDecl = false;
            prevWasFuncDecl = false;
            regexCanFollow = false;
            continue;
        }
        if (c == ':' && i + 1 < n && code[i + 1] == ':') {
            out.push(i, 2, CodeToken::Operator);
            i += 2;
            prevWasDotOrArrow = false;
            regexCanFollow = false;
            continue;
        }
        if (std::strchr("+-*/%=<>!&|^~?:;,()[]{}", c)) {
            out.push(i, 1, CodeToken::Operator);
            regexCanFollow = (std::strchr("([{=,:;!&|?+-*~^<>%", c) != nullptr);
            prevWasDotOrArrow = false;
            if (c != '<' && c != ',' && c != ':') {
                prevWasTypeDecl = false;
                prevWasFuncDecl = false;
            }
            ++i;
            continue;
        }

        out.push(i, 1, CodeToken::Plain);
        prevWasDotOrArrow = false;
        regexCanFollow = false;
        ++i;
    }
}

// 思维导图与流程图代码块分词（mindmap / markmap / mermaid / flowchart）：
// 高亮 %% 注释、Markdown 标题/列表/任务复选框、图结构关键字、箭头、|标签| 及形状定界符
void tokenizeMindmap(std::string_view code, TokenBuilder& out) {
    const size_t n = code.size();
    for (size_t pos = 0; pos < n;) {
        size_t nl = code.find('\n', pos);
        const size_t lineEnd = (nl == std::string_view::npos) ? n : nl;
        const size_t nextPos = (nl == std::string_view::npos) ? n : (nl + 1);

        size_t i = pos;
        while (i < lineEnd && (code[i] == ' ' || code[i] == '\t')) ++i;
        if (i < lineEnd) {
            // Mermaid comment `%% ...`
            if (i + 1 < lineEnd && code[i] == '%' && code[i + 1] == '%') {
                out.push(i, lineEnd - i, CodeToken::Comment);
            } else if (code[i] == '#') {
                // Markdown heading node inside mindmap/markmap
                out.push(i, lineEnd - i, CodeToken::Keyword);
            } else if (i + 1 < lineEnd && code[i] == ':' && code[i + 1] == ':') {
                // Mermaid directive `::icon(...)` or `:::class`
                out.push(i, lineEnd - i, CodeToken::Attribute);
            } else {
                // Check leading Mermaid header keyword `mindmap` or list bullet `-` / `*` / `+` / `1.`
                size_t cur = i;
                if ((code[cur] == '-' || code[cur] == '*' || code[cur] == '+') &&
                    cur + 1 < lineEnd && (code[cur + 1] == ' ' || code[cur + 1] == '\t')) {
                    out.push(cur, 1, CodeToken::Control);
                    cur += 2;
                    if (cur + 2 < lineEnd && code[cur] == '[' &&
                        (code[cur + 1] == ' ' || code[cur + 1] == 'x' || code[cur + 1] == 'X') &&
                        code[cur + 2] == ']') {
                        out.push(cur, 3, CodeToken::Preprocessor);
                        cur += 3;
                    }
                } else if (isDigit(code[cur])) {
                    size_t d = cur;
                    while (d < lineEnd && isDigit(code[d])) ++d;
                    if (d + 1 < lineEnd && (code[d] == '.' || code[d] == ')') &&
                        (code[d + 1] == ' ' || code[d + 1] == '\t')) {
                        out.push(cur, d - cur + 1, CodeToken::Control);
                        cur = d + 2;
                    }
                } else {
                    size_t wEnd = cur;
                    while (wEnd < lineEnd && isAlpha(code[wEnd])) ++wEnd;
                    const std::string_view word = code.substr(cur, wEnd - cur);
                    if ((word == "mindmap" || word == "flowchart" || word == "graph" ||
                         word == "subgraph" || word == "end" || word == "direction") &&
                        (wEnd == lineEnd || code[wEnd] == ' ' || code[wEnd] == '\t' || code[wEnd] == ';')) {
                        out.push(cur, wEnd - cur, CodeToken::Keyword);
                        cur = wEnd;
                    }
                }

                // Highlight Mermaid shape delimiters, flowchart arrows, pipe labels & quoted strings
                while (cur < lineEnd) {
                    const char ch = code[cur];
                    if (ch == '"') {
                        size_t q = cur + 1;
                        while (q < lineEnd && code[q] != '"') {
                            if (code[q] == '\\' && q + 1 < lineEnd) q += 2;
                            else ++q;
                        }
                        if (q < lineEnd) ++q;
                        out.push(cur, q - cur, CodeToken::String);
                        cur = q;
                    } else if (ch == '|' && cur + 1 < lineEnd) {
                        const size_t closeP = code.find('|', cur + 1);
                        if (closeP != std::string_view::npos && closeP < lineEnd) {
                            out.push(cur, 1, CodeToken::Operator);
                            if (closeP > cur + 1) out.push(cur + 1, closeP - cur - 1, CodeToken::String);
                            out.push(closeP, 1, CodeToken::Operator);
                            cur = closeP + 1;
                            continue;
                        }
                        out.push(cur, 1, CodeToken::Operator);
                        ++cur;
                    } else if ((ch == '-' || ch == '=') && cur + 1 < lineEnd &&
                               (code[cur + 1] == '-' || code[cur + 1] == '=' || code[cur + 1] == '.' || code[cur + 1] == '>')) {
                        size_t a = cur;
                        while (a < lineEnd && (code[a] == '-' || code[a] == '=' || code[a] == '.' || code[a] == '>' || code[a] == '<')) ++a;
                        out.push(cur, a - cur, CodeToken::Control);
                        cur = a;
                    } else if (ch == '(' || ch == ')' || ch == '[' || ch == ']' || ch == '{' || ch == '}') {
                        out.push(cur, 1, CodeToken::Preprocessor);
                        ++cur;
                    } else if (cur + 2 < lineEnd && code[cur] == ':' && code[cur + 1] == ':' && code[cur + 2] == ':') {
                        out.push(cur, lineEnd - cur, CodeToken::Attribute);
                        cur = lineEnd;
                    } else {
                        out.push(cur, 1, CodeToken::Plain);
                        ++cur;
                    }
                }
            }
        }
        pos = nextPos;
    }
}

} // namespace

// ---------------------------------------------------------------------------
// 对外接口：VS Code 配色表、语言归一化、分词入口与 UTF-16 偏移转换
// ---------------------------------------------------------------------------

// 返回与 VS Code Dark+ / Light+ Modern 对齐的语法高亮调色板
VsCodePalette vscodeCodePalette(bool dark) {
    VsCodePalette p{};
    if (dark) {
        // VS Code Dark+ Modern
        p.bg = RGB(0x1E, 0x1E, 0x1E);
        p.headerBg = RGB(0x25, 0x25, 0x26);
        p.border = RGB(0x38, 0x38, 0x3C);
        p.headerText = RGB(0xA6, 0xAC, 0xB8);
        p.tokens[static_cast<size_t>(CodeToken::Plain)] = RGB(0xD4, 0xD4, 0xD4);
        p.tokens[static_cast<size_t>(CodeToken::Comment)] = RGB(0x6A, 0x99, 0x55);
        p.tokens[static_cast<size_t>(CodeToken::Keyword)] = RGB(0x56, 0x9C, 0xD6);
        p.tokens[static_cast<size_t>(CodeToken::Control)] = RGB(0xC5, 0x86, 0xC0);
        p.tokens[static_cast<size_t>(CodeToken::Type)] = RGB(0x4E, 0xC9, 0xB0);
        p.tokens[static_cast<size_t>(CodeToken::Function)] = RGB(0xDC, 0xDC, 0xAA);
        p.tokens[static_cast<size_t>(CodeToken::Variable)] = RGB(0x9C, 0xDC, 0xFE);
        p.tokens[static_cast<size_t>(CodeToken::String)] = RGB(0xCE, 0x91, 0x78);
        p.tokens[static_cast<size_t>(CodeToken::Escape)] = RGB(0xD7, 0xBA, 0x7D);
        p.tokens[static_cast<size_t>(CodeToken::Number)] = RGB(0xB5, 0xCE, 0xA8);
        p.tokens[static_cast<size_t>(CodeToken::Constant)] = RGB(0x4F, 0xC1, 0xFF);
        p.tokens[static_cast<size_t>(CodeToken::Preprocessor)] = RGB(0xC5, 0x86, 0xC0);
        p.tokens[static_cast<size_t>(CodeToken::Operator)] = RGB(0xD4, 0xD4, 0xD4);
        p.tokens[static_cast<size_t>(CodeToken::Tag)] = RGB(0x56, 0x9C, 0xD6);
        p.tokens[static_cast<size_t>(CodeToken::Attribute)] = RGB(0x9C, 0xDC, 0xFE);
        p.tokens[static_cast<size_t>(CodeToken::Regex)] = RGB(0xD1, 0x69, 0x69);
    } else {
        // VS Code Light+ Modern
        p.bg = RGB(0xF6, 0xF8, 0xFA);
        p.headerBg = RGB(0xED, 0xF1, 0xF5);
        p.border = RGB(0xD8, 0xDE, 0xE4);
        p.headerText = RGB(0x57, 0x60, 0x6A);
        p.tokens[static_cast<size_t>(CodeToken::Plain)] = RGB(0x1F, 0x1F, 0x1F);
        p.tokens[static_cast<size_t>(CodeToken::Comment)] = RGB(0x00, 0x80, 0x00);
        p.tokens[static_cast<size_t>(CodeToken::Keyword)] = RGB(0x00, 0x00, 0xFF);
        p.tokens[static_cast<size_t>(CodeToken::Control)] = RGB(0xAF, 0x00, 0xDB);
        p.tokens[static_cast<size_t>(CodeToken::Type)] = RGB(0x26, 0x7F, 0x99);
        p.tokens[static_cast<size_t>(CodeToken::Function)] = RGB(0x79, 0x5E, 0x26);
        p.tokens[static_cast<size_t>(CodeToken::Variable)] = RGB(0x00, 0x10, 0x80);
        p.tokens[static_cast<size_t>(CodeToken::String)] = RGB(0xA3, 0x15, 0x15);
        p.tokens[static_cast<size_t>(CodeToken::Escape)] = RGB(0xEE, 0x00, 0x00);
        p.tokens[static_cast<size_t>(CodeToken::Number)] = RGB(0x09, 0x86, 0x58);
        p.tokens[static_cast<size_t>(CodeToken::Constant)] = RGB(0x00, 0x70, 0xC1);
        p.tokens[static_cast<size_t>(CodeToken::Preprocessor)] = RGB(0xAF, 0x00, 0xDB);
        p.tokens[static_cast<size_t>(CodeToken::Operator)] = RGB(0x3B, 0x3B, 0x3B);
        p.tokens[static_cast<size_t>(CodeToken::Tag)] = RGB(0x80, 0x00, 0x00);
        p.tokens[static_cast<size_t>(CodeToken::Attribute)] = RGB(0xE5, 0x00, 0x00);
        p.tokens[static_cast<size_t>(CodeToken::Regex)] = RGB(0x81, 0x1F, 0x3F);
    }
    return p;
}

// 将围栏代码块的原始 info 字符串归一化为内部标准语言标识（用于词法分发与图表识别）
std::string normalizeCodeLang(std::string_view lang) {
    // Extract first whitespace-delimited token and lowercase
    size_t start = 0;
    while (start < lang.size() && (lang[start] == ' ' || lang[start] == '\t')) ++start;
    size_t end = start;
    while (end < lang.size() && lang[end] != ' ' && lang[end] != '\t' && lang[end] != '\r' && lang[end] != '\n' && lang[end] != '{') {
        ++end;
    }
    std::string l;
    l.reserve(end - start);
    for (size_t i = start; i < end; ++i) l.push_back(asciiLower(lang[i]));

    if (l.empty()) return {};
    if (l == "txt" || l == "text" || l == "plaintext" || l == "plain" || l == "raw" || l == "log") return "text";
    if (l == "c++" || l == "cpp" || l == "cc" || l == "cxx" || l == "hpp" || l == "hxx" || l == "hh" || l == "h++") return "cpp";
    if (l == "c" || l == "h") return "c";
    if (l == "py" || l == "python" || l == "python3" || l == "py3") return "python";
    if (l == "js" || l == "javascript" || l == "mjs" || l == "cjs") return "javascript";
    if (l == "ts" || l == "typescript" || l == "mts" || l == "cts") return "typescript";
    if (l == "jsx") return "jsx";
    if (l == "tsx") return "tsx";
    if (l == "rs" || l == "rust") return "rust";
    if (l == "go" || l == "golang") return "go";
    if (l == "java") return "java";
    if (l == "cs" || l == "c#" || l == "csharp" || l == "dotnet") return "csharp";
    if (l == "kt" || l == "kts" || l == "kotlin") return "kotlin";
    if (l == "swift") return "swift";
    if (l == "json" || l == "jsonc" || l == "json5") return "json";
    if (l == "html" || l == "htm" || l == "xhtml") return "html";
    if (l == "xml" || l == "svg" || l == "xaml" || l == "plist" || l == "csproj") return "xml";
    if (l == "css" || l == "scss" || l == "sass" || l == "less") return "css";
    if (l == "sh" || l == "bash" || l == "zsh" || l == "shell" || l == "shellscript" || l == "console") return "bash";
    if (l == "ps" || l == "ps1" || l == "pwsh" || l == "powershell") return "powershell";
    if (l == "bat" || l == "cmd" || l == "batch" || l == "dos") return "batch";
    if (l == "sql" || l == "mysql" || l == "pgsql" || l == "postgresql" || l == "sqlite" || l == "tsql") return "sql";
    if (l == "yml" || l == "yaml") return "yaml";
    if (l == "toml") return "toml";
    if (l == "ini" || l == "cfg" || l == "conf" || l == "properties" || l == "env") return "ini";
    if (l == "cmake") return "cmake";
    if (l == "make" || l == "makefile" || l == "mk") return "makefile";
    if (l == "docker" || l == "dockerfile") return "dockerfile";
    if (l == "diff" || l == "patch") return "diff";
    if (l == "tex" || l == "latex") return "latex";
    if (l == "math" || l == "katex") return "math";
    if (l == "mindmap") return "mindmap";
    if (l == "markmap") return "markmap";
    if (l == "flowchart") return "flowchart";
    if (l == "mermaid" || l == "mmd") return "mermaid";
    return l;
}

// 将语言标识映射为代码块标题栏展示名称
std::wstring displayCodeLang(std::string_view lang) {
    const std::string norm = normalizeCodeLang(lang);
    if (norm.empty()) return L"Code";
    if (norm == "text") return L"Plain Text";
    if (norm == "cpp") return L"C++";
    if (norm == "c") return L"C";
    if (norm == "python") return L"Python";
    if (norm == "javascript") return L"JavaScript";
    if (norm == "typescript") return L"TypeScript";
    if (norm == "jsx") return L"JSX";
    if (norm == "tsx") return L"TSX";
    if (norm == "rust") return L"Rust";
    if (norm == "go") return L"Go";
    if (norm == "java") return L"Java";
    if (norm == "csharp") return L"C#";
    if (norm == "kotlin") return L"Kotlin";
    if (norm == "swift") return L"Swift";
    if (norm == "json") return L"JSON";
    if (norm == "html") return L"HTML";
    if (norm == "xml") return L"XML";
    if (norm == "css") return L"CSS";
    if (norm == "bash") return L"Shell";
    if (norm == "powershell") return L"PowerShell";
    if (norm == "batch") return L"Batch";
    if (norm == "sql") return L"SQL";
    if (norm == "yaml") return L"YAML";
    if (norm == "toml") return L"TOML";
    if (norm == "ini") return L"INI";
    if (norm == "cmake") return L"CMake";
    if (norm == "makefile") return L"Makefile";
    if (norm == "dockerfile") return L"Dockerfile";
    if (norm == "diff") return L"Diff";
    if (norm == "latex") return L"LaTeX";
    if (norm == "mindmap") return L"Mind Map";
    if (norm == "markmap") return L"Markmap";
    if (norm == "flowchart") return L"Flowchart";
    if (norm == "mermaid") return L"Mermaid";
    return toWide(lang);
}

bool isMathFenceLang(std::string_view lang) {
    return normalizeCodeLang(lang) == "math";
}

// 对 UTF-8 代码文本按语族执行词法高亮，返回 UTF-8 字节坐标的 token 区间列表
std::vector<CodeTokenSpan> tokenizeCode(std::string_view code, std::string_view lang) {
    if (code.empty()) return {};
    const std::string norm = normalizeCodeLang(lang);
    const LangProfile& profile = getProfile(norm);
    TokenBuilder out;

    switch (profile.family) {
    case LangFamily::PlainText:
        out.push(0, code.size(), CodeToken::Plain);
        break;
    case LangFamily::Diff:
        tokenizeDiff(code, out);
        break;
    case LangFamily::Latex:
        tokenizeLatex(code, out);
        break;
    case LangFamily::Markup:
        tokenizeMarkup(code, out);
        break;
    case LangFamily::Css:
        tokenizeCss(code, out);
        break;
    case LangFamily::YamlTomlIni:
        tokenizeYamlTomlIni(code, profile, out);
        break;
    case LangFamily::Mindmap:
        tokenizeMindmap(code, out);
        break;
    default:
        tokenizeGeneral(code, profile, out);
        break;
    }
    return out.take();
}

// 执行词法高亮并将 token 区间从 UTF-8 字节偏移精确转换为 UTF-16 码元偏移（适配 DirectWrite TextRange）
std::vector<CodeTokenSpan> tokenizeCodeForUtf16(std::string_view utf8Code, std::string_view lang) {
    auto byteSpans = tokenizeCode(utf8Code, lang);
    if (byteSpans.empty()) return {};

    // Build exact UTF-8 byte offset -> UTF-16 code unit offset table in O(N)
    std::vector<uint32_t> u16Offset(utf8Code.size() + 1, 0);
    uint32_t u16 = 0;
    for (size_t i = 0; i < utf8Code.size();) {
        const auto c = static_cast<unsigned char>(utf8Code[i]);
        size_t len = 1;
        uint32_t units = 1;
        if (c < 0x80) {
            len = 1;
            units = 1;
        } else if ((c & 0xE0) == 0xC0) {
            len = 2;
            units = 1;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
            units = 1;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
            units = 2; // surrogate pair
        }
        if (i + len > utf8Code.size()) len = utf8Code.size() - i;
        for (size_t k = 0; k < len; ++k) u16Offset[i + k] = u16;
        u16 += units;
        i += len;
    }
    u16Offset[utf8Code.size()] = u16;

    std::vector<CodeTokenSpan> out;
    out.reserve(byteSpans.size());
    for (const auto& sp : byteSpans) {
        const size_t b0 = std::min<size_t>(sp.start, utf8Code.size());
        const size_t b1 = std::min<size_t>(static_cast<size_t>(sp.start) + sp.length, utf8Code.size());
        const uint32_t u0 = u16Offset[b0];
        const uint32_t u1 = u16Offset[b1];
        if (u1 > u0) {
            out.push_back({u0, u1 - u0, sp.token});
        }
    }
    return out;
}

} // namespace moying
