Unicode True
!include "MUI2.nsh"
!include "LogicLib.nsh"
!include "x64.nsh"
!include "WinVer.nsh"
!include "FileFunc.nsh"

!ifndef APP_VERSION
  !define APP_VERSION "2.10.1"
!endif
!ifndef EXE_PATH
  !define EXE_PATH "C:\edit-markdown-build\EditMarkdown.exe"
!endif
!ifndef OUT_FILE
  !define OUT_FILE "..\dist\EditMarkdown-${APP_VERSION}-win64-setup.exe"
!endif

!define APP_NAME "Edit Markdown"
!define APP_DISPLAY_NAME "Edit Markdown"
!define APP_PUBLISHER "Edit Markdown"
!define APP_EXE_NAME "EditMarkdown.exe"
!define APP_WINDOW_CLASS "MoyingPixelWindow"
!define APP_PROGID "EditMarkdown.Document"
!define APP_SHELL_VERB "EditMarkdown"
!define UNINSTALL_REG_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\EditMarkdown"
!define APP_PATHS_REG_KEY "Software\Microsoft\Windows\CurrentVersion\App Paths\${APP_EXE_NAME}"
!define APP_REG_KEY "Software\Edit Markdown"
!define LEGACY_APP_REG_KEY "Software\Moying"
!define APP_CAPABILITIES_KEY "${APP_REG_KEY}\Capabilities"
!define APP_TOASTS_REG_KEY "Software\Microsoft\Windows\CurrentVersion\ApplicationAssociationToasts"
!define APPCOMPAT_STORE_KEY "Software\Microsoft\Windows NT\CurrentVersion\AppCompatFlags\Compatibility Assistant\Store"

Name "${APP_DISPLAY_NAME}"
OutFile "${OUT_FILE}"
InstallDir "$PROGRAMFILES64\Edit Markdown"
InstallDirRegKey HKLM "${APP_REG_KEY}" "InstallDir"
RequestExecutionLevel admin
SetCompressor /SOLID lzma

VIProductVersion "${APP_VERSION}.0"
VIAddVersionKey "ProductName" "${APP_DISPLAY_NAME}"
VIAddVersionKey "ProductVersion" "${APP_VERSION}"
VIAddVersionKey "FileDescription" "${APP_DISPLAY_NAME} 安装程序"
VIAddVersionKey "FileVersion" "${APP_VERSION}"
VIAddVersionKey "LegalCopyright" "Edit Markdown Contributors"

!define MUI_ABORTWARNING
!define MUI_ICON "..\src\Moying.ico"
!define MUI_UNICON "..\src\Moying.ico"
!define MUI_FINISHPAGE_RUN
!define MUI_FINISHPAGE_RUN_FUNCTION "LaunchAppAsUser"
!define MUI_FINISHPAGE_RUN_TEXT "$(FINISH_RUN_TEXT)"

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_COMPONENTS
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "SimpChinese"
!insertmacro MUI_LANGUAGE "English"

LangString FINISH_RUN_TEXT ${LANG_SIMPCHINESE} "立即启动 Edit Markdown"
LangString FINISH_RUN_TEXT ${LANG_ENGLISH} "Launch Edit Markdown now"

LangString SEC_CORE_TITLE ${LANG_SIMPCHINESE} "Edit Markdown 主程序 (必需)"
LangString SEC_CORE_TITLE ${LANG_ENGLISH} "Edit Markdown Core (Required)"

LangString SEC_FILE_ASSOC_TITLE ${LANG_SIMPCHINESE} "注册 Markdown (.md / .markdown / .mdown / .mkd) 打开方式与默认应用"
LangString SEC_FILE_ASSOC_TITLE ${LANG_ENGLISH} "Register Markdown (.md / .markdown / .mdown / .mkd) Open With & Default App"

LangString SEC_CONTEXT_MENU_TITLE ${LANG_SIMPCHINESE} "添加到 Markdown 文件右键菜单"
LangString SEC_CONTEXT_MENU_TITLE ${LANG_ENGLISH} "Add Markdown Explorer Context Menu"

LangString SEC_DESKTOP_TITLE ${LANG_SIMPCHINESE} "桌面快捷方式"
LangString SEC_DESKTOP_TITLE ${LANG_ENGLISH} "Desktop Shortcut"

LangString DESC_SecCore ${LANG_SIMPCHINESE} "将 Edit Markdown 全局安装到 Program Files，并创建开始菜单快捷方式与系统应用卸载项。"
LangString DESC_SecFileAssoc ${LANG_SIMPCHINESE} "遵循 Windows 原生机制注册 .md、.markdown、.mdown、.mkd 候选打开方式与专属文档图标：安装后选择为默认程序时自动显示 Markdown 文件图标，同时出现在系统“默认应用”设置中（卸载时彻底清理）。"
LangString DESC_SecContextMenu ${LANG_SIMPCHINESE} "为 .md、.markdown、.mdown、.mkd 文件添加右键“使用 Edit Markdown 打开”菜单项（卸载时彻底清理）。"
LangString DESC_SecDesktop ${LANG_SIMPCHINESE} "为所有用户在桌面创建 Edit Markdown 快捷方式。"

