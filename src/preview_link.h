// ============================================================================
// @file    src/preview_link.h
// @module  core.preview_link
// @layer   Core
// @brief   Pure-C++ Markdown preview link classification, URL sanitization, heading slug matching, and relative Markdown path validation.
// @deps    STL only (<algorithm>, <cstdint>, <string>, <string_view>)
// @exports PreviewLinkKind, ClassifiedPreviewLink, classifyPreviewLink,
//          percentDecodeUtf8ToWide, slugifyHeadingText, headingMatchesAnchor
// @invariants
//   - External links passed to ShellExecuteW are strictly restricted to http://, https://, and mailto:
//     with zero control/whitespace/shell-injection characters (<= 0x20, 0x7F, ", \, <, >, `) and bounded length.
//   - Relative links are restricted to local Markdown extensions (.md, .markdown, .mdown, .mkd) without UNC or scheme prefixes.
//   - Hover cursor and click dispatch share classifyPreviewLink so blocked schemes never show a clickable hand cursor.
// ============================================================================

#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>

namespace moying {

enum class PreviewLinkKind : uint8_t {
    Invalid = 0,
    ExternalUrl,       // Sanitized http://, https://, or mailto: safe for ShellExecuteW
    HeadingAnchor,     // In-document #heading-slug anchor
    RelativeMarkdown,  // Safe relative path to a .md/.markdown/.mdown/.mkd file (with optional #fragment)
};

struct ClassifiedPreviewLink {
    PreviewLinkKind kind = PreviewLinkKind::Invalid;
    std::wstring target;    // External URL, heading anchor (without leading '#'), or relative file path (without fragment)
    std::wstring fragment;  // Optional '#fragment' (without leading '#') for RelativeMarkdown links
};

namespace detail {

inline bool asciiStartsWithCIW(std::wstring_view s, std::wstring_view prefix) noexcept {
    if (s.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        wchar_t a = s[i];
        wchar_t b = prefix[i];
        if (a >= L'A' && a <= L'Z') a = static_cast<wchar_t>(a - L'A' + L'a');
        if (b >= L'A' && b <= L'Z') b = static_cast<wchar_t>(b - L'A' + L'a');
        if (a != b) return false;
    }
    return true;
}

inline bool asciiEndsWithCIW(std::wstring_view s, std::wstring_view suffix) noexcept {
    if (s.size() < suffix.size()) return false;
    const size_t off = s.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        wchar_t a = s[off + i];
        wchar_t b = suffix[i];
        if (a >= L'A' && a <= L'Z') a = static_cast<wchar_t>(a - L'A' + L'a');
        if (b >= L'A' && b <= L'Z') b = static_cast<wchar_t>(b - L'A' + L'a');
        if (a != b) return false;
    }
    return true;
}

inline int hexDigitValW(wchar_t ch) noexcept {
    if (ch >= L'0' && ch <= L'9') return ch - L'0';
    if (ch >= L'a' && ch <= L'f') return 10 + (ch - L'a');
    if (ch >= L'A' && ch <= L'F') return 10 + (ch - L'A');
    return -1;
}

inline bool hasDangerousExternalUrlChar(std::wstring_view url) noexcept {
    for (wchar_t ch : url) {
        const uint32_t u = static_cast<uint32_t>(ch);
        if (u <= 0x20u || u == 0x7Fu || (u >= 0x80u && u <= 0x9Fu)) return true;
        if (ch == L'"' || ch == L'\\' || ch == L'<' || ch == L'>' || ch == L'`') return true;
    }
    return false;
}

inline bool hasEncodedCrLf(std::wstring_view url) noexcept {
    for (size_t i = 0; i + 2 < url.size(); ++i) {
        if (url[i] == L'%') {
            const int hi = hexDigitValW(url[i + 1]);
            const int lo = hexDigitValW(url[i + 2]);
            if (hi >= 0 && lo >= 0) {
                const int byteVal = (hi << 4) | lo;
                if (byteVal == 0x0A || byteVal == 0x0D || byteVal == 0x00) {
                    return true;
                }
            }
        }
    }
    return false;
}

inline bool hasAllowedMarkdownExtensionW(std::wstring_view path) noexcept {
    return asciiEndsWithCIW(path, L".md") ||
           asciiEndsWithCIW(path, L".markdown") ||
           asciiEndsWithCIW(path, L".mdown") ||
           asciiEndsWithCIW(path, L".mkd");
}

inline void appendCodePointUtf16(std::wstring& out, uint32_t cp) {
    if (cp <= 0xFFFFu) {
        if (cp < 0xD800u || cp > 0xDFFFu) {
            out.push_back(static_cast<wchar_t>(cp));
        }
    } else if (cp <= 0x10FFFFu) {
        cp -= 0x10000u;
        out.push_back(static_cast<wchar_t>(0xD800u | (cp >> 10)));
        out.push_back(static_cast<wchar_t>(0xDC00u | (cp & 0x3FFu)));
    }
}

} // namespace detail

