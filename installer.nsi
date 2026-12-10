; Monitor Profiles installer (NSIS 3, Unicode)
; Build: makensis installer.nsi

Unicode true
!include "MUI2.nsh"
!include "LogicLib.nsh"
!include "Sections.nsh"

!define APPNAME   "Monitor Profiles"
!define APPEXE    "MonitorProfiles.exe"
!define VERSION   "1.2.0"
!define PUBLISHER "Serhii Ponomarenko"
!define UNINSTKEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\MonitorProfiles"
!define RUNKEY    "Software\Microsoft\Windows\CurrentVersion\Run"

Name "${APPNAME}"
OutFile "build\MonitorProfiles-Setup-${VERSION}.exe"
InstallDir "$LOCALAPPDATA\Programs\MonitorProfiles"
InstallDirRegKey HKCU "${UNINSTKEY}" "InstallLocation"
RequestExecutionLevel user          ; per-user install, no admin prompt
SetCompressor /SOLID lzma
ManifestDPIAware true
BrandingText "${APPNAME} ${VERSION}"

VIProductVersion "${VERSION}.0"
VIAddVersionKey "ProductName" "${APPNAME}"
VIAddVersionKey "FileDescription" "${APPNAME} Setup"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "LegalCopyright" "Copyright (c) 2026 Serhii Ponomarenko. MIT License."

!define MUI_ICON   "app.ico"
!define MUI_UNICON "app.ico"
!define MUI_ABORTWARNING
!define MUI_WELCOMEPAGE_TEXT "This will install ${APPNAME} ${VERSION}.$\r$\n$\r$\nSave your monitor layouts (which screens are on, primary, resolution, refresh rate, rotation, position) and switch between them from the system tray.$\r$\n$\r$\nNo administrator rights are required."
!define MUI_FINISHPAGE_RUN "$INSTDIR\${APPEXE}"
!define MUI_FINISHPAGE_RUN_TEXT "Start ${APPNAME} now"

!insertmacro MUI_PAGE_WELCOME
!define MUI_LICENSEPAGE_BUTTON "&Next >"
!define MUI_LICENSEPAGE_TEXT_BOTTOM "${APPNAME} is free software under the MIT License. Click Next to continue."
!insertmacro MUI_PAGE_LICENSE "LICENSE.txt"
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_COMPONENTS
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "English"

Var WasRunning   ; 1 if the tray app was running before we closed it

; Close a running copy so the exe can be replaced / removed.
; The tray app holds the mutex Local\MonitorProfilesTray while it runs.
!macro CloseRunning
  StrCpy $WasRunning 0
  System::Call 'kernel32::OpenMutexW(i 0x00100000, i 0, w "Local\MonitorProfilesTray") p .r0'
  ${If} $0 P<> 0
    StrCpy $WasRunning 1
    System::Call 'kernel32::CloseHandle(p r0)'
  ${EndIf}
  ${If} ${FileExists} "$INSTDIR\${APPEXE}"
    ExecWait '"$INSTDIR\${APPEXE}" --exit'
    Sleep 300
  ${EndIf}
!macroend

Section "!${APPNAME}" SecMain
  SectionIn RO
  SetOutPath "$INSTDIR"
  !insertmacro CloseRunning
  ClearErrors
  File "build\MonitorProfiles.exe"
  ${If} ${Errors}
    MessageBox MB_RETRYCANCEL|MB_ICONEXCLAMATION "Cannot write $INSTDIR\${APPEXE}.$\r$\nClose ${APPNAME} from the tray and click Retry." IDRETRY +2
    Abort
    File "build\MonitorProfiles.exe"
  ${EndIf}
  File "app.ico"
  File "LICENSE.txt"

  WriteUninstaller "$INSTDIR\Uninstall.exe"

  ; Apps & Features entry
  WriteRegStr   HKCU "${UNINSTKEY}" "DisplayName"     "${APPNAME}"
  WriteRegStr   HKCU "${UNINSTKEY}" "DisplayVersion"  "${VERSION}"
  WriteRegStr   HKCU "${UNINSTKEY}" "Publisher"       "${PUBLISHER}"
  WriteRegStr   HKCU "${UNINSTKEY}" "DisplayIcon"     "$INSTDIR\${APPEXE}"
  WriteRegStr   HKCU "${UNINSTKEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr   HKCU "${UNINSTKEY}" "UninstallString" '"$INSTDIR\Uninstall.exe"'
  WriteRegStr   HKCU "${UNINSTKEY}" "QuietUninstallString" '"$INSTDIR\Uninstall.exe" /S'
  WriteRegDWORD HKCU "${UNINSTKEY}" "NoModify" 1
  WriteRegDWORD HKCU "${UNINSTKEY}" "NoRepair" 1
  WriteRegDWORD HKCU "${UNINSTKEY}" "EstimatedSize" 300
