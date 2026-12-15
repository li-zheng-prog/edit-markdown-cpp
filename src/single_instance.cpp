// 单实例协调与外部打开文件 IPC 模块实现。
#include "single_instance.h"
#include <algorithm>
#include <cstring>
#include <cwchar>

namespace moying {
namespace {

bool equalsIgnoreCaseAscii(std::wstring_view a, std::wstring_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        wchar_t ca = a[i];
        wchar_t cb = b[i];
        if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca - L'A' + L'a');
        if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb - L'A' + L'a');
        if (ca != cb) return false;
    }
    return true;
}

void appendU32Le(std::vector<uint8_t>& out, uint32_t value) {
    out.push_back(static_cast<uint8_t>(value & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 24) & 0xFFu));
}

bool readU32Le(const uint8_t* bytes, size_t size, size_t& offset, uint32_t& out) {
    if (offset > size || size - offset < sizeof(uint32_t)) return false;
    out = static_cast<uint32_t>(bytes[offset]) |
          (static_cast<uint32_t>(bytes[offset + 1]) << 8) |
          (static_cast<uint32_t>(bytes[offset + 2]) << 16) |
          (static_cast<uint32_t>(bytes[offset + 3]) << 24);
    offset += sizeof(uint32_t);
    return true;
}

struct EnumTargetContext {
    const wchar_t* className = nullptr;
    DWORD selfPid = 0;
    std::vector<HWND> windows;
};

BOOL CALLBACK enumPrimaryWindowsProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<EnumTargetContext*>(lParam);
    if (!ctx || !ctx->className || !IsWindow(hwnd)) return TRUE;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == ctx->selfPid) return TRUE;

    wchar_t cls[128] = {};
    const int len = GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls)));
    if (len > 0 && wcscmp(cls, ctx->className) == 0) {
        ctx->windows.push_back(hwnd);
    }
    return TRUE;
}

} // namespace

std::wstring resolveLaunchFilePath(std::wstring_view rawPath, bool expandLongPath) {
    if (rawPath.empty()) return {};

    std::wstring input(rawPath);
    std::wstring full = input;

    const DWORD needed = GetFullPathNameW(input.c_str(), 0, nullptr, nullptr);
    if (needed > 0) {
        std::wstring buf(static_cast<size_t>(needed), L'\0');
        const DWORD written = GetFullPathNameW(input.c_str(), needed, buf.data(), nullptr);
        if (written > 0 && written < needed) {
            buf.resize(static_cast<size_t>(written));
            full = std::move(buf);
        }
    }

    if (expandLongPath) {
        const DWORD longNeeded = GetLongPathNameW(full.c_str(), nullptr, 0);
        if (longNeeded > 0) {
            std::wstring longBuf(static_cast<size_t>(longNeeded), L'\0');
            const DWORD longWritten = GetLongPathNameW(full.c_str(), longBuf.data(), longNeeded);
            if (longWritten > 0 && longWritten < longNeeded) {
                longBuf.resize(static_cast<size_t>(longWritten));
                full = std::move(longBuf);
            }
        }
    }

    return full;
}

LaunchRequest parseLaunchArguments(
    const std::vector<std::wstring>& args,
    bool resolveFullPaths,
    bool expandLongPaths) {
    LaunchRequest req{};
    bool optionsEnded = false;

    for (const auto& arg : args) {
        if (arg.empty()) continue;

        if (!optionsEnded) {
            if (arg == L"--") {
                optionsEnded = true;
                continue;
            }
            if (equalsIgnoreCaseAscii(arg, L"--new-window")) {
                req.forceNewWindow = true;
                continue;
            }
            if (equalsIgnoreCaseAscii(arg, L"--profile-startup")) {
                req.profileStartup = true;
                continue;
            }
        }

        std::wstring path = resolveFullPaths ? resolveLaunchFilePath(arg, expandLongPaths) : arg;
        if (!path.empty()) {
            req.files.push_back(std::move(path));
        }
    }
    return req;
}

std::vector<uint8_t> encodeOpenFilesPayload(const std::vector<std::wstring>& files) {
    std::vector<const std::wstring*> included;
    included.reserve(std::min<size_t>(files.size(), kMaxSingleInstanceFileCount));

    size_t totalBytes = sizeof(uint32_t) * 2u; // version + fileCount
    for (const auto& path : files) {
        if (path.empty()) continue;
        if (included.size() >= kMaxSingleInstanceFileCount) break;
        if (path.size() > (kMaxSingleInstancePayloadBytes / sizeof(wchar_t))) continue;
        const size_t entryBytes = sizeof(uint32_t) + path.size() * sizeof(wchar_t);
        if (entryBytes > kMaxSingleInstancePayloadBytes - totalBytes) break;
        totalBytes += entryBytes;
        included.push_back(&path);
    }

    std::vector<uint8_t> payload;
    payload.reserve(totalBytes);
    appendU32Le(payload, kSingleInstanceProtocolVersion);
    appendU32Le(payload, static_cast<uint32_t>(included.size()));

    for (const std::wstring* path : included) {
        appendU32Le(payload, static_cast<uint32_t>(path->size()));
        const auto* raw = reinterpret_cast<const uint8_t*>(path->data());
        payload.insert(payload.end(), raw, raw + path->size() * sizeof(wchar_t));
    }
    return payload;
}

