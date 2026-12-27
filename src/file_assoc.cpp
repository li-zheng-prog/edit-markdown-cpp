// ============================================================================
// @file    src/file_assoc.cpp
// @module  platform.file_assoc
// @layer   Platform
// @brief   Win32 registry and shell-notification implementation for Markdown file associations.
// @deps    file_assoc.h, Win32 Registry & Shell (<shlobj.h>), STL (<cwchar>).
// @exports Implements file_assoc.h and internal 64-bit registry reconciliation helpers.
// @index
//   [SECTION:REGISTRY_HELPERS] 64-Bit Registry Query & Idempotent Write Helpers
//   [SECTION:MACHINE_CHECK] HKLM Registration Verification & HKCU Shadow Detection
//   [SECTION:SHELL_FORMATTERS] Executable Path & Shell String Formatters
//   [SECTION:ASSOCIATION_SYNC] Shell Registration Reconciliation & Explorer Notification
// @invariants
//   - Every registry access uses KEY_WOW64_64KEY so 32-bit/64-bit views stay consistent.
//   - Existing matching values are left untouched so `changed` accurately gates SHChangeNotify.
//   - Any pre-existing HKCU ProgID/Applications/Capabilities key shadows HKLM in HKCR and disables the HKLM skip path.
// ============================================================================

#include "file_assoc.h"
#include <shlobj.h>
#include <cwchar>

namespace moying {
namespace {

// ----------------------------------------------------------------------------
// [SECTION:REGISTRY_HELPERS] 64-Bit Registry Query & Idempotent Write Helpers
// ----------------------------------------------------------------------------

// Locale-independent ordinal case-insensitive comparison for Windows paths and ProgIDs.
bool equalsIgnoreCase(std::wstring_view a, std::wstring_view b) {
    if (a.size() != b.size()) return false;
    return CompareStringOrdinal(
        a.data(), static_cast<int>(a.size()),
        b.data(), static_cast<int>(b.size()),
        TRUE) == CSTR_EQUAL;
}

std::wstring normalizeShellIconLocationForCompare(std::wstring_view raw) {
    while (!raw.empty() && (raw.front() == L' ' || raw.front() == L'\t')) raw.remove_prefix(1);
    while (!raw.empty() && (raw.back() == L' ' || raw.back() == L'\t')) raw.remove_suffix(1);
    const size_t comma = raw.rfind(L',');
    if (comma == std::wstring_view::npos) {
        if (raw.size() >= 2 && raw.front() == L'"' && raw.back() == L'"') {
            raw = raw.substr(1, raw.size() - 2);
        }
        return std::wstring(raw);
    }
    std::wstring_view pathPart = raw.substr(0, comma);
    std::wstring_view indexPart = raw.substr(comma + 1);
    while (!pathPart.empty() && (pathPart.back() == L' ' || pathPart.back() == L'\t')) pathPart.remove_suffix(1);
    if (pathPart.size() >= 2 && pathPart.front() == L'"' && pathPart.back() == L'"') {
        pathPart = pathPart.substr(1, pathPart.size() - 2);
    }
    while (!indexPart.empty() && (indexPart.front() == L' ' || indexPart.front() == L'\t')) indexPart.remove_prefix(1);
    std::wstring out;
    out.reserve(pathPart.size() + 1 + indexPart.size());
    out.append(pathPart);
    out.push_back(L',');
    out.append(indexPart);
    return out;
}

bool startsWithPathPrefixCI(std::wstring_view path, std::wstring_view prefix) {
    while (!prefix.empty() && (prefix.back() == L'\\' || prefix.back() == L'/')) {
        prefix.remove_suffix(1);
    }
    if (prefix.empty() || path.size() < prefix.size()) return false;
    if (!equalsIgnoreCase(path.substr(0, prefix.size()), prefix)) return false;
    return path.size() == prefix.size() || path[prefix.size()] == L'\\' || path[prefix.size()] == L'/';
}

std::wstring readEnvVarLocal(const wchar_t* name) {
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0) return {};
    std::wstring buf(static_cast<size_t>(needed), L'\0');
    const DWORD len = GetEnvironmentVariableW(name, buf.data(), needed);
    if (len == 0 || len >= needed) return {};
    buf.resize(static_cast<size_t>(len));
    return buf;
}

// Joins an optional test-isolation prefix with a relative registry subkey path.
std::wstring joinSubKey(std::wstring_view prefix, std::wstring_view subKey) {
    if (prefix.empty()) return std::wstring(subKey);
    std::wstring out(prefix);
    if (!out.empty() && out.back() != L'\\') {
        out.push_back(L'\\');
    }
    out.append(subKey);
    return out;
}

bool regKeyExists(HKEY root, const std::wstring& subKey) {
    HKEY key = nullptr;
    // Win32: Force KEY_WOW64_64KEY so queries hit the canonical 64-bit registry view.
    const LONG rc = RegOpenKeyExW(root, subKey.c_str(), 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key);
    if (rc != ERROR_SUCCESS) return false;
    RegCloseKey(key);
    return true;
}

// Reads a REG_SZ or REG_EXPAND_SZ value and trims any trailing NUL padding returned by Win32.
bool readRegStringValue(HKEY root, const std::wstring& subKey, const wchar_t* valueName, std::wstring& out) {
    out.clear();
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, subKey.c_str(), 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD bytes = 0;
    LONG rc = RegQueryValueExW(key, valueName, nullptr, &type, nullptr, &bytes);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
        RegCloseKey(key);
        return false;
    }
    if (bytes < sizeof(wchar_t)) {
        RegCloseKey(key);
        return true;
    }
    const size_t capChars = (bytes + sizeof(wchar_t) - 1) / sizeof(wchar_t);
    std::wstring buf(capChars, L'\0');
    DWORD bufBytes = static_cast<DWORD>(capChars * sizeof(wchar_t));
    rc = RegQueryValueExW(key, valueName, nullptr, &type, reinterpret_cast<BYTE*>(buf.data()), &bufBytes);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS) {
        return false;
    }
    buf.resize(std::min<size_t>(capChars, bufBytes / sizeof(wchar_t)));
    while (!buf.empty() && buf.back() == L'\0') {
        buf.pop_back();
    }
    out = std::move(buf);
    return true;
}

