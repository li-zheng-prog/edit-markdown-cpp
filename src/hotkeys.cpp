// ============================================================================
// @file    src/hotkeys.cpp
// @module  core.hotkeys
// @layer   Core
// @brief   Hotkey catalog defaults, chord parsing/formatting, conflict handling, minimal JSON parser/writer, and atomic Win32 persistence.
// @deps    hotkeys.h, Win32 File/Env/Module APIs (<windows.h>), STL
// @exports Implements HotkeyManager and config-path helpers; internal key-token codec, minimal JSON cursor, and Win32 FS helpers
// @index
//   [SECTION:KEY_NAME_CODEC] Named virtual-key table and ASCII/display key-token conversion
//   [SECTION:MINIMAL_JSON_CODEC] Zero-dependency JSON string escaping and recursive-descent cursor
//   [SECTION:WIN32_FS_HELPERS] Win32 error formatting, recursive directory creation, and install-mode detection
//   [SECTION:ACTION_CATALOG] Built-in Obsidian-style hotkey spec table and metadata lookup
//   [SECTION:BINDINGS_CONFLICTS_MATCHING] Binding storage, customization queries, conflict resolution, and chord matching
//   [SECTION:CHORD_FORMAT_AND_PARSE] Public chord formatting, serialization, parsing, and validation
//   [SECTION:JSON_AND_FILE_PERSISTENCE] JSON codec, atomic file save/load, and portable/installed path resolution
// @invariants
//   - Spec string IDs in specs() are persistent JSON keys; changing an ID breaks existing user hotkeys.json files.
//   - loadFromJson() stages all overrides and resets bindings only after full parse success so corrupt input never mutates state.
//   - saveToFile() writes + flushes a .tmp sibling before MoveFileExW atomic replacement to avoid partial config files.
//   - Numpad +, -, and 0 fall back to OEM +, -, and '0' during chord matching when no explicit numpad binding exists.
// ============================================================================

#include "hotkeys.h"
#include "document.h"
#include <algorithm>
#include <cctype>
#include <charconv>
#include <climits>
#include <cstdio>

namespace moying {
namespace {

// ----------------------------------------------------------------------------
// [SECTION:KEY_NAME_CODEC] Named virtual-key table and ASCII/display key-token conversion
// ----------------------------------------------------------------------------

constexpr KeyChord mkChord(uint8_t mods, uint16_t vk) {
    return KeyChord{mods, vk};
}

std::string asciiLower(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string_view trimAscii(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1);
    }
    return s;
}

// Maps non-alphanumeric, non-function VK codes between canonical JSON tokens and UI display labels.
struct KeyNameEntry {
    uint16_t vk;
    const char* canonical;
    const wchar_t* display;
};

constexpr KeyNameEntry kNamedKeys[] = {
    {VK_TAB, "Tab", L"Tab"},
    {VK_RETURN, "Enter", L"Enter"},
    {VK_SPACE, "Space", L"Space"},
    {VK_BACK, "Backspace", L"Backspace"},
    {VK_DELETE, "Delete", L"Delete"},
    {VK_INSERT, "Insert", L"Insert"},
    {VK_HOME, "Home", L"Home"},
    {VK_END, "End", L"End"},
    {VK_PRIOR, "PageUp", L"PageUp"},
    {VK_NEXT, "PageDown", L"PageDown"},
    {VK_UP, "Up", L"\u2191"},
    {VK_DOWN, "Down", L"\u2193"},
    {VK_LEFT, "Left", L"\u2190"},
    {VK_RIGHT, "Right", L"\u2192"},
    {VK_ESCAPE, "Escape", L"Esc"},
    {VK_OEM_PLUS, "=", L"="},
    {VK_OEM_MINUS, "-", L"-"},
    {VK_OEM_COMMA, ",", L","},
    {VK_OEM_PERIOD, ".", L"."},
    {VK_OEM_2, "/", L"/"},
    {VK_OEM_1, ";", L";"},
    {VK_OEM_3, "`", L"`"},
    {VK_OEM_4, "[", L"["},
    {VK_OEM_5, "\\", L"\\"},
    {VK_OEM_6, "]", L"]"},
    {VK_OEM_7, "'", L"'"},
    {VK_ADD, "Numpad+", L"Numpad+"},
    {VK_SUBTRACT, "Numpad-", L"Numpad-"},
    {VK_MULTIPLY, "Numpad*", L"Numpad*"},
    {VK_DIVIDE, "Numpad/", L"Numpad/"},
    {VK_DECIMAL, "Numpad.", L"Numpad."},
};

std::string keyTokenAscii(uint16_t vk) {
    if (vk >= 'A' && vk <= 'Z') {
        return std::string(1, static_cast<char>(vk));
    }
    if (vk >= '0' && vk <= '9') {
        return std::string(1, static_cast<char>(vk));
    }
    if (vk >= VK_F1 && vk <= VK_F24) {
        return "F" + std::to_string(vk - VK_F1 + 1);
    }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
        return "Numpad" + std::to_string(vk - VK_NUMPAD0);
    }
    for (const auto& entry : kNamedKeys) {
        if (entry.vk == vk) return entry.canonical;
    }
    char buf[16] = {};
    std::snprintf(buf, sizeof(buf), "VK_%02X", static_cast<unsigned>(vk));
    return buf;
}

std::wstring keyTokenDisplay(uint16_t vk) {
    if (vk >= 'A' && vk <= 'Z') {
        return std::wstring(1, static_cast<wchar_t>(vk));
    }
    if (vk >= '0' && vk <= '9') {
        return std::wstring(1, static_cast<wchar_t>(vk));
    }
    if (vk >= VK_F1 && vk <= VK_F24) {
        return L"F" + std::to_wstring(vk - VK_F1 + 1);
    }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
        return L"Numpad" + std::to_wstring(vk - VK_NUMPAD0);
    }
    for (const auto& entry : kNamedKeys) {
        if (entry.vk == vk) return entry.display;
    }
    wchar_t buf[16] = {};
    std::swprintf(buf, std::size(buf), L"VK_%02X", static_cast<unsigned>(vk));
    return buf;
}

