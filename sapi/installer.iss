; DECtalk USB SAPI voices (libdtusb): the installer.
;
; Adapted from Panthera Speech's SAPI installer (sapi/installer.iss),
; Copyright (c) 2026 Tamas Geczy, MIT License: see LICENSE-Panthera.txt.
;
; It places the files, and while it has administrator rights, has the
; settings program register the voices of the speech modules already in
; %ProgramData%\libdtusb and set that folder's permissions. A machine with no
; modules shows six "not installed" languages until its owner adds them in
; the settings window, which Setup offers to open at the end. Upgrades
; register again only the languages that were registered, so one left out on
; purpose stays out.
;
; It ships only libdtusb's code: no firmware is packaged, looked for or
; touched. Uninstalling removes the voices, the engine and the settings files,
; and leaves the speech modules where they are, for the drop-in DLLs.
;
; Build: build both MSVC folders as Release, stage them, then compile:
;     powershell -NoProfile -ExecutionPolicy Bypass -File sapi\stage.ps1
;     ISCC sapi\installer.iss
; The staged folder can be given with /DStageDir=<path>.

#ifndef StageDir
#define StageDir AddBackslash(SourcePath) + "..\build\sapi-stage"
#endif
#define AppVer "1.0.0"

[Setup]
AppId={{0807041E-6AB8-461F-87C2-437F2C49590B}
AppName=DECtalk USB SAPI voices (libdtusb)
AppVersion={#AppVer}
AppPublisher=RetroBunn
AppSupportURL=https://github.com/RetroBunn/libdtusb
DefaultDirName={autopf}\libdtusb SAPI
ArchitecturesInstallIn64BitMode=x64compatible
PrivilegesRequired=admin
Compression=lzma2
SolidCompression=yes
OutputDir={#StageDir}\..
OutputBaseFilename=dtusb-sapi-{#AppVer}-setup
DisableProgramGroupPage=yes
UninstallDisplayName=DECtalk USB SAPI voices (libdtusb) {#AppVer}
LicenseFile={#StageDir}\LICENSE
; The HKCU entry below is the settings window's own state (the languages
; someone said no to). On a consent elevation the elevated HKCU is the
; installing user's, the same account the window's own elevated trips write
; as, so the warning this silences does not apply.
UsedUserAreasWarning=no

[Files]
; Both bitnesses of the engine DLL: SAPI programs come in both.
Source: "{#StageDir}\x86\dtusb_sapi.dll"; DestDir: "{app}\x86"
Source: "{#StageDir}\x64\dtusb_sapi.dll"; DestDir: "{app}\x64"; Check: Is64BitInstallMode
; The settings launcher in the bitness of the Windows it lands on: 32-bit
; Windows cannot run the 64-bit one, and on 64-bit Windows a 32-bit one would
; start the 32-bit PowerShell.
Source: "{#StageDir}\dtusb_sapi_settings.exe"; DestDir: "{app}"; Check: Is64BitInstallMode
Source: "{#StageDir}\x86\dtusb_sapi_settings.exe"; DestDir: "{app}"; Check: not Is64BitInstallMode
Source: "{#StageDir}\settings.ps1"; DestDir: "{app}"
Source: "{#StageDir}\README.md"; DestDir: "{app}"
Source: "{#StageDir}\LICENSE"; DestDir: "{app}"
Source: "{#StageDir}\LICENSE-Panthera.txt"; DestDir: "{app}"

[Icons]
; The launcher: a GUI program creates no console, so nothing flashes or
; steals focus before the window appears.
Name: "{autoprograms}\DECtalk USB SAPI settings"; Filename: "{app}\dtusb_sapi_settings.exe"; WorkingDir: "{app}"

[Registry]
; The settings window's own state. Written by the window, removed with the
; product; dontcreatekey keeps the installer from inventing it.
Root: HKCU; Subkey: "Software\libdtusb\SAPI"; Flags: uninsdeletekey dontcreatekey

[Run]
; Registration is not here: it runs from CurStepChanged below, because a
; [Run] entry cannot see the settings program's exit code, and a failed
; registration has to be said out loud.
Filename: "{app}\dtusb_sapi_settings.exe"; Description: "Open the DECtalk USB SAPI settings, to add speech modules"; Flags: postinstall nowait skipifsilent

[UninstallRun]
; Every voice, and with the last of them the engine, for both DLLs. The
; speech modules are not touched.
Filename: "powershell.exe"; Parameters: "-NoProfile -ExecutionPolicy Bypass -STA -File ""{app}\settings.ps1"" -Unregister -Modules all"; RunOnceId: "UnregisterVoices"; Flags: runhidden

[UninstallDelete]
; The settings files go with the product, as its registry key does. The
; speech modules in the folder above stay, for the drop-in DLLs.
Type: filesandordirs; Name: "{commonappdata}\libdtusb\settings"
Type: files; Name: "{userappdata}\libdtusb\sapi.toml"

[Code]
const
  UninstallKey = 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{0807041E-6AB8-461F-87C2-437F2C49590B}_is1';
  { Windows PowerShell 3, 4 and 5.x all register under "3". }
  PowerShellKey = 'SOFTWARE\Microsoft\PowerShell\3\PowerShellEngine';
var
  ExistingInstall: Boolean;

function InitializeSetup: Boolean;
begin
  { The settings program, which registers every voice, needs PowerShell 3 or
    later. Windows 7 comes with 2.0, and without this the install would
    finish and register nothing, silently. }
  if not RegValueExists(HKLM, PowerShellKey, 'PowerShellVersion') then
  begin
    SuppressibleMsgBox('The DECtalk USB SAPI voices need Windows PowerShell 3 or later, and this copy of Windows does not have it yet.' + #13#10#13#10 +
      'On Windows 7, install Windows Management Framework 5.1 from https://aka.ms/wmf51download, restart, and run this installer again.',
      mbCriticalError, MB_OK, IDOK);
    Result := False;
    exit;
  end;
  { Before Setup writes its own uninstall key: checking later would take a
    first install for an upgrade. Both registry views. }
  ExistingInstall := RegKeyExists(HKLM32, UninstallKey);
  if IsWin64 then
    ExistingInstall := ExistingInstall or RegKeyExists(HKLM64, UninstallKey);
  Result := True;
end;

{ One run of the settings program, with administrator rights already, and its
  exit code heard. Setup still finishes when it fails: the files are in
  place, and the message says how to try again. /SUPPRESSMSGBOXES skips the
  message, and /LOG records the failure either way. }
procedure RunSettingsStep(const Switches, Status, Failed, Retry: String);
var
  Code: Integer;
begin
  WizardForm.StatusLabel.Caption := Status;
  if not Exec('powershell.exe', '-NoProfile -ExecutionPolicy Bypass -STA -File "' + ExpandConstant('{app}\settings.ps1') + '" ' + Switches,
              '', SW_HIDE, ewWaitUntilTerminated, Code) then
    Log(Format('DECtalk USB SAPI: the settings program could not start (%d)', [Code]))
  else if Code <> 0 then
    Log(Format('DECtalk USB SAPI: the settings program failed with %d', [Code]))
  else
    exit;
  SuppressibleMsgBox(Failed + #13#10#13#10 + Retry, mbError, MB_OK, IDOK);
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if CurStep <> ssPostInstall then
    exit;
  { A fresh install registers the voices of every module already there, which
    with none is a clean no-op that still sets the folders' permissions. An
    upgrade registers again only the languages registered now, so the DLLs'
    paths are current and a language left out on purpose stays out. }
  if ExistingInstall then
    RunSettingsStep('-Register -Modules registered', 'Updating the SAPI voices...',
      'The DECtalk USB SAPI voices were updated, but could not be registered again, so they may not speak.',
      'Run this installer again to try once more.')
  else
    RunSettingsStep('-Register -Modules present', 'Registering the voices of your speech modules...',
      'The DECtalk USB SAPI voices were installed, but could not be registered, so no program can use them yet.',
      'Run this installer again, or open "DECtalk USB SAPI settings" from the Start menu and press Register.');
end;
