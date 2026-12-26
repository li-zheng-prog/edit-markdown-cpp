// ============================================================================
// @file    src/single_instance.h
// @module  platform.single_instance
// @layer   Platform
// @brief   Single-instance startup mutex, CLI launch argument parser, and WM_COPYDATA open-files IPC.
// @deps    Win32 (<windows.h>), STL (<cstdint>, <string>, <string_view>, <vector>).
// @exports Protocol constants, LaunchRequest, resolveLaunchFilePath, parseLaunchArguments,
//          encodeOpenFilesPayload, decodeOpenFilesPayload, SingleInstanceLock,
//          sendOpenFilesToWindow, forwardLaunchToExistingInstance.
// @invariants
//   - Binary wire format is little-endian: [u32 version][u32 count]([u32 utf16Len][utf16 bytes])*,
//     capped at kMaxSingleInstancePayloadBytes (4 MiB) and kMaxSingleInstanceFileCount (4096).
//   - Receivers identify payloads by COPYDATASTRUCT::dwData == kSingleInstanceCopyDataMagic ('EMD1')
//     and acknowledge handled deliveries by returning kSingleInstanceAck ('EMOK').
//   - SingleInstanceLock is move-only RAII; destruction releases and closes the Win32 mutex.
// ============================================================================

#pragma once
#include <windows.h>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace moying {

// WM_COPYDATA protocol constants, wire limits, startup mutex name, and primary window class.
inline constexpr ULONG_PTR kSingleInstanceCopyDataMagic = 0x454D4431u; // ASCII 'EMD1'
inline constexpr LRESULT kSingleInstanceAck = 0x454D4F4Bu; // ASCII 'EMOK'
inline constexpr uint32_t kSingleInstanceProtocolVersion = 1u;
inline constexpr size_t kMaxSingleInstancePayloadBytes = 4u * 1024u * 1024u;
inline constexpr uint32_t kMaxSingleInstanceFileCount = 4096u;
inline constexpr wchar_t kSingleInstanceMutexName[] = L"Local\\EditMarkdown.Startup.v1";
inline constexpr wchar_t kPrimaryWindowClass[] = L"MoyingPixelWindow";

// Parsed command-line flags and ordered UTF-16 file paths extracted from launch arguments.
struct LaunchRequest {
    std::vector<std::wstring> files;
    bool forceNewWindow = false;
    bool profileStartup = false;
    bool profileFrames = false;
};

// Normalizes a raw UTF-16 path to an absolute path via GetFullPathNameW and optionally expands 8.3
// short names via GetLongPathNameW; falls back gracefully to the unexpanded path when Win32 calls fail.
std::wstring resolveLaunchFilePath(std::wstring_view rawPath, bool expandLongPath = true);

// Parses CLI arguments (excluding argv[0]) into LaunchRequest; recognizes case-insensitive ASCII flags
// `--new-window`, `--profile-startup`, and `--profile-frames`, and treats all arguments after `--` as file paths.
LaunchRequest parseLaunchArguments(
    const std::vector<std::wstring>& args,
    bool resolveFullPaths = true,
    bool expandLongPaths = false);

// Serializes non-empty UTF-16 file paths into the v1 little-endian WM_COPYDATA payload, skipping empty
// strings and stopping once kMaxSingleInstanceFileCount or kMaxSingleInstancePayloadBytes is reached.
std::vector<uint8_t> encodeOpenFilesPayload(const std::vector<std::wstring>& files);

// Decodes and strictly validates a v1 WM_COPYDATA payload (version, bounds, exact length match);
// leaves outFiles unmodified and returns false on any malformed input.
bool decodeOpenFilesPayload(const void* data, size_t size, std::vector<std::wstring>& outFiles);

// Move-only RAII guard around a named Win32 mutex used to serialize single-instance startup handoff.
class SingleInstanceLock {
public:
    SingleInstanceLock() = default;
    ~SingleInstanceLock();
    SingleInstanceLock(const SingleInstanceLock&) = delete;
    SingleInstanceLock& operator=(const SingleInstanceLock&) = delete;
    SingleInstanceLock(SingleInstanceLock&& other) noexcept;
    SingleInstanceLock& operator=(SingleInstanceLock&& other) noexcept;

    // Acquires the named mutex within timeoutMs (accepting WAIT_ABANDONED); returns false on timeout/error.
    bool acquire(const wchar_t* mutexName = kSingleInstanceMutexName, DWORD timeoutMs = 5000);
    // Releases mutex ownership (if held) and closes the underlying handle.
    void release();
    bool ownsLock() const { return owned_; }

private:
    HANDLE mutex_ = nullptr;
    bool owned_ = false;
};

// Grants foreground activation rights to targetWindow's process and synchronously sends `files` via
// SendMessageTimeoutW(WM_COPYDATA); returns true only if the receiver replies with kSingleInstanceAck.
bool sendOpenFilesToWindow(HWND targetWindow, const std::vector<std::wstring>& files, DWORD timeoutMs = 5000);

// Finds top-level windows of targetWindowClass in other processes, canonicalizes `files` to full long
// paths, and forwards them to the first responsive window; returns false if no instance acknowledged.
bool forwardLaunchToExistingInstance(
    const std::vector<std::wstring>& files,
    const wchar_t* targetWindowClass = kPrimaryWindowClass,
    DWORD timeoutMs = 5000);

}