bool regValueExists(HKEY root, const std::wstring& subKey, const wchar_t* valueName) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, subKey.c_str(), 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) {
        return false;
    }
    const LONG rc = RegQueryValueExW(key, valueName, nullptr, nullptr, nullptr, nullptr);
    RegCloseKey(key);
    return rc == ERROR_SUCCESS;
}

// Creates subKey if absent and writes REG_SZ only when the existing value is missing, wrong type, or differs.
bool ensureRegStringValue(
    HKEY root,
    const std::wstring& subKey,
    const wchar_t* valueName,
    std::wstring_view desired,
    bool caseInsensitiveCompare,
    bool& changed) {
    HKEY key = nullptr;
    const LONG openRc = RegCreateKeyExW(
        root,
        subKey.c_str(),
        0,
        nullptr,
        0,
        KEY_QUERY_VALUE | KEY_SET_VALUE | KEY_WOW64_64KEY,
        nullptr,
        &key,
        nullptr);
    if (openRc != ERROR_SUCCESS) {
        return false;
    }

    DWORD existingType = 0;
    DWORD existingBytes = 0;
    if (RegQueryValueExW(key, valueName, nullptr, &existingType, nullptr, &existingBytes) == ERROR_SUCCESS &&
        existingType == REG_SZ) {
        std::wstring current;
        if (existingBytes >= sizeof(wchar_t)) {
            const size_t capChars = (existingBytes + sizeof(wchar_t) - 1) / sizeof(wchar_t);
            current.resize(capChars, L'\0');
            DWORD bufBytes = static_cast<DWORD>(capChars * sizeof(wchar_t));
            if (RegQueryValueExW(
                    key, valueName, nullptr, &existingType,
                    reinterpret_cast<BYTE*>(current.data()), &bufBytes) == ERROR_SUCCESS) {
                current.resize(std::min<size_t>(capChars, bufBytes / sizeof(wchar_t)));
                while (!current.empty() && current.back() == L'\0') {
                    current.pop_back();
                }
                const bool same = caseInsensitiveCompare
                    ? equalsIgnoreCase(current, desired)
                    : (current == desired);
                if (same) {
                    RegCloseKey(key);
                    return true;
                }
            }
        } else if (desired.empty()) {
            RegCloseKey(key);
            return true;
        }
    }

    const std::wstring valueCopy(desired);
    const DWORD writeBytes = static_cast<DWORD>((valueCopy.size() + 1) * sizeof(wchar_t));
    const LONG setRc = RegSetValueExW(
        key,
        valueName,
        0,
        REG_SZ,
        reinterpret_cast<const BYTE*>(valueCopy.c_str()),
        writeBytes);
    RegCloseKey(key);
    if (setRc != ERROR_SUCCESS) {
        return false;
    }
    changed = true;
    return true;
}