LangString DESC_SecCore ${LANG_ENGLISH} "Install Edit Markdown for all users into Program Files with Start Menu shortcuts and Settings/Apps uninstall entry."
LangString DESC_SecFileAssoc ${LANG_ENGLISH} "Register Edit Markdown using native Windows Default Apps for .md, .markdown, .mdown, and .mkd with its dedicated Markdown document icon so Windows displays the custom file icon when selected as default and lists Edit Markdown in Settings > Default Apps (cleanly removed on uninstall)."
LangString DESC_SecContextMenu ${LANG_ENGLISH} "Add 'Open with Edit Markdown' to the right-click menu for .md, .markdown, .mdown, and .mkd files (cleanly removed on uninstall)."
LangString DESC_SecDesktop ${LANG_ENGLISH} "Create a Desktop shortcut for all users."

LangString CTX_MENU_TEXT ${LANG_SIMPCHINESE} "使用 Edit Markdown 打开"
LangString CTX_MENU_TEXT ${LANG_ENGLISH} "Open with Edit Markdown"

LangString PROGID_DESC ${LANG_SIMPCHINESE} "Markdown 文档"
LangString PROGID_DESC ${LANG_ENGLISH} "Markdown Document"

LangString APP_CAP_DESC ${LANG_SIMPCHINESE} "轻量级 Windows 原生 Markdown 编辑器"
LangString APP_CAP_DESC ${LANG_ENGLISH} "Lightweight native Markdown editor for Windows"

LangString MSG_NEED_ADMIN ${LANG_SIMPCHINESE} "此安装/卸载程序需要管理员权限，请以管理员身份运行。"
LangString MSG_NEED_ADMIN ${LANG_ENGLISH} "Administrator privileges are required to install or uninstall Edit Markdown."

LangString MSG_APP_RUNNING_INST ${LANG_SIMPCHINESE} "检测到 Edit Markdown 正在运行，请先保存文档并关闭程序后再点击“重试”继续安装。"
LangString MSG_APP_RUNNING_INST ${LANG_ENGLISH} "Edit Markdown is currently running. Please save your work and close it, then click Retry to continue installation."

LangString MSG_APP_RUNNING_UNINST ${LANG_SIMPCHINESE} "检测到 Edit Markdown 正在运行，请先保存文档并关闭程序后再点击“重试”继续卸载，以确保彻底清理无残留。"
LangString MSG_APP_RUNNING_UNINST ${LANG_ENGLISH} "Edit Markdown is currently running. Please save your work and close it, then click Retry to uninstall cleanly without leftover files."

LangString MSG_UNINST_REMOVE_USER_DATA ${LANG_SIMPCHINESE} "是否同时删除您的个人配置与本地缓存（包括主题/字体偏好、自定义快捷键 hotkeys.json 与启动日志）？$\r$\n$\r$\n• 点击“是”：彻底清除全部注册表项与个人数据，不留任何残留。$\r$\n• 点击“否”：清除全部系统、文件关联与卸载注册表项，仅保留个人偏好设置。"
LangString MSG_UNINST_REMOVE_USER_DATA ${LANG_ENGLISH} "Do you also want to delete your personal settings and local cache (theme/font preferences, hotkeys.json, and startup logs)?$\r$\n$\r$\n• Yes: Completely remove all registry entries and personal data.$\r$\n• No: Remove all system, file-association, and uninstall registry entries while keeping personal preferences."

; ---------------------------------------------------------------------------
; 辅助宏与清理函数（安装重装覆盖与卸载流程共用同一套彻底清理逻辑，避免漂移）
; ---------------------------------------------------------------------------

; 为指定扩展名注册 Windows 原生默认应用能力与 OpenWithProgids（不篡改默认 ProgID 或 UserChoice）
!macro RegisterMarkdownFileAssoc EXT
  WriteRegStr HKLM "Software\Classes\Applications\${APP_EXE_NAME}\SupportedTypes" "${EXT}" ""
  WriteRegStr HKLM "${APP_CAPABILITIES_KEY}\FileAssociations" "${EXT}" "${APP_PROGID}"
  WriteRegNone HKLM "Software\Classes\${EXT}\OpenWithProgids" "${APP_PROGID}"

  ; 清理历史上本软件在该扩展名上的提示抑制记录，使重新安装后仍可触发系统原生“选择打开方式”弹窗
  DeleteRegValue HKCU "${APP_TOASTS_REG_KEY}" "${APP_PROGID}_${EXT}"
  DeleteRegValue HKCU "${APP_TOASTS_REG_KEY}" "Applications\${APP_EXE_NAME}_${EXT}"
!macroend

