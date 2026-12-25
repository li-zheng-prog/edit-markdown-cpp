// ============================================================================
// @file    src/hotkeys.h
// @module  core.hotkeys
// @layer   Core
// @brief   Customizable keyboard shortcut catalog, chord parsing/formatting, conflict detection, and JSON persistence.
// @deps    Win32 (<windows.h>), STL
// @exports HotkeyCategory, HotkeyAction, KeyModBits, KeyChord, HotkeySpec, HotkeyManager, executableDirectory, resolveHotkeysFilePath, defaultHotkeysFilePath
// @index
//   [SECTION:ACTION_AND_CHORD_TYPES] Action enums, modifier bits, KeyChord, and HotkeySpec descriptors
//   [SECTION:HOTKEY_MANAGER] HotkeyManager bindings, conflict resolution, chord codec, and persistence
//   [SECTION:CONFIG_PATH_HELPERS] Executable directory and portable/installed config path resolution
// @invariants
//   - HotkeyAction values are contiguous 0..Count-1 and index directly into HotkeyManager::bindings_; None (0) is never bound.
//   - KeyChord::vk == 0 denotes an unbound action; valid user chords require Ctrl or Alt except for VK_F1..VK_F24.
//   - Serialized chord tokens and JSON content are UTF-8 ASCII; UI labels and file paths are UTF-16 (std::wstring).
//   - toJson() serializes only overrides that differ from built-in defaults (including cleared defaults as "").
// ============================================================================

#pragma once
#include <windows.h>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace moying {

// ----------------------------------------------------------------------------
// [SECTION:ACTION_AND_CHORD_TYPES] Action enums, modifier bits, KeyChord, and HotkeySpec descriptors
// ----------------------------------------------------------------------------

// Logical settings-panel groups for presenting shortcuts to the user.
enum class HotkeyCategory : int {
    FileAndTabs = 0,
    ViewAndApp = 1,
    Editing = 2,
    Formatting = 3,
};

// Contiguous command identifier enum; None (0) is the invalid sentinel and Count sizes bindings_.
enum class HotkeyAction : int {
    None = 0,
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
    Redo,
    PastePlain,
    DeleteLine,
    Indent,
    Unindent,
    SwapLineUp,
    SwapLineDown,
    DuplicateLine,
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

// Modifier bitmask stored in KeyChord::modifiers (Win key is intentionally excluded).
enum KeyModBits : uint8_t {
    kModNone = 0,
    kModCtrl = 1u << 0,
    kModAlt = 1u << 1,
    kModShift = 1u << 2,
};

// Modifier bitmask paired with a Win32 virtual-key code (VK_*); vk == 0 indicates an unbound shortcut.
struct KeyChord {
    uint8_t modifiers = kModNone;
    uint16_t vk = 0;

    constexpr bool empty() const { return vk == 0; }
    constexpr bool operator==(const KeyChord& o) const {
        return modifiers == o.modifiers && vk == o.vk;
    }
    constexpr bool operator!=(const KeyChord& o) const {
        return !(*this == o);
    }
};

// Immutable metadata descriptor for one bindable application command.
struct HotkeySpec {
    HotkeyAction action = HotkeyAction::None;
    HotkeyCategory category = HotkeyCategory::FileAndTabs;
    const char* id = "";             // Stable ASCII JSON key (e.g. "file.save").
    const wchar_t* label = L"";      // Simplified Chinese UI label.
    const wchar_t* labelEn = L"";    // English UI label.
    KeyChord defaultChord{};         // Built-in default binding (empty when unbound by default).
    bool editorOnly = false;         // True if command only executes when the editor pane is active.
    bool allowRepeat = false;        // True if key auto-repeat events should re-trigger the command.
};

// ----------------------------------------------------------------------------
// [SECTION:HOTKEY_MANAGER] HotkeyManager bindings, conflict resolution, chord codec, and persistence
// ----------------------------------------------------------------------------

// Manages active shortcut bindings, conflict detection/resolution, chord parsing, and JSON file I/O.
class HotkeyManager {
public:
    // Initializes all actions to their built-in default chords.
    HotkeyManager();