// Parses a single non-modifier key token (single ASCII char, F1..F24, Numpad0..9, VK_XX hex,
// canonical names, or common aliases) into a Win32 VK code; returns 0 on unrecognized input.
uint16_t parseKeyToken(std::string_view raw) {
    const std::string_view trimmed = trimAscii(raw);
    if (trimmed.empty()) return 0;

    if (trimmed.size() == 1) {
        const unsigned char ch = static_cast<unsigned char>(trimmed[0]);
        if (ch >= 'a' && ch <= 'z') return static_cast<uint16_t>(ch - 'a' + 'A');
        if (ch >= 'A' && ch <= 'Z') return static_cast<uint16_t>(ch);
        if (ch >= '0' && ch <= '9') return static_cast<uint16_t>(ch);
        switch (ch) {
        case '=':
        case '+':
            return VK_OEM_PLUS;
        case '-':
            return VK_OEM_MINUS;
        case ',':
            return VK_OEM_COMMA;
        case '.':
            return VK_OEM_PERIOD;
        case '/':
            return VK_OEM_2;
        case ';':
            return VK_OEM_1;
        case '`':
            return VK_OEM_3;
        case '[':
            return VK_OEM_4;
        case '\\':
            return VK_OEM_5;
        case ']':
            return VK_OEM_6;
        case '\'':
            return VK_OEM_7;
        default:
            return 0;
        }
    }

    const std::string low = asciiLower(trimmed);
    if (low.size() >= 2 && low[0] == 'f') {
        int n = 0;
        const char* begin = low.data() + 1;
        const char* end = low.data() + low.size();
        const auto [ptr, ec] = std::from_chars(begin, end, n, 10);
        if (ec == std::errc{} && ptr == end && n >= 1 && n <= 24) {
            return static_cast<uint16_t>(VK_F1 + n - 1);
        }
    }
    if (low.rfind("numpad", 0) == 0 && low.size() == 7 && std::isdigit(static_cast<unsigned char>(low[6]))) {
        return static_cast<uint16_t>(VK_NUMPAD0 + (low[6] - '0'));
    }
    if (low.rfind("vk_", 0) == 0 && low.size() > 3) {
        unsigned val = 0;
        const char* begin = low.data() + 3;
        const char* end = low.data() + low.size();
        const auto [ptr, ec] = std::from_chars(begin, end, val, 16);
        if (ec == std::errc{} && ptr == end && val > 0 && val <= 0xFF) {
            return static_cast<uint16_t>(val);
        }
    }

    for (const auto& entry : kNamedKeys) {
        if (asciiLower(entry.canonical) == low) return entry.vk;
    }

    if (low == "plus" || low == "equal" || low == "equals") return VK_OEM_PLUS;
    if (low == "minus" || low == "dash") return VK_OEM_MINUS;
    if (low == "comma") return VK_OEM_COMMA;
    if (low == "period" || low == "dot") return VK_OEM_PERIOD;
    if (low == "slash") return VK_OEM_2;
    if (low == "backslash") return VK_OEM_5;
    if (low == "semicolon") return VK_OEM_1;
    if (low == "backquote" || low == "grave") return VK_OEM_3;
    if (low == "bracketleft") return VK_OEM_4;
    if (low == "bracketright") return VK_OEM_6;
    if (low == "quote") return VK_OEM_7;
    if (low == "return") return VK_RETURN;
    if (low == "esc") return VK_ESCAPE;
    if (low == "del") return VK_DELETE;
    if (low == "ins") return VK_INSERT;
    if (low == "pgup") return VK_PRIOR;
    if (low == "pgdn" || low == "pgdown") return VK_NEXT;
    if (low == "arrowup") return VK_UP;
    if (low == "arrowdown") return VK_DOWN;
    if (low == "arrowleft") return VK_LEFT;
    if (low == "arrowright") return VK_RIGHT;
    if (low == "numpadadd") return VK_ADD;
    if (low == "numpadsubtract") return VK_SUBTRACT;
    if (low == "numpadmultiply") return VK_MULTIPLY;
    if (low == "numpaddivide") return VK_DIVIDE;
    return 0;
}

// ----------------------------------------------------------------------------
// [SECTION:MINIMAL_JSON_CODEC] Zero-dependency JSON string escaping and recursive-descent cursor
// ----------------------------------------------------------------------------

std::string jsonEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (unsigned char c : s) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8] = {};
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    return out;
}

// Minimal recursive-descent JSON reader sufficient for flat or nested string-binding objects
// while safely skipping unknown metadata values (numbers, booleans, nested objects/arrays).
struct JsonCursor {
    std::string_view src;
    size_t pos = 0;