; 为指定扩展名注册资源管理器右键菜单项
!macro RegisterMarkdownContextMenu EXT
  WriteRegStr HKLM "Software\Classes\SystemFileAssociations\${EXT}\shell\${APP_SHELL_VERB}" "" "$(CTX_MENU_TEXT)"
  WriteRegStr HKLM "Software\Classes\SystemFileAssociations\${EXT}\shell\${APP_SHELL_VERB}" "Icon" '"$INSTDIR\${APP_EXE_NAME}",0'
  WriteRegStr HKLM "Software\Classes\SystemFileAssociations\${EXT}\shell\${APP_SHELL_VERB}" "MultiSelectModel" "Document"
  WriteRegStr HKLM "Software\Classes\SystemFileAssociations\${EXT}\shell\${APP_SHELL_VERB}\command" "" '"$INSTDIR\${APP_EXE_NAME}" "%1"'
!macroend

; 清理单个扩展名在 HKLM、旧版 HKCU 及资源管理器缓存中的所有自有条目，不影响其他软件
!macro UnregisterMarkdownExt UN_PREFIX EXT IS_UNINSTALL
  ; 1. 移除 HKLM 自有右键菜单与 OpenWithProgids（父键为空时才回收）
  DeleteRegKey HKLM "Software\Classes\SystemFileAssociations\${EXT}\shell\${APP_SHELL_VERB}"
  DeleteRegKey /ifempty HKLM "Software\Classes\SystemFileAssociations\${EXT}\shell"
  DeleteRegKey /ifempty HKLM "Software\Classes\SystemFileAssociations\${EXT}"

  DeleteRegValue HKLM "Software\Classes\${EXT}\OpenWithProgids" "${APP_PROGID}"
  DeleteRegKey /ifempty HKLM "Software\Classes\${EXT}\OpenWithProgids"
  DeleteRegKey /ifempty HKLM "Software\Classes\${EXT}"

  ; 2. 兼容清理旧版每用户安装写入的 HKCU 项
  DeleteRegKey HKCU "Software\Classes\SystemFileAssociations\${EXT}\shell\${APP_SHELL_VERB}"
  DeleteRegKey /ifempty HKCU "Software\Classes\SystemFileAssociations\${EXT}\shell"
  DeleteRegKey /ifempty HKCU "Software\Classes\SystemFileAssociations\${EXT}"

  DeleteRegValue HKCU "Software\Classes\${EXT}\OpenWithProgids" "${APP_PROGID}"
  DeleteRegKey /ifempty HKCU "Software\Classes\${EXT}\OpenWithProgids"
  DeleteRegKey /ifempty HKCU "Software\Classes\${EXT}"

  ; 3. 清理 Windows 通知抑制记录（ApplicationAssociationToasts）
  DeleteRegValue HKCU "${APP_TOASTS_REG_KEY}" "${APP_PROGID}_${EXT}"
  DeleteRegValue HKCU "${APP_TOASTS_REG_KEY}" "Applications\${APP_EXE_NAME}_${EXT}"

  ; 4. 仅在彻底卸载时清理 Explorer\FileExts 下的 OpenWithProgids、OpenWithList 与指向本软件的 UserChoice
  !if "${IS_UNINSTALL}" == "1"
    DeleteRegValue HKCU "Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\${EXT}\OpenWithProgids" "${APP_PROGID}"
    DeleteRegKey /ifempty HKCU "Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\${EXT}\OpenWithProgids"

    Push "${EXT}"
    Call ${UN_PREFIX}RemoveOpenWithListEntry

    Push "${EXT}"
    Call ${UN_PREFIX}RemoveOwnedUserChoice

    DeleteRegKey /ifempty HKCU "Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\${EXT}"
  !endif
!macroend

!macro DefineShellCleanupHelpers un IS_UNINSTALL
; 仅在卸载流程中生成 Explorer OpenWithList 与 UserChoice 清理辅助函数
!if "${IS_UNINSTALL}" == "1"
; 仅从 Explorer\FileExts\<ext>\OpenWithList 中剔除指向 EditMarkdown.exe 的值及对应 MRUList 字母，不影响其他应用。
Function ${un}RemoveOpenWithListEntry
  Exch $0 ; $0 = extension (e.g. ".md")
  Push $1 ; subkey
  Push $2 ; enum index
  Push $3 ; value name
  Push $4 ; value data / temp char / length
  Push $5 ; MRUList string
  Push $6 ; filtered MRUList
  Push $7 ; char loop index

  StrCpy $1 "Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\$0\OpenWithList"
  StrCpy $2 0

  ${Do}
    ClearErrors
    EnumRegValue $3 HKCU $1 $2
    ${If} ${Errors}
    ${OrIf} $3 == ""
      ${ExitDo}
    ${EndIf}

    ${If} $3 != "MRUList"
      ReadRegStr $4 HKCU $1 $3
      ${If} $4 == "${APP_EXE_NAME}"
        DeleteRegValue HKCU $1 $3

        StrLen $4 $3
        ${If} $4 == 1
          ReadRegStr $5 HKCU $1 "MRUList"
          ${If} $5 != ""
            StrCpy $6 ""
            StrCpy $7 0
            ${Do}
              StrCpy $4 $5 1 $7
              ${If} $4 == ""
                ${ExitDo}
              ${EndIf}
              ${If} $4 != $3
                StrCpy $6 "$6$4"
              ${EndIf}
              IntOp $7 $7 + 1
            ${Loop}

            ${If} $6 == ""
              DeleteRegValue HKCU $1 "MRUList"
            ${Else}
              WriteRegStr HKCU $1 "MRUList" $6
            ${EndIf}
          ${EndIf}
        ${EndIf}

        ; 删除值后枚举索引会前移，归零重新扫描避免漏项
        StrCpy $2 0
        ${Continue}
      ${EndIf}
    ${EndIf}

    IntOp $2 $2 + 1
  ${Loop}

  DeleteRegKey /ifempty HKCU $1
  ClearErrors

  Pop $7
  Pop $6
  Pop $5
  Pop $4
  Pop $3
  Pop $2
  Pop $1
  Pop $0
