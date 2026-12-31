; Inno Setup 6.3+ (Unicode). Run after building Release | x64.
#define AppName "RocketChatClient"
#define Version "2.1.0"
#define ExeName "RocketChatClient.exe"
#define Root ".."
#ifndef BinaryDir
  #define BinaryDir Root + "\build\x64\Release"
#endif
[Setup]
AppId={{F9B22057-FC1B-477E-AFCE-7353BDEE1D4D}
AppName={#AppName}
AppVersion={#Version}
VersionInfoVersion={#Version}.0
AppPublisher=RocketChatClient
DefaultDirName={localappdata}\Programs\{#AppName}
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.14393
WizardStyle=modern
OutputDir={#Root}\build\installer
OutputBaseFilename=RocketChatClient-{#Version}-x64
UninstallDisplayIcon={app}\{#ExeName}
SetupIconFile={#Root}\src\RocketChatClient\res\RocketChatClient.ico
Compression=lzma2
SolidCompression=yes
CloseApplications=yes
RestartApplications=no

[Languages]
#if FileExists(AddBackslash(CompilerPath) + "Languages\ChineseSimplified.isl")
Name: "chinesesimplified"; MessagesFile: "compiler:Languages\ChineseSimplified.isl"
#endif
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
Source: "{#BinaryDir}\{#ExeName}"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BinaryDir}\microtex\fonts\*.ttf"; DestDir: "{app}\microtex\fonts"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "{#Root}\README.md"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#Root}\LICENSE"; DestDir: "{app}"; DestName: "LICENSE.txt"; Flags: ignoreversion
Source: "{#Root}\third_party\NOTICE.txt"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#Root}\third_party\licenses\*"; DestDir: "{app}\licenses"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "{#Root}\third_party\gemoji\LICENSE"; DestDir: "{app}\licenses"; DestName: "gemoji-LICENSE"; Flags: ignoreversion

[Icons]
Name: "{userprograms}\{#AppName}"; Filename: "{app}\{#ExeName}"; WorkingDir: "{app}"; AppUserModelID: "RocketChatClient.Win32.Desktop"
Name: "{userdesktop}\{#AppName}"; Filename: "{app}\{#ExeName}"; Tasks: desktopicon

[Run]
Filename: "{app}\{#ExeName}"; Description: "{cm:LaunchProgram,{#AppName}}"; Flags: nowait postinstall skipifsilent

[UninstallRun]
Filename: "{app}\{#ExeName}"; Parameters: "--clear-credentials"; Flags: runhidden waituntilterminated skipifdoesntexist; RunOnceId: "RemoveRocketChatClientCredentials"

[UninstallDelete]
Type: files; Name: "{localappdata}\RocketChatClient\history\*.sqlite3"
Type: files; Name: "{localappdata}\RocketChatClient\history\*.sqlite3-journal"
Type: files; Name: "{localappdata}\RocketChatClient\history\*.sqlite3-wal"
Type: files; Name: "{localappdata}\RocketChatClient\history\*.sqlite3-shm"
Type: dirifempty; Name: "{localappdata}\RocketChatClient\history"
Type: files; Name: "{localappdata}\RocketChatClient\drafts\*.sqlite3"
Type: files; Name: "{localappdata}\RocketChatClient\drafts\*.sqlite3-journal"
Type: files; Name: "{localappdata}\RocketChatClient\drafts\*.sqlite3-wal"
Type: files; Name: "{localappdata}\RocketChatClient\drafts\*.sqlite3-shm"
Type: dirifempty; Name: "{localappdata}\RocketChatClient\drafts"
Type: dirifempty; Name: "{localappdata}\RocketChatClient"
Type: files; Name: "{userappdata}\RocketChatClient\config.json"
Type: files; Name: "{userappdata}\RocketChatClient\config.json.tmp"
Type: files; Name: "{userappdata}\RocketChatClient\avatars\*.bgr"
Type: files; Name: "{userappdata}\RocketChatClient\dumps\RocketChatClient-*.dmp"
Type: files; Name: "{userappdata}\RocketChatClient\logs\RocketChatClient_*.log"
Type: dirifempty; Name: "{userappdata}\RocketChatClient\avatars"
Type: dirifempty; Name: "{userappdata}\RocketChatClient\dumps"
Type: dirifempty; Name: "{userappdata}\RocketChatClient\logs"
Type: dirifempty; Name: "{userappdata}\RocketChatClient"
