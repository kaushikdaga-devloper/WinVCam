#define PayloadDir AddBackslash(SourcePath) + "..\dist\installer\payload"

[Setup]
AppId={{A02BFED1-193C-4D56-8DB5-CC4DB2F4DB4E}}
AppName=WinVCam
AppVersion=1.0.0
AppPublisher=WinVCam
DefaultDirName={autopf}\WinVCam
DefaultGroupName=WinVCam
DisableProgramGroupPage=yes
PrivilegesRequired=admin
ArchitecturesAllowed=x64
ArchitecturesInstallIn64BitMode=x64
OutputDir=..\dist\installer
OutputBaseFilename=WinVCam-Setup
SetupIconFile=..\assets\vcam_icon.ico
UninstallDisplayIcon={app}\WinVCam.exe
Compression=lzma2
SolidCompression=yes
WizardStyle=modern

[Tasks]
Name: "desktopicon"; Description: "Create a &desktop shortcut"; GroupDescription: "Additional icons:"; Flags: unchecked

[Dirs]
Name: "{commonappdata}\WinVCam"

[Files]
Source: "{#PayloadDir}\WinVCam.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\VCamSource.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\avcodec-*.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\avformat-*.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\avutil-*.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\swscale-*.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\swresample-*.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\scripts\register_vcam.ps1"; DestDir: "{app}\scripts"; Flags: ignoreversion
Source: "{#PayloadDir}\scripts\unregister_vcam.ps1"; DestDir: "{app}\scripts"; Flags: ignoreversion
Source: "{#PayloadDir}\assets\yt-dlp.exe"; DestDir: "{app}\assets"; Flags: ignoreversion skipifsourcedoesntexist

[Icons]
Name: "{group}\WinVCam"; Filename: "{app}\WinVCam.exe"; IconFilename: "{app}\WinVCam.exe"; IconIndex: 0
Name: "{autodesktop}\WinVCam"; Filename: "{app}\WinVCam.exe"; IconFilename: "{app}\WinVCam.exe"; IconIndex: 0; Tasks: desktopicon

[Run]
Filename: "{sys}\icacls.exe"; Parameters: """{commonappdata}\WinVCam"" /grant ""Users:(OI)(CI)M"" ""NT AUTHORITY\LOCAL SERVICE:(OI)(CI)M"" /T /C"; StatusMsg: "Setting camera frame-buffer permissions..."; Flags: runhidden waituntilterminated
Filename: "{sys}\WindowsPowerShell\v1.0\powershell.exe"; Parameters: "-NoProfile -ExecutionPolicy Bypass -File ""{app}\scripts\register_vcam.ps1"""; StatusMsg: "Registering the WinVCam virtual camera..."; Flags: runhidden waituntilterminated

[UninstallRun]
Filename: "{sys}\WindowsPowerShell\v1.0\powershell.exe"; Parameters: "-NoProfile -ExecutionPolicy Bypass -File ""{app}\scripts\unregister_vcam.ps1"""; StatusMsg: "Unregistering the WinVCam virtual camera..."; Flags: runhidden waituntilterminated; Check: FileExists(ExpandConstant('{commonappdata}\WinVCam\VCamSource.dll'))
