; lci's Windows setup program: a per-user install that needs no elevation, to the
; directory install.ps1 uses. CPack's NSIS generator is not used, because its
; template installs for the whole machine and asks for administrator rights.
;
; Required defines, all paths absolute:
;   VERSION         x.y.z[-suffix], shown to the user
;   VERSION_CORE    x.y.z, for the version resource
;   EXE             lci.exe
;   LICENSE_FILE    LICENSE
;   UNINSTALL_PS1   uninstall.ps1, which the uninstaller runs
;   USERPATH_PS1    add-user-path.ps1
;   OUTFILE         the setup program to write

Unicode true

!include "MUI2.nsh"
!include "LogicLib.nsh"
!include "x64.nsh"
!include "FileFunc.nsh"

!define APPNAME "lci"
!define COMPANY "StandardBeagle"
!define ARP "Software\Microsoft\Windows\CurrentVersion\Uninstall\${APPNAME}"

Name "${APPNAME} ${VERSION}"
OutFile "${OUTFILE}"
RequestExecutionLevel user
InstallDir "$LOCALAPPDATA\Programs\lci"
; An upgrade goes where the last setup put lci.
InstallDirRegKey HKCU "Software\${APPNAME}" "InstallDir"
AllowSkipFiles off

VIProductVersion "${VERSION_CORE}.0"
VIAddVersionKey "ProductName" "${APPNAME}"
VIAddVersionKey "CompanyName" "${COMPANY}"
VIAddVersionKey "FileDescription" "Lightning Code Index setup"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "ProductVersion" "${VERSION}"
VIAddVersionKey "LegalCopyright" "${COMPANY}"

!define MUI_ABORTWARNING
!insertmacro MUI_PAGE_LICENSE "${LICENSE_FILE}"
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"

; Run a script from $PLUGINSDIR on $INSTDIR; $0 gets its exit code. Sysnative is
; the 64-bit PowerShell: a 32-bit one cannot see the path of a running lci.exe.
; The directory goes in the environment, so that no quoting can change it.
; PSModulePath is cleared: one inherited from PowerShell 7 makes Windows
; PowerShell load modules it cannot run.
!macro RunScript SCRIPT
  System::Call 'Kernel32::SetEnvironmentVariable(t "PSModulePath", p 0)'
  System::Call 'Kernel32::SetEnvironmentVariable(t "LCI_PREFIX", t "$INSTDIR")'
  nsExec::ExecToLog '"$WINDIR\Sysnative\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "$PLUGINSDIR\${SCRIPT}"'
  Pop $0
!macroend

Var ExeSetAside ; 1 while the installed lci.exe is lci.exe.old and no new one is there

Function .onInit
  ${IfNot} ${IsNativeAMD64}
    MessageBox MB_ICONSTOP "lci has a release for x86_64 Windows only." /SD IDOK
    Abort
  ${EndIf}
FunctionEnd

; The new lci.exe could not be written: the old one comes back.
Function .onInstFailed
  ${If} $ExeSetAside == 1
    Delete "$INSTDIR\lci.exe"
    Rename "$INSTDIR\lci.exe.old" "$INSTDIR\lci.exe"
  ${EndIf}
FunctionEnd

Section "lci"
  SetOutPath "$INSTDIR"

  ; A running lci.exe cannot be overwritten but can be renamed, as `lci update` does.
  Delete "$INSTDIR\lci.exe.old"
  ClearErrors
  Rename "$INSTDIR\lci.exe" "$INSTDIR\lci.exe.old"
  ${IfNot} ${Errors}
    StrCpy $ExeSetAside 1
  ${EndIf}
  File "/oname=lci.exe" "${EXE}"
  StrCpy $ExeSetAside 0
  Delete "$INSTDIR\lci.exe.old"

  WriteUninstaller "$INSTDIR\lci-uninstall.exe"

  WriteRegStr HKCU "Software\${APPNAME}" "InstallDir" "$INSTDIR"
  WriteRegStr HKCU "${ARP}" "DisplayName" "${APPNAME}"
  WriteRegStr HKCU "${ARP}" "DisplayVersion" "${VERSION}"
  WriteRegStr HKCU "${ARP}" "Publisher" "${COMPANY}"
  WriteRegStr HKCU "${ARP}" "URLInfoAbout" "https://github.com/standardbeagle/lci-cpp"
  WriteRegStr HKCU "${ARP}" "DisplayIcon" "$INSTDIR\lci.exe"
  WriteRegStr HKCU "${ARP}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "${ARP}" "UninstallString" '"$INSTDIR\lci-uninstall.exe"'
  WriteRegStr HKCU "${ARP}" "QuietUninstallString" '"$INSTDIR\lci-uninstall.exe" /S'
  WriteRegDWORD HKCU "${ARP}" "NoModify" 1
  WriteRegDWORD HKCU "${ARP}" "NoRepair" 1
  ${GetSize} "$INSTDIR" "/M=lci.exe /S=0K /G=0" $0 $1 $2
  IntFmt $0 "0x%08X" $0
  WriteRegDWORD HKCU "${ARP}" "EstimatedSize" "$0"

  InitPluginsDir
  File "/oname=$PLUGINSDIR\add-user-path.ps1" "${USERPATH_PS1}"
  !insertmacro RunScript "add-user-path.ps1"
  ${If} $0 != 0
    MessageBox MB_ICONEXCLAMATION "lci is installed, but $INSTDIR could not be added to your PATH." /SD IDOK
    SetErrorLevel 3
  ${EndIf}

  CreateDirectory "$SMPROGRAMS\${APPNAME}"
  SetOutPath "$PROFILE" ; the directory the command prompt opens in
  CreateShortCut "$SMPROGRAMS\${APPNAME}\lci (command prompt).lnk" \
    "$SYSDIR\cmd.exe" '/K ""$INSTDIR\lci.exe" --help"' "$INSTDIR\lci.exe"
  CreateShortCut "$SMPROGRAMS\${APPNAME}\Uninstall lci.lnk" "$INSTDIR\lci-uninstall.exe"
SectionEnd

; uninstall.ps1 removes the files, the PATH entry, the update task and the
; slop-mcp registration. What only the setup program made is removed here, and
; only once the script has succeeded, so that a failed run can be repeated.
Section "Uninstall"
  InitPluginsDir
  SetOutPath "$PLUGINSDIR" ; not $INSTDIR, which the script removes
  File "/oname=$PLUGINSDIR\uninstall.ps1" "${UNINSTALL_PS1}"
  System::Call 'Kernel32::SetEnvironmentVariable(t "LCI_FROM_SETUP", t "1")'
  !insertmacro RunScript "uninstall.ps1"
  ${If} $0 != 0
    MessageBox MB_ICONSTOP "lci could not be removed. Close programs that use it and try again." /SD IDOK
    Abort
  ${EndIf}

  ; Setup may have put lci in another directory since: these entries are that one's.
  ReadRegStr $1 HKCU "Software\${APPNAME}" "InstallDir"
  ${If} ${FileExists} "$1\lci-uninstall.exe"
    Return
  ${EndIf}

  Delete "$SMPROGRAMS\${APPNAME}\lci (command prompt).lnk"
  Delete "$SMPROGRAMS\${APPNAME}\Uninstall lci.lnk"
  RMDir "$SMPROGRAMS\${APPNAME}"
  DeleteRegKey HKCU "${ARP}"
  DeleteRegKey HKCU "Software\${APPNAME}"
SectionEnd
