// ============================================================================
// @file    src/file_assoc.h
// @module  platform.file_assoc
// @layer   Platform
// @brief   Windows shell file-association constants, path/command formatters, and idempotent registry sync API.
// @deps    Win32 (<windows.h>), STL (<array>, <string>, <string_view>).
// @exports Icon/ProgID constants, kMarkdownFileExtensions, FileAssociationOptions, FileAssociationResult,
//          currentExecutablePath, extractExecutableFileName, formatShellIconLocation,
//          formatShellOpenCommand, ensureMarkdownFileAssociations, ensureCurrentUserMarkdownFileAssociations.
// @invariants
//   - All registry subkeys and values are UTF-16 and operate on the 64-bit registry view (KEY_WOW64_64KEY).
//   - Never touches UserChoice (shell-protected); only registers Applications, ProgID, OpenWithProgids,
//     and RegisteredApplications/Capabilities.
//   - Idempotent: existing matching values are not rewritten, and SHCNE_ASSOCCHANGED fires only on actual changes.
// ============================================================================

#pragma once
#include <windows.h>
#include <array>
#include <string>
#include <string_view>

namespace moying {

// Embedded Win32 icon resource IDs (negated when referenced in shell DefaultIcon/ApplicationIcon entries).
inline constexpr int kAppIconResourceId = 101;
inline constexpr int kMarkdownFileIconResourceId = 102;

// Canonical Windows shell registration names and registry subkey paths.
inline constexpr wchar_t kFileAssocAppDisplayName[] = L"Edit Markdown";
inline constexpr wchar_t kFileAssocAppPublisher[] = L"Edit Markdown";
inline constexpr wchar_t kFileAssocProgId[] = L"EditMarkdown.Document";
inline constexpr wchar_t kFileAssocCapabilitiesSubKey[] = L"Software\\Edit Markdown\\Capabilities";
inline constexpr wchar_t kFileAssocAppRegSubKey[] = L"Software\\Edit Markdown";
inline constexpr wchar_t kFileAssocRegisterValueName[] = L"RegisterFileAssoc";
inline constexpr wchar_t kFileAssocRegisteredAppsSubKey[] = L"Software\\RegisteredApplications";

// Markdown extensions advertised in SupportedTypes, Capabilities\FileAssociations, and OpenWithProgids.
inline constexpr std::array<const wchar_t*, 4> kMarkdownFileExtensions = {
    L".md",
    L".markdown",
    L".mdown",
    L".mkd",
};

// Configuration for ensureMarkdownFileAssociations; supports redirecting writes under rootPrefix for tests.
struct FileAssociationOptions {
    HKEY targetRoot = HKEY_CURRENT_USER;
    std::wstring rootPrefix; // Optional registry path prepended to every relative subkey (test isolation).
    HKEY machineRoot = HKEY_LOCAL_MACHINE;
    std::wstring machineRootPrefix; // Optional registry prefix for machine registration checks (test isolation).
    bool skipIfMachineUpToDate = true; // Skip HKCU writes when HKLM already matches and has no HKCU shadow.
    bool skipInPortableMode = false;   // When true, avoid writing HKCU associations for portable (non-installed) runs.
    bool notifyShell = true; // Broadcast SHCNE_ASSOCCHANGED when at least one registry value changed.
    bool englishUi = false; // Controls localized ProgID and Capabilities description strings.
};

// Outcome summary returned by ensureMarkdownFileAssociations.
struct FileAssociationResult {
    bool ok = false; // True if every required registry key/value was verified or written.
    bool changed = false; // True if at least one registry value was created or updated.
    bool usedMachineRegistration = false; // True if HKCU writes were skipped due to up-to-date HKLM state.
};

// Returns the full UTF-16 path of the current process executable, or an empty string on Win32 error.
std::wstring currentExecutablePath();

// Extracts the trailing filename after the last '\' or '/'; returns exePath unchanged if no slash exists.
std::wstring extractExecutableFileName(std::wstring_view exePath);

// Formats "<exePath>,<id>" for shell icon locations, quoting exePath only if it contains a comma.
// Non-negative IDs are 0-based icon indices; negative IDs address embedded Win32 icon resource IDs.
std::wstring formatShellIconLocation(std::wstring_view exePath, int iconIndexOrNegResourceId);

// Formats `"<exePath>" "%1"` for shell open\command entries; returns empty string when exePath is empty.
std::wstring formatShellOpenCommand(std::wstring_view exePath);

// Compares two shell icon location strings ("<path>,<id>" or "\"<path>\",<id>") ignoring outer quotes and ASCII case.
bool shellIconLocationsMatch(std::wstring_view a, std::wstring_view b);

// Returns true when exePath appears to be running in portable mode (not under Program Files and no sibling uninstall.exe).
bool isPortableExecutablePath(std::wstring_view exePath);

// Returns true when HKLM\Software\Edit Markdown\RegisterFileAssoc explicitly disables registration (== 0).
bool isMachineFileAssociationDisabled(
    HKEY root = HKEY_LOCAL_MACHINE,
    std::wstring_view rootPrefix = {});

// Idempotently ensures all shell registration keys for exePath under options.targetRoot/rootPrefix.
FileAssociationResult ensureMarkdownFileAssociations(
    std::wstring_view exePath,
    const FileAssociationOptions& options = {});

// Convenience wrapper registering the current process executable under HKEY_CURRENT_USER.
FileAssociationResult ensureCurrentUserMarkdownFileAssociations(bool englishUi = false);

}
