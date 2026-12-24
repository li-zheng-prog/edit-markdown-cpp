// Windows Markdown 文件图标与打开方式（HKCU）注册模块实现。
#include "file_assoc.h"
#include <shlobj.h>
#include <cwchar>

namespace moying {
namespace {

bool equalsIgnoreCase(std::wstring_view a, std::wstring_view b) {
    if (a.size() != b.size()) return false;
    return CompareStringOrdinal(
        a.data(), static_cast<int>(a.size()),
        b.data(), static_cast<int>(b.size()),
        TRUE) == CSTR_EQUAL;
}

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
    const LONG rc = RegOpenKeyExW(root, subKey.c_str(), 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key);
    if (rc != ERROR_SUCCESS) return false;
    RegCloseKey(key);
    return true;
}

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
    std::wstring buf(bytes / sizeof(wchar_t), L'\0');
    rc = RegQueryValueExW(key, valueName, nullptr, &type, reinterpret_cast<BYTE*>(buf.data()), &bytes);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS) {
        return false;
    }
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
            current.resize(existingBytes / sizeof(wchar_t), L'\0');
            if (RegQueryValueExW(
                    key, valueName, nullptr, &existingType,
                    reinterpret_cast<BYTE*>(current.data()), &existingBytes) == ERROR_SUCCESS) {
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

bool isMachineRegistrationUpToDate(
    std::wstring_view exeFileName,
    std::wstring_view fileIconLoc,
    std::wstring_view appIconLoc,
    std::wstring_view openCommand) {
    const std::wstring progIdKey = std::wstring(L"Software\\Classes\\") + kFileAssocProgId;
    const std::wstring appExeKey = std::wstring(L"Software\\Classes\\Applications\\") + std::wstring(exeFileName);

    // 若当前用户下已存在同名 HKCU 覆盖项，HKCR 会优先取 HKCU，此时不能仅依赖 HKLM，应继续同步 HKCU。
    if (regKeyExists(HKEY_CURRENT_USER, progIdKey) ||
        regKeyExists(HKEY_CURRENT_USER, appExeKey) ||
        regKeyExists(HKEY_CURRENT_USER, kFileAssocCapabilitiesSubKey)) {
        return false;
    }

    auto checkRegEq = [](const std::wstring& subKey, const wchar_t* valName, std::wstring_view expected) -> bool {
        std::wstring actual;
        return readRegStringValue(HKEY_LOCAL_MACHINE, subKey, valName, actual) &&
               equalsIgnoreCase(actual, expected);
    };

    if (!checkRegEq(progIdKey + L"\\DefaultIcon", nullptr, fileIconLoc)) return false;
    if (!checkRegEq(progIdKey + L"\\Application", L"ApplicationIcon", appIconLoc)) return false;
    if (!checkRegEq(progIdKey + L"\\shell\\open\\command", nullptr, openCommand)) return false;

    if (!checkRegEq(appExeKey + L"\\DefaultIcon", nullptr, fileIconLoc)) return false;
    if (!checkRegEq(appExeKey + L"\\shell\\open\\command", nullptr, openCommand)) return false;

    if (!checkRegEq(kFileAssocCapabilitiesSubKey, L"ApplicationIcon", appIconLoc)) return false;
    if (!checkRegEq(kFileAssocRegisteredAppsSubKey, kFileAssocAppDisplayName, kFileAssocCapabilitiesSubKey)) {
        return false;
    }

    const std::wstring supportedTypesKey = appExeKey + L"\\SupportedTypes";
    const std::wstring fileAssocCapKey = std::wstring(kFileAssocCapabilitiesSubKey) + L"\\FileAssociations";
    for (const wchar_t* ext : kMarkdownFileExtensions) {
        if (!regValueExists(HKEY_LOCAL_MACHINE, supportedTypesKey, ext)) return false;
        if (!checkRegEq(fileAssocCapKey, ext, kFileAssocProgId)) return false;
        const std::wstring openWithKey = std::wstring(L"Software\\Classes\\") + ext + L"\\OpenWithProgids";
        if (!regValueExists(HKEY_LOCAL_MACHINE, openWithKey, kFileAssocProgId)) return false;
    }
    return true;
}

} // namespace

std::wstring currentExecutablePath() {
    std::wstring buf(MAX_PATH, L'\0');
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

    const std::wstring appIconLoc = formatShellIconLocation(exePath, 0);
    const std::wstring fileIconLoc = formatShellIconLocation(exePath, -kMarkdownFileIconResourceId);
    const std::wstring openCommand = formatShellOpenCommand(exePath);

    if (options.skipIfMachineUpToDate &&
        options.targetRoot == HKEY_CURRENT_USER &&
        options.rootPrefix.empty() &&
        isMachineRegistrationUpToDate(exeFileName, fileIconLoc, appIconLoc, openCommand)) {
        result.ok = true;
        result.changed = false;
        result.usedMachineRegistration = true;
        return result;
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

    // 1. Applications\<exe>：覆盖通过“打开方式 -> 选择其他应用”直接选中 exe 的场景
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(appExeBase), L"FriendlyAppName", kFileAssocAppDisplayName, false, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(appExeBase + L"\\DefaultIcon"), nullptr, fileIconLoc, true, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(appExeBase + L"\\shell\\open"), L"FriendlyAppName", kFileAssocAppDisplayName, false, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(appExeBase + L"\\shell\\open"), L"MultiSelectModel", L"Document", false, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(appExeBase + L"\\shell\\open\\command"), nullptr, openCommand, true, changed);

    // 2. 专属 ProgID（EditMarkdown.Document）：覆盖“默认应用”与 OpenWithProgids 场景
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

    // 3. Windows 默认应用能力（RegisteredApplications + Capabilities\FileAssociations）
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(kFileAssocCapabilitiesSubKey), L"ApplicationName", kFileAssocAppDisplayName, false, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(kFileAssocCapabilitiesSubKey), L"ApplicationDescription", appCapDesc, false, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(kFileAssocCapabilitiesSubKey), L"ApplicationIcon", appIconLoc, true, changed);
    allOk &= ensureRegStringValue(options.targetRoot, keyOf(kFileAssocRegisteredAppsSubKey), kFileAssocAppDisplayName, kFileAssocCapabilitiesSubKey, true, changed);

    // 4. 为常见 Markdown 扩展名注册候选关联（不修改默认 ProgID 或 UserChoice）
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
    if (allOk && changed && options.notifyShell) {
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    }
    return result;
}

FileAssociationResult ensureCurrentUserMarkdownFileAssociations(bool englishUi) {
    const std::wstring exePath = currentExecutablePath();
    if (exePath.empty()) {
        return {};
    }
    FileAssociationOptions options{};
    options.englishUi = englishUi;
    return ensureMarkdownFileAssociations(exePath, options);
}

} // namespace moying
