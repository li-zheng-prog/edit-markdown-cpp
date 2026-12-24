// 文档读写模块：负责 Markdown 文件的 UTF-8 合法性校验、BOM 识别与保留、
// 宽字符转换，以及基于同目录临时文件的原子写盘。
#include "document.h"
#include <windows.h>
#include <objbase.h>
#include <algorithm>
#include <cstdint>

namespace moying {
namespace {
constexpr std::string_view utf8Bom = "\xef\xbb\xbf";

// Win32 文件句柄的 RAII 封装，确保任意返回路径都能安全关闭句柄。
struct File {
    HANDLE handle = INVALID_HANDLE_VALUE;
    ~File() { close(); }
    void close() {
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
        handle = INVALID_HANDLE_VALUE;
    }
};

// 将 Win32 错误码格式化为系统错误文本写入 error，统一返回 false 便于早退。
bool fail(std::wstring& error, DWORD code = GetLastError()) {
    wchar_t* value = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
        FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0, reinterpret_cast<LPWSTR>(&value), 0, nullptr);
    error = value ? value : L"Windows error " + std::to_wstring(code);
    if (value) LocalFree(value);
    return false;
}

// 严格校验内容不含内嵌 NUL 字节且符合合法 UTF-8 编码，防止二进制文件或损坏编码被误读写。
bool valid(std::string_view text) {
    return text.find('\0') == std::string_view::npos && (text.empty() ||
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0));
}
}

// 将 UTF-8 字符串严格转换为 UTF-16（std::wstring），遇到非法字节序列时返回空串。
std::wstring toWide(std::string_view utf8) {
    if (utf8.empty()) return {};
    const auto size = static_cast<int>(utf8.size());
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), size, nullptr, 0);
    if (!count) return {};
    std::wstring result(static_cast<size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), size, result.data(), count);
    return result;
}

// 读取磁盘文档：仅允许常规磁盘文件（排除设备/管道），循环读完防止网络盘/云同步盘短读截断，
// 剥离并记录 UTF-8 BOM，校验大小上限与编码合法性。
bool readDocument(const std::wstring& path, Document& out, std::wstring& error) {
    File file{CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
    if (file.handle == INVALID_HANDLE_VALUE) return fail(error);
    if (GetFileType(file.handle) != FILE_TYPE_DISK) return fail(error, ERROR_INVALID_DATA);
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.handle, &size)) return fail(error);
    // 文件体积上限额外预留 3 字节，兼容带 UTF-8 BOM 的满载文档。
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

// 原子写入文档：先在目标文件同目录创建 GUID 临时文件并循环写完落盘（FlushFileBuffers），
// 再通过 MoveFileExW 原子替换目标文件（遇到杀软/云同步短暂占用时自动退避重试），避免损坏原文件。
bool writeDocument(const std::wstring& path, std::string_view utf8, bool bom, std::wstring& error) {
    if (utf8.size() > maxDocumentBytes) return fail(error, ERROR_FILE_TOO_LARGE);
    if (!valid(utf8)) return fail(error, ERROR_NO_UNICODE_TRANSLATION);
    GUID id{};
    if (FAILED(CoCreateGuid(&id))) return fail(error, ERROR_GEN_FAILURE);
    wchar_t name[40]{};
    StringFromGUID2(id, name, 40);
    const auto lastSlash = path.find_last_of(L"\\/");
    const auto temp = (lastSlash == std::wstring::npos ? L"" : path.substr(0, lastSlash + 1)) +
        L".moying-" + name + L".tmp";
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
        // 先保存原始错误码再关闭并删除临时文件，防止清理操作覆盖 GetLastError。
        const auto code = GetLastError();
        file.close();
        DeleteFileW(temp.c_str());
        return fail(error, code);
    }
    file.close();
    DWORD moveErr = ERROR_SUCCESS;
    bool moved = false;
    for (int attempt = 0; attempt < 6; ++attempt) {
        if (MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            moved = true;
            break;
        }
        moveErr = GetLastError();
        if (moveErr != ERROR_SHARING_VIOLATION && moveErr != ERROR_ACCESS_DENIED && moveErr != ERROR_LOCK_VIOLATION) {
            break;
        }
        Sleep(static_cast<DWORD>(15 * (attempt + 1)));
    }
    if (!moved) {
        DeleteFileW(temp.c_str());
        return fail(error, moveErr);
    }
    return true;
}

bool writeDocument(const std::wstring& path, const Document& data, std::wstring& error) {
    return writeDocument(path, std::string_view(data.utf8), data.bom, error);
}
}
