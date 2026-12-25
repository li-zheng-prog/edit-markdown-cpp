// ============================================================================
// @file    src/document.h
// @module  core.document
// @layer   Core
// @brief   Bounded UTF-8 Markdown document model and atomic Win32 disk I/O API.
// @deps    STL only (<string>, <string_view>).
// @exports maxDocumentBytes, Document, toWide, readDocument, writeDocument.
// @invariants
//   - Document::utf8 always stores strict, NUL-free UTF-8 bytes capped at maxDocumentBytes (4 MiB).
//   - Any leading 3-byte UTF-8 BOM on disk is stripped into Document::bom on read and re-emitted on write.
//   - All file paths and diagnostic error strings use UTF-16 (std::wstring).
// ============================================================================

#pragma once
#include <string>
#include <string_view>

namespace moying {
// Hard upper bound on in-memory UTF-8 document payload bytes (4 MiB), excluding optional 3-byte BOM.
inline constexpr unsigned maxDocumentBytes = 4 * 1024 * 1024;

// Loaded Markdown payload in BOM-stripped UTF-8 plus original UTF-8 BOM presence flag.
struct Document {
    std::string utf8;
    bool bom = false;
};

// Converts strict UTF-8 bytes to UTF-16; returns an empty string on empty input or invalid UTF-8.
std::wstring toWide(std::string_view utf8);

// Reads a regular disk file up to maxDocumentBytes (+ optional 3-byte UTF-8 BOM) and validates strict
// NUL-free UTF-8; leaves `out` unmodified and populates `error` with a Win32 message on failure.
bool readDocument(const std::wstring& path, Document& out, std::wstring& error);

// Atomically writes strict NUL-free UTF-8 (optionally prefixed with a UTF-8 BOM) via a sibling temp file,
// buffer flush, and retrying rename; populates `error` and returns false on validation or I/O failure.
bool writeDocument(const std::wstring& path, std::string_view utf8, bool bom, std::wstring& error);

// Convenience overload forwarding Document::utf8 and Document::bom to writeDocument.
bool writeDocument(const std::wstring& path, const Document& data, std::wstring& error);
}
