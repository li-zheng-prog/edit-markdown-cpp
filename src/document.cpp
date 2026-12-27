// ============================================================================
// @file    src/document.cpp
// @module  core.document
// @layer   Core
// @brief   Win32 implementation of strict UTF-8 validation/conversion and atomic unbounded Markdown file I/O.
// @deps    document.h, Win32 (<windows.h>, <objbase.h>), STL (<algorithm>, <climits>, <cstdint>, <cstring>, <limits>, <new>).
// @exports Implements document.h (isValidStrictUtf8, toWide, readDocument, writeDocument) and internal handle helpers.
// @invariants
//   - readDocument rejects non-disk handles (pipes/devices), strips UTF-8 BOM without shifting large buffers,
//     and catches allocation failures cleanly as ERROR_NOT_ENOUGH_MEMORY.
//   - writeDocument normalizes paths (supporting long paths and resolving reparse points), stages in a short temp file
//     in the final target directory, flushes before replace, and prefers ReplaceFileW to preserve ACLs/attributes/ADS.
//   - Embedded NUL bytes, overlong UTF-8 sequences, surrogates, and > U+10FFFF code points are strictly rejected.
// ============================================================================

#include "document.h"
#include <windows.h>
#include <objbase.h>
#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <new>

namespace moying {
namespace {
constexpr std::string_view utf8Bom = "\xef\xbb\xbf";

// RAII Win32 file handle wrapper using INVALID_HANDLE_VALUE as the closed sentinel.
struct File {
    HANDLE handle = INVALID_HANDLE_VALUE;
    ~File() { close(); }
    void close() {
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
        handle = INVALID_HANDLE_VALUE;
    }
};

// Formats a Win32 error code into `error` (falling back to numeric text) and returns false.
bool fail(std::wstring& error, DWORD code = GetLastError()) {
    wchar_t* value = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
        FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0, reinterpret_cast<LPWSTR>(&value), 0, nullptr);
    error = value ? value : L"Windows error " + std::to_wstring(code);
    if (value) LocalFree(value);
    return false;
}

// Validates that `text` contains no embedded NULs and is strictly decodable RFC 3629 UTF-8.
// Uses an 8-byte SWAR fast path for non-NUL ASCII runs so 100 MiB+ documents validate in milliseconds
// without MultiByteToWideChar's 2 GiB INT_MAX length limit.
bool valid(std::string_view text) noexcept {
    const auto* p = reinterpret_cast<const unsigned char*>(text.data());
    const size_t n = text.size();
    size_t i = 0;
    while (i < n) {
        if (i + 8 <= n) {
            uint64_t w = 0;
            std::memcpy(&w, p + i, sizeof(w));
            // Fast path: all 8 bytes are in [0x01, 0x7F] (strict non-NUL ASCII).
            if (((w & 0x8080808080808080ull) == 0ull) &&
                (((w - 0x0101010101010101ull) & ~w & 0x8080808080808080ull) == 0ull)) {
                i += 8;
                continue;
            }
        }
        const unsigned char b0 = p[i];
        if (b0 == 0x00u) return false;
        if (b0 <= 0x7Fu) {
            ++i;
            continue;
        }
        if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1 >= n) return false;
            if ((p[i + 1] & 0xC0u) != 0x80u) return false;
            i += 2;
            continue;
        }
        if (b0 >= 0xE0u && b0 <= 0xEFu) {
            if (i + 2 >= n) return false;
            const unsigned char b1 = p[i + 1];
            const unsigned char b2 = p[i + 2];
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) return false;
            if (b0 == 0xE0u && b1 < 0xA0u) return false; // Overlong 3-byte encoding.
            if (b0 == 0xEDu && b1 >= 0xA0u) return false; // UTF-16 surrogate U+D800..U+DFFF.
            i += 3;
            continue;
        }
        if (b0 >= 0xF0u && b0 <= 0xF4u) {
            if (i + 3 >= n) return false;
            const unsigned char b1 = p[i + 1];
            const unsigned char b2 = p[i + 2];
            const unsigned char b3 = p[i + 3];
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) return false;
            if (b0 == 0xF0u && b1 < 0x90u) return false; // Overlong 4-byte encoding.
            if (b0 == 0xF4u && b1 > 0x8Fu) return false; // Above U+10FFFF.
            i += 4;
            continue;
        }
        return false;
    }
    return true;
}

