// ============================================================================
// @file    src/single_instance.cpp
// @module  platform.single_instance
// @layer   Platform
// @brief   Win32 implementation of launch argument parsing, binary IPC framing, mutex guard, and window handoff.
// @deps    single_instance.h, Win32 (EnumWindows, SendMessageTimeoutW, CreateMutexW), STL (<algorithm>, <cstring>, <cwchar>).
// @exports Implements single_instance.h and internal framing/window-enumeration helpers.
// @index
//   [SECTION:INTERNAL_HELPERS] ASCII Flag Matching, Little-Endian I/O & Window Enumeration
//   [SECTION:LAUNCH_ARGS] Path Canonicalization & Command-Line Parsing
//   [SECTION:IPC_CODEC] WM_COPYDATA Payload Encoding & Strict Decoding
//   [SECTION:INSTANCE_LOCK] SingleInstanceLock RAII Mutex Guard
//   [SECTION:WINDOW_FORWARDING] Cross-Process WM_COPYDATA Delivery & Discovery
// @invariants
//   - All payload bounds checks use subtraction/division against remaining size to avoid size_t overflow.
//   - Decoders reject frames with trailing unconsumed bytes (offset != size).
//   - Window enumeration excludes windows owned by the current process to prevent self-forwarding loops.
// ============================================================================

#include "single_instance.h"
#include <algorithm>
#include <cstring>
#include <cwchar>

namespace moying {
namespace {

// ----------------------------------------------------------------------------
// [SECTION:INTERNAL_HELPERS] ASCII Flag Matching, Little-Endian I/O & Window Enumeration
// ----------------------------------------------------------------------------

// Locale-independent ASCII case-insensitive match for CLI option flags.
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

// EnumWindows callback collecting top-level windows of className owned by other processes.
BOOL CALLBACK enumPrimaryWindowsProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<EnumTargetContext*>(lParam);
    if (!ctx || !ctx->className || !IsWindow(hwnd)) return TRUE;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == ctx->selfPid) return TRUE;

    wchar_t cls[257] = {};
    const int len = GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls)));
    if (len > 0 && wcscmp(cls, ctx->className) == 0) {
        ctx->windows.push_back(hwnd);
    }
    return TRUE;
}

}