// Creates subKey if absent and ensures a zero-length REG_NONE marker value (used by OpenWithProgids).
bool ensureRegNoneValue(
    HKEY root,
    const std::wstring& subKey,
    const wchar_t* valueName,
    bool& changed) {
    HKEY key = nullptr;
    const LONG openRc = RegCreateKeyExW(
        root,
        subKey.c_str(),
        0,
        nullptr,
        0,
        KEY_QUERY_VALUE | KEY_SET_VALUE | KEY_WOW64_64KEY,
        nullptr,
        &key,
        nullptr);
    if (openRc != ERROR_SUCCESS) {
        return false;
    }

    if (RegQueryValueExW(key, valueName, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS) {
        RegCloseKey(key);
        return true;
    }

    const LONG setRc = RegSetValueExW(key, valueName, 0, REG_NONE, nullptr, 0);
    RegCloseKey(key);
    if (setRc != ERROR_SUCCESS) {
        return false;
    }
    changed = true;
    return true;
}

// ----------------------------------------------------------------------------
// [SECTION:MACHINE_CHECK] HKLM Registration Verification & HKCU Shadow Detection
// ----------------------------------------------------------------------------

// Returns true when machineRoot already holds matching associations for this exe and no targetRoot keys shadow them.
bool isMachineRegistrationUpToDate(
    HKEY targetRoot,
    std::wstring_view targetPrefix,
    HKEY machineRoot,
    std::wstring_view machinePrefix,
    std::wstring_view exeFileName,
    std::wstring_view fileIconLoc,
    std::wstring_view appIconLoc,
    std::wstring_view openCommand) {
    if (!targetRoot || !machineRoot) return false;
    const std::wstring progIdKey = std::wstring(L"Software\\Classes\\") + kFileAssocProgId;
    const std::wstring appExeKey = std::wstring(L"Software\\Classes\\Applications\\") + std::wstring(exeFileName);

    // Invariant: HKCR merges HKCU over HKLM; if any HKCU override key exists it may hold stale paths,
    // so we must fall through and reconcile HKCU instead of assuming HKLM wins.
    if (regKeyExists(targetRoot, joinSubKey(targetPrefix, progIdKey)) ||
        regKeyExists(targetRoot, joinSubKey(targetPrefix, appExeKey)) ||
        regKeyExists(targetRoot, joinSubKey(targetPrefix, kFileAssocCapabilitiesSubKey))) {
        return false;
    }

    auto checkRegEq = [&](const std::wstring& relSubKey, const wchar_t* valName, std::wstring_view expected, bool isIconLoc = false) -> bool {
        std::wstring actual;
        if (!readRegStringValue(machineRoot, joinSubKey(machinePrefix, relSubKey), valName, actual)) {
            return false;
        }
        return isIconLoc
            ? shellIconLocationsMatch(actual, expected)
            : equalsIgnoreCase(actual, expected);
    };

    if (!checkRegEq(progIdKey + L"\\DefaultIcon", nullptr, fileIconLoc, true)) return false;
    if (!checkRegEq(progIdKey + L"\\Application", L"ApplicationIcon", appIconLoc, true)) return false;
    if (!checkRegEq(progIdKey + L"\\shell\\open\\command", nullptr, openCommand)) return false;

    if (!checkRegEq(appExeKey + L"\\DefaultIcon", nullptr, fileIconLoc, true)) return false;
    if (!checkRegEq(appExeKey + L"\\shell\\open\\command", nullptr, openCommand)) return false;

    if (!checkRegEq(kFileAssocCapabilitiesSubKey, L"ApplicationIcon", appIconLoc, true)) return false;
    if (!checkRegEq(kFileAssocRegisteredAppsSubKey, kFileAssocAppDisplayName, kFileAssocCapabilitiesSubKey)) {
        return false;
    }

    const std::wstring supportedTypesKey = appExeKey + L"\\SupportedTypes";
    const std::wstring fileAssocCapKey = std::wstring(kFileAssocCapabilitiesSubKey) + L"\\FileAssociations";
    for (const wchar_t* ext : kMarkdownFileExtensions) {
        if (!regValueExists(machineRoot, joinSubKey(machinePrefix, supportedTypesKey), ext)) return false;
        if (!checkRegEq(fileAssocCapKey, ext, kFileAssocProgId)) return false;
        const std::wstring openWithKey = std::wstring(L"Software\\Classes\\") + ext + L"\\OpenWithProgids";
        if (!regValueExists(machineRoot, joinSubKey(machinePrefix, openWithKey), kFileAssocProgId)) return false;
    }
    return true;
}

}