FunctionEnd

; 仅当 UserChoice 或 UserChoiceLatest (Win11 24H2+) 明确指向本软件 ProgID/EXE 时才移除，绝不触碰其他软件的默认设置。
Function ${un}RemoveOwnedUserChoice
  Exch $0 ; $0 = extension (e.g. ".md")
  Push $1 ; ProgId string

  ClearErrors
  ReadRegStr $1 HKCU "Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\$0\UserChoice" "ProgId"
  ${If} $1 == "${APP_PROGID}"
  ${OrIf} $1 == "Applications\${APP_EXE_NAME}"
    DeleteRegKey HKCU "Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\$0\UserChoice"
  ${EndIf}

  ClearErrors
  ReadRegStr $1 HKCU "Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\$0\UserChoiceLatest\ProgId" "ProgId"
  ${If} $1 == "${APP_PROGID}"
  ${OrIf} $1 == "Applications\${APP_EXE_NAME}"
    DeleteRegKey HKCU "Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\$0\UserChoiceLatest"
  ${EndIf}

  ClearErrors
  Pop $1
  Pop $0
FunctionEnd
!endif

; 清理 Windows Shell MuiCache 与 AppCompatFlags 针对指定安装目录缓存的应用记录。
Function ${un}RemoveDirCaches
  Exch $0 ; $0 = directory path
  ${If} $0 != ""
    DeleteRegValue HKCU "Software\Classes\Local Settings\Software\Microsoft\Windows\Shell\MuiCache" "$0\${APP_EXE_NAME}.FriendlyAppName"
    DeleteRegValue HKCU "Software\Classes\Local Settings\Software\Microsoft\Windows\Shell\MuiCache" "$0\${APP_EXE_NAME}.ApplicationCompany"
    DeleteRegValue HKCU "${APPCOMPAT_STORE_KEY}" "$0\${APP_EXE_NAME}"
    DeleteRegValue HKCU "${APPCOMPAT_STORE_KEY}" "$0\uninstall.exe"
  ${EndIf}
  ClearErrors
  Pop $0
FunctionEnd

; 彻底清理全部 HKLM 及旧版 HKCU 文件关联、右键菜单、ProgID、Applications 与默认应用能力注册项。
Function ${un}RemoveShellIntegration
  !insertmacro UnregisterMarkdownExt "${un}" ".md" "${IS_UNINSTALL}"
  !insertmacro UnregisterMarkdownExt "${un}" ".markdown" "${IS_UNINSTALL}"
  !insertmacro UnregisterMarkdownExt "${un}" ".mdown" "${IS_UNINSTALL}"
  !insertmacro UnregisterMarkdownExt "${un}" ".mkd" "${IS_UNINSTALL}"

  DeleteRegKey /ifempty HKLM "Software\Classes\SystemFileAssociations"
  DeleteRegKey HKLM "Software\Classes\${APP_PROGID}"
  DeleteRegKey HKLM "Software\Classes\Applications\${APP_EXE_NAME}"
  DeleteRegKey /ifempty HKLM "Software\Classes\Applications"
  DeleteRegValue HKLM "Software\RegisteredApplications" "${APP_DISPLAY_NAME}"
  DeleteRegKey HKLM "${APP_CAPABILITIES_KEY}"

  ; 清理旧版 HKCU 安装器可能遗留的 Shell 集成项
  DeleteRegKey /ifempty HKCU "Software\Classes\SystemFileAssociations"
  DeleteRegKey HKCU "Software\Classes\${APP_PROGID}"
  DeleteRegKey HKCU "Software\Classes\Applications\${APP_EXE_NAME}"
  DeleteRegKey /ifempty HKCU "Software\Classes\Applications"
  DeleteRegValue HKCU "Software\RegisteredApplications" "${APP_DISPLAY_NAME}"
  DeleteRegKey HKCU "${APP_CAPABILITIES_KEY}"
  ClearErrors
FunctionEnd