// Percent-decodes UTF-8 %XX sequences inside a wide URL/anchor string while preserving non-ASCII UTF-16 text.
inline std::wstring percentDecodeUtf8ToWide(std::wstring_view input) {
    std::wstring out;
    out.reserve(input.size());
    std::string utf8Run;
    auto flushUtf8 = [&]() {
        if (utf8Run.empty()) return;
        size_t i = 0;
        const size_t n = utf8Run.size();
        while (i < n) {
            const unsigned char b0 = static_cast<unsigned char>(utf8Run[i]);
            if (b0 < 0x80u) {
                out.push_back(static_cast<wchar_t>(b0));
                ++i;
            } else if ((b0 & 0xE0u) == 0xC0u && i + 1 < n &&
                       (static_cast<unsigned char>(utf8Run[i + 1]) & 0xC0u) == 0x80u) {
                const uint32_t cp = ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(utf8Run[i + 1]) & 0x3Fu);
                if (cp >= 0x80u) detail::appendCodePointUtf16(out, cp);
                i += 2;
            } else if ((b0 & 0xF0u) == 0xE0u && i + 2 < n &&
                       (static_cast<unsigned char>(utf8Run[i + 1]) & 0xC0u) == 0x80u &&
                       (static_cast<unsigned char>(utf8Run[i + 2]) & 0xC0u) == 0x80u) {
                const uint32_t cp = ((b0 & 0x0Fu) << 12) |
                                    ((static_cast<unsigned char>(utf8Run[i + 1]) & 0x3Fu) << 6) |
                                    (static_cast<unsigned char>(utf8Run[i + 2]) & 0x3Fu);
                if (cp >= 0x800u && (cp < 0xD800u || cp > 0xDFFFu)) detail::appendCodePointUtf16(out, cp);
                i += 3;
            } else if ((b0 & 0xF8u) == 0xF0u && i + 3 < n &&
                       (static_cast<unsigned char>(utf8Run[i + 1]) & 0xC0u) == 0x80u &&
                       (static_cast<unsigned char>(utf8Run[i + 2]) & 0xC0u) == 0x80u &&
                       (static_cast<unsigned char>(utf8Run[i + 3]) & 0xC0u) == 0x80u) {
                const uint32_t cp = ((b0 & 0x07u) << 18) |
                                    ((static_cast<unsigned char>(utf8Run[i + 1]) & 0x3Fu) << 12) |
                                    ((static_cast<unsigned char>(utf8Run[i + 2]) & 0x3Fu) << 6) |
                                    (static_cast<unsigned char>(utf8Run[i + 3]) & 0x3Fu);
                if (cp >= 0x10000u && cp <= 0x10FFFFu) detail::appendCodePointUtf16(out, cp);
                i += 4;
            } else {
                ++i;
            }
        }
        utf8Run.clear();
    };

    for (size_t i = 0; i < input.size();) {
        if (input[i] == L'%' && i + 2 < input.size()) {
            const int hi = detail::hexDigitValW(input[i + 1]);
            const int lo = detail::hexDigitValW(input[i + 2]);
            if (hi >= 0 && lo >= 0) {
                utf8Run.push_back(static_cast<char>((hi << 4) | lo));
                i += 3;
                continue;
            }
        }
        flushUtf8();
        out.push_back(input[i]);
        ++i;
    }
    flushUtf8();
    return out;
}