SectionEnd

Section "Start menu shortcut" SecStartMenu
  CreateShortcut "$SMPROGRAMS\${APPNAME}.lnk" "$INSTDIR\${APPEXE}" "" "$INSTDIR\${APPEXE}" 0
SectionEnd

Section /o "Desktop shortcut" SecDesktop
  CreateShortcut "$DESKTOP\${APPNAME}.lnk" "$INSTDIR\${APPEXE}" "" "$INSTDIR\${APPEXE}" 0
SectionEnd

Section "Start with Windows" SecAutostart
  WriteRegStr HKCU "${RUNKEY}" "MonitorProfiles" '"$INSTDIR\${APPEXE}"'
SectionEnd

Section "-Finish"
  ; Unticked "Start with Windows" (e.g. on upgrade, after the user turned autostart off) removes the entry.
  ${IfNot} ${SectionIsSelected} ${SecAutostart}
    DeleteRegValue HKCU "${RUNKEY}" "MonitorProfiles"
  ${EndIf}
  ; A silent upgrade has no finish page: bring back the tray app if it was running.
  ${If} ${Silent}
  ${AndIf} $WasRunning == 1
    Exec '"$INSTDIR\${APPEXE}"'
  ${EndIf}
SectionEnd

Function .onInit
  ; Upgrade: preselect "Start with Windows" only if autostart is currently on.
  ReadRegStr $0 HKCU "${UNINSTKEY}" "InstallLocation"
  ${If} $0 != ""
    ClearErrors
    ReadRegStr $1 HKCU "${RUNKEY}" "MonitorProfiles"
    ${If} ${Errors}
      !insertmacro UnselectSection ${SecAutostart}
    ${EndIf}
  ${EndIf}
FunctionEnd

!insertmacro MUI_FUNCTION_DESCRIPTION_BEGIN
  !insertmacro MUI_DESCRIPTION_TEXT ${SecMain}      "The ${APPNAME} tray application."
  !insertmacro MUI_DESCRIPTION_TEXT ${SecStartMenu} "Add ${APPNAME} to the Start menu."
  !insertmacro MUI_DESCRIPTION_TEXT ${SecDesktop}   "Add a shortcut to the desktop."
  !insertmacro MUI_DESCRIPTION_TEXT ${SecAutostart} "Launch ${APPNAME} in the tray when you sign in. Can be changed later from the tray menu."
!insertmacro MUI_FUNCTION_DESCRIPTION_END

; ---------------------------------------------------------------------------

Section "Uninstall"
  !insertmacro CloseRunning

  Delete "$INSTDIR\${APPEXE}"
  Delete "$INSTDIR\app.ico"
  Delete "$INSTDIR\LICENSE.txt"
  Delete "$INSTDIR\Uninstall.exe"
  RMDir  "$INSTDIR"

  Delete "$SMPROGRAMS\${APPNAME}.lnk"
  Delete "$DESKTOP\${APPNAME}.lnk"
  DeleteRegValue HKCU "${RUNKEY}" "MonitorProfiles"
  DeleteRegKey   HKCU "${UNINSTKEY}"
  DeleteRegKey   HKCU "Software\MonitorProfiles"

  ; Saved layouts live in %APPDATA%\MonitorProfiles — keep them unless asked.
  IfFileExists "$APPDATA\MonitorProfiles\*.*" 0 done
    MessageBox MB_YESNO|MB_ICONQUESTION|MB_DEFBUTTON2 "Also delete your saved monitor layouts?$\r$\n($APPDATA\MonitorProfiles)" /SD IDNO IDNO done
    RMDir /r "$APPDATA\MonitorProfiles"
  done:
SectionEnd
