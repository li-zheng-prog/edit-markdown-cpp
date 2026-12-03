Unicode True
!include "MUI2.nsh"
!include "LogicLib.nsh"
!include "x64.nsh"
!include "WinVer.nsh"
!include "FileFunc.nsh"

!ifndef APP_VERSION
  !define APP_VERSION "2.1.0"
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
!define APP_REG_KEY "Software\Edit Markdown"
!define APP_CAPABILITIES_KEY "${APP_REG_KEY}\Capabilities"

Name "${APP_DISPLAY_NAME}"
OutFile "${OUT_FILE}"
InstallDir "$LOCALAPPDATA\Programs\Edit Markdown"
InstallDirRegKey HKCU "${APP_REG_KEY}" "InstallDir"
RequestExecutionLevel user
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
!define MUI_FINISHPAGE_RUN "$INSTDIR\${APP_EXE_NAME}"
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

LangString SEC_DESKTOP_TITLE ${LANG_SIMPCHINESE} "桌面快捷方式"
LangString SEC_DESKTOP_TITLE ${LANG_ENGLISH} "Desktop Shortcut"

LangString SEC_CONTEXT_MENU_TITLE ${LANG_SIMPCHINESE} "添加到 Markdown 文件右键菜单与打开方式"
LangString SEC_CONTEXT_MENU_TITLE ${LANG_ENGLISH} "Add Markdown Context Menu & Open With"

LangString DESC_SecCore ${LANG_SIMPCHINESE} "安装 Edit Markdown 主程序与开始菜单快捷方式。"
LangString DESC_SecDesktop ${LANG_SIMPCHINESE} "在桌面创建 Edit Markdown 快捷方式。"
LangString DESC_SecContextMenu ${LANG_SIMPCHINESE} "为 .md、.markdown、.mdown、.mkd 文件添加右键“使用 Edit Markdown 打开”菜单并注册到“打开方式”列表（卸载时彻底清理，不留残留）。"
LangString DESC_SecCore ${LANG_ENGLISH} "Install Edit Markdown executable and Start Menu shortcuts."
LangString DESC_SecDesktop ${LANG_ENGLISH} "Create a Desktop shortcut for Edit Markdown."
LangString DESC_SecContextMenu ${LANG_ENGLISH} "Add 'Open with Edit Markdown' context menu and 'Open With' registration for .md, .markdown, .mdown, and .mkd files (completely removed on uninstall)."

LangString CTX_MENU_TEXT ${LANG_SIMPCHINESE} "使用 Edit Markdown 打开"
LangString CTX_MENU_TEXT ${LANG_ENGLISH} "Open with Edit Markdown"

LangString PROGID_DESC ${LANG_SIMPCHINESE} "Markdown 文档"
LangString PROGID_DESC ${LANG_ENGLISH} "Markdown Document"

LangString APP_CAP_DESC ${LANG_SIMPCHINESE} "轻量级 Windows 原生 Markdown 编辑器"
LangString APP_CAP_DESC ${LANG_ENGLISH} "Lightweight native Markdown editor for Windows"

LangString MSG_APP_RUNNING_INST ${LANG_SIMPCHINESE} "检测到 Edit Markdown 正在运行，请先保存文档并关闭程序后再点击“重试”继续安装。"
LangString MSG_APP_RUNNING_INST ${LANG_ENGLISH} "Edit Markdown is currently running. Please save your work and close it, then click Retry to continue installation."

LangString MSG_APP_RUNNING_UNINST ${LANG_SIMPCHINESE} "检测到 Edit Markdown 正在运行，请先保存文档并关闭程序后再点击“重试”继续卸载，以确保彻底清理无残留。"
LangString MSG_APP_RUNNING_UNINST ${LANG_ENGLISH} "Edit Markdown is currently running. Please save your work and close it, then click Retry to uninstall cleanly without leftover files."

; ---------------------------------------------------------------------------
; 辅助宏与清理函数（安装重装覆盖与卸载流程共用同一套彻底清理逻辑，避免漂移）
; ---------------------------------------------------------------------------

!macro RegisterMarkdownExt EXT
  WriteRegStr HKCU "Software\Classes\Applications\${APP_EXE_NAME}\SupportedTypes" "${EXT}" ""
  WriteRegStr HKCU "${APP_CAPABILITIES_KEY}\FileAssociations" "${EXT}" "${APP_PROGID}"
  WriteRegStr HKCU "Software\Classes\${EXT}\OpenWithProgids" "${APP_PROGID}" ""
  WriteRegStr HKCU "Software\Classes\SystemFileAssociations\${EXT}\shell\${APP_SHELL_VERB}" "" "$(CTX_MENU_TEXT)"
  WriteRegStr HKCU "Software\Classes\SystemFileAssociations\${EXT}\shell\${APP_SHELL_VERB}" "Icon" "$INSTDIR\${APP_EXE_NAME},0"
  WriteRegStr HKCU "Software\Classes\SystemFileAssociations\${EXT}\shell\${APP_SHELL_VERB}" "MultiSelectModel" "Document"
  WriteRegStr HKCU "Software\Classes\SystemFileAssociations\${EXT}\shell\${APP_SHELL_VERB}\command" "" '"$INSTDIR\${APP_EXE_NAME}" "%1"'