; 安装/卸载前检测主窗口是否仍在运行，避免可执行文件被占用导致覆盖失败或卸载残留。
Function ${un}EnsureAppClosed
  Exch $0 ; $0 = prompt message
  Push $1 ; hwnd
  Push $2 ; silent wait counter

  ${Do}
    FindWindow $1 "${APP_WINDOW_CLASS}" ""
    ${If} $1 == 0
      ${ExitDo}
    ${EndIf}

    ${If} ${Silent}
      ; 向所有匹配的主窗口发送 WM_CLOSE，避免多实例时遗漏
      StrCpy $1 0
      ${Do}
        System::Call 'user32::FindWindowExW(p 0, p r1, w "${APP_WINDOW_CLASS}", p 0) p .r1'
        ${If} $1 == 0
          ${ExitDo}
        ${EndIf}
        SendMessage $1 0x0010 0 0 ; WM_CLOSE
      ${Loop}

      StrCpy $2 0
      ${DoWhile} $2 < 25
        Sleep 200
        FindWindow $1 "${APP_WINDOW_CLASS}" ""
        ${If} $1 == 0
          ${ExitDo}
        ${EndIf}
        SendMessage $1 0x0010 0 0 ; WM_CLOSE
        IntOp $2 $2 + 1
      ${Loop}

      FindWindow $1 "${APP_WINDOW_CLASS}" ""
      ${If} $1 != 0
        SetErrorLevel 1618
        Abort
      ${EndIf}
      ${ExitDo}
    ${Else}
      MessageBox MB_RETRYCANCEL|MB_ICONEXCLAMATION "$0" IDRETRY continue_wait
        Abort
      continue_wait:
    ${EndIf}
  ${Loop}

  Pop $2
  Pop $1
  Pop $0
FunctionEnd
!macroend

!insertmacro DefineShellCleanupHelpers "" "0"
!insertmacro DefineShellCleanupHelpers "un." "1"

; 结束页以降权（普通桌面用户权限）启动主程序，确保拖拽打开文件与单实例转发不受 UIPI 限制
Function LaunchAppAsUser
  Exec '"$WINDIR\explorer.exe" "$INSTDIR\${APP_EXE_NAME}"'
FunctionEnd

Function .onInit
  ${IfNot} ${RunningX64}
    MessageBox MB_OK|MB_ICONSTOP "Edit Markdown 需要 64 位 Windows 10 或 Windows 11 系统。"
    Abort
  ${EndIf}
  ${IfNot} ${AtLeastWin10}
    MessageBox MB_OK|MB_ICONSTOP "Edit Markdown 需要 Windows 10 或更高版本。"
    Abort
  ${EndIf}

  UserInfo::GetAccountType
  Pop $0
  ${If} $0 != "admin"
    MessageBox MB_OK|MB_ICONSTOP "$(MSG_NEED_ADMIN)"
    SetErrorLevel 740
    Abort
  ${EndIf}

  SetRegView 64
  SetShellVarContext all
FunctionEnd

Function un.onInit
  UserInfo::GetAccountType
  Pop $0
  ${If} $0 != "admin"
    MessageBox MB_OK|MB_ICONSTOP "$(MSG_NEED_ADMIN)"
    SetErrorLevel 740
    Abort
  ${EndIf}

  SetRegView 64
  SetShellVarContext all
  Push "$(MSG_APP_RUNNING_UNINST)"
  Call un.EnsureAppClosed
FunctionEnd