bool decodeOpenFilesPayload(const void* data, size_t size, std::vector<std::wstring>& outFiles) {
    if (!data || size < sizeof(uint32_t) * 2u || size > kMaxSingleInstancePayloadBytes) {
        return false;
    }

    const auto* bytes = static_cast<const uint8_t*>(data);
    size_t offset = 0;

    uint32_t version = 0;
    uint32_t count = 0;
    if (!readU32Le(bytes, size, offset, version) || !readU32Le(bytes, size, offset, count)) {
        return false;
    }
    if (version != kSingleInstanceProtocolVersion || count > kMaxSingleInstanceFileCount) {
        return false;
    }

    std::vector<std::wstring> parsed;
    parsed.reserve(count);

    for (uint32_t i = 0; i < count; ++i) {
        uint32_t charCount = 0;
        if (!readU32Le(bytes, size, offset, charCount)) {
            return false;
        }
        const size_t remainingBytes = size - offset;
        if (charCount > remainingBytes / sizeof(wchar_t)) {
            return false;
        }
        const size_t byteLen = static_cast<size_t>(charCount) * sizeof(wchar_t);
        std::wstring path(charCount, L'\0');
        if (byteLen > 0) {
            std::memcpy(path.data(), bytes + offset, byteLen);
            offset += byteLen;
        }
        if (!path.empty()) {
            parsed.push_back(std::move(path));
        }
    }

    if (offset != size) {
        return false;
    }

    outFiles = std::move(parsed);
    return true;
}

SingleInstanceLock::~SingleInstanceLock() {
    release();
}

SingleInstanceLock::SingleInstanceLock(SingleInstanceLock&& other) noexcept
    : mutex_(other.mutex_), owned_(other.owned_) {
    other.mutex_ = nullptr;
    other.owned_ = false;
}

SingleInstanceLock& SingleInstanceLock::operator=(SingleInstanceLock&& other) noexcept {
    if (this != &other) {
        release();
        mutex_ = other.mutex_;
        owned_ = other.owned_;
        other.mutex_ = nullptr;
        other.owned_ = false;
    }
    return *this;
}

bool SingleInstanceLock::acquire(const wchar_t* mutexName, DWORD timeoutMs) {
    release();
    if (!mutexName || mutexName[0] == L'\0') return false;

    HANDLE handle = CreateMutexW(nullptr, FALSE, mutexName);
    if (!handle) return false;

    const DWORD wait = WaitForSingleObject(handle, timeoutMs);
    if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED) {
        mutex_ = handle;
        owned_ = true;
        return true;
    }

    CloseHandle(handle);
    return false;
}

void SingleInstanceLock::release() {
    if (mutex_) {
        if (owned_) {
            ReleaseMutex(mutex_);
            owned_ = false;
        }
        CloseHandle(mutex_);
        mutex_ = nullptr;
    }
}

bool sendOpenFilesToWindow(HWND targetWindow, const std::vector<std::wstring>& files, DWORD timeoutMs) {
    if (!targetWindow || !IsWindow(targetWindow)) return false;

    DWORD targetPid = 0;
    GetWindowThreadProcessId(targetWindow, &targetPid);
    if (targetPid != 0 && targetPid != GetCurrentProcessId()) {
        AllowSetForegroundWindow(targetPid);
    }

    std::vector<uint8_t> payload = encodeOpenFilesPayload(files);
    if (payload.empty()) return false;

    COPYDATASTRUCT cds{};
    cds.dwData = kSingleInstanceCopyDataMagic;
    cds.cbData = static_cast<DWORD>(payload.size());
    cds.lpData = payload.data();

    DWORD_PTR result = 0;
    const LRESULT sent = SendMessageTimeoutW(
        targetWindow,
        WM_COPYDATA,
        0,
        reinterpret_cast<LPARAM>(&cds),
        SMTO_ABORTIFHUNG | SMTO_BLOCK,
        timeoutMs,
        &result);
    return sent != 0 && static_cast<LRESULT>(result) == kSingleInstanceAck;
}

bool forwardLaunchToExistingInstance(
    const std::vector<std::wstring>& files,
    const wchar_t* targetWindowClass,
    DWORD timeoutMs) {
    if (!targetWindowClass || targetWindowClass[0] == L'\0') return false;

    // 冷启动快路径：若系统中尚无任何同类名顶层窗口，跳过 EnumWindows 全桌面遍历
    if (!FindWindowW(targetWindowClass, nullptr)) {
        return false;
    }

    EnumTargetContext ctx{};
    ctx.className = targetWindowClass;
    ctx.selfPid = GetCurrentProcessId();
    EnumWindows(enumPrimaryWindowsProc, reinterpret_cast<LPARAM>(&ctx));
    if (ctx.windows.empty()) {
        return false;
    }

    // 确认存在可转发的目标实例后，再按需展开 8.3 长路径，避免无已有实例时的冷启动建窗前磁盘元数据 I/O
    std::vector<std::wstring> canonicalFiles;
    canonicalFiles.reserve(files.size());
    for (const auto& f : files) {
        if (!f.empty()) {
            canonicalFiles.push_back(resolveLaunchFilePath(f, /*expandLongPath=*/true));
        }
    }

    for (HWND hwnd : ctx.windows) {
        if (sendOpenFilesToWindow(hwnd, canonicalFiles, timeoutMs)) {
            return true;
        }
    }
    return false;
}

} // namespace moying