!macroend

!macro UnregisterMarkdownExt UN_PREFIX EXT
  ; 1. 仅移除自有右键菜单键，父键为空时才回收，不破坏其他软件的关联
  DeleteRegKey HKCU "Software\Classes\SystemFileAssociations\${EXT}\shell\${APP_SHELL_VERB}"
  DeleteRegKey /ifempty HKCU "Software\Classes\SystemFileAssociations\${EXT}\shell"
  DeleteRegKey /ifempty HKCU "Software\Classes\SystemFileAssociations\${EXT}"

  ; 2. 仅移除自有 OpenWithProgids 值，不整键删除公共扩展名项
  DeleteRegValue HKCU "Software\Classes\${EXT}\OpenWithProgids" "${APP_PROGID}"
  DeleteRegKey /ifempty HKCU "Software\Classes\${EXT}\OpenWithProgids"
  DeleteRegKey /ifempty HKCU "Software\Classes\${EXT}"

  ; 3. 清理资源管理器自动记录的 FileExts OpenWithProgids / OpenWithList 条目
  DeleteRegValue HKCU "Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\${EXT}\OpenWithProgids" "${APP_PROGID}"
  DeleteRegKey /ifempty HKCU "Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\${EXT}\OpenWithProgids"

  Push "${EXT}"
  Call ${UN_PREFIX}RemoveOpenWithListEntry
  DeleteRegKey /ifempty HKCU "Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\${EXT}"
!macroend

!macro DefineShellCleanupHelpers un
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

  Pop $7
  Pop $6
  Pop $5
  Pop $4
  Pop $3
  Pop $2
  Pop $1
  Pop $0
FunctionEnd

; 清理 Windows Shell MuiCache 中针对指定安装目录缓存的应用显示名与发行商信息。
Function ${un}RemoveMuiCacheForDir
  Exch $0 ; $0 = directory path
  ${If} $0 != ""
    DeleteRegValue HKCU "Software\Classes\Local Settings\Software\Microsoft\Windows\Shell\MuiCache" "$0\${APP_EXE_NAME}.FriendlyAppName"
    DeleteRegValue HKCU "Software\Classes\Local Settings\Software\Microsoft\Windows\Shell\MuiCache" "$0\${APP_EXE_NAME}.ApplicationCompany"
  ${EndIf}
  Pop $0
FunctionEnd

; 彻底清理全部 HKCU 右键菜单、ProgID、Applications 与默认应用能力注册项。
Function ${un}RemoveShellIntegration
  !insertmacro UnregisterMarkdownExt "${un}" ".md"
  !insertmacro UnregisterMarkdownExt "${un}" ".markdown"
  !insertmacro UnregisterMarkdownExt "${un}" ".mdown"
  !insertmacro UnregisterMarkdownExt "${un}" ".mkd"
  DeleteRegKey /ifempty HKCU "Software\Classes\SystemFileAssociations"

  DeleteRegKey HKCU "Software\Classes\${APP_PROGID}"
  DeleteRegKey HKCU "Software\Classes\Applications\${APP_EXE_NAME}"
  DeleteRegKey /ifempty HKCU "Software\Classes\Applications"

  DeleteRegValue HKCU "Software\RegisteredApplications" "${APP_DISPLAY_NAME}"
  DeleteRegKey HKCU "${APP_CAPABILITIES_KEY}"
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
      SendMessage $1 0x0010 0 0 ; WM_CLOSE
      StrCpy $2 0
      ${DoWhile} $2 < 10
        Sleep 200
        FindWindow $1 "${APP_WINDOW_CLASS}" ""
        ${If} $1 == 0
          ${ExitDo}
        ${EndIf}
        IntOp $2 $2 + 1
      ${Loop}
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

!insertmacro DefineShellCleanupHelpers ""
!insertmacro DefineShellCleanupHelpers "un."

Function .onInit
  ${IfNot} ${RunningX64}
    MessageBox MB_OK|MB_ICONSTOP "Edit Markdown 需要 64 位 Windows 10 或 Windows 11 系统。"
    Abort
  ${EndIf}
  ${IfNot} ${AtLeastWin10}
    MessageBox MB_OK|MB_ICONSTOP "Edit Markdown 需要 Windows 10 或更高版本。"
    Abort
  ${EndIf}
  SetRegView 64
