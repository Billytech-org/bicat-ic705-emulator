; SPDX-License-Identifier: MIT
; Windows installer of the IC-705 emulator. Built on Linux by tools/win64-installer.sh:
;   makensis -DVERSION=... -DSTAGE=stage -DTEXTS=dir -DSIZE_KB=n -DOUTFILE=Setup.exe ic705-emulator.nsi
; Per-user install (no administrator rights): %LOCALAPPDATA%\Programs\IC-705 Emulator.
; Silent: Setup.exe /S [/NODESKTOP] [/D=C:\path]    uninstall: Uninstall.exe /S [/PURGE]
; (/PURGE also deletes the data folder %LOCALAPPDATA%\ic705-emulator: your imported images and settings.)
Unicode true
ManifestDPIAware true
SetCompressor /SOLID lzma
RequestExecutionLevel user
!include "MUI2.nsh"
!include "FileFunc.nsh"
!include "LogicLib.nsh"

!define NAME "IC-705 Emulator"
!define UNINST_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\IC705Emulator"
Name "${NAME}"
OutFile "${OUTFILE}"
InstallDir "$LOCALAPPDATA\Programs\${NAME}"
InstallDirRegKey HKCU "${UNINST_KEY}" "InstallLocation"
BrandingText "${NAME} ${VERSION}"
VIProductVersion "${VERSION}.0"
VIAddVersionKey "ProductName" "${NAME}"
VIAddVersionKey "FileDescription" "${NAME} installer"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "ProductVersion" "${VERSION}"
VIAddVersionKey "LegalCopyright" "bicat-ic705-emulator contributors; MIT, GPL-2.0-or-later"
VIAddVersionKey "Comments" "Not affiliated with Icom Inc."

!define MUI_ABORTWARNING
!define MUI_WELCOMEPAGE_TITLE "IC-705 emulator ${VERSION}"
!define MUI_WELCOMEPAGE_TEXT "This installs an emulator of the Icom IC-705 transceiver for your Windows user account (no administrator rights needed): QEMU with the IC-705 main board machine and the front panel, which opens in your browser.$\r$\n$\r$\nIt contains nothing from Icom. After installation it asks for your own copy of Icom's IC-705 firmware update file (.dat).$\r$\n$\r$\nNot affiliated with Icom Inc."
!insertmacro MUI_PAGE_WELCOME
!define MUI_LICENSEPAGE_TEXT_TOP "LICENSE, NOTICE, the bundled third-party software and the source offer:"
!insertmacro MUI_PAGE_LICENSE "${TEXTS}\licence-page.txt"
!define MUI_PAGE_HEADER_TEXT "Bring your own Icom firmware file"
!define MUI_PAGE_HEADER_SUBTEXT "Nothing from Icom is included. Not affiliated with Icom. Use at your own risk."
!define MUI_LICENSEPAGE_TEXT_TOP "Please read:"
!define MUI_LICENSEPAGE_CHECKBOX
!define MUI_LICENSEPAGE_CHECKBOX_TEXT "I bring my own firmware file. Not an Icom product. At my own risk."
!insertmacro MUI_PAGE_LICENSE "${TEXTS}\byo-page.txt"
!insertmacro MUI_PAGE_COMPONENTS
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!define MUI_FINISHPAGE_RUN
!define MUI_FINISHPAGE_RUN_TEXT "Start the IC-705 emulator (it asks for your firmware file)"
!define MUI_FINISHPAGE_RUN_FUNCTION RunPanel
!define MUI_FINISHPAGE_SHOWREADME "$INSTDIR\docs\INSTALL_WINDOWS.md"
!define MUI_FINISHPAGE_SHOWREADME_TEXT "Show the Windows notes"
!define MUI_FINISHPAGE_SHOWREADME_NOTCHECKED
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"

!define PYW '"$INSTDIR\python\pythonw.exe"'
!define LAUNCH '"$INSTDIR\host\panel\windows\launch.py"'

; Stop what this installation runs (the panel and its QEMU), and only that: processes whose program file is
; inside this installation's folder.
!macro StopOurs
    nsExec::Exec `powershell.exe -NoProfile -NonInteractive -Command "$$d = '$INSTDIR\'; Get-Process | Where-Object { $$_.Path -and $$_.Path.StartsWith($$d, [StringComparison]::OrdinalIgnoreCase) } | Stop-Process -Force -ErrorAction SilentlyContinue"`
    Pop $0
!macroend

