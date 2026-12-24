#pragma once
// Windows Markdown 文件图标与打开方式（HKCU）注册模块：
// 为常见 Markdown 扩展名注册专用 ProgID（EditMarkdown.Document）与 Applications\<exe> 的 DefaultIcon，
// 将内嵌于可执行文件中的 Markdown 文档图标资源（ID 102）暴露给资源管理器，同时保留应用主图标（ID 101）。
#include <windows.h>
#include <array>
#include <string>
#include <string_view>

namespace moying {

inline constexpr int kAppIconResourceId = 101;
inline constexpr int kMarkdownFileIconResourceId = 102;

inline constexpr wchar_t kFileAssocAppDisplayName[] = L"Edit Markdown";
inline constexpr wchar_t kFileAssocAppPublisher[] = L"Edit Markdown";
inline constexpr wchar_t kFileAssocProgId[] = L"EditMarkdown.Document";
inline constexpr wchar_t kFileAssocCapabilitiesSubKey[] = L"Software\\Edit Markdown\\Capabilities";
inline constexpr wchar_t kFileAssocRegisteredAppsSubKey[] = L"Software\\RegisteredApplications";

inline constexpr std::array<const wchar_t*, 4> kMarkdownFileExtensions = {
    L".md",
    L".markdown",
    L".mdown",
    L".mkd",
};

struct FileAssociationOptions {
    HKEY targetRoot = HKEY_CURRENT_USER;
    // 仅供单元测试注入隔离前缀（例如 L"Software\\EditMarkdownTest_1234"）；生产环境留空即直接写入 HKCU\Software\...
    std::wstring rootPrefix;
    // 若为 true，会先检查 HKLM 是否已由安装程序完整注册且指向当前 exe（且 HKCU 无冲突覆盖）；匹配时跳过重复写入 HKCU。
    bool skipIfMachineUpToDate = true;
    // 是否在注册表发生实际变更时调用 SHChangeNotify(SHCNE_ASSOCCHANGED, ...) 通知资源管理器刷新图标缓存。
    bool notifyShell = true;
    // 控制 ProgID 与默认应用能力的描述语言（false = 简体中文，true = English）。
    bool englishUi = false;
};

struct FileAssociationResult {
    bool ok = false;
    bool changed = false;
    bool usedMachineRegistration = false;
};

// 获取当前进程可执行文件的完整路径（动态倍增缓冲区以兼容长路径）。
std::wstring currentExecutablePath();

// 从完整可执行文件路径提取文件名部分（例如 "EditMarkdown.exe"）。
std::wstring extractExecutableFileName(std::wstring_view exePath);

// 格式化 Windows Shell 图标位置字符串（例如 "C:\...\EditMarkdown.exe,-102" 或 "C:\...\EditMarkdown.exe,0"）。
// 当路径本身包含逗号时自动用双引号包裹路径，以兼容 PathParseIconLocationW。
std::wstring formatShellIconLocation(std::wstring_view exePath, int iconIndexOrNegResourceId);

// 格式化 Shell open 命令行（"\"<exePath>\" \"%1\""）。
std::wstring formatShellOpenCommand(std::wstring_view exePath);

// 注册或同步 Markdown 文件关联与文档图标：
// - 绝不覆盖任何扩展名的默认 ProgID 或 UserChoice，仅维护候选打开方式与本应用 ProgID / Applications\<exe> 的 DefaultIcon；
// - 若检测到任意注册表键值新建或更新且 notifyShell 为 true，调用 SHChangeNotify 通知资源管理器刷新图标。
FileAssociationResult ensureMarkdownFileAssociations(
    std::wstring_view exePath,
    const FileAssociationOptions& options = {});

// 便捷入口：使用当前进程 exe 路径自动注册/同步当前用户（HKCU）的 Markdown 文件图标与关联。
FileAssociationResult ensureCurrentUserMarkdownFileAssociations(bool englishUi = false);

} // namespace moying