// GitHub-Flavored Markdown heading slugifier supporting ASCII, CJK, and Unicode letters/digits.
inline std::wstring slugifyHeadingText(std::wstring_view headingText) {
    std::wstring out;
    out.reserve(headingText.size());
    for (wchar_t ch : headingText) {
        if (ch == L' ' || ch == L'\t') {
            out.push_back(L'-');
        } else if (ch == L'-' || ch == L'_') {
            out.push_back(ch);
        } else if (ch >= L'A' && ch <= L'Z') {
            out.push_back(static_cast<wchar_t>(ch - L'A' + L'a'));
        } else if ((ch >= L'a' && ch <= L'z') || (ch >= L'0' && ch <= L'9')) {
            out.push_back(ch);
        } else if (static_cast<uint32_t>(ch) >= 0x80u) {
            const uint32_t u = static_cast<uint32_t>(ch);
            // Strip common CJK/fullwidth/general punctuation while retaining CJK ideographs & non-ASCII letters.
            const bool isPunct = (u >= 0x2000u && u <= 0x206Fu) ||
                                 (u >= 0x3000u && u <= 0x303Fu) ||
                                 (u >= 0xFF01u && u <= 0xFF0Fu) ||
                                 (u >= 0xFF1Au && u <= 0xFF20u) ||
                                 (u >= 0xFF3Bu && u <= 0xFF40u) ||
                                 (u >= 0xFF5Bu && u <= 0xFF65u);
            if (!isPunct) {
                out.push_back(ch);
            }
        }
    }
    return out;
}

inline bool headingMatchesAnchor(std::wstring_view headingText, std::wstring_view rawAnchor, int duplicateIndex = 0) {
    if (rawAnchor.empty()) return false;
    std::wstring decoded = percentDecodeUtf8ToWide(rawAnchor);
    if (!decoded.empty() && decoded.front() == L'#') decoded.erase(decoded.begin());
    if (decoded.empty()) return false;

    std::wstring normAnchor;
    normAnchor.reserve(decoded.size());
    for (wchar_t ch : decoded) {
        if (ch >= L'A' && ch <= L'Z') normAnchor.push_back(static_cast<wchar_t>(ch - L'A' + L'a'));
        else normAnchor.push_back(ch);
    }

    const std::wstring baseSlug = slugifyHeadingText(headingText);
    const std::wstring indexedSlug = (duplicateIndex > 0)
        ? (baseSlug + L"-" + std::to_wstring(duplicateIndex))
        : baseSlug;
    if (!indexedSlug.empty() && indexedSlug == normAnchor) return true;

    const std::wstring anchorSlug = slugifyHeadingText(decoded);
    if (!indexedSlug.empty() && !anchorSlug.empty() && indexedSlug == anchorSlug) return true;

    // Also accept raw trimmed lowercase match for non-slug anchors like `#My Section`.
    if (duplicateIndex == 0) {
        std::wstring rawLower;
        rawLower.reserve(headingText.size());
        for (wchar_t ch : headingText) {
            if (ch >= L'A' && ch <= L'Z') rawLower.push_back(static_cast<wchar_t>(ch - L'A' + L'a'));
            else rawLower.push_back(ch);
        }
        if (rawLower == normAnchor) return true;
    }
    return false;
}