// ----------------------------------------------------------------------------
// [SECTION:SHELL_FORMATTERS] Executable Path & Shell String Formatters
// ----------------------------------------------------------------------------

std::wstring currentExecutablePath() {
    std::wstring buf(MAX_PATH, L'\0');
    // Win32: GetModuleFileNameW truncates without returning required length; double buffer up to 32768 cap.
    while (true) {
        const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) return {};
        if (len < buf.size() - 1) {
            buf.resize(len);
            return buf;
        }
        if (buf.size() >= 32768) {
            buf.resize(len);
            return buf;
        }
        buf.resize(buf.size() * 2);
    }
}

std::wstring extractExecutableFileName(std::wstring_view exePath) {
    if (exePath.empty()) return {};
    const size_t slash = exePath.find_last_of(L"\\/");
    if (slash == std::wstring_view::npos) {
        return std::wstring(exePath);
    }
    return std::wstring(exePath.substr(slash + 1));
}

std::wstring formatShellIconLocation(std::wstring_view exePath, int iconIndexOrNegResourceId) {
    if (exePath.empty()) return {};
    // Win32: Explorer parses icon locations by splitting on the comma; quote exePath only if it contains one.
    const bool needsQuotes = exePath.find(L',') != std::wstring_view::npos;
    std::wstring out;
    out.reserve(exePath.size() + 16);
    if (needsQuotes) out.push_back(L'"');
    out.append(exePath);
    if (needsQuotes) out.push_back(L'"');
    out.push_back(L',');
    out.append(std::to_wstring(iconIndexOrNegResourceId));
    return out;
}

std::wstring formatShellOpenCommand(std::wstring_view exePath) {
    if (exePath.empty()) return {};
    std::wstring out;
    out.reserve(exePath.size() + 8);
    out.push_back(L'"');
    out.append(exePath);
    out.append(L"\" \"%1\"");
    return out;
}

bool shellIconLocationsMatch(std::wstring_view a, std::wstring_view b) {
    const std::wstring na = normalizeShellIconLocationForCompare(a);
    const std::wstring nb = normalizeShellIconLocationForCompare(b);
    return !na.empty() && equalsIgnoreCase(na, nb);
}

