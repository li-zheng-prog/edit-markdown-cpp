#pragma once
// 单实例协调与外部打开文件 IPC 模块：
// 负责命令行参数解析与路径归一化、跨进程启动互斥锁、WM_COPYDATA 负载编解码及向已有主窗口转发文件请求。
#include <windows.h>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace moying {

inline constexpr ULONG_PTR kSingleInstanceCopyDataMagic = 0x454D4431u; // 'EMD1'
inline constexpr LRESULT kSingleInstanceAck = 0x454D4F4Bu;             // 'EMOK'
inline constexpr uint32_t kSingleInstanceProtocolVersion = 1u;
inline constexpr size_t kMaxSingleInstancePayloadBytes = 4u * 1024u * 1024u;
inline constexpr uint32_t kMaxSingleInstanceFileCount = 4096u;
inline constexpr wchar_t kSingleInstanceMutexName[] = L"Local\\EditMarkdown.Startup.v1";
inline constexpr wchar_t kPrimaryWindowClass[] = L"MoyingPixelWindow";

struct LaunchRequest {
    std::vector<std::wstring> files;
    bool forceNewWindow = false;
    bool profileStartup = false;
};

// 将单个命令行路径规范化为完整绝对路径（expandLongPath 为 true 且文件存在时展开 8.3 短路径）。
std::wstring resolveLaunchFilePath(std::wstring_view rawPath, bool expandLongPath = true);

// 解析启动参数（不含程序路径 argv[0]）：
// 支持 `--new-window`（强制新开窗口）、`--profile-startup`（冷启动诊断埋点）与 `--`（终止选项解析，后续参数均按文件路径处理）。
LaunchRequest parseLaunchArguments(
    const std::vector<std::wstring>& args,
    bool resolveFullPaths = true,
    bool expandLongPaths = false);

// 将文件路径列表编码为带版本号与长度前缀的二进制负载，用于 WM_COPYDATA 跨进程投递。
// 允许空列表（表示仅激活并置前已有窗口）。
std::vector<uint8_t> encodeOpenFilesPayload(const std::vector<std::wstring>& files);

// 校验并解码 WM_COPYDATA 负载；负载非法、版本不匹配或越界时返回 false 且不修改 outFiles。
bool decodeOpenFilesPayload(const void* data, size_t size, std::vector<std::wstring>& outFiles);

// RAII 会话级启动互斥锁：避免在资源管理器多选文件右键打开时并发拉起多个主窗口。
class SingleInstanceLock {
public:
    SingleInstanceLock() = default;
    ~SingleInstanceLock();
    SingleInstanceLock(const SingleInstanceLock&) = delete;
    SingleInstanceLock& operator=(const SingleInstanceLock&) = delete;
    SingleInstanceLock(SingleInstanceLock&& other) noexcept;
    SingleInstanceLock& operator=(SingleInstanceLock&& other) noexcept;

    bool acquire(const wchar_t* mutexName = kSingleInstanceMutexName, DWORD timeoutMs = 5000);
    void release();
    bool ownsLock() const { return owned_; }

private:
    HANDLE mutex_ = nullptr;
    bool owned_ = false;
};

// 向指定目标窗口投递 WM_COPYDATA；仅当对方确认并返回 kSingleInstanceAck 时返回 true。
bool sendOpenFilesToWindow(HWND targetWindow, const std::vector<std::wstring>& files, DWORD timeoutMs = 5000);

// 按 Z 序枚举当前会话中其他进程拥有的主窗口，依次尝试转发打开请求；成功交接后返回 true。
bool forwardLaunchToExistingInstance(
    const std::vector<std::wstring>& files,
    const wchar_t* targetWindowClass = kPrimaryWindowClass,
    DWORD timeoutMs = 5000);

} // namespace moying