    void skipWs() {
        while (pos < src.size()) {
            const char c = src[pos];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos;
            } else {
                break;
            }
        }
    }

    bool consume(char ch) {
        skipWs();
        if (pos < src.size() && src[pos] == ch) {
            ++pos;
            return true;
        }
        return false;
    }

    char peek() {
        skipWs();
        return pos < src.size() ? src[pos] : '\0';
    }

    bool parseString(std::string& out) {
        skipWs();
        if (pos >= src.size() || src[pos] != '"') return false;
        ++pos;
        out.clear();
        while (pos < src.size()) {
            const char c = src[pos++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos >= src.size()) return false;
                const char esc = src[pos++];
                switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    // Decodes BMP \uXXXX and UTF-16 surrogate pairs \uD800-\uDBFF + \uDC00-\uDFFF into valid UTF-8.
                    auto parseHex4 = [&](unsigned& outVal) -> bool {
                        if (pos + 4 > src.size()) return false;
                        unsigned v = 0;
                        for (int i = 0; i < 4; ++i) {
                            const char h = src[pos++];
                            v <<= 4;
                            if (h >= '0' && h <= '9') v |= static_cast<unsigned>(h - '0');
                            else if (h >= 'a' && h <= 'f') v |= static_cast<unsigned>(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') v |= static_cast<unsigned>(h - 'A' + 10);
                            else return false;
                        }
                        outVal = v;
                        return true;
                    };
                    unsigned code = 0;
                    if (!parseHex4(code)) return false;
                    uint32_t cp = code;
                    if (code >= 0xD800u && code <= 0xDBFFu) {
                        if (pos + 6 <= src.size() && src[pos] == '\\' && src[pos + 1] == 'u') {
                            const size_t savedPos = pos;
                            pos += 2;
                            unsigned low = 0;
                            if (parseHex4(low) && low >= 0xDC00u && low <= 0xDFFFu) {
                                cp = 0x10000u + (((code - 0xD800u) << 10) | (low - 0xDC00u));
                            } else {
                                pos = savedPos;
                                cp = 0xFFFDu;
                            }
                        } else {
                            cp = 0xFFFDu;
                        }
                    } else if (code >= 0xDC00u && code <= 0xDFFFu) {
                        cp = 0xFFFDu;
                    }
                    if (cp < 0x80u) {
                        out.push_back(static_cast<char>(cp));
                    } else if (cp < 0x800u) {
                        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
                        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                    } else if (cp < 0x10000u) {
                        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
                        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                    } else {
                        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
                        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
                        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                    }
                    break;
                }
                default:
                    out.push_back(esc);
                    break;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool skipValue(int depth = 0) {
        if (depth >= 64) return false;
        const char c = peek();
        if (c == '\0') return false;
        if (c == '"') {
            std::string dummy;
            return parseString(dummy);
        }
        if (c == '{') {
            ++pos;
            if (consume('}')) return true;
            while (true) {
                std::string k;
                if (!parseString(k)) return false;
                if (!consume(':')) return false;
                if (!skipValue(depth + 1)) return false;
                if (consume('}')) return true;
                if (!consume(',')) return false;
            }
        }
        if (c == '[') {
            ++pos;
            if (consume(']')) return true;
            while (true) {
                if (!skipValue(depth + 1)) return false;
                if (consume(']')) return true;
                if (!consume(',')) return false;
            }
        }
        if (src.compare(pos, 4, "true") == 0) {
            pos += 4;
        } else if (src.compare(pos, 5, "false") == 0) {
            pos += 5;
        } else if (src.compare(pos, 4, "null") == 0) {
            pos += 4;
        } else {
            size_t p = pos;
            if (p < src.size() && src[p] == '-') ++p;
            if (p >= src.size()) return false;
            if (src[p] == '0') {
                ++p;
                if (p < src.size() && src[p] >= '0' && src[p] <= '9') return false;
            } else if (src[p] >= '1' && src[p] <= '9') {
                while (p < src.size() && src[p] >= '0' && src[p] <= '9') ++p;
            } else {
                return false;
            }
            if (p < src.size() && src[p] == '.') {
                ++p;
                if (p >= src.size() || src[p] < '0' || src[p] > '9') return false;
                while (p < src.size() && src[p] >= '0' && src[p] <= '9') ++p;
            }
            if (p < src.size() && (src[p] == 'e' || src[p] == 'E')) {
                ++p;
                if (p < src.size() && (src[p] == '+' || src[p] == '-')) ++p;
                if (p >= src.size() || src[p] < '0' || src[p] > '9') return false;
                while (p < src.size() && src[p] >= '0' && src[p] <= '9') ++p;
            }
            pos = p;
        }
        if (pos < src.size()) {
            const char ch = src[pos];
            if (ch != ',' && ch != '}' && ch != ']' &&
                ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') {
                return false;
            }
        }
        return true;
    }
};

// ----------------------------------------------------------------------------
// [SECTION:WIN32_FS_HELPERS] Win32 error formatting, recursive directory creation, and install-mode detection
// ----------------------------------------------------------------------------

// Formats a Win32 error code via FormatMessageW, falling back to a localized numeric error string.
std::wstring formatWinError(DWORD err) {
    wchar_t* msg = nullptr;
    const DWORD len = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, err, 0, reinterpret_cast<LPWSTR>(&msg), 0, nullptr);
    std::wstring out;
    if (len > 0 && msg) {
        out.assign(msg, len);
        while (!out.empty() && (out.back() == L'\r' || out.back() == L'\n' || out.back() == L' ')) {
            out.pop_back();
        }
        LocalFree(msg);
    }
    if (out.empty()) {
        out = L"\u9519\u8BEF\u7801 " + std::to_wstring(err);
    }
    return out;
}

std::wstring joinPath(std::wstring base, const wchar_t* child) {
    if (!base.empty() && base.back() != L'\\' && base.back() != L'/') {
        base.push_back(L'\\');
    }
    base += child;
    return base;
}

std::wstring readEnvVar(const wchar_t* name) {
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0) return {};
    std::wstring buf(static_cast<size_t>(needed), L'\0');
    const DWORD written = GetEnvironmentVariableW(name, buf.data(), needed);
    if (written == 0 || written >= needed) return {};
    buf.resize(static_cast<size_t>(written));
    return buf;
}

bool startsWithPathPrefixIgnoreCase(const std::wstring& path, const std::wstring& prefix) {
    size_t prefixLen = prefix.size();
    while (prefixLen > 0 && (prefix[prefixLen - 1] == L'\\' || prefix[prefixLen - 1] == L'/')) {
        --prefixLen;
    }
    if (prefixLen == 0 || path.size() < prefixLen || prefixLen > static_cast<size_t>(INT_MAX)) {
        return false;
    }
    std::wstring pathHead = path.substr(0, prefixLen);
    std::wstring normPrefix = prefix.substr(0, prefixLen);
    std::replace(pathHead.begin(), pathHead.end(), L'/', L'\\');
    std::replace(normPrefix.begin(), normPrefix.end(), L'/', L'\\');
    if (CompareStringOrdinal(
            pathHead.c_str(), static_cast<int>(prefixLen),
            normPrefix.c_str(), static_cast<int>(prefixLen), TRUE) != CSTR_EQUAL) {
        return false;
    }
    return path.size() == prefixLen || path[prefixLen] == L'\\' || path[prefixLen] == L'/';
}

