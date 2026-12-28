; Builds build\SampleTap-Setup.exe. Needs Inno Setup 6.
; Clsid must match driver/ids.h
#define Clsid "{{7C1E5B0A-93D4-4E57-8A3B-5D2F6E90C4B1}"
#include "..\common\version.h"
[Setup]
AppId=SampleTap
AppName=SampleTap
AppVersion={#VER_MAJOR}.{#VER_MINOR}.{#VER_PATCH}
AppPublisherURL=https://github.com/gcoulby/sample-tap
VersionInfoVersion={#VER_MAJOR}.{#VER_MINOR}.{#VER_PATCH}
SetupIconFile=..\settings\SampleTap.ico
; We ask for Maschine to be closed ourselves; never close it with unsaved work.
CloseApplications=no
AppMutex=SampleTapSettingsOpen
UninstallDisplayIcon={app}\SampleTapSettings.exe
; The settings are per user; the uninstaller removes them for the user running it.
UsedUserAreasWarning=no
DefaultDirName={autopf}\SampleTap
DisableDirPage=yes
DisableProgramGroupPage=yes
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.20348
OutputDir=..\build
OutputBaseFilename=SampleTap-Setup
UninstallDisplayName=SampleTap
Compression=lzma2
SolidCompression=yes
; Follows the Windows light/dark setting too.
WizardStyle=modern dynamic
[Files]
Source: "..\build\SampleTap.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\build\SampleTapSettings.exe"; DestDir: "{app}"; Flags: ignoreversion
[Icons]
Name: "{autoprograms}\SampleTap"; Filename: "{app}\SampleTapSettings.exe"
[Run]
Filename: "{app}\SampleTapSettings.exe"; Description: "Open SampleTap settings"; Flags: postinstall nowait skipifsilent
; Updates run silently from the settings window, so open it again afterwards.
Filename: "{app}\SampleTapSettings.exe"; Flags: nowait skipifnotsilent runasoriginaluser
[Registry]
Root: HKLM64; Subkey: "Software\Classes\CLSID\{#Clsid}"; ValueType: string; ValueData: "SampleTap"; Flags: uninsdeletekey
Root: HKLM64; Subkey: "Software\Classes\CLSID\{#Clsid}\InprocServer32"; ValueType: string; ValueData: "{app}\SampleTap.dll"
Root: HKLM64; Subkey: "Software\Classes\CLSID\{#Clsid}\InprocServer32"; ValueType: string; ValueName: "ThreadingModel"; ValueData: "Both"
; Shared with other audio drivers, so only removed if nothing else is in it.
Root: HKLM64; Subkey: "Software\ASIO"; Flags: uninsdeletekeyifempty
Root: HKLM64; Subkey: "Software\ASIO\SampleTap"; ValueType: string; ValueName: "CLSID"; ValueData: "{#Clsid}"; Flags: uninsdeletekey
Root: HKLM64; Subkey: "Software\ASIO\SampleTap"; ValueType: string; ValueName: "Description"; ValueData: "SampleTap"
Root: HKCU; Subkey: "Software\SampleTap"; Flags: dontcreatekey uninsdeletekey
[Code]
// The driver file can't be replaced or removed while Maschine has it loaded.
function DriverInUse(): Boolean;
var
  F: TFileStream;
  Name: String;
begin
  Result := False;
  Name := ExpandConstant('{app}\SampleTap.dll');
  if not FileExists(Name) then Exit;
  try
    F := TFileStream.Create(Name, fmOpenReadWrite or fmShareExclusive);
    F.Free;
  except
    Result := True;
  end;
end;

function DriverFree(): Boolean;
begin
  Result := not DriverInUse();
  while not Result do begin
    if SuppressibleMsgBox('Maschine is using SampleTap. Save your work, close Maschine, then click Retry.',
                          mbInformation, MB_RETRYCANCEL, IDCANCEL) <> IDRETRY then Exit;
    Result := not DriverInUse();
  end;
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  if not DriverFree() then Result := 'Nothing was changed. Close Maschine, then run this again.';
end;

function InitializeUninstall(): Boolean;
begin
  Result := DriverFree();
end;