Section "$(SEC_CORE_TITLE)" SecCore
  SectionIn RO
  Push "$(MSG_APP_RUNNING_INST)"
  Call EnsureAppClosed

  SetRegView 64
  SetShellVarContext all

  ; 1. 若为覆盖安装或变更目录重装，先清理旧 HKLM Shell 集成、目录缓存与旧目录已安装文件
  ReadRegStr $R0 HKLM "${APP_REG_KEY}" "InstallDir"
  ReadRegStr $R1 HKCU "${APP_REG_KEY}" "InstallDir"
  Call RemoveShellIntegration
  Delete "$DESKTOP\Edit Markdown.lnk"
  ${If} $R0 != ""
    ${If} $R0 != $INSTDIR
      Push $R0
      Call RemoveDirCaches
      Delete "$R0\${APP_EXE_NAME}"
      Delete "$R0\README.md"
      Delete "$R0\LICENSE.txt"
      Delete "$R0\LICENSE-Scintilla.txt"
      Delete "$R0\LICENSE-MD4C.md"
      Delete "$R0\hotkeys.json.tmp"
      Delete "$R0\uninstall.exe"
      RMDir "$R0"
    ${EndIf}
  ${EndIf}

  ; 2. 平滑迁移旧版每用户（HKCU）安装：迁移 hotkeys.json 至 %APPDATA%\Edit Markdown 并清理旧版每用户残留
  ${If} $R1 != ""
    Push $R1
    Call RemoveDirCaches

    SetShellVarContext current
    ${If} ${FileExists} "$R1\hotkeys.json"
      ${IfNot} ${FileExists} "$APPDATA\Edit Markdown\hotkeys.json"
        CreateDirectory "$APPDATA\Edit Markdown"
        ClearErrors
        CopyFiles /SILENT "$R1\hotkeys.json" "$APPDATA\Edit Markdown\hotkeys.json"
        ${IfNot} ${Errors}
        ${AndIf} ${FileExists} "$APPDATA\Edit Markdown\hotkeys.json"
          Delete "$R1\hotkeys.json"
        ${EndIf}
      ${Else}
        Delete "$R1\hotkeys.json"
      ${EndIf}
    ${EndIf}
    Delete "$SMPROGRAMS\Edit Markdown\Edit Markdown.lnk"
    Delete "$SMPROGRAMS\Edit Markdown\卸载 Edit Markdown.lnk"
    RMDir "$SMPROGRAMS\Edit Markdown"
    Delete "$DESKTOP\Edit Markdown.lnk"
    SetShellVarContext all

    ${If} $R1 != $INSTDIR
      Delete "$R1\${APP_EXE_NAME}"
      Delete "$R1\README.md"
      Delete "$R1\LICENSE.txt"
      Delete "$R1\LICENSE-Scintilla.txt"
      Delete "$R1\LICENSE-MD4C.md"
      Delete "$R1\hotkeys.json.tmp"
      Delete "$R1\uninstall.exe"
      RMDir "$R1"
    ${EndIf}
  ${EndIf}
  DeleteRegValue HKCU "${APP_REG_KEY}" "InstallDir"
  DeleteRegKey HKCU "${UNINSTALL_REG_KEY}"

  ; 3. 写入主程序与许可文件
  SetOutPath "$INSTDIR"

  File "/oname=${APP_EXE_NAME}" "${EXE_PATH}"
  File "..\README.md"
  File "/oname=LICENSE.txt" "..\LICENSE"
  File "/oname=LICENSE-Scintilla.txt" "..\third_party\scintilla\License.txt"
  File "/oname=LICENSE-MD4C.md" "..\third_party\md4c\LICENSE.md"

  WriteUninstaller "$INSTDIR\uninstall.exe"

  ; 4. 创建所有用户开始菜单快捷方式
  CreateDirectory "$SMPROGRAMS\Edit Markdown"
  CreateShortcut "$SMPROGRAMS\Edit Markdown\Edit Markdown.lnk" "$INSTDIR\${APP_EXE_NAME}" "" "$INSTDIR\${APP_EXE_NAME}" 0
  CreateShortcut "$SMPROGRAMS\Edit Markdown\卸载 Edit Markdown.lnk" "$INSTDIR\uninstall.exe"

  ; 5. 写入全局安装路径、文件关联开关默认值、App Paths 与“系统设置 → 应用 → 安装的应用”卸载信息
  WriteRegStr HKLM "${APP_REG_KEY}" "InstallDir" "$INSTDIR"
  WriteRegDWORD HKLM "${APP_REG_KEY}" "RegisterFileAssoc" 0

  WriteRegStr HKLM "${APP_PATHS_REG_KEY}" "" "$INSTDIR\${APP_EXE_NAME}"
  WriteRegStr HKLM "${APP_PATHS_REG_KEY}" "Path" "$INSTDIR"

  WriteRegStr HKLM "${UNINSTALL_REG_KEY}" "DisplayName" "${APP_DISPLAY_NAME}"
  WriteRegStr HKLM "${UNINSTALL_REG_KEY}" "DisplayVersion" "${APP_VERSION}"
  WriteRegStr HKLM "${UNINSTALL_REG_KEY}" "Publisher" "${APP_PUBLISHER}"
  WriteRegStr HKLM "${UNINSTALL_REG_KEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKLM "${UNINSTALL_REG_KEY}" "DisplayIcon" '"$INSTDIR\${APP_EXE_NAME}",0'
  WriteRegStr HKLM "${UNINSTALL_REG_KEY}" "UninstallString" '"$INSTDIR\uninstall.exe"'
  WriteRegStr HKLM "${UNINSTALL_REG_KEY}" "QuietUninstallString" '"$INSTDIR\uninstall.exe" /S'
  WriteRegDWORD HKLM "${UNINSTALL_REG_KEY}" "NoModify" 1
  WriteRegDWORD HKLM "${UNINSTALL_REG_KEY}" "NoRepair" 1

  ${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
  IntFmt $0 "0x%08X" $0
  WriteRegDWORD HKLM "${UNINSTALL_REG_KEY}" "EstimatedSize" "$0"

  ; 立即刷新资源管理器与任务栏图标/应用缓存（SHCNE_ASSOCCHANGED | SHCNF_FLUSH）
  System::Call 'shell32::SHChangeNotify(i 0x08000000, i 0x1000, p 0, p 0)'
SectionEnd

Section "$(SEC_FILE_ASSOC_TITLE)" SecFileAssoc
  SetRegView 64
  SetShellVarContext all

  WriteRegDWORD HKLM "${APP_REG_KEY}" "RegisterFileAssoc" 1

  ; 1. 注册 Applications\EditMarkdown.exe 以支持“打开方式”菜单与专属 Markdown 文件图标（资源 ID 102）
  WriteRegStr HKLM "Software\Classes\Applications\${APP_EXE_NAME}" "FriendlyAppName" "${APP_DISPLAY_NAME}"
  WriteRegStr HKLM "Software\Classes\Applications\${APP_EXE_NAME}\DefaultIcon" "" '"$INSTDIR\${APP_EXE_NAME}",-102'
  WriteRegStr HKLM "Software\Classes\Applications\${APP_EXE_NAME}\shell\open" "FriendlyAppName" "${APP_DISPLAY_NAME}"
  WriteRegStr HKLM "Software\Classes\Applications\${APP_EXE_NAME}\shell\open" "MultiSelectModel" "Document"
  WriteRegStr HKLM "Software\Classes\Applications\${APP_EXE_NAME}\shell\open\command" "" '"$INSTDIR\${APP_EXE_NAME}" "%1"'

  ; 2. 注册专属 ProgID（供 OpenWithProgids、系统“如何打开此文件”弹窗与“默认应用”使用；DefaultIcon 指向文档图标资源 ID 102）
  WriteRegStr HKLM "Software\Classes\${APP_PROGID}" "" "$(PROGID_DESC)"
  WriteRegStr HKLM "Software\Classes\${APP_PROGID}" "FriendlyTypeName" "$(PROGID_DESC)"
  WriteRegStr HKLM "Software\Classes\${APP_PROGID}\DefaultIcon" "" '"$INSTDIR\${APP_EXE_NAME}",-102'
  WriteRegStr HKLM "Software\Classes\${APP_PROGID}\Application" "ApplicationName" "${APP_DISPLAY_NAME}"
  WriteRegStr HKLM "Software\Classes\${APP_PROGID}\Application" "ApplicationDescription" "$(APP_CAP_DESC)"
  WriteRegStr HKLM "Software\Classes\${APP_PROGID}\Application" "ApplicationIcon" '"$INSTDIR\${APP_EXE_NAME}",0'
  WriteRegStr HKLM "Software\Classes\${APP_PROGID}\Application" "ApplicationCompany" "${APP_PUBLISHER}"
  WriteRegStr HKLM "Software\Classes\${APP_PROGID}\shell" "" "open"
  WriteRegStr HKLM "Software\Classes\${APP_PROGID}\shell\open" "FriendlyAppName" "${APP_DISPLAY_NAME}"
  WriteRegStr HKLM "Software\Classes\${APP_PROGID}\shell\open" "MultiSelectModel" "Document"
  WriteRegStr HKLM "Software\Classes\${APP_PROGID}\shell\open\command" "" '"$INSTDIR\${APP_EXE_NAME}" "%1"'

  ; 3. 注册 Windows 全局默认应用能力（使软件出现在“系统设置 → 应用 → 默认应用”中）
  WriteRegStr HKLM "${APP_CAPABILITIES_KEY}" "ApplicationName" "${APP_DISPLAY_NAME}"
  WriteRegStr HKLM "${APP_CAPABILITIES_KEY}" "ApplicationDescription" "$(APP_CAP_DESC)"
  WriteRegStr HKLM "${APP_CAPABILITIES_KEY}" "ApplicationIcon" '"$INSTDIR\${APP_EXE_NAME}",0'
  WriteRegStr HKLM "Software\RegisteredApplications" "${APP_DISPLAY_NAME}" "${APP_CAPABILITIES_KEY}"

  ; 4. 为常见 Markdown 扩展名注册候选关联（不强抢默认打开方式，由系统弹窗供用户选择并保留）
  !insertmacro RegisterMarkdownFileAssoc ".md"
  !insertmacro RegisterMarkdownFileAssoc ".markdown"
  !insertmacro RegisterMarkdownFileAssoc ".mdown"
  !insertmacro RegisterMarkdownFileAssoc ".mkd"

  ; 立即同步通知资源管理器与系统设置刷新文件关联缓存
  System::Call 'shell32::SHChangeNotify(i 0x08000000, i 0x1000, p 0, p 0)'
SectionEnd

Section "$(SEC_CONTEXT_MENU_TITLE)" SecContextMenu
  SetRegView 64
  SetShellVarContext all

  !insertmacro RegisterMarkdownContextMenu ".md"
  !insertmacro RegisterMarkdownContextMenu ".markdown"
  !insertmacro RegisterMarkdownContextMenu ".mdown"
  !insertmacro RegisterMarkdownContextMenu ".mkd"

  System::Call 'shell32::SHChangeNotify(i 0x08000000, i 0x1000, p 0, p 0)'
SectionEnd

Section "$(SEC_DESKTOP_TITLE)" SecDesktop
  SetShellVarContext all
  CreateShortcut "$DESKTOP\Edit Markdown.lnk" "$INSTDIR\${APP_EXE_NAME}" "" "$INSTDIR\${APP_EXE_NAME}" 0
SectionEnd

!insertmacro MUI_FUNCTION_DESCRIPTION_BEGIN
  !insertmacro MUI_DESCRIPTION_TEXT ${SecCore} $(DESC_SecCore)
  !insertmacro MUI_DESCRIPTION_TEXT ${SecFileAssoc} $(DESC_SecFileAssoc)
  !insertmacro MUI_DESCRIPTION_TEXT ${SecContextMenu} $(DESC_SecContextMenu)
  !insertmacro MUI_DESCRIPTION_TEXT ${SecDesktop} $(DESC_SecDesktop)
!insertmacro MUI_FUNCTION_DESCRIPTION_END

Section "Uninstall"
  SetRegView 64
  SetShellVarContext all

  Push "$(MSG_APP_RUNNING_UNINST)"
  Call un.EnsureAppClosed

  ; 判断是否同时清除用户个人配置与本地缓存：
  ; 交互式卸载弹窗询问；静默卸载默认保留个人配置，传入 /PURGE 时一并清除。
  StrCpy $R2 "0"
  ${If} ${Silent}
    ${GetParameters} $0
    ClearErrors
    ${GetOptions} $0 "/PURGE" $1
    ${IfNot} ${Errors}
      StrCpy $R2 "1"
    ${EndIf}
  ${Else}
    MessageBox MB_YESNO|MB_ICONQUESTION|MB_DEFBUTTON2 "$(MSG_UNINST_REMOVE_USER_DATA)" IDYES purge_user_data
    Goto keep_user_data
    purge_user_data:
      StrCpy $R2 "1"
    keep_user_data:
  ${EndIf}

  ; 在删除应用注册表前读取记录的安装路径，确保 MuiCache 与 AppCompatFlags 也能彻底清理
  ReadRegStr $R0 HKLM "${APP_REG_KEY}" "InstallDir"
  ReadRegStr $R1 HKCU "${APP_REG_KEY}" "InstallDir"

  ; 1. 删除安装目录中的全部程序文件与卸载程序
  Delete "$INSTDIR\${APP_EXE_NAME}"
  Delete "$INSTDIR\README.md"
  Delete "$INSTDIR\LICENSE.txt"
  Delete "$INSTDIR\LICENSE-Scintilla.txt"
  Delete "$INSTDIR\LICENSE-MD4C.md"
  Delete "$INSTDIR\hotkeys.json"
  Delete "$INSTDIR\hotkeys.json.tmp"
  Delete "$INSTDIR\uninstall.exe"
  RMDir "$INSTDIR"

  ; 2. 删除所有用户快捷方式（并兜底清理旧版每用户快捷方式）
  Delete "$SMPROGRAMS\Edit Markdown\Edit Markdown.lnk"
  Delete "$SMPROGRAMS\Edit Markdown\卸载 Edit Markdown.lnk"
  RMDir "$SMPROGRAMS\Edit Markdown"
  Delete "$DESKTOP\Edit Markdown.lnk"

  SetShellVarContext current
  Delete "$SMPROGRAMS\Edit Markdown\Edit Markdown.lnk"
  Delete "$SMPROGRAMS\Edit Markdown\卸载 Edit Markdown.lnk"
  RMDir "$SMPROGRAMS\Edit Markdown"
  Delete "$DESKTOP\Edit Markdown.lnk"
  SetShellVarContext all

  ; 3. 彻底清理全部文件关联、右键菜单、ProgID、默认应用能力、Explorer 历史记录及系统缓存
  Call un.RemoveShellIntegration
  Push "$INSTDIR"
  Call un.RemoveDirCaches
  ${If} $R0 != ""
    ${If} $R0 != $INSTDIR
      Push $R0
      Call un.RemoveDirCaches
    ${EndIf}
  ${EndIf}
  ${If} $R1 != ""
    ${If} $R1 != $INSTDIR
      ${If} $R1 != $R0
        Push $R1
        Call un.RemoveDirCaches
      ${EndIf}
    ${EndIf}
  ${EndIf}

  ; 4. 彻底删除全部 HKLM 应用注册表项（App Paths、Uninstall、软件主键）
  DeleteRegKey HKLM "${APP_PATHS_REG_KEY}"
  DeleteRegKey HKLM "${UNINSTALL_REG_KEY}"
  DeleteRegKey HKLM "${APP_REG_KEY}"

  ; 5. 清理旧版每用户卸载项与安装目录键值；若用户选择清除个人数据则彻底删除用户配置与本地缓存
  DeleteRegKey HKCU "${UNINSTALL_REG_KEY}"
  DeleteRegValue HKCU "${APP_REG_KEY}" "InstallDir"

  ${If} $R2 == "1"
    DeleteRegKey HKCU "${APP_REG_KEY}"
    DeleteRegKey HKCU "${LEGACY_APP_REG_KEY}"

    SetShellVarContext current
    Delete "$APPDATA\Edit Markdown\hotkeys.json"
    Delete "$APPDATA\Edit Markdown\hotkeys.json.tmp"
    RMDir "$APPDATA\Edit Markdown"
    Delete "$LOCALAPPDATA\EditMarkdown\startup_profile.log"
    RMDir "$LOCALAPPDATA\EditMarkdown"
    SetShellVarContext all
  ${Else}
    ; 若用户从未保存过个人设置（键已为空），仍将其回收避免空键残留
    DeleteRegKey /ifempty HKCU "${APP_REG_KEY}"
  ${EndIf}

  ; 立即同步通知资源管理器与系统设置刷新文件关联、默认应用列表与图标缓存
  System::Call 'shell32::SHChangeNotify(i 0x08000000, i 0x1000, p 0, p 0)'
SectionEnd
