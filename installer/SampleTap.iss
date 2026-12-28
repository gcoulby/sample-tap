; Builds build\SampleTap-Setup.exe. Needs Inno Setup 6.
; Clsid must match driver/ids.h
#define Clsid "{{7C1E5B0A-93D4-4E57-8A3B-5D2F6E90C4B1}"
[Setup]
AppId=SampleTap
AppName=SampleTap
AppVersion=0.2.0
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
WizardStyle=modern
[Files]
Source: "..\build\SampleTap.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\build\SampleTapSettings.exe"; DestDir: "{app}"; Flags: ignoreversion
[Icons]
Name: "{autoprograms}\SampleTap"; Filename: "{app}\SampleTapSettings.exe"
[Run]
Filename: "{app}\SampleTapSettings.exe"; Description: "Open SampleTap settings"; Flags: postinstall nowait skipifsilent
[Registry]
Root: HKLM64; Subkey: "Software\Classes\CLSID\{#Clsid}"; ValueType: string; ValueData: "SampleTap"; Flags: uninsdeletekey
Root: HKLM64; Subkey: "Software\Classes\CLSID\{#Clsid}\InprocServer32"; ValueType: string; ValueData: "{app}\SampleTap.dll"
Root: HKLM64; Subkey: "Software\Classes\CLSID\{#Clsid}\InprocServer32"; ValueType: string; ValueName: "ThreadingModel"; ValueData: "Both"
Root: HKLM64; Subkey: "Software\ASIO\SampleTap"; ValueType: string; ValueName: "CLSID"; ValueData: "{#Clsid}"; Flags: uninsdeletekey
Root: HKLM64; Subkey: "Software\ASIO\SampleTap"; ValueType: string; ValueName: "Description"; ValueData: "SampleTap"
Root: HKCU; Subkey: "Software\SampleTap"; Flags: dontcreatekey uninsdeletekey
