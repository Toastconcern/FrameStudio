; Frame Studio setup for Windows: FrameStudio-<target>-setup.exe.
; Built by scripts/build-studio.sh (makensis runs on Linux, macOS and Windows alike):
;   makensis -DSTAGE=<packaged folder> -DOUTFILE=<setup.exe> -DVERSION=0.2.4 -DROOT=<repo> -DARCH=x64 installer.nsi
; Installs for the person running it (no administrator prompt) into %LOCALAPPDATA%\Programs\Frame Studio, where
; Studio's own updater can replace it; adds Start menu (and, if wanted, desktop) shortcuts, .fenv / .fbundle files
; that open in Studio, and an entry in Settings > Apps that uninstalls it. The uninstaller removes everything Studio
; installed and made (%APPDATA%\FrameStudio: settings, caches, logs) and asks whether to keep the saved environments
; (Documents\Frame Studio, and the home edits); a silent uninstall (/S) keeps them.
Unicode true
SetCompressor /SOLID lzma
ManifestDPIAware true

!ifndef STAGE
  !error "STAGE (the packaged Frame Studio folder) is required"
!endif
!ifndef OUTFILE
  !define OUTFILE "FrameStudio-setup.exe"
!endif
!ifndef VERSION
  !define VERSION "0.0.0"
!endif
!ifndef ROOT
  !define ROOT "..\.."
!endif
!ifndef ARCH
  !define ARCH "x64"
!endif

!define APP "Frame Studio"
!define EXE "Frame Studio.exe"
!define UNINST_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\FrameStudio"
!define PROGID_ENV "FrameStudio.Environment"
!define PROGID_BUNDLE "FrameStudio.Bundle"

Name "${APP}"
Caption "${APP} ${VERSION} Setup"
OutFile "${OUTFILE}"
InstallDir "$LOCALAPPDATA\Programs\${APP}"
InstallDirRegKey HKCU "${UNINST_KEY}" "InstallLocation"
RequestExecutionLevel user
BrandingText "${APP} ${VERSION}"
VIProductVersion "${VERSION}.0"
VIAddVersionKey "ProductName" "${APP}"
VIAddVersionKey "FileDescription" "${APP} Setup"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "ProductVersion" "${VERSION}"
VIAddVersionKey "LegalCopyright" "See LICENSE.txt"

!include "MUI2.nsh"
!include "LogicLib.nsh"
!include "FileFunc.nsh"
!include "x64.nsh"

!define MUI_ICON "${ROOT}\art\icon\frame-studio.ico"
!define MUI_UNICON "${ROOT}\art\icon\frame-studio.ico"
!define MUI_ABORTWARNING
!define MUI_WELCOMEPAGE_TITLE "Set up ${APP} ${VERSION}"
!define MUI_WELCOMEPAGE_TEXT "${APP} makes and edits environments for Frame Home on the Steam Frame.$\r$\n$\r$\nIt installs just for you (no administrator needed). If ${APP} is already installed, this updates it; your environments and settings stay.$\r$\n$\r$\nClick Next to continue."
!define MUI_FINISHPAGE_RUN "$INSTDIR\${EXE}"
!define MUI_FINISHPAGE_RUN_TEXT "Open ${APP}"
!define MUI_COMPONENTSPAGE_NODESC

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_LICENSE "${STAGE}\LICENSE.txt"
!insertmacro MUI_PAGE_COMPONENTS
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"

; Frame Studio must be closed: its program file can't be replaced (or removed) while it runs.
!macro WaitForStudioClosed UN
Function ${UN}WaitForStudioClosed
  retry:
  IfFileExists "$INSTDIR\${EXE}" 0 done
  ClearErrors
  FileOpen $0 "$INSTDIR\${EXE}" a
  IfErrors 0 closeIt
    MessageBox MB_RETRYCANCEL|MB_ICONEXCLAMATION "${APP} is open. Close it, then click Retry." IDRETRY retry
    Abort
  closeIt:
  FileClose $0
  done:
FunctionEnd
!macroend
!insertmacro WaitForStudioClosed ""
!insertmacro WaitForStudioClosed "un."

Var KeepEnvironments
Function un.onInit
  StrCpy $KeepEnvironments 1
  IfSilent done
  MessageBox MB_YESNOCANCEL|MB_ICONQUESTION "Remove ${APP} and everything it made (settings, caches, shortcuts, file types)?$\r$\n$\r$\nKeep your saved environments (Documents\Frame Studio)?$\r$\n  Yes: keep them$\r$\n  No: delete them too" IDYES done IDNO deleteToo
  Abort
  deleteToo:
  StrCpy $KeepEnvironments 0
  done:
FunctionEnd