FunctionEnd

Function un.onInit
  SetRegView 64
  Push "$(MSG_APP_RUNNING_UNINST)"
  Call un.EnsureAppClosed
FunctionEnd

Section "$(SEC_CORE_TITLE)" SecCore
  SectionIn RO
  Push "$(MSG_APP_RUNNING_INST)"
  Call EnsureAppClosed

  SetShellVarContext current

  ; 若为覆盖安装或变更目录重装，先清理旧路径对应的 Shell 集成与 MuiCache，防止取消勾选右键菜单后残留旧项
  ReadRegStr $R0 HKCU "${APP_REG_KEY}" "InstallDir"
  Call RemoveShellIntegration
  ${If} $R0 != ""
    ${If} $R0 != $INSTDIR
      Push $R0
      Call RemoveMuiCacheForDir
    ${EndIf}
  ${EndIf}

  SetOutPath "$INSTDIR"

  File "/oname=${APP_EXE_NAME}" "${EXE_PATH}"
  File "..\README.md"
  File "/oname=LICENSE.txt" "..\LICENSE"
  File "/oname=LICENSE-Scintilla.txt" "..\third_party\scintilla\License.txt"
  File "/oname=LICENSE-MD4C.md" "..\third_party\md4c\LICENSE.md"

  WriteUninstaller "$INSTDIR\uninstall.exe"

  CreateDirectory "$SMPROGRAMS\Edit Markdown"
  CreateShortcut "$SMPROGRAMS\Edit Markdown\Edit Markdown.lnk" "$INSTDIR\${APP_EXE_NAME}" "" "$INSTDIR\${APP_EXE_NAME}" 0
  CreateShortcut "$SMPROGRAMS\Edit Markdown\卸载 Edit Markdown.lnk" "$INSTDIR\uninstall.exe"

  WriteRegStr HKCU "${APP_REG_KEY}" "InstallDir" "$INSTDIR"
  WriteRegStr HKCU "${UNINSTALL_REG_KEY}" "DisplayName" "${APP_DISPLAY_NAME}"
  WriteRegStr HKCU "${UNINSTALL_REG_KEY}" "DisplayVersion" "${APP_VERSION}"
  WriteRegStr HKCU "${UNINSTALL_REG_KEY}" "Publisher" "${APP_PUBLISHER}"
  WriteRegStr HKCU "${UNINSTALL_REG_KEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "${UNINSTALL_REG_KEY}" "DisplayIcon" "$INSTDIR\${APP_EXE_NAME},0"
  WriteRegStr HKCU "${UNINSTALL_REG_KEY}" "UninstallString" '"$INSTDIR\uninstall.exe"'
  WriteRegStr HKCU "${UNINSTALL_REG_KEY}" "QuietUninstallString" '"$INSTDIR\uninstall.exe" /S'
  WriteRegDWORD HKCU "${UNINSTALL_REG_KEY}" "NoModify" 1
  WriteRegDWORD HKCU "${UNINSTALL_REG_KEY}" "NoRepair" 1

  ${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
  IntFmt $0 "0x%08X" $0
  WriteRegDWORD HKCU "${UNINSTALL_REG_KEY}" "EstimatedSize" "$0"

  ; Refresh Windows Explorer / Taskbar icon cache immediately after installation
  System::Call 'shell32::SHChangeNotify(i 0x08000000, i 0, p 0, p 0)'
SectionEnd

Section "$(SEC_CONTEXT_MENU_TITLE)" SecContextMenu
  SetShellVarContext current

  ; 注册 Applications\EditMarkdown.exe 以支持“打开方式”菜单与友好名称/图标
  WriteRegStr HKCU "Software\Classes\Applications\${APP_EXE_NAME}" "FriendlyAppName" "${APP_DISPLAY_NAME}"
  WriteRegStr HKCU "Software\Classes\Applications\${APP_EXE_NAME}\DefaultIcon" "" "$INSTDIR\${APP_EXE_NAME},0"
  WriteRegStr HKCU "Software\Classes\Applications\${APP_EXE_NAME}\shell\open" "FriendlyAppName" "${APP_DISPLAY_NAME}"
  WriteRegStr HKCU "Software\Classes\Applications\${APP_EXE_NAME}\shell\open\command" "" '"$INSTDIR\${APP_EXE_NAME}" "%1"'

  ; 注册专属 ProgID（供 OpenWithProgids 与 Windows 默认应用使用；默认动词保持系统原生“打开”避免与右键项文案重复）
  WriteRegStr HKCU "Software\Classes\${APP_PROGID}" "" "$(PROGID_DESC)"
  WriteRegStr HKCU "Software\Classes\${APP_PROGID}" "FriendlyTypeName" "$(PROGID_DESC)"
  WriteRegStr HKCU "Software\Classes\${APP_PROGID}\DefaultIcon" "" "$INSTDIR\${APP_EXE_NAME},0"
  WriteRegStr HKCU "Software\Classes\${APP_PROGID}\shell\open" "FriendlyAppName" "${APP_DISPLAY_NAME}"
  WriteRegStr HKCU "Software\Classes\${APP_PROGID}\shell\open" "MultiSelectModel" "Document"
  WriteRegStr HKCU "Software\Classes\${APP_PROGID}\shell\open\command" "" '"$INSTDIR\${APP_EXE_NAME}" "%1"'

  ; 注册默认应用能力（仅写入 HKCU，无需管理员权限）
  WriteRegStr HKCU "${APP_CAPABILITIES_KEY}" "ApplicationName" "${APP_DISPLAY_NAME}"
  WriteRegStr HKCU "${APP_CAPABILITIES_KEY}" "ApplicationDescription" "$(APP_CAP_DESC)"
  WriteRegStr HKCU "Software\RegisteredApplications" "${APP_DISPLAY_NAME}" "${APP_CAPABILITIES_KEY}"

  ; 为 Markdown 扩展名注册右键菜单（SystemFileAssociations）与“打开方式”（OpenWithProgids）
  !insertmacro RegisterMarkdownExt ".md"
  !insertmacro RegisterMarkdownExt ".markdown"
  !insertmacro RegisterMarkdownExt ".mdown"
  !insertmacro RegisterMarkdownExt ".mkd"

  ; 立即通知资源管理器刷新文件关联与右键菜单缓存
  System::Call 'shell32::SHChangeNotify(i 0x08000000, i 0, p 0, p 0)'
SectionEnd

Section "$(SEC_DESKTOP_TITLE)" SecDesktop
  SetShellVarContext current
  CreateShortcut "$DESKTOP\Edit Markdown.lnk" "$INSTDIR\${APP_EXE_NAME}" "" "$INSTDIR\${APP_EXE_NAME}" 0
SectionEnd

!insertmacro MUI_FUNCTION_DESCRIPTION_BEGIN
  !insertmacro MUI_DESCRIPTION_TEXT ${SecCore} $(DESC_SecCore)
  !insertmacro MUI_DESCRIPTION_TEXT ${SecContextMenu} $(DESC_SecContextMenu)
  !insertmacro MUI_DESCRIPTION_TEXT ${SecDesktop} $(DESC_SecDesktop)
!insertmacro MUI_FUNCTION_DESCRIPTION_END

Section "Uninstall"
  SetShellVarContext current

  ; 在删除应用注册表前读取记录的安装路径，确保 MuiCache 也能彻底清理
  ReadRegStr $R0 HKCU "${APP_REG_KEY}" "InstallDir"

  Delete "$INSTDIR\${APP_EXE_NAME}"
  Delete "$INSTDIR\README.md"
  Delete "$INSTDIR\LICENSE.txt"
  Delete "$INSTDIR\LICENSE-Scintilla.txt"
  Delete "$INSTDIR\LICENSE-MD4C.md"
  Delete "$INSTDIR\hotkeys.json"
  Delete "$INSTDIR\hotkeys.json.tmp"
  Delete "$INSTDIR\uninstall.exe"
  RMDir "$INSTDIR"

  Delete "$SMPROGRAMS\Edit Markdown\Edit Markdown.lnk"
  Delete "$SMPROGRAMS\Edit Markdown\卸载 Edit Markdown.lnk"
  RMDir "$SMPROGRAMS\Edit Markdown"
  Delete "$DESKTOP\Edit Markdown.lnk"

  ; 彻底清理全部右键菜单、打开方式、ProgID、默认应用及 Explorer/MuiCache 缓存残留
  Call un.RemoveShellIntegration
  Push "$INSTDIR"
  Call un.RemoveMuiCacheForDir
  ${If} $R0 != ""
    ${If} $R0 != $INSTDIR
      Push $R0
      Call un.RemoveMuiCacheForDir
    ${EndIf}
  ${EndIf}

  DeleteRegKey HKCU "${UNINSTALL_REG_KEY}"
  DeleteRegKey HKCU "${APP_REG_KEY}"

  ; 立即通知资源管理器刷新文件关联与图标缓存
  System::Call 'shell32::SHChangeNotify(i 0x08000000, i 0, p 0, p 0)'
SectionEnd
