!include "MUI2.nsh"
!include "LogicLib.nsh"
!include "${__FILEDIR__}\magda-payload.nsh"

!define ProjectClass "MAGDA.Project"
!define ProductRegistry "Software\MAGDA"
!define UninstallRegistry "Software\Microsoft\Windows\CurrentVersion\Uninstall\MAGDA"

!ifndef VERSION
  !define VERSION "0.0.0"
!endif

Name "MAGDA"
OutFile "MAGDA-${VERSION}-Windows-Setup.exe"
InstallDir "$PROGRAMFILES64\MAGDA"
InstallDirRegKey HKLM "Software\MAGDA" "Install_Dir"
RequestExecutionLevel admin
Unicode True

; Set by sign-release.ps1; a build without them leaves the uninstaller unsigned.
!ifdef SIGNTOOL
  !uninstfinalize '"${SIGNTOOL}" sign /sha1 ${SIGN_THUMBPRINT} /fd sha256 /tr ${SIGN_TIMESTAMP_URL} /td sha256 "%1"' = 0
!endif

; %ProgramData%\MAGDA\bin — where the MCP bridge is installed. See the Install
; section for why it is not under $INSTDIR.
Var McpBinDir

; UI settings
!define MUI_ABORTWARNING

; Pages
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

; Uninstaller pages
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_COMPONENTS
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "English"

Section "Install"
    ; MAGDA, ONNX Runtime, and the OpenMP runtime dynamically link the
    ; Microsoft Visual C++ v14 runtime. A clean consumer Windows installation
    ; is not guaranteed to have it, so bootstrap the Microsoft-signed package
    ; before placing MAGDA on disk. $PLUGINSDIR is removed automatically when
    ; setup exits; the shared runtime itself remains serviceable by Windows.
    InitPluginsDir
    SetOutPath "$PLUGINSDIR"
    File "${__FILEDIR__}\vc_redist.x64.exe"
    DetailPrint "Installing Microsoft Visual C++ Runtime..."
    StrCpy $0 "-1"
    ClearErrors
    ExecWait '"$PLUGINSDIR\vc_redist.x64.exe" /install /quiet /norestart' $0
    IfErrors vc_redist_failed
    IntCmp $0 0 vc_redist_ok
    ; 1638 (ERROR_PRODUCT_VERSION): an equal/newer v14 runtime is installed.
    IntCmp $0 1638 vc_redist_ok
    ; 3010 (ERROR_SUCCESS_REBOOT_REQUIRED): installation succeeded.
    IntCmp $0 3010 vc_redist_reboot
    Goto vc_redist_failed

vc_redist_reboot:
    SetRebootFlag true
    Goto vc_redist_ok

vc_redist_failed:
    MessageBox MB_ICONSTOP|MB_OK \
        "Microsoft Visual C++ Runtime installation failed (exit code $0). MAGDA was not installed." /SD IDOK
    SetErrorLevel 1
    Abort