// ----------------------------------------------------------------------------
// [SECTION:LAUNCH_ARGS] Path Canonicalization & Command-Line Parsing
// ----------------------------------------------------------------------------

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

    // Fallback: GetLongPathNameW fails on non-existent files (e.g. new path on CLI); keep GetFullPathNameW result.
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
            if (equalsIgnoreCaseAscii(arg, L"--profile-frames")) {
                req.profileFrames = true;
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

// ----------------------------------------------------------------------------
// [SECTION:IPC_CODEC] WM_COPYDATA Payload Encoding & Strict Decoding
// ----------------------------------------------------------------------------

std::vector<uint8_t> encodeOpenFilesPayload(const std::vector<std::wstring>& files) {
    std::vector<const std::wstring*> included;
    included.reserve(std::min<size_t>(files.size(), kMaxSingleInstanceFileCount));

    // Invariant: Reserve 8-byte header (version + count) and guard each entry against payload byte cap.
    size_t totalBytes = sizeof(uint32_t) * 2u;
    for (const auto& path : files) {
        if (path.empty() || path.find(L'\0') != std::wstring::npos) continue;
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
        if (!readU32Le(bytes, size, offset, charCount) || charCount == 0) {
            return false;
        }
        const size_t remainingBytes = size - offset;
        // Invariant: Divide remainingBytes instead of multiplying charCount to prevent integer overflow.
        if (charCount > remainingBytes / sizeof(wchar_t)) {
            return false;
        }
        const size_t byteLen = static_cast<size_t>(charCount) * sizeof(wchar_t);
        std::wstring path(charCount, L'\0');
        std::memcpy(path.data(), bytes + offset, byteLen);
        offset += byteLen;
        if (path.find(L'\0') != std::wstring::npos) {
            return false;
        }
        parsed.push_back(std::move(path));
    }

    // Invariant: Require exact byte consumption to reject truncated or trailing-garbage frames.
    if (offset != size) {
        return false;
    }

    outFiles = std::move(parsed);
    return true;
}

// ----------------------------------------------------------------------------
// [SECTION:INSTANCE_LOCK] SingleInstanceLock RAII Mutex Guard
// ----------------------------------------------------------------------------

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

    SECURITY_ATTRIBUTES sa{};
    SECURITY_DESCRIPTOR sd{};
    std::vector<uint8_t> aclStorage;
    std::vector<uint8_t> tokenUserStorage;
    bool hasSecurityAttrs = false;

    HANDLE token = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        DWORD needed = 0;
        GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
        if (needed > 0) {
            tokenUserStorage.resize(needed);
            if (GetTokenInformation(token, TokenUser, tokenUserStorage.data(), needed, &needed)) {
                auto* tokenUser = reinterpret_cast<const TOKEN_USER*>(tokenUserStorage.data());
                PSID userSid = tokenUser->User.Sid;
                if (IsValidSid(userSid)) {
                    const DWORD aclSize = static_cast<DWORD>(
                        sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) + GetLengthSid(userSid));
                    aclStorage.resize(aclSize);
                    auto* acl = reinterpret_cast<PACL>(aclStorage.data());
                    if (InitializeAcl(acl, aclSize, ACL_REVISION) &&
                        AddAccessAllowedAce(acl, ACL_REVISION, MUTEX_ALL_ACCESS, userSid) &&
                        InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION) &&
                        SetSecurityDescriptorOwner(&sd, userSid, FALSE) &&
                        SetSecurityDescriptorDacl(&sd, TRUE, acl, FALSE)) {
                        sa.nLength = sizeof(sa);
                        sa.lpSecurityDescriptor = &sd;
                        sa.bInheritHandle = FALSE;
                        hasSecurityAttrs = true;
                    }
                }
            }
        }
        CloseHandle(token);
    }

    HANDLE handle = CreateMutexW(hasSecurityAttrs ? &sa : nullptr, FALSE, mutexName);
    if (!handle && GetLastError() == ERROR_ACCESS_DENIED) {
        handle = OpenMutexW(SYNCHRONIZE, FALSE, mutexName);
    }
    if (!handle) return false;

    const DWORD wait = WaitForSingleObject(handle, timeoutMs);
    // Win32: WAIT_ABANDONED occurs if a prior instance crashed while holding the mutex; ownership is still granted.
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

// ----------------------------------------------------------------------------
// [SECTION:WINDOW_FORWARDING] Cross-Process WM_COPYDATA Delivery & Discovery
// ----------------------------------------------------------------------------

bool sendOpenFilesToWindow(HWND targetWindow, const std::vector<std::wstring>& files, DWORD timeoutMs) {
    if (!targetWindow || !IsWindow(targetWindow)) return false;

    // Win32: Grant foreground permission before WM_COPYDATA so the existing window can activate itself.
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

    // Win32: SMTO_ABORTIFHUNG | SMTO_BLOCK bounds wait time when a target window is unresponsive.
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

    // Perf: Fast-path FindWindowW avoids full desktop EnumWindows when no instance is running yet.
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

    // Invariant: Expand paths to long canonical form prior to IPC so the target deduplicates tabs accurately.
    std::vector<std::wstring> canonicalFiles;
    canonicalFiles.reserve(files.size());
    for (const auto& f : files) {
        if (!f.empty()) {
            canonicalFiles.push_back(resolveLaunchFilePath(f, true));
        }
    }

    for (HWND hwnd : ctx.windows) {
        if (sendOpenFilesToWindow(hwnd, canonicalFiles, timeoutMs)) {
            return true;
        }
    }
    return false;
}

}
