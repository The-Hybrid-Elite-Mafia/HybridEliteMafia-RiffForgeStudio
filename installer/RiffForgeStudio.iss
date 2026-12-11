; Hybrid Elite Mafia - RiffForge Studio Windows installer (Inno Setup 6)
; Program Files + Start menu + desktop icon. Projects, bounces and settings
; live in Documents\RiffForge Studio and %APPDATA%, so upgrades and
; uninstalls never touch them.

#ifndef AppVersion
  #define AppVersion "0.1.0"
#endif
#define AppName "RiffForge Studio"
#define AppExe  "HybridEliteMafia_RiffForgeStudio.exe"

[Setup]
AppId={{7B59765C-F290-4901-B40C-32F7BE3A321E}
AppName={#AppName}
AppVersion={#AppVersion}
AppVerName={#AppName} {#AppVersion}
AppPublisher=The Hybrid Elite Mafia
DefaultDirName={autopf}\Hybrid Elite Mafia\RiffForge Studio
DefaultGroupName=Hybrid Elite Mafia
DisableProgramGroupPage=yes
OutputDir=..\dist
OutputBaseFilename=RiffForge-Studio-Setup-{#AppVersion}
Compression=lzma2
SolidCompression=yes
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
PrivilegesRequired=admin
UninstallDisplayIcon={app}\{#AppExe}
CloseApplications=force
RestartApplications=no

[Tasks]
Name: "desktopicon"; Description: "Create a desktop icon"; GroupDescription: "Icons:"

[Files]
Source: "..\dist\HybridEliteMafia-RiffForgeStudio\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{group}\{#AppName}";           Filename: "{app}\{#AppExe}"; WorkingDir: "{app}"
Name: "{group}\Uninstall {#AppName}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\{#AppName}";     Filename: "{app}\{#AppExe}"; WorkingDir: "{app}"; Tasks: desktopicon

[Run]
Filename: "{app}\{#AppExe}"; Description: "Open {#AppName} now"; WorkingDir: "{app}"; Flags: nowait postinstall skipifsilent
