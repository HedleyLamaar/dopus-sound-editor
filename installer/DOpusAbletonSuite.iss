; DOpus Sound Editor for Ableton - Inno Setup 6 Installer Script (Windows 10/11 x64 only)
; Author: Berkeley Goodloe (@HedleyLamaar)
; Repository: https://github.com/HedleyLamaar/dopus-ableton-suite

#ifndef MyAppVersion
  #define MyAppVersion "1.0.0"
#endif

#ifndef BuildDir
  #define BuildDir GetEnv("LOCALAPPDATA") + "\dopus-ableton-build\x64-release"
#endif

#define MyAppName "DOpus Sound Editor for Ableton"
#define MyAppPublisher "Berkeley Goodloe"
#define MyAppURL "https://github.com/HedleyLamaar/dopus-ableton-suite"
#define MyAppSupportURL "https://github.com/HedleyLamaar/dopus-ableton-suite/issues"

[Setup]
AppId={{6B4C89E1-7A2F-4E3D-9B18-C4F2A7D5E831}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppVerName={#MyAppName} v{#MyAppVersion} (Windows x64)
AppPublisher={#MyAppPublisher}
AppPublisherURL={#MyAppURL}
AppSupportURL={#MyAppSupportURL}
AppUpdatesURL={#MyAppURL}/releases
AppCopyright=Copyright (c) 2026 {#MyAppPublisher}
VersionInfoVersion={#MyAppVersion}.0
VersionInfoCompany={#MyAppPublisher}
VersionInfoDescription={#MyAppName} Setup (Windows x64)
VersionInfoProductName={#MyAppName}
VersionInfoProductVersion={#MyAppVersion}

; Strictly 64-bit Windows 10 / 11
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0

PrivilegesRequired=admin
LicenseFile=..\LICENSE.md
DefaultDirName={code:GetDOpusDir}
AppendDefaultDirName=no
DirExistsWarning=no
DisableProgramGroupPage=yes
UsePreviousAppDir=yes
UninstallFilesDir={localappdata}\DOpusAbletonSuite\Uninstall
UninstallDisplayName={#MyAppName} v{#MyAppVersion} (Windows x64)
UninstallDisplayIcon={app}\dopus.exe

OutputDir=..\dist
OutputBaseFilename=DOpusSoundEditorForAbleton-Setup-x64-v{#MyAppVersion}
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
SetupLogging=yes

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Types]
Name: "full"; Description: "Full installation (Viewer Plugin + Script Add-in & CLI)"
Name: "compact"; Description: "Viewer Plugin only"
Name: "custom"; Description: "Custom installation"; Flags: iscustom

[Components]
Name: "viewer"; Description: "Directory Opus Viewer Plugin DLL (waveform, DSP, converter, .als X-Ray)"; Types: full compact custom; Flags: fixed
Name: "script"; Description: "Script Add-in & CLI Helper (Ableton columns, .asd sync, batch slicer)"; Types: full custom

[InstallDelete]
; Remove any legacy per-user Viewer DLL copy so Directory Opus does not load duplicates.
Type: files; Name: "{userappdata}\GPSoftware\Directory Opus\Viewers\dopus_ableton_viewer.dll"

[Files]
Source: "{#BuildDir}\dopus_ableton_viewer.dll"; DestDir: "{app}\Viewers"; Components: viewer; Flags: ignoreversion
Source: "..\script_addin\AbletonSuite.js"; DestDir: "{userappdata}\GPSoftware\Directory Opus\Script AddIns"; Components: script; Flags: ignoreversion
Source: "{#BuildDir}\ableton_cli.exe"; DestDir: "{userappdata}\GPSoftware\Directory Opus\Script AddIns\bin"; Components: script; Flags: ignoreversion
Source: "..\LICENSE.md"; DestDir: "{localappdata}\DOpusAbletonSuite"; Flags: ignoreversion
Source: "..\THIRD_PARTY_NOTICES.md"; DestDir: "{localappdata}\DOpusAbletonSuite"; Flags: ignoreversion
Source: "..\README.md"; DestDir: "{localappdata}\DOpusAbletonSuite"; Flags: ignoreversion

[Run]
Filename: "{app}\dopusrt.exe"; Parameters: "/cmd Go NEW"; Description: "Launch Directory Opus 13"; Flags: nowait postinstall runasoriginaluser skipifsilent; Check: HasDOpusRt

[Code]
function HasDOpusRt(): Boolean;
begin
  Result := FileExists(ExpandConstant('{app}\dopusrt.exe'));
end;

function GetDOpusDir(Param: String): String;
var
  InstallPath: String;
begin
  InstallPath := '';
  if not RegQueryStringValue(HKLM64, 'SOFTWARE\GPSoftware\Directory Opus', 'InstallPath', InstallPath) then
  begin
    RegQueryStringValue(HKLM, 'SOFTWARE\GPSoftware\Directory Opus', 'InstallPath', InstallPath);
  end;

  InstallPath := RemoveBackslashUnlessRoot(Trim(InstallPath));
  if (InstallPath <> '') and DirExists(InstallPath) then
  begin
    Result := InstallPath;
  end
  else
  begin
    Result := ExpandConstant('{commonpf64}\GPSoftware\Directory Opus');
  end;
end;

function IsVcRedistX64Installed(): Boolean;
var
  Installed: Cardinal;
begin
  Result := False;
  if RegQueryDWordValue(HKLM64, 'SOFTWARE\Microsoft\VisualStudio\14.0\VC\Runtimes\x64', 'Installed', Installed) then
  begin
    if Installed = 1 then
    begin
      Result := True;
      Exit;
    end;
  end;
  if RegQueryDWordValue(HKLM, 'SOFTWARE\WOW6432Node\Microsoft\VisualStudio\14.0\VC\Runtimes\x64', 'Installed', Installed) then
  begin
    Result := (Installed = 1);
  end;
end;

function InitializeSetup(): Boolean;
var
  ErrCode: Integer;
  Answer: Integer;
begin
  Result := True;
  if not IsVcRedistX64Installed() then
  begin
    Answer := MsgBox(
      'The Microsoft Visual C++ 2015-2022 Redistributable (x64) was not detected.' + #13#10 +
      'The plugin DLL requires it to load inside Directory Opus 13.' + #13#10#13#10 +
      'Click Yes to open Microsoft''s official download page and exit setup,' + #13#10 +
      'or click No to continue installing anyway.',
      mbConfirmation, MB_YESNO);
    if Answer = IDYES then
    begin
      ShellExec('open', 'https://aka.ms/vs/17/release/vc_redist.x64.exe', '', '', SW_SHOWNORMAL, ewNoWait, ErrCode);
      Result := False;
    end;
  end;
end;

function NextButtonClick(CurPageID: Integer): Boolean;
var
  CandidateDir: String;
  Answer: Integer;
begin
  Result := True;
  if CurPageID = wpSelectDir then
  begin
    CandidateDir := RemoveBackslashUnlessRoot(WizardDirValue);
    if not FileExists(CandidateDir + '\dopus.exe') then
    begin
      Answer := MsgBox(
        'dopus.exe was not found in:' + #13#10 + CandidateDir + #13#10#13#10 +
        'Select your Directory Opus 13 installation folder (usually C:\Program Files\GPSoftware\Directory Opus).' + #13#10#13#10 +
        'Continue using this folder anyway?',
        mbConfirmation, MB_YESNO);
      if Answer <> IDYES then
      begin
        Result := False;
      end;
    end;
  end;
end;

procedure CloseDirectoryOpus();
var
  RtPath: String;
  ResultCode: Integer;
begin
  RtPath := ExpandConstant('{app}\dopusrt.exe');
  if FileExists(RtPath) then
  begin
    Exec(RtPath, '/cmd Close PROGRAM', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
    Sleep(1200);
  end;

  { Ensure no lingering dopus.exe holds a lock on dopus_ableton_viewer.dll. }
  Exec(ExpandConstant('{sys}\taskkill.exe'), '/IM dopus.exe /F', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Sleep(400);
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  NeedsRestart := False;
  CloseDirectoryOpus();
  Result := '';
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usUninstall then
  begin
    CloseDirectoryOpus();
  end;
end;
