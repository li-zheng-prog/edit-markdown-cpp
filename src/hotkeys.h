#pragma once
// 快捷键管理模块：定义 Obsidian 风格默认按键映射、冲突检测/消解与安装目录 hotkeys.json 持久化。
#include <windows.h>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace moying {

// 快捷键设置页分组类别
enum class HotkeyCategory : int {
    FileAndTabs = 0,
    ViewAndApp = 1,
    Editing = 2,
    Formatting = 3,
};

// 全应用可自定义绑定的命令枚举
enum class HotkeyAction : int {
    None = 0,
    // File & Tabs
    NewNote,
    OpenFile,
    Save,
    SaveAs,
    NewTab,
    CloseTab,
    ReopenClosedTab,
    NextTab,
    PrevTab,
    Tab1,
    Tab2,
    Tab3,
    Tab4,
    Tab5,
    Tab6,
    Tab7,
    Tab8,
    TabLast,
    CloseOtherTabs,
    // View & Appearance
    ToggleReadEdit,
    ViewEditor,
    ViewSplit,
    ViewPreview,
    ZoomIn,
    ZoomOut,
    ZoomReset,
    OpenSettings,
    ToggleTheme,
    ToggleWordWrap,
    ToggleSyncScroll,
    ToggleLineWidth,
    // Editing
    Redo,
    PastePlain,
    DeleteLine,
    Indent,
    Unindent,
    SwapLineUp,
    SwapLineDown,
    DuplicateLine,
    // Formatting
    ToggleBold,
    ToggleItalic,
    InsertLink,
    ToggleCheckbox,
    ToggleComment,
    ToggleStrike,
    ToggleHighlight,
    ToggleCode,
    InsertCodeBlock,
    ToggleQuote,
    ToggleBulletList,
    ToggleOrderedList,
    InsertHr,
    ToggleHeading1,
    ToggleHeading2,
    ToggleHeading3,
    ToggleHeading4,
    ToggleHeading5,
    ToggleHeading6,
    Count
};

inline constexpr size_t kHotkeyActionCount = static_cast<size_t>(HotkeyAction::Count);

enum KeyModBits : uint8_t {
    kModNone = 0,
    kModCtrl = 1u << 0,
    kModAlt = 1u << 1,
    kModShift = 1u << 2,
};

struct KeyChord {
    uint8_t modifiers = kModNone;
    uint16_t vk = 0; // 0 = unbound

    constexpr bool empty() const { return vk == 0; }
    constexpr bool operator==(const KeyChord& o) const {
        return modifiers == o.modifiers && vk == o.vk;
    }
    constexpr bool operator!=(const KeyChord& o) const {
        return !(*this == o);
    }
};

struct HotkeySpec {
    HotkeyAction action = HotkeyAction::None;
    HotkeyCategory category = HotkeyCategory::FileAndTabs;
    const char* id = "";
    const wchar_t* label = L"";
    const wchar_t* labelEn = L"";
    KeyChord defaultChord{};
    bool editorOnly = false;
    bool allowRepeat = false;
};

class HotkeyManager {
public:
    HotkeyManager();

    static const std::vector<HotkeySpec>& specs();
    static const HotkeySpec* specFor(HotkeyAction action);
    static HotkeyAction actionFromId(std::string_view id);
    static const wchar_t* categoryLabel(HotkeyCategory category, bool english = false);
    static const wchar_t* actionLabel(HotkeyAction action, bool english = false);

    KeyChord chordFor(HotkeyAction action) const;
    KeyChord defaultChordFor(HotkeyAction action) const;
    bool isCustomized(HotkeyAction action) const;
    size_t customizedCount() const;
    bool hasAnyCustomization() const;

    void setChord(HotkeyAction action, KeyChord chord);
    void clearChord(HotkeyAction action);
    void resetAction(HotkeyAction action);
    void resetAll();

    // Conflict detection & resolution (Obsidian-style highlighting + explicit resolve)
    std::vector<HotkeyAction> conflictsFor(HotkeyAction action) const;
    bool hasConflict(HotkeyAction action) const;
    size_t conflictActionCount() const;
    bool hasAnyConflict() const;
    int resolveConflictsKeeping(HotkeyAction keepAction);

    // Lookup for live dispatch (matches exact chord, plus numpad +,-,0 fallback if unassigned)
    std::vector<HotkeyAction> matchChord(const KeyChord& chord) const;
    size_t matchChordInto(const KeyChord& chord, std::array<HotkeyAction, 4>& out) const;

    // Formatting, serialization, parsing & validation
    static std::wstring formatChord(const KeyChord& chord);
    static std::wstring formatModifiersPrefix(uint8_t modifiers);
    static std::string serializeChord(const KeyChord& chord);
    static bool parseChord(std::string_view text, KeyChord& out);
    static bool isModifierVk(uint16_t vk);
    static bool isValidChord(const KeyChord& chord);

    // JSON persistence (stored in executable / installation directory as hotkeys.json)
    std::string toJson() const;
    bool loadFromJson(std::string_view json);
    bool loadFromFile(const std::wstring& path);
    bool saveToFile(const std::wstring& path, std::wstring* errorOut = nullptr) const;

private:
    std::vector<KeyChord> bindings_;
};

// Returns the directory containing the running executable (installation directory).
std::wstring executableDirectory();

// Resolves `hotkeys.json` path: installed builds store user bindings under
// `<roamingAppDataDir>\Edit Markdown\hotkeys.json` (writable without admin privileges),
// while portable builds keep `<exeDir>\hotkeys.json` beside the executable.
std::wstring resolveHotkeysFilePath(
    const std::wstring& exeDir,
    const std::wstring& roamingAppDataDir,
    bool installedMode);

// Returns the active `hotkeys.json` path for the current process (installed or portable).
std::wstring defaultHotkeysFilePath();

} // namespace moying
