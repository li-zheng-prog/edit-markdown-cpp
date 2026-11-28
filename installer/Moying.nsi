Unicode True
!include "MUI2.nsh"
!include "x64.nsh"
!include "WinVer.nsh"
!include "FileFunc.nsh"

!ifndef APP_VERSION
  !define APP_VERSION "1.0.0"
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
!define UNINSTALL_REG_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\EditMarkdown"
!define APP_REG_KEY "Software\Edit Markdown"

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
!define MUI_FINISHPAGE_RUN "$INSTDIR\EditMarkdown.exe"
!define MUI_FINISHPAGE_RUN_TEXT "立即启动 Edit Markdown"

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_COMPONENTS
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "SimpChinese"
!insertmacro MUI_LANGUAGE "English"

Function .onInit
  ${IfNot} ${RunningX64}
    MessageBox MB_OK|MB_ICONSTOP "Edit Markdown 需要 64 位 Windows 10 或 Windows 11 系统。"
    Abort
  ${EndIf}
  ${IfNot} ${AtLeastWin10}
    MessageBox MB_OK|MB_ICONSTOP "Edit Markdown 需要 Windows 10 或更高版本。"
    Abort
  ${EndIf}
FunctionEnd

Section "Edit Markdown 主程序 (必需)" SecCore
  SectionIn RO
  SetShellVarContext current
  SetOutPath "$INSTDIR"

  File "/oname=EditMarkdown.exe" "${EXE_PATH}"
  File "..\README.md"
  File "/oname=LICENSE.txt" "..\LICENSE"
  File "/oname=LICENSE-Scintilla.txt" "..\third_party\scintilla\License.txt"
  File "/oname=LICENSE-MD4C.md" "..\third_party\md4c\LICENSE.md"

  WriteUninstaller "$INSTDIR\uninstall.exe"

  CreateDirectory "$SMPROGRAMS\Edit Markdown"
  CreateShortcut "$SMPROGRAMS\Edit Markdown\Edit Markdown.lnk" "$INSTDIR\EditMarkdown.exe" "" "$INSTDIR\EditMarkdown.exe" 0
  CreateShortcut "$SMPROGRAMS\Edit Markdown\卸载 Edit Markdown.lnk" "$INSTDIR\uninstall.exe"

  WriteRegStr HKCU "${APP_REG_KEY}" "InstallDir" "$INSTDIR"
  WriteRegStr HKCU "${UNINSTALL_REG_KEY}" "DisplayName" "${APP_DISPLAY_NAME}"
  WriteRegStr HKCU "${UNINSTALL_REG_KEY}" "DisplayVersion" "${APP_VERSION}"
  WriteRegStr HKCU "${UNINSTALL_REG_KEY}" "Publisher" "${APP_PUBLISHER}"
  WriteRegStr HKCU "${UNINSTALL_REG_KEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "${UNINSTALL_REG_KEY}" "DisplayIcon" "$INSTDIR\EditMarkdown.exe,0"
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

Section "桌面快捷方式" SecDesktop
  SetShellVarContext current
  CreateShortcut "$DESKTOP\Edit Markdown.lnk" "$INSTDIR\EditMarkdown.exe" "" "$INSTDIR\EditMarkdown.exe" 0
SectionEnd

LangString DESC_SecCore ${LANG_SIMPCHINESE} "安装 Edit Markdown 主程序与开始菜单快捷方式。"
LangString DESC_SecDesktop ${LANG_SIMPCHINESE} "在桌面创建 Edit Markdown 快捷方式。"
LangString DESC_SecCore ${LANG_ENGLISH} "Install Edit Markdown executable and Start Menu shortcuts."
LangString DESC_SecDesktop ${LANG_ENGLISH} "Create a Desktop shortcut for Edit Markdown."

!insertmacro MUI_FUNCTION_DESCRIPTION_BEGIN
  !insertmacro MUI_DESCRIPTION_TEXT ${SecCore} $(DESC_SecCore)
  !insertmacro MUI_DESCRIPTION_TEXT ${SecDesktop} $(DESC_SecDesktop)
!insertmacro MUI_FUNCTION_DESCRIPTION_END

Section "Uninstall"
  SetShellVarContext current
  Delete "$INSTDIR\EditMarkdown.exe"
  Delete "$INSTDIR\README.md"
  Delete "$INSTDIR\LICENSE.txt"
  Delete "$INSTDIR\LICENSE-Scintilla.txt"
  Delete "$INSTDIR\LICENSE-MD4C.md"
  Delete "$INSTDIR\uninstall.exe"
  RMDir "$INSTDIR"

  Delete "$SMPROGRAMS\Edit Markdown\Edit Markdown.lnk"
  Delete "$SMPROGRAMS\Edit Markdown\卸载 Edit Markdown.lnk"
  RMDir "$SMPROGRAMS\Edit Markdown"
  Delete "$DESKTOP\Edit Markdown.lnk"

  DeleteRegKey HKCU "${UNINSTALL_REG_KEY}"
  DeleteRegKey HKCU "${APP_REG_KEY}"
  System::Call 'shell32::SHChangeNotify(i 0x08000000, i 0, p 0, p 0)'
SectionEnd
