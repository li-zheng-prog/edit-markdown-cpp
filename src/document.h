// ============================================================================
// @file    src/document.h
// @module  core.document
// @layer   Core
// @brief   Unbounded UTF-8 Markdown document model, large-file tier thresholds, and atomic Win32 disk I/O API.
// @deps    STL only (<cstddef>, <string>, <string_view>).
// @exports kLargeSyntaxWindowThresholdBytes, kLargePreviewAsyncThresholdBytes, kWindowedPreviewThresholdBytes,
//          Document, isValidStrictUtf8, toWide, readDocument, writeDocument.
// @invariants
//   - Document::utf8 always stores strict, NUL-free UTF-8 bytes with no artificial small-file size cap.
//   - Any leading 3-byte UTF-8 BOM on disk is stripped into Document::bom on read and re-emitted on write.
//   - All file paths and diagnostic error strings use UTF-16 (std::wstring).
// ============================================================================

#pragma once
#include <cstddef>
#include <string>
#include <string_view>

namespace moying {
// Adaptive large-document protection thresholds (UTF-8 payload bytes):
// - Above kLargeSyntaxWindowThresholdBytes: Scintilla switches to viewport-windowed syntax styling.
// - Above kLargePreviewAsyncThresholdBytes: Markdown preview always parses asynchronously off the UI thread.
// - Above kWindowedPreviewThresholdBytes: Markdown preview renders a bounded window around the active viewport
//   so 20 MiB–100 MiB+ files open instantly without freezing the UI thread or spiking RAM.
inline constexpr size_t kLargeSyntaxWindowThresholdBytes = 2u * 1024u * 1024u;
inline constexpr size_t kLargePreviewAsyncThresholdBytes = 2u * 1024u * 1024u;
inline constexpr size_t kWindowedPreviewThresholdBytes = 8u * 1024u * 1024u;

// Loaded Markdown payload in BOM-stripped UTF-8 plus original UTF-8 BOM presence flag.
struct Document {
    std::string utf8;
    bool bom = false;
};

// Returns true iff `utf8` contains no embedded NULs and is strictly valid RFC 3629 UTF-8 (handles > 2 GiB safely).
bool isValidStrictUtf8(std::string_view utf8) noexcept;

// Converts strict UTF-8 bytes to UTF-16; returns an empty string on empty input or invalid UTF-8.
std::wstring toWide(std::string_view utf8);

// Reads a regular disk file of arbitrary size (bounded only by available memory) and validates strict
// NUL-free UTF-8; leaves `out` unmodified and populates `error` with a Win32 message on failure.
bool readDocument(const std::wstring& path, Document& out, std::wstring& error);

// Atomically writes strict NUL-free UTF-8 (optionally prefixed with a UTF-8 BOM) via a sibling temp file,
// buffer flush, and retrying rename; populates `error` and returns false on validation or I/O failure.
bool writeDocument(const std::wstring& path, std::string_view utf8, bool bom, std::wstring& error);

// Convenience overload forwarding Document::utf8 and Document::bom to writeDocument.
bool writeDocument(const std::wstring& path, const Document& data, std::wstring& error);
}