// Classifies and strictly sanitizes a Markdown preview href for both hover feedback and click execution.
inline ClassifiedPreviewLink classifyPreviewLink(std::wstring_view rawHref) {
    ClassifiedPreviewLink out{};
    size_t start = 0;
    size_t end = rawHref.size();
    while (start < end && (rawHref[start] == L' ' || rawHref[start] == L'\t')) ++start;
    while (end > start && (rawHref[end - 1] == L' ' || rawHref[end - 1] == L'\t')) --end;
    if (start >= end) return out;

    const std::wstring_view trimmed = rawHref.substr(start, end - start);
    constexpr size_t kMaxLinkChars = 2048u;
    if (trimmed.size() > kMaxLinkChars) return out;

    // 1. In-document heading anchor (`#section-id`)
    if (trimmed.front() == L'#') {
        const std::wstring_view frag = trimmed.substr(1);
        if (frag.empty()) return out;
        for (wchar_t ch : frag) {
            const uint32_t u = static_cast<uint32_t>(ch);
            if (u < 0x20u || u == 0x7Fu) return out;
        }
        out.kind = PreviewLinkKind::HeadingAnchor;
        out.target.assign(frag);
        return out;
    }

    // 2. External http://, https://, mailto:, plus www. and bare email shorthand.
    const bool isHttp = detail::asciiStartsWithCIW(trimmed, L"http://");
    const bool isHttps = detail::asciiStartsWithCIW(trimmed, L"https://");
    const bool isMailto = detail::asciiStartsWithCIW(trimmed, L"mailto:");
    if (isHttp || isHttps || isMailto) {
        if (detail::hasDangerousExternalUrlChar(trimmed)) return out;
        if (isMailto) {
            if (trimmed.size() <= 7u || detail::hasEncodedCrLf(trimmed)) return out;
        } else {
            const size_t schemeLen = isHttps ? 8u : 7u;
            if (trimmed.size() <= schemeLen || trimmed[schemeLen] == L'/') return out;
        }
        out.kind = PreviewLinkKind::ExternalUrl;
        out.target.assign(trimmed);
        return out;
    }

    if (detail::asciiStartsWithCIW(trimmed, L"www.")) {
        if (trimmed.size() <= 4u || detail::hasDangerousExternalUrlChar(trimmed)) return out;
        out.kind = PreviewLinkKind::ExternalUrl;
        out.target = L"https://" + std::wstring(trimmed);
        return out;
    }

    // Reject explicit schemes (javascript:, file:, data:, cmd:, ms-msdt:, etc.) and drive/UNC paths.
    const size_t firstSlash = trimmed.find_first_of(L"/\\?#");
    const size_t colonPos = trimmed.find(L':');
    const bool hasSchemeOrDrive = (colonPos != std::wstring_view::npos) &&
                                  (firstSlash == std::wstring_view::npos || colonPos < firstSlash);
    if (hasSchemeOrDrive) {
        return out;
    }

    // Bare email shorthand (user@example.com)
    if (trimmed.find(L'@') != std::wstring_view::npos &&
        trimmed.front() != L'/' && trimmed.front() != L'\\' && trimmed.front() != L'.' &&
        !detail::hasDangerousExternalUrlChar(trimmed) && !detail::hasEncodedCrLf(trimmed) &&
        trimmed.find(L'/') == std::wstring_view::npos) {
        out.kind = PreviewLinkKind::ExternalUrl;
        out.target = L"mailto:" + std::wstring(trimmed);
        return out;
    }

    // 3. Relative local Markdown file links (`./other.md`, `../docs/a.md#sec`, `guide.markdown`)
    // Reject UNC (`//server`, `\\server`) and absolute root-relative paths (`/etc/passwd`).
    if (trimmed.front() == L'/' || trimmed.front() == L'\\') {
        return out;
    }
    std::wstring_view pathPart = trimmed;
    std::wstring_view fragPart;
    if (const size_t hashPos = pathPart.find(L'#'); hashPos != std::wstring_view::npos) {
        fragPart = pathPart.substr(hashPos + 1);
        pathPart = pathPart.substr(0, hashPos);
    }
    if (const size_t qPos = pathPart.find(L'?'); qPos != std::wstring_view::npos) {
        pathPart = pathPart.substr(0, qPos);
    }
    if (pathPart.empty()) return out;

    const std::wstring decodedPath = percentDecodeUtf8ToWide(pathPart);
    if (decodedPath.empty() || decodedPath.size() > 512u) return out;
    for (wchar_t ch : decodedPath) {
        const uint32_t u = static_cast<uint32_t>(ch);
        if (u < 0x20u || u == 0x7Fu ||
            ch == L'"' || ch == L'<' || ch == L'>' || ch == L'|' ||
            ch == L'*' || ch == L'?' || ch == L':' || ch == L'`') {
            return out;
        }
    }
    if (!detail::hasAllowedMarkdownExtensionW(decodedPath)) {
        return out;
    }
    for (wchar_t ch : fragPart) {
        const uint32_t u = static_cast<uint32_t>(ch);
        if (u < 0x20u || u == 0x7Fu) return out;
    }

    out.kind = PreviewLinkKind::RelativeMarkdown;
    out.target = decodedPath;
    out.fragment.assign(fragPart);
    return out;
}

} // namespace moying