bool hasExtendedPrefix(const std::wstring& path) {
    return path.compare(0, 4, L"\\\\?\\") == 0 || path.compare(0, 4, L"\\\\.\\") == 0;
}

std::wstring applyLongPathPrefixIfNeeded(std::wstring path, size_t threshold = 230) {
    if (path.empty() || hasExtendedPrefix(path) || path.size() < threshold) {
        return path;
    }
    if (path.size() >= 2 && path[0] == L'\\' && path[1] == L'\\') {
        return L"\\\\?\\UNC\\" + path.substr(2);
    }
    if (path.size() >= 3 && path[1] == L':' && path[2] == L'\\') {
        return L"\\\\?\\" + path;
    }
    return path;
}

// Normalizes relative/drive-relative paths via GetFullPathNameW and adds \\?\ or \\?\UNC\ when near/over MAX_PATH.
std::wstring normalizePathForIo(const std::wstring& path) {
    if (path.empty()) return {};
    if (hasExtendedPrefix(path)) return path;
    const DWORD needed = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (needed == 0) {
        return applyLongPathPrefixIfNeeded(path);
    }
    std::wstring full(static_cast<size_t>(needed), L'\0');
    const DWORD len = GetFullPathNameW(path.c_str(), needed, full.data(), nullptr);
    if (len == 0 || len >= needed) {
        return applyLongPathPrefixIfNeeded(path);
    }
    full.resize(static_cast<size_t>(len));
    return applyLongPathPrefixIfNeeded(std::move(full));
}
}

bool isValidStrictUtf8(std::string_view utf8) noexcept {
    return valid(utf8);
}

std::wstring toWide(std::string_view utf8) {
    if (utf8.empty() || utf8.size() > static_cast<size_t>(INT_MAX)) return {};
    const auto size = static_cast<int>(utf8.size());
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), size, nullptr, 0);
    if (!count) return {};
    std::wstring result(static_cast<size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), size, result.data(), count);
    return result;
}