Section "Emulator (required)" SecMain
    SectionIn RO
    SetShellVarContext current
    SetOutPath "$INSTDIR"
    !insertmacro StopOurs
    ; an upgrade replaces the program folders whole; the data folder is never touched
    RMDir /r "$INSTDIR\python"
    RMDir /r "$INSTDIR\qemu"
    RMDir /r "$INSTDIR\host"
    RMDir /r "$INSTDIR\tools"
    File /r "${STAGE}\*.*"
    WriteUninstaller "$INSTDIR\Uninstall.exe"
    CreateDirectory "$SMPROGRAMS\${NAME}"
    CreateShortcut "$SMPROGRAMS\${NAME}\IC-705 Emulator.lnk" ${PYW} '${LAUNCH}' "$SYSDIR\shell32.dll" 137 SW_SHOWNORMAL "" "Open the IC-705 emulator front panel"
    CreateShortcut "$SMPROGRAMS\${NAME}\Import Icom firmware file.lnk" ${PYW} '${LAUNCH} --import' "$SYSDIR\shell32.dll" 45 SW_SHOWNORMAL "" "Import your own Icom IC-705 firmware update file"
    CreateShortcut "$SMPROGRAMS\${NAME}\Uninstall IC-705 Emulator.lnk" "$INSTDIR\Uninstall.exe"
    WriteRegStr HKCU "${UNINST_KEY}" "DisplayName" "${NAME}"
    WriteRegStr HKCU "${UNINST_KEY}" "DisplayVersion" "${VERSION}"
    WriteRegStr HKCU "${UNINST_KEY}" "Publisher" "bicat-ic705-emulator contributors"
    WriteRegStr HKCU "${UNINST_KEY}" "InstallLocation" "$INSTDIR"
    WriteRegStr HKCU "${UNINST_KEY}" "UninstallString" '"$INSTDIR\Uninstall.exe"'
    WriteRegStr HKCU "${UNINST_KEY}" "QuietUninstallString" '"$INSTDIR\Uninstall.exe" /S'
    WriteRegStr HKCU "${UNINST_KEY}" "URLInfoAbout" "https://github.com/Billytech-org/bicat-ic705-emulator"
    WriteRegDWORD HKCU "${UNINST_KEY}" "EstimatedSize" ${SIZE_KB}
    WriteRegDWORD HKCU "${UNINST_KEY}" "NoModify" 1
    WriteRegDWORD HKCU "${UNINST_KEY}" "NoRepair" 1
SectionEnd

Section "Desktop shortcuts" SecDesktop
    SetShellVarContext current
    ${GetParameters} $R0
    ${GetOptions} $R0 "/NODESKTOP" $R1
    ${IfNot} ${Errors}
        Return
    ${EndIf}
    CreateShortcut "$DESKTOP\IC-705 Emulator.lnk" ${PYW} '${LAUNCH}' "$SYSDIR\shell32.dll" 137 SW_SHOWNORMAL "" "Open the IC-705 emulator front panel"
    CreateShortcut "$DESKTOP\Import Icom firmware file.lnk" ${PYW} '${LAUNCH} --import' "$SYSDIR\shell32.dll" 45 SW_SHOWNORMAL "" "Import your own Icom IC-705 firmware update file"
    WriteRegDWORD HKCU "${UNINST_KEY}" "DesktopShortcuts" 1
SectionEnd

LangString DESC_Main ${LANG_ENGLISH} "QEMU with the IC-705 machine, the front panel, a private Python runtime, Start menu entries."
LangString DESC_Desktop ${LANG_ENGLISH} "'IC-705 Emulator' and 'Import Icom firmware file' on the Desktop."
!insertmacro MUI_FUNCTION_DESCRIPTION_BEGIN
    !insertmacro MUI_DESCRIPTION_TEXT ${SecMain} $(DESC_Main)
    !insertmacro MUI_DESCRIPTION_TEXT ${SecDesktop} $(DESC_Desktop)
!insertmacro MUI_FUNCTION_DESCRIPTION_END

Function RunPanel
    Exec '${PYW} ${LAUNCH}'
FunctionEnd

Section "Uninstall"
    SetShellVarContext current
    !insertmacro StopOurs
    Delete "$SMPROGRAMS\${NAME}\IC-705 Emulator.lnk"
    Delete "$SMPROGRAMS\${NAME}\Import Icom firmware file.lnk"
    Delete "$SMPROGRAMS\${NAME}\Uninstall IC-705 Emulator.lnk"
    RMDir "$SMPROGRAMS\${NAME}"
    Delete "$DESKTOP\IC-705 Emulator.lnk"
    Delete "$DESKTOP\Import Icom firmware file.lnk"
    ; only what the installer put there, never the whole folder (it may have been chosen by hand)
    RMDir /r "$INSTDIR\python"
    RMDir /r "$INSTDIR\qemu"
    RMDir /r "$INSTDIR\host"
    RMDir /r "$INSTDIR\tools"
    RMDir /r "$INSTDIR\docs"
    RMDir /r "$INSTDIR\LICENSES"
    RMDir /r "$INSTDIR\THIRD_PARTY"
    Delete "$INSTDIR\LICENSE"
    Delete "$INSTDIR\NOTICE.md"
    Delete "$INSTDIR\README.md"
    Delete "$INSTDIR\SOURCE.txt"
    Delete "$INSTDIR\Uninstall.exe"
    RMDir "$INSTDIR"
    DeleteRegKey HKCU "${UNINST_KEY}"
    ; the data folder holds the images made from YOUR updater, your radio settings and the card image
    ${GetParameters} $R0
    ${GetOptions} $R0 "/PURGE" $R1
    ${IfNot} ${Errors}
        RMDir /r "$LOCALAPPDATA\ic705-emulator"
    ${ElseIfNot} ${Silent}
        MessageBox MB_YESNO|MB_DEFBUTTON2|MB_ICONQUESTION "Also delete your data folder?$\r$\n$\r$\n$LOCALAPPDATA\ic705-emulator$\r$\n$\r$\nIt holds the flash images made from your Icom firmware file and the radio's saved settings." IDNO keep
        RMDir /r "$LOCALAPPDATA\ic705-emulator"
        keep:
    ${EndIf}
SectionEnd