    // Static catalog and localized label queries.
    static const std::vector<HotkeySpec>& specs();
    static const HotkeySpec* specFor(HotkeyAction action);
    // Returns HotkeyAction::None if id does not match any registered spec.
    static HotkeyAction actionFromId(std::string_view id);
    static const wchar_t* categoryLabel(HotkeyCategory category, bool english = false);
    static const wchar_t* actionLabel(HotkeyAction action, bool english = false);

    // Active binding inspection and customization tracking.
    KeyChord chordFor(HotkeyAction action) const;
    KeyChord defaultChordFor(HotkeyAction action) const;
    bool isCustomized(HotkeyAction action) const;
    size_t customizedCount() const;
    bool hasAnyCustomization() const;

    // Binding mutation (ignores HotkeyAction::None or out-of-range actions).
    void setChord(HotkeyAction action, KeyChord chord);
    void clearChord(HotkeyAction action);
    void resetAction(HotkeyAction action);
    void resetAll();

    // Conflict queries and resolution across non-empty bindings sharing the same KeyChord.
    std::vector<HotkeyAction> conflictsFor(HotkeyAction action) const;
    bool hasConflict(HotkeyAction action) const;
    size_t conflictActionCount() const;
    bool hasAnyConflict() const;
    // Clears all other actions sharing keepAction's chord; returns number of cleared actions.
    int resolveConflictsKeeping(HotkeyAction keepAction);

    // Matches chord against active bindings, falling back from Numpad + / - / 0 to OEM + / - / '0'.
    std::vector<HotkeyAction> matchChord(const KeyChord& chord) const;
    // Zero-allocation variant for the WM_KEYDOWN hot path; writes at most 4 matches and returns count.
    size_t matchChordInto(const KeyChord& chord, std::array<HotkeyAction, 4>& out) const;

    // Human-readable UTF-16 display formatting (uses Unicode arrows for arrow keys, empty if unbound).
    static std::wstring formatChord(const KeyChord& chord);
    static std::wstring formatModifiersPrefix(uint8_t modifiers);
    // Canonical ASCII persistence format ("Ctrl+Alt+Shift+<Key>"), or "" if unbound.
    static std::string serializeChord(const KeyChord& chord);
    // Parses an ASCII chord string into out. Empty/whitespace input succeeds with an empty chord.
    // Returns false on unknown tokens or chords failing isValidChord().
    static bool parseChord(std::string_view text, KeyChord& out);
    // True for pure modifier, lock, Windows, and IME process virtual-key codes.
    static bool isModifierVk(uint16_t vk);
    // True for non-zero, non-modifier keys with Ctrl/Alt held (or bare/modified VK_F1..VK_F24).
    static bool isValidChord(const KeyChord& chord);

    // Serializes customized overrides as versioned UTF-8 JSON (preset "obsidian").
    std::string toJson() const;
    // Parses UTF-8 (optional BOM) JSON and replaces bindings atomically only on full parse success.
    bool loadFromJson(std::string_view json);
    // Reads up to 4 MiB from path and applies via loadFromJson(); returns false on I/O or syntax error.
    bool loadFromFile(const std::wstring& path);
    // Atomically writes JSON via a sibling .tmp file + MoveFileExW; populates optional errorOut on failure.
    bool saveToFile(const std::wstring& path, std::wstring* errorOut = nullptr) const;

private:
    std::vector<KeyChord> bindings_; // Indexed directly by static_cast<size_t>(HotkeyAction).
};

// ----------------------------------------------------------------------------
// [SECTION:CONFIG_PATH_HELPERS] Executable directory and portable/installed config path resolution
// ----------------------------------------------------------------------------

// Returns the directory containing the current executable (falls back to "." on failure).
std::wstring executableDirectory();

// Pure path builder: returns "<roamingAppDataDir>\\Edit Markdown\\hotkeys.json" in installed mode
// (when roamingAppDataDir is non-empty), or "<exeDir>\\hotkeys.json" in portable mode.
std::wstring resolveHotkeysFilePath(
    const std::wstring& exeDir,
    const std::wstring& roamingAppDataDir,
    bool installedMode);

// Detects installed vs portable mode and resolves the default hotkeys.json path.
std::wstring defaultHotkeysFilePath();

}