Function .onInit
  ; The Windows the program was built for (an x64 or arm64 build won't start on 32-bit Windows)
  !if "${ARCH}" != "x86"
    ${IfNot} ${RunningX64}
      MessageBox MB_OK|MB_ICONSTOP "This is ${APP} for 64-bit Windows. Download the x86 setup for this computer."
      Abort
    ${EndIf}
  !endif
FunctionEnd

Section "${APP}" SecMain
  SectionIn RO
  Call WaitForStudioClosed
  SetOutPath "$INSTDIR"
  ; (what an older version had that this one doesn't: gone, so nothing stale is left beside the new program)
  RMDir /r "$INSTDIR\frame"
  RMDir /r "$INSTDIR\pc"
  File "${STAGE}\${EXE}"
  File "${STAGE}\LICENSE.txt"
  File /r "${STAGE}\frame"
  !if /FileExists "${STAGE}\pc\*.*"
    File /r "${STAGE}\pc"
  !endif
  WriteUninstaller "$INSTDIR\Uninstall Frame Studio.exe"

  CreateShortcut "$SMPROGRAMS\${APP}.lnk" "$INSTDIR\${EXE}" "" "$INSTDIR\${EXE}" 0

  ; Settings > Apps
  WriteRegStr HKCU "${UNINST_KEY}" "DisplayName" "${APP}"
  WriteRegStr HKCU "${UNINST_KEY}" "DisplayVersion" "${VERSION}"
  WriteRegStr HKCU "${UNINST_KEY}" "Publisher" "Frame Studio"
  WriteRegStr HKCU "${UNINST_KEY}" "DisplayIcon" "$\"$INSTDIR\${EXE}$\",0"
  WriteRegStr HKCU "${UNINST_KEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "${UNINST_KEY}" "UninstallString" "$\"$INSTDIR\Uninstall Frame Studio.exe$\""
  WriteRegStr HKCU "${UNINST_KEY}" "QuietUninstallString" "$\"$INSTDIR\Uninstall Frame Studio.exe$\" /S"
  WriteRegDWORD HKCU "${UNINST_KEY}" "NoModify" 1
  WriteRegDWORD HKCU "${UNINST_KEY}" "NoRepair" 1
  ${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
  IntFmt $0 "0x%08X" $0
  WriteRegDWORD HKCU "${UNINST_KEY}" "EstimatedSize" "$0"
SectionEnd

Section "Desktop shortcut" SecDesktop
  CreateShortcut "$DESKTOP\${APP}.lnk" "$INSTDIR\${EXE}" "" "$INSTDIR\${EXE}" 0
SectionEnd

Section "Open .fenv and .fbundle files with ${APP}" SecAssoc
  WriteRegStr HKCU "Software\Classes\.fenv" "" "${PROGID_ENV}"
  WriteRegStr HKCU "Software\Classes\.fbundle" "" "${PROGID_BUNDLE}"
  WriteRegStr HKCU "Software\Classes\${PROGID_ENV}" "" "Frame environment"
  WriteRegStr HKCU "Software\Classes\${PROGID_ENV}\DefaultIcon" "" "$\"$INSTDIR\${EXE}$\",0"
  WriteRegStr HKCU "Software\Classes\${PROGID_ENV}\shell\open\command" "" "$\"$INSTDIR\${EXE}$\" $\"%1$\""
  WriteRegStr HKCU "Software\Classes\${PROGID_BUNDLE}" "" "Frame environment bundle"
  WriteRegStr HKCU "Software\Classes\${PROGID_BUNDLE}\DefaultIcon" "" "$\"$INSTDIR\${EXE}$\",0"
  WriteRegStr HKCU "Software\Classes\${PROGID_BUNDLE}\shell\open\command" "" "$\"$INSTDIR\${EXE}$\" $\"%1$\""
  WriteRegStr HKCU "Software\Classes\Applications\${EXE}\SupportedTypes" ".fenv" ""
  WriteRegStr HKCU "Software\Classes\Applications\${EXE}\SupportedTypes" ".fbundle" ""
  ; (Explorer shows the new icons straight away)
  System::Call 'shell32::SHChangeNotify(i 0x08000000, i 0, p 0, p 0)'
SectionEnd

Section "Uninstall"
  Call un.WaitForStudioClosed
  Delete "$SMPROGRAMS\${APP}.lnk"
  Delete "$DESKTOP\${APP}.lnk"
  ; (only what setup put there, and what Studio's updater sets aside beside it ("<name>.old"): a folder someone picked that holds
  ; other things keeps them)
  Delete "$INSTDIR\${EXE}"
  Delete "$INSTDIR\${EXE}.old"
  Delete "$INSTDIR\LICENSE.txt"
  RMDir /r "$INSTDIR\frame"
  RMDir /r "$INSTDIR\pc"
  RMDir /r "$INSTDIR\frame.old"
  RMDir /r "$INSTDIR\pc.old"
  Delete "$INSTDIR\Uninstall Frame Studio.exe"
  RMDir "$INSTDIR"

  ; Studio's own files: settings, recent list, caches, logs, updates (and the headset address). With "keep", the
  ; home edits stay with the saved environments (they're your work too).
  SetShellVarContext current
  ${If} $KeepEnvironments == 1
    FindFirst $0 $1 "$APPDATA\FrameStudio\*"
    ${DoWhile} $1 != ""
      ${If} $1 != "."
      ${AndIf} $1 != ".."
      ${AndIf} $1 != "edits"
        RMDir /r "$APPDATA\FrameStudio\$1"
        Delete "$APPDATA\FrameStudio\$1"
      ${EndIf}
      FindNext $0 $1
    ${Loop}
    FindClose $0
    RMDir "$APPDATA\FrameStudio"
  ${Else}
    RMDir /r "$APPDATA\FrameStudio"
    RMDir /r "$DOCUMENTS\Frame Studio"
  ${EndIf}
  Delete "$TEMP\frame-video-import.*"

  ; the file types, only while they're still ours
  ReadRegStr $0 HKCU "Software\Classes\.fenv" ""
  ${If} $0 == "${PROGID_ENV}"
    DeleteRegKey HKCU "Software\Classes\.fenv"
  ${EndIf}
  ReadRegStr $0 HKCU "Software\Classes\.fbundle" ""
  ${If} $0 == "${PROGID_BUNDLE}"
    DeleteRegKey HKCU "Software\Classes\.fbundle"
  ${EndIf}
  DeleteRegKey HKCU "Software\Classes\${PROGID_ENV}"
  DeleteRegKey HKCU "Software\Classes\${PROGID_BUNDLE}"
  DeleteRegKey HKCU "Software\Classes\Applications\${EXE}"
  DeleteRegKey HKCU "${UNINST_KEY}"
  System::Call 'shell32::SHChangeNotify(i 0x08000000, i 0, p 0, p 0)'
SectionEnd