// Win32: recursively creates missing parent directories, skipping drive roots ("C:\") and UNC "\\server\share\" prefixes.
bool ensureParentDirectoryExists(const std::wstring& filePath) {
    const size_t lastSlash = filePath.find_last_of(L"\\/");
    if (lastSlash == std::wstring::npos || lastSlash == 0) return true;
    std::wstring dir = filePath.substr(0, lastSlash);
    if (dir.size() == 2 && dir[1] == L':') return true;

    const DWORD existing = GetFileAttributesW(dir.c_str());
    if (existing != INVALID_FILE_ATTRIBUTES && (existing & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return true;
    }

    size_t start = 0;
    if (dir.size() >= 3 && dir[1] == L':' && (dir[2] == L'\\' || dir[2] == L'/')) {
        start = 3;
    } else if (dir.size() >= 2 && (dir[0] == L'\\' || dir[0] == L'/') && (dir[1] == L'\\' || dir[1] == L'/')) {
        size_t sep = dir.find_first_of(L"\\/", 2);
        if (sep == std::wstring::npos) return true;
        sep = dir.find_first_of(L"\\/", sep + 1);
        if (sep == std::wstring::npos) return true;
        start = sep + 1;
    }

    for (size_t i = start; i <= dir.size(); ++i) {
        if (i == dir.size() || dir[i] == L'\\' || dir[i] == L'/') {
            if (i > start) {
                std::wstring sub = dir.substr(0, i);
                if (!CreateDirectoryW(sub.c_str(), nullptr)) {
                    const DWORD err = GetLastError();
                    if (err != ERROR_ALREADY_EXISTS) {
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

// Win32: treats sibling uninstall.exe or installation under Program Files as installed mode
// (where exeDir is typically read-only), directing hotkeys.json to %APPDATA%.
bool detectInstalledMode(const std::wstring& exeDir) {
    const std::wstring uninstallerPath = joinPath(exeDir, L"uninstall.exe");
    const DWORD attrs = GetFileAttributesW(uninstallerPath.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return true;
    }
    const std::wstring pf = readEnvVar(L"ProgramFiles");
    if (!pf.empty() && startsWithPathPrefixIgnoreCase(exeDir, pf)) {
        return true;
    }
    const std::wstring pf86 = readEnvVar(L"ProgramFiles(x86)");
    if (!pf86.empty() && startsWithPathPrefixIgnoreCase(exeDir, pf86)) {
        return true;
    }
    return false;
}

std::wstring readRoamingAppDataDir() {
    std::wstring appData = readEnvVar(L"APPDATA");
    if (!appData.empty()) return appData;
    std::wstring profile = readEnvVar(L"USERPROFILE");
    if (!profile.empty()) {
        return joinPath(std::move(profile), L"AppData\\Roaming");
    }
    return {};
}

}

// ----------------------------------------------------------------------------
// [SECTION:ACTION_CATALOG] Built-in Obsidian-style hotkey spec table and metadata lookup
// ----------------------------------------------------------------------------

// Invariant: each entry's ASCII id is a persisted JSON key and must remain backward-compatible.
const std::vector<HotkeySpec>& HotkeyManager::specs() {
    static const std::vector<HotkeySpec> kSpecs = {
        {HotkeyAction::NewNote, HotkeyCategory::FileAndTabs, "file.new",
            L"\u65B0\u5EFA\u6587\u6863", L"New document", mkChord(kModCtrl, 'N'), false, false},
        {HotkeyAction::OpenFile, HotkeyCategory::FileAndTabs, "file.open",
            L"\u6253\u5F00\u6587\u4EF6", L"Open file", mkChord(kModCtrl, 'O'), false, false},
        {HotkeyAction::Save, HotkeyCategory::FileAndTabs, "file.save",
            L"\u4FDD\u5B58", L"Save", mkChord(kModCtrl, 'S'), false, false},
        {HotkeyAction::SaveAs, HotkeyCategory::FileAndTabs, "file.save_as",
            L"\u53E6\u5B58\u4E3A", L"Save as", mkChord(kModCtrl | kModShift, 'S'), false, false},
        {HotkeyAction::NewTab, HotkeyCategory::FileAndTabs, "tab.new",
            L"\u65B0\u5EFA\u6807\u7B7E\u9875", L"New tab", mkChord(kModCtrl, 'T'), false, false},
        {HotkeyAction::CloseTab, HotkeyCategory::FileAndTabs, "tab.close",
            L"\u5173\u95ED\u5F53\u524D\u6807\u7B7E\u9875", L"Close current tab", mkChord(kModCtrl, 'W'), false, false},
        {HotkeyAction::ReopenClosedTab, HotkeyCategory::FileAndTabs, "tab.reopen_closed",
            L"\u6062\u590D\u5DF2\u5173\u95ED\u6807\u7B7E\u9875", L"Reopen closed tab", mkChord(kModCtrl | kModShift, 'T'), false, false},
        {HotkeyAction::NextTab, HotkeyCategory::FileAndTabs, "tab.next",
            L"\u4E0B\u4E00\u4E2A\u6807\u7B7E\u9875", L"Next tab", mkChord(kModCtrl, VK_TAB), false, true},
        {HotkeyAction::PrevTab, HotkeyCategory::FileAndTabs, "tab.prev",
            L"\u4E0A\u4E00\u4E2A\u6807\u7B7E\u9875", L"Previous tab", mkChord(kModCtrl | kModShift, VK_TAB), false, true},
        {HotkeyAction::Tab1, HotkeyCategory::FileAndTabs, "tab.goto_1",
            L"\u5207\u6362\u5230\u7B2C 1 \u4E2A\u6807\u7B7E\u9875", L"Switch to tab 1", mkChord(kModCtrl, '1'), false, false},
        {HotkeyAction::Tab2, HotkeyCategory::FileAndTabs, "tab.goto_2",
            L"\u5207\u6362\u5230\u7B2C 2 \u4E2A\u6807\u7B7E\u9875", L"Switch to tab 2", mkChord(kModCtrl, '2'), false, false},
        {HotkeyAction::Tab3, HotkeyCategory::FileAndTabs, "tab.goto_3",
            L"\u5207\u6362\u5230\u7B2C 3 \u4E2A\u6807\u7B7E\u9875", L"Switch to tab 3", mkChord(kModCtrl, '3'), false, false},
        {HotkeyAction::Tab4, HotkeyCategory::FileAndTabs, "tab.goto_4",
            L"\u5207\u6362\u5230\u7B2C 4 \u4E2A\u6807\u7B7E\u9875", L"Switch to tab 4", mkChord(kModCtrl, '4'), false, false},
        {HotkeyAction::Tab5, HotkeyCategory::FileAndTabs, "tab.goto_5",
            L"\u5207\u6362\u5230\u7B2C 5 \u4E2A\u6807\u7B7E\u9875", L"Switch to tab 5", mkChord(kModCtrl, '5'), false, false},
        {HotkeyAction::Tab6, HotkeyCategory::FileAndTabs, "tab.goto_6",
            L"\u5207\u6362\u5230\u7B2C 6 \u4E2A\u6807\u7B7E\u9875", L"Switch to tab 6", mkChord(kModCtrl, '6'), false, false},
        {HotkeyAction::Tab7, HotkeyCategory::FileAndTabs, "tab.goto_7",
            L"\u5207\u6362\u5230\u7B2C 7 \u4E2A\u6807\u7B7E\u9875", L"Switch to tab 7", mkChord(kModCtrl, '7'), false, false},
        {HotkeyAction::Tab8, HotkeyCategory::FileAndTabs, "tab.goto_8",
            L"\u5207\u6362\u5230\u7B2C 8 \u4E2A\u6807\u7B7E\u9875", L"Switch to tab 8", mkChord(kModCtrl, '8'), false, false},
        {HotkeyAction::TabLast, HotkeyCategory::FileAndTabs, "tab.goto_last",
            L"\u5207\u6362\u5230\u6700\u540E\u4E00\u4E2A\u6807\u7B7E\u9875", L"Switch to last tab", mkChord(kModCtrl, '9'), false, false},
        {HotkeyAction::CloseOtherTabs, HotkeyCategory::FileAndTabs, "tab.close_others",
            L"\u5173\u95ED\u5176\u4ED6\u6807\u7B7E\u9875", L"Close other tabs", KeyChord{}, false, false},

        {HotkeyAction::ToggleReadEdit, HotkeyCategory::ViewAndApp, "view.toggle_reading",
            L"\u5207\u6362\u9605\u8BFB / \u7F16\u8F91\u89C6\u56FE", L"Toggle reading / editing view", mkChord(kModCtrl, 'E'), false, false},
        {HotkeyAction::ViewEditor, HotkeyCategory::ViewAndApp, "view.editor",
            L"\u5207\u6362\u5230\u6E90\u7801\u89C6\u56FE", L"Switch to editor view", KeyChord{}, false, false},
        {HotkeyAction::ViewSplit, HotkeyCategory::ViewAndApp, "view.split",
            L"\u5207\u6362\u5230\u53CC\u680F\u89C6\u56FE", L"Switch to split view", KeyChord{}, false, false},
        {HotkeyAction::ViewPreview, HotkeyCategory::ViewAndApp, "view.preview",
            L"\u5207\u6362\u5230\u9884\u89C8\u89C6\u56FE", L"Switch to preview view", KeyChord{}, false, false},
        {HotkeyAction::ZoomIn, HotkeyCategory::ViewAndApp, "view.zoom_in",
            L"\u589E\u5927\u5B57\u53F7", L"Increase font size", mkChord(kModCtrl, VK_OEM_PLUS), false, true},
        {HotkeyAction::ZoomOut, HotkeyCategory::ViewAndApp, "view.zoom_out",
            L"\u51CF\u5C0F\u5B57\u53F7", L"Decrease font size", mkChord(kModCtrl, VK_OEM_MINUS), false, true},
        {HotkeyAction::ZoomReset, HotkeyCategory::ViewAndApp, "view.zoom_reset",
            L"\u91CD\u7F6E\u5B57\u53F7", L"Reset font size", mkChord(kModCtrl, '0'), false, false},
        {HotkeyAction::OpenSettings, HotkeyCategory::ViewAndApp, "app.settings",
            L"\u6253\u5F00 / \u5173\u95ED\u8BBE\u7F6E", L"Open / close settings", mkChord(kModCtrl, VK_OEM_COMMA), false, false},
        {HotkeyAction::ToggleTheme, HotkeyCategory::ViewAndApp, "view.toggle_theme",
            L"\u5207\u6362\u6DF1\u6D45\u8272\u4E3B\u9898", L"Toggle light / dark theme", KeyChord{}, false, false},
        {HotkeyAction::ToggleWordWrap, HotkeyCategory::ViewAndApp, "editor.toggle_wrap",
            L"\u5207\u6362\u81EA\u52A8\u6362\u884C", L"Toggle word wrap", KeyChord{}, false, false},
        {HotkeyAction::ToggleSyncScroll, HotkeyCategory::ViewAndApp, "view.toggle_sync_scroll",
            L"\u5207\u6362\u53CC\u680F\u540C\u6B65\u6EDA\u52A8", L"Toggle sync scroll", KeyChord{}, false, false},
        {HotkeyAction::ToggleLineWidth, HotkeyCategory::ViewAndApp, "view.toggle_line_width",
            L"\u5207\u6362\u9650\u5236\u884C\u5BBD", L"Toggle line width limit", KeyChord{}, false, false},

        {HotkeyAction::Redo, HotkeyCategory::Editing, "editor.redo",
            L"\u91CD\u505A", L"Redo", mkChord(kModCtrl | kModShift, 'Z'), true, true},
        {HotkeyAction::PastePlain, HotkeyCategory::Editing, "editor.paste_plain",
            L"\u7C98\u8D34\u4E3A\u7EAF\u6587\u672C", L"Paste as plain text", mkChord(kModCtrl | kModShift, 'V'), true, false},
        {HotkeyAction::DeleteLine, HotkeyCategory::Editing, "editor.delete_line",
            L"\u5220\u9664\u5F53\u524D\u884C", L"Delete current line", mkChord(kModCtrl, 'D'), true, true},
        {HotkeyAction::Indent, HotkeyCategory::Editing, "editor.indent",
            L"\u589E\u52A0\u7F29\u8FDB", L"Indent line", mkChord(kModCtrl, VK_OEM_6), true, true},
        {HotkeyAction::Unindent, HotkeyCategory::Editing, "editor.unindent",
            L"\u51CF\u5C11\u7F29\u8FDB", L"Unindent line", mkChord(kModCtrl, VK_OEM_4), true, true},
        {HotkeyAction::SwapLineUp, HotkeyCategory::Editing, "editor.swap_line_up",
            L"\u4E0A\u79FB\u5F53\u524D\u884C", L"Move line up", KeyChord{}, true, true},
        {HotkeyAction::SwapLineDown, HotkeyCategory::Editing, "editor.swap_line_down",
            L"\u4E0B\u79FB\u5F53\u524D\u884C", L"Move line down", KeyChord{}, true, true},
        {HotkeyAction::DuplicateLine, HotkeyCategory::Editing, "editor.duplicate_line",
            L"\u590D\u5236\u5F53\u524D\u884C", L"Duplicate line", KeyChord{}, true, true},

        {HotkeyAction::ToggleBold, HotkeyCategory::Formatting, "format.bold",
            L"\u5207\u6362\u52A0\u7C97", L"Toggle bold", mkChord(kModCtrl, 'B'), true, false},
        {HotkeyAction::ToggleItalic, HotkeyCategory::Formatting, "format.italic",
            L"\u5207\u6362\u659C\u4F53", L"Toggle italic", mkChord(kModCtrl, 'I'), true, false},
        {HotkeyAction::InsertLink, HotkeyCategory::Formatting, "format.link",
            L"\u63D2\u5165\u94FE\u63A5", L"Insert link", mkChord(kModCtrl, 'K'), true, false},
        {HotkeyAction::ToggleCheckbox, HotkeyCategory::Formatting, "format.checkbox",
            L"\u5207\u6362\u5F85\u529E\u590D\u9009\u6846", L"Toggle task checkbox", mkChord(kModCtrl, 'L'), true, false},
        {HotkeyAction::ToggleComment, HotkeyCategory::Formatting, "format.comment",
            L"\u5207\u6362\u6CE8\u91CA", L"Toggle comment", mkChord(kModCtrl, VK_OEM_2), true, false},
        {HotkeyAction::ToggleStrike, HotkeyCategory::Formatting, "format.strikethrough",
            L"\u5207\u6362\u5220\u9664\u7EBF", L"Toggle strikethrough", KeyChord{}, true, false},
        {HotkeyAction::ToggleHighlight, HotkeyCategory::Formatting, "format.highlight",
            L"\u5207\u6362\u9AD8\u4EAE", L"Toggle highlight", KeyChord{}, true, false},
        {HotkeyAction::ToggleCode, HotkeyCategory::Formatting, "format.code",
            L"\u5207\u6362\u884C\u5185\u4EE3\u7801", L"Toggle inline code", KeyChord{}, true, false},
        {HotkeyAction::InsertCodeBlock, HotkeyCategory::Formatting, "format.code_block",
            L"\u63D2\u5165\u4EE3\u7801\u5757", L"Insert code block", KeyChord{}, true, false},
        {HotkeyAction::ToggleQuote, HotkeyCategory::Formatting, "format.quote",
            L"\u5207\u6362\u5F15\u7528", L"Toggle blockquote", KeyChord{}, true, false},
        {HotkeyAction::ToggleBulletList, HotkeyCategory::Formatting, "format.bullet_list",
            L"\u5207\u6362\u65E0\u5E8F\u5217\u8868", L"Toggle bullet list", KeyChord{}, true, false},
        {HotkeyAction::ToggleOrderedList, HotkeyCategory::Formatting, "format.ordered_list",
            L"\u5207\u6362\u6709\u5E8F\u5217\u8868", L"Toggle numbered list", KeyChord{}, true, false},
        {HotkeyAction::InsertHr, HotkeyCategory::Formatting, "format.hr",
            L"\u63D2\u5165\u5206\u5272\u7EBF", L"Insert horizontal rule", KeyChord{}, true, false},
        {HotkeyAction::ToggleHeading1, HotkeyCategory::Formatting, "format.h1",
            L"\u5207\u6362\u4E00\u7EA7\u6807\u9898 (H1)", L"Toggle heading 1 (H1)", KeyChord{}, true, false},
        {HotkeyAction::ToggleHeading2, HotkeyCategory::Formatting, "format.h2",
            L"\u5207\u6362\u4E8C\u7EA7\u6807\u9898 (H2)", L"Toggle heading 2 (H2)", KeyChord{}, true, false},
        {HotkeyAction::ToggleHeading3, HotkeyCategory::Formatting, "format.h3",
            L"\u5207\u6362\u4E09\u7EA7\u6807\u9898 (H3)", L"Toggle heading 3 (H3)", KeyChord{}, true, false},
        {HotkeyAction::ToggleHeading4, HotkeyCategory::Formatting, "format.h4",
            L"\u5207\u6362\u56DB\u7EA7\u6807\u9898 (H4)", L"Toggle heading 4 (H4)", KeyChord{}, true, false},
        {HotkeyAction::ToggleHeading5, HotkeyCategory::Formatting, "format.h5",
            L"\u5207\u6362\u4E94\u7EA7\u6807\u9898 (H5)", L"Toggle heading 5 (H5)", KeyChord{}, true, false},
        {HotkeyAction::ToggleHeading6, HotkeyCategory::Formatting, "format.h6",
            L"\u5207\u6362\u516D\u7EA7\u6807\u9898 (H6)", L"Toggle heading 6 (H6)", KeyChord{}, true, false},
    };
    return kSpecs;
}

const HotkeySpec* HotkeyManager::specFor(HotkeyAction action) {
    for (const auto& sp : specs()) {
        if (sp.action == action) return &sp;
    }
    return nullptr;
}

HotkeyAction HotkeyManager::actionFromId(std::string_view id) {
    for (const auto& sp : specs()) {
        if (id == sp.id) return sp.action;
    }
    return HotkeyAction::None;
}

const wchar_t* HotkeyManager::categoryLabel(HotkeyCategory category, bool english) {
    switch (category) {
    case HotkeyCategory::FileAndTabs: return english ? L"File & Tabs" : L"\u6587\u4EF6\u4E0E\u6807\u7B7E\u9875";
    case HotkeyCategory::ViewAndApp: return english ? L"View & App" : L"\u89C6\u56FE\u4E0E\u5916\u89C2";
    case HotkeyCategory::Editing: return english ? L"Editing" : L"\u7F16\u8F91\u64CD\u4F5C";
    case HotkeyCategory::Formatting: return english ? L"Formatting" : L"Markdown \u6392\u7248";
    default: return L"";
    }
}

const wchar_t* HotkeyManager::actionLabel(HotkeyAction action, bool english) {
    const HotkeySpec* sp = specFor(action);
    if (!sp) return L"";
    return (english && sp->labelEn && sp->labelEn[0] != L'\0') ? sp->labelEn : sp->label;
}

// ----------------------------------------------------------------------------
// [SECTION:BINDINGS_CONFLICTS_MATCHING] Binding storage, customization queries, conflict resolution, and chord matching
// ----------------------------------------------------------------------------

HotkeyManager::HotkeyManager() {
    resetAll();
}

KeyChord HotkeyManager::chordFor(HotkeyAction action) const {
    const size_t idx = static_cast<size_t>(action);
    if (idx >= bindings_.size()) return {};
    return bindings_[idx];
}

KeyChord HotkeyManager::defaultChordFor(HotkeyAction action) const {
    const HotkeySpec* sp = specFor(action);
    return sp ? sp->defaultChord : KeyChord{};
}

bool HotkeyManager::isCustomized(HotkeyAction action) const {
    if (action == HotkeyAction::None || static_cast<size_t>(action) >= kHotkeyActionCount) return false;
    return chordFor(action) != defaultChordFor(action);
}

size_t HotkeyManager::customizedCount() const {
    size_t n = 0;
    for (const auto& sp : specs()) {
        if (isCustomized(sp.action)) ++n;
    }
    return n;
}

bool HotkeyManager::hasAnyCustomization() const {
    return customizedCount() > 0;
}

void HotkeyManager::setChord(HotkeyAction action, KeyChord chord) {
    const size_t idx = static_cast<size_t>(action);
    if (action == HotkeyAction::None || idx >= bindings_.size()) return;
    if (chord.empty()) {
        bindings_[idx] = {};
    } else {
        bindings_[idx] = chord;
    }
}

void HotkeyManager::clearChord(HotkeyAction action) {
    setChord(action, {});
}

void HotkeyManager::resetAction(HotkeyAction action) {
    setChord(action, defaultChordFor(action));
}

void HotkeyManager::resetAll() {
    bindings_.assign(kHotkeyActionCount, KeyChord{});
    for (const auto& sp : specs()) {
        const size_t idx = static_cast<size_t>(sp.action);
        if (idx < bindings_.size()) {
            bindings_[idx] = sp.defaultChord;
        }
    }
}

std::vector<HotkeyAction> HotkeyManager::conflictsFor(HotkeyAction action) const {
    std::vector<HotkeyAction> out;
    const KeyChord mine = chordFor(action);
    if (mine.empty()) return out;
    for (const auto& sp : specs()) {
        if (sp.action == action) continue;
        if (chordFor(sp.action) == mine) {
            out.push_back(sp.action);
        }
    }
    return out;
}

bool HotkeyManager::hasConflict(HotkeyAction action) const {
    const KeyChord mine = chordFor(action);
    if (mine.empty()) return false;
    for (const auto& sp : specs()) {
        if (sp.action != action && chordFor(sp.action) == mine) return true;
    }
    return false;
}

size_t HotkeyManager::conflictActionCount() const {
    size_t n = 0;
    for (const auto& sp : specs()) {
        if (hasConflict(sp.action)) ++n;
    }
    return n;
}

bool HotkeyManager::hasAnyConflict() const {
    return conflictActionCount() > 0;
}

int HotkeyManager::resolveConflictsKeeping(HotkeyAction keepAction) {
    const KeyChord target = chordFor(keepAction);
    if (target.empty()) return 0;
    int cleared = 0;
    for (const auto& sp : specs()) {
        if (sp.action == keepAction) continue;
        if (chordFor(sp.action) == target) {
            clearChord(sp.action);
            ++cleared;
        }
    }
    return cleared;
}

std::vector<HotkeyAction> HotkeyManager::matchChord(const KeyChord& chord) const {
    std::vector<HotkeyAction> matches;
    if (chord.empty()) return matches;
    for (const auto& sp : specs()) {
        if (chordFor(sp.action) == chord) {
            matches.push_back(sp.action);
        }
    }
    if (!matches.empty()) return matches;

    // Fallback: map Numpad +, -, and 0 to OEM +, -, and '0' when no explicit numpad binding exists.
    uint16_t fallbackVk = 0;
    if (chord.vk == VK_ADD) fallbackVk = VK_OEM_PLUS;
    else if (chord.vk == VK_SUBTRACT) fallbackVk = VK_OEM_MINUS;
    else if (chord.vk == VK_NUMPAD0) fallbackVk = '0';

    if (fallbackVk != 0) {
        const KeyChord fb{chord.modifiers, fallbackVk};
        for (const auto& sp : specs()) {
            if (chordFor(sp.action) == fb) {
                matches.push_back(sp.action);
            }
        }
    }
    return matches;
}

// Perf: allocation-free dispatch lookup capped at 4 simultaneous matches for WM_KEYDOWN handling.
size_t HotkeyManager::matchChordInto(const KeyChord& chord, std::array<HotkeyAction, 4>& out) const {
    if (chord.empty()) return 0;
    size_t count = 0;
    for (const auto& sp : specs()) {
        if (chordFor(sp.action) == chord) {
            if (count < out.size()) out[count++] = sp.action;
            else break;
        }
    }
    if (count > 0) return count;

    uint16_t fallbackVk = 0;
    if (chord.vk == VK_ADD) fallbackVk = VK_OEM_PLUS;
    else if (chord.vk == VK_SUBTRACT) fallbackVk = VK_OEM_MINUS;
    else if (chord.vk == VK_NUMPAD0) fallbackVk = '0';

    if (fallbackVk != 0) {
        const KeyChord fb{chord.modifiers, fallbackVk};
        for (const auto& sp : specs()) {
            if (chordFor(sp.action) == fb) {
                if (count < out.size()) out[count++] = sp.action;
                else break;
            }
        }
    }
    return count;
}

// ----------------------------------------------------------------------------
// [SECTION:CHORD_FORMAT_AND_PARSE] Public chord formatting, serialization, parsing, and validation
// ----------------------------------------------------------------------------

std::wstring HotkeyManager::formatModifiersPrefix(uint8_t modifiers) {
    std::wstring out;
    if (modifiers & kModCtrl) out += L"Ctrl+";
    if (modifiers & kModAlt) out += L"Alt+";
    if (modifiers & kModShift) out += L"Shift+";
    return out;
}

std::wstring HotkeyManager::formatChord(const KeyChord& chord) {
    if (chord.empty()) return {};
    return formatModifiersPrefix(chord.modifiers) + keyTokenDisplay(chord.vk);
}

std::string HotkeyManager::serializeChord(const KeyChord& chord) {
    if (chord.empty()) return {};
    std::string out;
    if (chord.modifiers & kModCtrl) out += "Ctrl+";
    if (chord.modifiers & kModAlt) out += "Alt+";
    if (chord.modifiers & kModShift) out += "Shift+";
    out += keyTokenAscii(chord.vk);
    return out;
}

bool HotkeyManager::parseChord(std::string_view text, KeyChord& out) {
    out = {};
    const std::string_view trimmed = trimAscii(text);
    if (trimmed.empty()) {
        return true;
    }

    uint8_t mods = kModNone;
    std::vector<std::string_view> parts;
    size_t i = 0;
    while (i < trimmed.size()) {
        size_t plus = trimmed.find('+', i);
        if (plus == std::string_view::npos) {
            parts.push_back(trimmed.substr(i));
            break;
        }
        // Preserve a trailing '+' (e.g. "Ctrl++") as a literal plus key token rather than an empty segment.
        if (plus == trimmed.size() - 1) {
            if (plus == i) {
                parts.push_back("+");
            } else {
                parts.push_back(trimmed.substr(i));
            }
            break;
        }
        if (plus > i) {
            parts.push_back(trimmed.substr(i, plus - i));
        }
        i = plus + 1;
    }

    if (parts.empty()) return false;

    // Accept common cross-platform modifier aliases (Control/Mod/Cmd -> Ctrl, Option -> Alt).
    for (size_t idx = 0; idx + 1 < parts.size(); ++idx) {
        const std::string low = asciiLower(trimAscii(parts[idx]));
        if (low == "ctrl" || low == "control" || low == "mod" || low == "cmd") {
            mods |= kModCtrl;
        } else if (low == "alt" || low == "option") {
            mods |= kModAlt;
        } else if (low == "shift") {
            mods |= kModShift;
        } else {
            return false;
        }
    }

    const uint16_t vk = parseKeyToken(parts.back());
    if (vk == 0) return false;
    const KeyChord candidate{mods, vk};
    if (!isValidChord(candidate)) return false;
    out = candidate;
    return true;
}

bool HotkeyManager::isModifierVk(uint16_t vk) {
    switch (vk) {
    case VK_SHIFT:
    case VK_LSHIFT:
    case VK_RSHIFT:
    case VK_CONTROL:
    case VK_LCONTROL:
    case VK_RCONTROL:
    case VK_MENU:
    case VK_LMENU:
    case VK_RMENU:
    case VK_LWIN:
    case VK_RWIN:
    case VK_CAPITAL:
    case VK_NUMLOCK:
    case VK_SCROLL:
    case VK_PROCESSKEY:
        return true;
    default:
        return false;
    }
}

bool HotkeyManager::isValidChord(const KeyChord& chord) {
    if (chord.vk == 0 || (chord.vk >= 0x01 && chord.vk <= 0x06) || isModifierVk(chord.vk)) return false;
    if (chord.vk >= VK_F1 && chord.vk <= VK_F24) return true;
    if (chord.vk == VK_ESCAPE) {
        return (chord.modifiers & (kModCtrl | kModAlt)) != 0;
    }
    return (chord.modifiers & (kModCtrl | kModAlt)) != 0;
}

// ----------------------------------------------------------------------------
// [SECTION:JSON_AND_FILE_PERSISTENCE] JSON codec, atomic file save/load, and portable/installed path resolution
// ----------------------------------------------------------------------------

std::string HotkeyManager::toJson() const {
    std::string out;
    out.reserve(512);
    out += "{\n";
    out += "  \"version\": 1,\n";
    out += "  \"preset\": \"obsidian\",\n";
    out += "  \"bindings\": {";

    bool first = true;
    for (const auto& sp : specs()) {
        if (!isCustomized(sp.action)) continue;
        if (first) {
            out += "\n";
            first = false;
        } else {
            out += ",\n";
        }
        out += "    \"";
        out += jsonEscape(sp.id);
        out += "\": \"";
        out += jsonEscape(serializeChord(chordFor(sp.action)));
        out += "\"";
    }
    if (!first) out += "\n  ";
    out += "}\n";
    out += "}\n";
    return out;
}

bool HotkeyManager::loadFromJson(std::string_view json) {
    // Strip optional UTF-8 BOM before parsing.
    if (json.size() >= 3 &&
        static_cast<unsigned char>(json[0]) == 0xEF &&
        static_cast<unsigned char>(json[1]) == 0xBB &&
        static_cast<unsigned char>(json[2]) == 0xBF) {
        json.remove_prefix(3);
    }

    JsonCursor cur{json, 0};
    if (!cur.consume('{')) return false;

    std::vector<std::pair<HotkeyAction, KeyChord>> parsedOverrides;
    auto parseBindingsObject = [&](JsonCursor& c) -> bool {
        if (!c.consume('{')) return false;
        if (c.consume('}')) return true;
        while (true) {
            std::string key;
            if (!c.parseString(key)) return false;
            if (!c.consume(':')) return false;
            if (c.peek() == '"') {
                std::string val;
                if (!c.parseString(val)) return false;
                const HotkeyAction act = actionFromId(key);
                if (act != HotkeyAction::None) {
                    KeyChord chord{};
                    if (parseChord(val, chord)) {
                        parsedOverrides.push_back({act, chord});
                    }
                }
            } else if (!c.skipValue()) {
                return false;
            }
            if (c.consume('}')) return true;
            if (!c.consume(',')) return false;
        }
    };

    if (!cur.consume('}')) {
        while (true) {
            std::string key;
            if (!cur.parseString(key)) return false;
            if (!cur.consume(':')) return false;
            if (key == "bindings") {
                if (cur.peek() != '{' || !parseBindingsObject(cur)) return false;
            } else if (cur.peek() == '"') {
                std::string val;
                if (!cur.parseString(val)) return false;
                const HotkeyAction act = actionFromId(key);
                if (act != HotkeyAction::None) {
                    KeyChord chord{};
                    if (parseChord(val, chord)) {
                        parsedOverrides.push_back({act, chord});
                    }
                }
            } else if (!cur.skipValue()) {
                return false;
            }
            if (cur.consume('}')) break;
            if (!cur.consume(',')) return false;
        }
    }

    cur.skipWs();
    if (cur.pos != cur.src.size()) return false;

    // Invariant: commit parsed overrides only after the entire JSON document parses cleanly.
    resetAll();
    for (const auto& [act, chord] : parsedOverrides) {
        setChord(act, chord);
    }
    return true;
}

bool HotkeyManager::loadFromFile(const std::wstring& path) {
    if (path.empty()) return false;
    std::wstring ioPath = path;
    const bool hasExtended = (ioPath.compare(0, 4, L"\\\\?\\") == 0 || ioPath.compare(0, 4, L"\\\\.\\") == 0);
    if (!hasExtended) {
        const DWORD needed = GetFullPathNameW(ioPath.c_str(), 0, nullptr, nullptr);
        if (needed > 0) {
            std::wstring full(static_cast<size_t>(needed), L'\0');
            const DWORD len = GetFullPathNameW(ioPath.c_str(), needed, full.data(), nullptr);
            if (len > 0 && len < needed) {
                full.resize(static_cast<size_t>(len));
                ioPath = std::move(full);
            }
        }
        if (ioPath.size() >= 230u) {
            if (ioPath.size() >= 2 && ioPath[0] == L'\\' && ioPath[1] == L'\\') {
                ioPath = L"\\\\?\\UNC\\" + ioPath.substr(2);
            } else if (ioPath.size() >= 3 && ioPath[1] == L':' && ioPath[2] == L'\\') {
                ioPath = L"\\\\?\\" + ioPath;
            }
        }
    }
    HANDLE file = CreateFileW(ioPath.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    if (GetFileType(file) != FILE_TYPE_DISK) {
        CloseHandle(file);
        return false;
    }

    // Guard against corrupt or misdirected files with a 4 MiB ceiling.
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 || size.QuadPart > 4 * 1024 * 1024) {
        CloseHandle(file);
        return false;
    }

    std::string content(static_cast<size_t>(size.QuadPart), '\0');
    DWORD totalRead = 0;
    while (totalRead < content.size()) {
        DWORD chunk = 0;
        const DWORD toRead = static_cast<DWORD>(content.size() - totalRead);
        if (!ReadFile(file, content.data() + totalRead, toRead, &chunk, nullptr)) {
            CloseHandle(file);
            return false;
        }
        if (chunk == 0) {
            break;
        }
        totalRead += chunk;
    }
    CloseHandle(file);
    content.resize(totalRead);
    return loadFromJson(content);
}

bool HotkeyManager::saveToFile(const std::wstring& path, std::wstring* errorOut) const {
    if (!ensureParentDirectoryExists(path)) {
        if (errorOut) *errorOut = formatWinError(GetLastError());
        return false;
    }

    const std::string json = toJson();
    std::wstring err;
    if (!writeDocument(path, json, false, err)) {
        if (errorOut) *errorOut = std::move(err);
        return false;
    }
    return true;
}

// Win32: grows buffer up to 32768 wchar_t to handle extended Windows paths beyond MAX_PATH.
std::wstring executableDirectory() {
    std::wstring buf(MAX_PATH, L'\0');
    while (true) {
        const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) return L".";
        if (len < buf.size() - 1) {
            buf.resize(len);
            break;
        }
        if (buf.size() >= 32768) {
            buf.resize(len);
            break;
        }
        buf.resize(buf.size() * 2);
    }
    const size_t slash = buf.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return L".";
    return buf.substr(0, slash);
}

std::wstring resolveHotkeysFilePath(
    const std::wstring& exeDir,
    const std::wstring& roamingAppDataDir,
    bool installedMode) {
    if (installedMode && !roamingAppDataDir.empty()) {
        return joinPath(joinPath(roamingAppDataDir, L"Edit Markdown"), L"hotkeys.json");
    }
    return joinPath(exeDir, L"hotkeys.json");
}

std::wstring defaultHotkeysFilePath() {
    const std::wstring exeDir = executableDirectory();
    const bool installed = detectInstalledMode(exeDir);
    return resolveHotkeysFilePath(exeDir, installed ? readRoamingAppDataDir() : std::wstring{}, installed);
}

}