bool readDocument(const std::wstring& path, Document& out, std::wstring& error) {
    const std::wstring ioPath = normalizePathForIo(path);
    if (ioPath.empty()) return fail(error, ERROR_INVALID_NAME);
    File file{CreateFileW(ioPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
    if (file.handle == INVALID_HANDLE_VALUE) return fail(error);
    // Win32: Reject non-disk handles (pipes, devices, console) before querying file size.
    if (GetFileType(file.handle) != FILE_TYPE_DISK) return fail(error, ERROR_INVALID_DATA);
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.handle, &size)) return fail(error);
    if (size.QuadPart < 0 ||
        static_cast<uint64_t>(size.QuadPart) > static_cast<uint64_t>(std::numeric_limits<size_t>::max() - 1u)) {
        return fail(error, ERROR_FILE_TOO_LARGE);
    }

    Document data;
    try {
        const size_t expected = static_cast<size_t>(size.QuadPart);
        // Strip leading UTF-8 BOM on the initial read so large files avoid an O(N) memmove via erase(0, 3).
        char headBuf[3]{};
        size_t headRead = 0;
        while (headRead < std::min<size_t>(expected, 3u)) {
            DWORD bytes = 0;
            if (!ReadFile(file.handle, headBuf + headRead,
                    static_cast<DWORD>(std::min<size_t>(expected, 3u) - headRead), &bytes, nullptr)) {
                return fail(error);
            }
            if (bytes == 0) break;
            headRead += static_cast<size_t>(bytes);
        }
        const bool hasBom = (headRead == 3u &&
            static_cast<unsigned char>(headBuf[0]) == 0xEFu &&
            static_cast<unsigned char>(headBuf[1]) == 0xBBu &&
            static_cast<unsigned char>(headBuf[2]) == 0xBFu);
        data.bom = hasBom;

        const size_t payloadExpected = hasBom ? (expected - 3u) : expected;
        data.utf8.reserve(payloadExpected);
        if (!hasBom && headRead > 0) {
            data.utf8.append(headBuf, headRead);
        }

        // Read directly into pre-sized payload storage when expected > headRead, then drain any concurrent growth.
        if (payloadExpected > data.utf8.size()) {
            const size_t startOffset = data.utf8.size();
            data.utf8.resize(payloadExpected);
            size_t totalRead = startOffset;
            constexpr DWORD kMaxReadChunk = 4u * 1024u * 1024u;
            while (totalRead < payloadExpected) {
                const DWORD toRead = static_cast<DWORD>(std::min<size_t>(payloadExpected - totalRead, kMaxReadChunk));
                DWORD bytes = 0;
                if (!ReadFile(file.handle, data.utf8.data() + totalRead, toRead, &bytes, nullptr)) {
                    return fail(error);
                }
                if (bytes == 0) break;
                totalRead += static_cast<size_t>(bytes);
            }
            data.utf8.resize(totalRead);
        }

        // Probe EOF with a small stack buffer first so small files avoid allocating a 1 MiB drain buffer.
        char probe[4096];
        DWORD probeBytes = 0;
        if (!ReadFile(file.handle, probe, static_cast<DWORD>(sizeof(probe)), &probeBytes, nullptr)) {
            return fail(error);
        }
        if (probeBytes > 0) {
            data.utf8.append(probe, static_cast<size_t>(probeBytes));
            std::string extraBuf;
            constexpr size_t kExtraChunk = 256u * 1024u;
            extraBuf.resize(kExtraChunk);
            while (true) {
                DWORD bytes = 0;
                if (!ReadFile(file.handle, extraBuf.data(), static_cast<DWORD>(extraBuf.size()), &bytes, nullptr)) {
                    return fail(error);
                }
                if (bytes == 0) break;
                data.utf8.append(extraBuf.data(), static_cast<size_t>(bytes));
            }
        }
    } catch (const std::bad_alloc&) {
        return fail(error, ERROR_NOT_ENOUGH_MEMORY);
    }

    if (!valid(data.utf8)) return fail(error, ERROR_NO_UNICODE_TRANSLATION);
    out = std::move(data);
    return true;
}