vc_redist_ok:
    ; Factory presets are replaced whole, so a preset a release drops is gone after an upgrade.
    RMDir /r "$INSTDIR\presets"
    !insertmacro InstallPayload

    ; The MCP bridge (#1858) goes to %ProgramData%\MAGDA\bin, NOT $INSTDIR.
    ; An MCP host is configured with its absolute path and launches it itself,
    ; and hosts differ on whether that string is an argv array or something they
    ; split on whitespace. The default $INSTDIR is "C:\Program Files\MAGDA", so
    ; for the splitters the space breaks the command. %ProgramData% is a fixed
    ; name on every supported Windows and carries no user name, making it
    ; space-free regardless of who is logged in.
    ;
    ; The bridge does not need to sit beside MAGDA: it locates a running
    ; instance through the discovery record under the data dir, not by relative
    ; path. SetShellVarContext is restored straight away so the Start Menu and
    ; Desktop shortcuts below stay per-user as before.
!ifdef HasMcpBridge
    SetShellVarContext all
    StrCpy $McpBinDir "$APPDATA\MAGDA\bin"
    SetShellVarContext current

    SetOutPath "$McpBinDir"
    File "${__FILEDIR__}\magda-mcp.exe"
    SetOutPath $INSTDIR
!endif

    ; Create uninstaller
    WriteUninstaller "$INSTDIR\Uninstall.exe"

    ; Start Menu shortcuts
    CreateDirectory "$SMPROGRAMS\MAGDA"
    CreateShortcut "$SMPROGRAMS\MAGDA\MAGDA.lnk" "$INSTDIR\MAGDA.exe"
    CreateShortcut "$SMPROGRAMS\MAGDA\Uninstall MAGDA.lnk" "$INSTDIR\Uninstall.exe"

    ; Desktop shortcut
    CreateShortcut "$DESKTOP\MAGDA.lnk" "$INSTDIR\MAGDA.exe"

    ; Registry for Add/Remove Programs
    WriteRegStr HKLM "${UninstallRegistry}" \
        "DisplayName" "MAGDA"
    WriteRegStr HKLM "${UninstallRegistry}" \
        "UninstallString" '"$INSTDIR\Uninstall.exe"'
    WriteRegStr HKLM "${UninstallRegistry}" \
        "DisplayVersion" "${VERSION}"
    WriteRegStr HKLM "${UninstallRegistry}" \
        "Publisher" "Conceptual Machines"
    WriteRegStr HKLM "Software\MAGDA" "Install_Dir" "$INSTDIR"

    ; Keep a parallel installation's class and its association intact.
    ReadRegStr $0 HKCR "${ProjectClass}\shell\open\command" ""
    ${If} $0 == ""
    ${OrIf} $0 == '"$INSTDIR\MAGDA.exe" "%1"'
        ReadRegStr $1 HKCR ".mgd" ""
        ${If} $1 != "${ProjectClass}"
            WriteRegStr HKLM "${ProductRegistry}" "PreviousMgdAssociation" "$1"
        ${EndIf}
        WriteRegStr HKCR ".mgd" "" "${ProjectClass}"
        WriteRegStr HKCR "${ProjectClass}" "" "MAGDA Project"
        WriteRegStr HKCR "${ProjectClass}\shell\open\command" "" '"$INSTDIR\MAGDA.exe" "%1"'
        WriteRegStr HKCR "${ProjectClass}\DefaultIcon" "" "$INSTDIR\mgd_doc_icon.ico"
    ${EndIf}

    ; magda:// links from the browser (#3849)
    WriteRegStr HKCR "magda" "" "URL:MAGDA Link"
    WriteRegStr HKCR "magda" "URL Protocol" ""
    WriteRegStr HKCR "magda\DefaultIcon" "" "$INSTDIR\MAGDA.exe,0"
    WriteRegStr HKCR "magda\shell\open\command" "" '"$INSTDIR\MAGDA.exe" "%1"'

    ; Notify shell of file association change
    System::Call 'shell32::SHChangeNotify(i 0x08000000, i 0, i 0, i 0)'
SectionEnd

Section "un.MAGDA" SecUnProgram
    SectionIn RO
    !insertmacro UninstallPayload
    Delete "$INSTDIR\Uninstall.exe"
    RMDir "$INSTDIR"

    ; The MCP bridge, out under %ProgramData%. Both RMDirs are non-recursive on
    ; purpose: MAGDA\bin goes only if the bridge was all it held, and MAGDA only
    ; if nothing else has since been written there.
!ifdef HasMcpBridge
    SetShellVarContext all
    Delete "$APPDATA\MAGDA\bin\magda-mcp.exe"
    RMDir "$APPDATA\MAGDA\bin"
    RMDir "$APPDATA\MAGDA"
    SetShellVarContext current
!endif

    Delete "$SMPROGRAMS\MAGDA\MAGDA.lnk"
    Delete "$SMPROGRAMS\MAGDA\Uninstall MAGDA.lnk"
    RMDir "$SMPROGRAMS\MAGDA"
    Delete "$DESKTOP\MAGDA.lnk"

    ReadRegStr $0 HKCR "${ProjectClass}\shell\open\command" ""
    ${If} $0 == '"$INSTDIR\MAGDA.exe" "%1"'
        ReadRegStr $1 HKCR ".mgd" ""
        ${If} $1 == "${ProjectClass}"
            ReadRegStr $2 HKLM "${ProductRegistry}" "PreviousMgdAssociation"
            ${If} $2 == ""
                DeleteRegValue HKCR ".mgd" ""
                DeleteRegKey /ifempty HKCR ".mgd"
            ${Else}
                WriteRegStr HKCR ".mgd" "" "$2"
            ${EndIf}
        ${EndIf}
        DeleteRegValue HKCR "${ProjectClass}\shell\open\command" ""
        DeleteRegKey /ifempty HKCR "${ProjectClass}\shell\open\command"
        DeleteRegKey /ifempty HKCR "${ProjectClass}\shell\open"
        DeleteRegKey /ifempty HKCR "${ProjectClass}\shell"
        ReadRegStr $1 HKCR "${ProjectClass}\DefaultIcon" ""
        ${If} $1 == "$INSTDIR\mgd_doc_icon.ico"
            DeleteRegValue HKCR "${ProjectClass}\DefaultIcon" ""
            DeleteRegKey /ifempty HKCR "${ProjectClass}\DefaultIcon"
        ${EndIf}
        ReadRegStr $1 HKCR "${ProjectClass}" ""
        ${If} $1 == "MAGDA Project"
            DeleteRegValue HKCR "${ProjectClass}" ""
        ${EndIf}
        DeleteRegKey /ifempty HKCR "${ProjectClass}"
    ${EndIf}
    ReadRegStr $0 HKLM "${UninstallRegistry}" "UninstallString"
    ${If} $0 == '"$INSTDIR\Uninstall.exe"'
        DeleteRegValue HKLM "${UninstallRegistry}" "UninstallString"
        DeleteRegValue HKLM "${UninstallRegistry}" "DisplayName"
        DeleteRegValue HKLM "${UninstallRegistry}" "DisplayVersion"
        DeleteRegValue HKLM "${UninstallRegistry}" "Publisher"
        DeleteRegKey /ifempty HKLM "${UninstallRegistry}"
    ${EndIf}
    ReadRegStr $0 HKLM "${ProductRegistry}" "Install_Dir"
    ${If} $0 == "$INSTDIR"
        DeleteRegValue HKLM "${ProductRegistry}" "Install_Dir"
        DeleteRegValue HKLM "${ProductRegistry}" "PreviousMgdAssociation"
        DeleteRegKey /ifempty HKLM "${ProductRegistry}"
    ${EndIf}
    ReadRegStr $0 HKCR "magda\shell\open\command" ""
    ${If} $0 == '"$INSTDIR\MAGDA.exe" "%1"'
        DeleteRegKey HKCR "magda"
    ${EndIf}
    System::Call 'shell32::SHChangeNotify(i 0x08000000, i 0, i 0, i 0)'
SectionEnd

; Settings, logs and caches in %APPDATA%\MAGDA. Left behind, a setting that crashes MAGDA
; survives a reinstall (#3090). Documents\MAGDA holds the user's own work and stays.
Section /o "un.Settings, logs and caches" SecUnData
    SetShellVarContext current
    StrCmp $APPDATA "" +2
    RMDir /r "$APPDATA\MAGDA"
SectionEnd