bool isPortableExecutablePath(std::wstring_view exePath) {
    if (exePath.empty()) return true;
    const size_t slash = exePath.find_last_of(L"\\/");
    if (slash == std::wstring_view::npos) return true;
    const std::wstring dir(exePath.substr(0, slash));

    // Explicit portable marker file overrides Program Files heuristics.
    const std::wstring portableMarker = dir + L"\\portable.txt";
    const DWORD markerAttrs = GetFileAttributesW(portableMarker.c_str());
    if (markerAttrs != INVALID_FILE_ATTRIBUTES && (markerAttrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return true;
    }

    const std::wstring uninstallerPath = dir + L"\\uninstall.exe";
    const DWORD uninstAttrs = GetFileAttributesW(uninstallerPath.c_str());
    if (uninstAttrs != INVALID_FILE_ATTRIBUTES && (uninstAttrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return false;
    }
    const std::wstring pf = readEnvVarLocal(L"ProgramFiles");
    if (!pf.empty() && startsWithPathPrefixCI(dir, pf)) {
        return false;
    }
    const std::wstring pf86 = readEnvVarLocal(L"ProgramFiles(x86)");
    if (!pf86.empty() && startsWithPathPrefixCI(dir, pf86)) {
        return false;
    }
    return true;
}

// ----------------------------------------------------------------------------
// [SECTION:ASSOCIATION_SYNC] Shell Registration Reconciliation & Explorer Notification
// ----------------------------------------------------------------------------

bool isMachineFileAssociationDisabled(HKEY root, std::wstring_view rootPrefix) {
    if (!root) return false;
    const std::wstring subKey = joinSubKey(rootPrefix, kFileAssocAppRegSubKey);
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, subKey.c_str(), 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD value = 1;
    DWORD bytes = sizeof(value);
    const LONG rc = RegQueryValueExW(
        key, kFileAssocRegisterValueName, nullptr, &type, reinterpret_cast<BYTE*>(&value), &bytes);
    RegCloseKey(key);
    return rc == ERROR_SUCCESS && type == REG_DWORD && value == 0;
}

FileAssociationResult ensureMarkdownFileAssociations(
    std::wstring_view exePath,
    const FileAssociationOptions& options) {
    FileAssociationResult result{};
    if (exePath.empty() || !options.targetRoot) {
        return result;
    }

    const std::wstring exeFileName = extractExecutableFileName(exePath);
    if (exeFileName.empty()) {
        return result;
    }

    // Win32: Index 0 selects the primary app icon; negative resource ID selects the document file icon.
    const std::wstring appIconLoc = formatShellIconLocation(exePath, 0);
    const std::wstring fileIconLoc = formatShellIconLocation(exePath, -kMarkdownFileIconResourceId);
    const std::wstring openCommand = formatShellOpenCommand(exePath);

    if (options.skipInPortableMode && isPortableExecutablePath(exePath)) {
        result.ok = true;
        result.changed = false;
        return result;
    }

    if (options.skipIfMachineUpToDate &&
        options.targetRoot == HKEY_CURRENT_USER &&
        (options.rootPrefix.empty() || !options.machineRootPrefix.empty())) {
        if (isMachineFileAssociationDisabled(options.machineRoot, options.machineRootPrefix)) {
            result.ok = true;
            result.changed = false;
            return result;
        }
        if (isMachineRegistrationUpToDate(
                options.targetRoot, options.rootPrefix,
                options.machineRoot, options.machineRootPrefix,
                exeFileName, fileIconLoc, appIconLoc, openCommand)) {
            result.ok = true;
            result.changed = false;
            result.usedMachineRegistration = true;
            return result;
        }
    }

    const wchar_t* progIdDesc = options.englishUi ? L"Markdown Document" : L"Markdown \u6587\u6863";
    const wchar_t* appCapDesc = options.englishUi
        ? L"Lightweight native Markdown editor for Windows"
        : L"\u8F7B\u91CF\u7EA7 Windows \u539F\u751F Markdown \u7F16\u8F91\u5668";

    const auto keyOf = [&](std::wstring_view rel) {
        return joinSubKey(options.rootPrefix, rel);
    };

    const std::wstring appExeBase = std::wstring(L"Software\\Classes\\Applications\\") + exeFileName;
    const std::wstring progIdBase = std::wstring(L"Software\\Classes\\") + kFileAssocProgId;

    bool allOk = true;
    bool changed = false;

    allOk &= ensureRegStringValue(options.targetRoot, keyOf(appExeBase), L"FriendlyAppName", kFileAssocAppDisplayName, false, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(appExeBase + L"\\DefaultIcon"), nullptr, fileIconLoc, true, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(appExeBase + L"\\shell\\open"), L"FriendlyAppName", kFileAssocAppDisplayName, false, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(appExeBase + L"\\shell\\open"), L"MultiSelectModel", L"Document", false, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(appExeBase + L"\\shell\\open\\command"), nullptr, openCommand, true, changed);

    allOk &= ensureRegStringValue(options.targetRoot, keyOf(progIdBase), nullptr, progIdDesc, false, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(progIdBase), L"FriendlyTypeName", progIdDesc, false, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(progIdBase + L"\\DefaultIcon"), nullptr, fileIconLoc, true, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(progIdBase + L"\\Application"), L"ApplicationName", kFileAssocAppDisplayName, false, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(progIdBase + L"\\Application"), L"ApplicationDescription", appCapDesc, false, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(progIdBase + L"\\Application"), L"ApplicationIcon", appIconLoc, true, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(progIdBase + L"\\Application"), L"ApplicationCompany", kFileAssocAppPublisher, false, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(progIdBase + L"\\shell"), nullptr, L"open", true, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(progIdBase + L"\\shell\\open"), L"FriendlyAppName", kFileAssocAppDisplayName, false, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(progIdBase + L"\\shell\\open"), L"MultiSelectModel", L"Document", false, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(progIdBase + L"\\shell\\open\\command"), nullptr, openCommand, true, changed);

    allOk &= ensureRegStringValue(options.targetRoot, keyOf(kFileAssocCapabilitiesSubKey), L"ApplicationName", kFileAssocAppDisplayName, false, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(kFileAssocCapabilitiesSubKey), L"ApplicationDescription", appCapDesc, false, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(kFileAssocCapabilitiesSubKey), L"ApplicationIcon", appIconLoc, true, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(kFileAssocRegisteredAppsSubKey), kFileAssocAppDisplayName, kFileAssocCapabilitiesSubKey, true, changed);

    const std::wstring supportedTypesKey = keyOf(appExeBase + L"\\SupportedTypes");
    const std::wstring fileAssocCapKey = keyOf(std::wstring(kFileAssocCapabilitiesSubKey) + L"\\FileAssociations");
    for (const wchar_t* ext : kMarkdownFileExtensions) {
        allOk &= ensureRegStringValue(options.targetRoot, supportedTypesKey, ext, L"", false, changed);
        allOk &= ensureRegStringValue(options.targetRoot, fileAssocCapKey, ext, kFileAssocProgId, true, changed);
        const std::wstring openWithKey = keyOf(std::wstring(L"Software\\Classes\\") + ext + L"\\OpenWithProgids");
        allOk &= ensureRegNoneValue(options.targetRoot, openWithKey, kFileAssocProgId, changed);
    }

    result.ok = allOk;
    result.changed = changed;
    // Win32: Notify Shell only when a registry value actually changed to avoid Explorer icon flicker on startup.
    if (allOk && changed && options.notifyShell) {
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    }
    return result;
}

FileAssociationResult ensureCurrentUserMarkdownFileAssociations(bool englishUi) {
    if (isMachineFileAssociationDisabled()) {
        return FileAssociationResult{true, false, false};
    }
    const std::wstring exePath = currentExecutablePath();
    if (exePath.empty()) {
        return {};
    }
    FileAssociationOptions options{};
    options.englishUi = englishUi;
    // Avoid polluting HKCU with dead paths when running a portable build from USB/Downloads.
    options.skipInPortableMode = true;
    return ensureMarkdownFileAssociations(exePath, options);
}

}