bool writeDocument(const std::wstring& path, std::string_view utf8, bool bom, std::wstring& error) {
    if (!valid(utf8)) return fail(error, ERROR_NO_UNICODE_TRANSLATION);
    std::wstring targetPath = normalizePathForIo(path);
    if (targetPath.empty()) return fail(error, ERROR_INVALID_NAME);

    DWORD attrs = GetFileAttributesW(targetPath.c_str());
    bool targetExists = (attrs != INVALID_FILE_ATTRIBUTES);
    if (targetExists) {
        if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
            return fail(error, ERROR_ACCESS_DENIED);
        }
        // Win32: Resolve symlinks/reparse points so the temp file is staged on the final target's directory/volume.
        if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
            File linkTarget{CreateFileW(
                targetPath.c_str(),
                FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL,
                nullptr)};
            if (linkTarget.handle == INVALID_HANDLE_VALUE) {
                return fail(error);
            }
            const DWORD needed = GetFinalPathNameByHandleW(
                linkTarget.handle, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
            if (needed == 0) {
                return fail(error);
            }
            std::wstring finalPath(static_cast<size_t>(needed), L'\0');
            const DWORD len = GetFinalPathNameByHandleW(
                linkTarget.handle, finalPath.data(), needed, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
            if (len == 0 || len >= needed) {
                return fail(error);
            }
            finalPath.resize(static_cast<size_t>(len));
            targetPath = std::move(finalPath);
            attrs = GetFileAttributesW(targetPath.c_str());
            targetExists = (attrs != INVALID_FILE_ATTRIBUTES);
            if (targetExists && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
                return fail(error, ERROR_ACCESS_DENIED);
            }
        }
        // Win32: Fail fast on read-only targets without sleeping through the transient-lock retry loop.
        if (targetExists && (attrs & FILE_ATTRIBUTE_READONLY)) {
            return fail(error, ERROR_ACCESS_DENIED);
        }
    }

    GUID id{};
    if (FAILED(CoCreateGuid(&id))) return fail(error, ERROR_GEN_FAILURE);
    wchar_t hexId[20]{};
    std::swprintf(hexId, std::size(hexId), L"%08x%04x%04x",
        static_cast<unsigned>(id.Data1),
        static_cast<unsigned>(id.Data2),
        static_cast<unsigned>(id.Data3));
    // Win32: Stage short temp file in the destination's directory so ReplaceFileW/MoveFileExW stays on the same volume.
    const auto lastSlash = targetPath.find_last_of(L"\\/");
    std::wstring temp = (lastSlash == std::wstring::npos ? L"" : targetPath.substr(0, lastSlash + 1)) +
        L".m-" + hexId + L".tmp";
    temp = applyLongPathPrefixIfNeeded(std::move(temp), 240);
    File file{CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (file.handle == INVALID_HANDLE_VALUE) return fail(error);
    const auto write = [&file](std::string_view bytes) {
        size_t writtenTotal = 0;
        while (writtenTotal < bytes.size()) {
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(bytes.size() - writtenTotal, 4u * 1024u * 1024u));
            DWORD count = 0;
            if (!WriteFile(file.handle, bytes.data() + writtenTotal, chunk, &count, nullptr)) return false;
            if (count == 0) {
                SetLastError(ERROR_WRITE_FAULT);
                return false;
            }
            writtenTotal += static_cast<size_t>(count);
        }
        return true;
    };
    if ((bom && !write(utf8Bom)) || !write(utf8) || !FlushFileBuffers(file.handle)) {
        const auto code = GetLastError();
        file.close();
        DeleteFileW(temp.c_str());
        return fail(error, code);
    }
    file.close();

    auto isTransientLockErr = [](DWORD err) {
        return err == ERROR_SHARING_VIOLATION || err == ERROR_ACCESS_DENIED || err == ERROR_LOCK_VIOLATION;
    };

    DWORD replaceErr = ERROR_SUCCESS;
    bool replaced = false;
    bool fallbackToMove = !targetExists;

    // Win32: Prefer ReplaceFileW on existing files to preserve ACLs, attributes, creation time, and NTFS ADS.
    if (targetExists) {
        for (int attempt = 0; attempt < 6; ++attempt) {
            if (ReplaceFileW(
                    targetPath.c_str(),
                    temp.c_str(),
                    nullptr,
                    REPLACEFILE_WRITE_THROUGH | REPLACEFILE_IGNORE_MERGE_ERRORS,
                    nullptr,
                    nullptr)) {
                replaced = true;
                break;
            }
            replaceErr = GetLastError();
            if (replaceErr == ERROR_FILE_NOT_FOUND ||
                replaceErr == ERROR_INVALID_FUNCTION ||
                replaceErr == ERROR_NOT_SUPPORTED ||
                replaceErr == ERROR_CALL_NOT_IMPLEMENTED) {
                fallbackToMove = true;
                break;
            }
            if (!isTransientLockErr(replaceErr)) {
                break;
            }
            Sleep(static_cast<DWORD>(15 * (attempt + 1)));
        }
    }

    if (!replaced && fallbackToMove) {
        // Win32: Fallback to MoveFileExW for new files or filesystems without ReplaceFileW support.
        for (int attempt = 0; attempt < 6; ++attempt) {
            if (MoveFileExW(temp.c_str(), targetPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                replaced = true;
                break;
            }
            replaceErr = GetLastError();
            if (!isTransientLockErr(replaceErr)) {
                break;
            }
            Sleep(static_cast<DWORD>(15 * (attempt + 1)));
        }
    }

    if (!replaced) {
        DeleteFileW(temp.c_str());
        return fail(error, replaceErr);
    }
    return true;
}

bool writeDocument(const std::wstring& path, const Document& data, std::wstring& error) {
    return writeDocument(path, std::string_view(data.utf8), data.bom, error);
}
}
