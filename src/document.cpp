// ============================================================================
// @file    src/document.cpp
// @module  core.document
// @layer   Core
// @brief   Win32 implementation of strict UTF-8 conversion and atomic bounded Markdown file I/O.
// @deps    document.h, Win32 (<windows.h>, <objbase.h>), STL (<algorithm>, <cstdint>).
// @exports Implements document.h (toWide, readDocument, writeDocument) and internal handle/UTF-8 helpers.
// @invariants
//   - readDocument rejects non-disk handles (pipes/devices) and re-checks size per chunk against concurrent growth.
//   - writeDocument normalizes paths (supporting long paths and resolving reparse points), stages in a short temp file
//     in the final target directory, flushes before replace, and prefers ReplaceFileW to preserve ACLs/attributes/ADS.
//   - Embedded NUL bytes are rejected even though MultiByteToWideChar accepts them.
// ============================================================================

#include "document.h"
#include <windows.h>
#include <objbase.h>
#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstdio>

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

// Validates that `text` contains no embedded NULs and is strictly decodable UTF-8.
bool valid(std::string_view text) {
    return text.find('\0') == std::string_view::npos && (text.empty() ||
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0));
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
    // Invariant: Allow +3 raw bytes for a potential UTF-8 BOM, then re-enforce maxDocumentBytes post-strip.
    constexpr size_t kMaxRawBytes = static_cast<size_t>(maxDocumentBytes) + 3u;
    if (size.QuadPart < 0 || static_cast<uint64_t>(size.QuadPart) > kMaxRawBytes) {
        return fail(error, ERROR_FILE_TOO_LARGE);
    }
    Document data;
    const size_t expected = static_cast<size_t>(size.QuadPart);
    data.utf8.reserve(expected);
    std::string chunkBuf(std::min<size_t>(std::max<size_t>(expected, 4096u), 64u * 1024u), '\0');
    while (true) {
        DWORD bytes = 0;
        if (!ReadFile(file.handle, chunkBuf.data(), static_cast<DWORD>(chunkBuf.size()), &bytes, nullptr)) {
            return fail(error);
        }
        if (bytes == 0) break;
        // Invariant: Re-check cumulative size per chunk in case another writer extends the file mid-read.
        if (bytes > kMaxRawBytes - data.utf8.size()) {
            return fail(error, ERROR_FILE_TOO_LARGE);
        }
        data.utf8.append(chunkBuf.data(), static_cast<size_t>(bytes));
    }
    if (data.utf8.compare(0, utf8Bom.size(), utf8Bom) == 0) {
        data.bom = true;
        data.utf8.erase(0, utf8Bom.size());
    }
    if (data.utf8.size() > maxDocumentBytes) return fail(error, ERROR_FILE_TOO_LARGE);
    if (!valid(data.utf8)) return fail(error, ERROR_NO_UNICODE_TRANSLATION);
    out = std::move(data);
    return true;
}

bool writeDocument(const std::wstring& path, std::string_view utf8, bool bom, std::wstring& error) {
    if (utf8.size() > maxDocumentBytes) return fail(error, ERROR_FILE_TOO_LARGE);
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
