; Desk Pod PC app installer (Inno Setup 6). Build: ISCC.exe DeskPod.iss   ->   Output\DeskPod-Setup.exe
; Prerequisite: dist\DeskPod\ produced by build_installer.bat (PyInstaller).

#define AppName "Desk Pod"
#define AppVersion "1.0.0"
#define Dashboard "http://127.0.0.1:8765"

[Setup]
AppId={{6D0F2F0E-5C0B-4B35-9B7E-DE5C9D0A2F11}
AppName={#AppName}
AppVersion={#AppVersion}
AppPublisher=Desk Pod
DefaultDirName={autopf}\Desk Pod
DefaultGroupName=Desk Pod
DisableProgramGroupPage=yes
OutputDir=Output
OutputBaseFilename=DeskPod-Setup
Compression=lzma2/max
SolidCompression=yes
PrivilegesRequired=admin
ArchitecturesInstallIn64BitMode=x64compatible
WizardStyle=modern
UninstallDisplayName={#AppName}
SetupIconFile=..\pc_agent\DeskPod.ico
UninstallDisplayIcon={app}\DeskPod.exe
DisableWelcomePage=no

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "Create a desktop shortcut"; GroupDescription: "Shortcuts:"

[Files]
Source: "dist\DeskPod\*"; DestDir: "{app}"; Flags: recursesubdirs ignoreversion createallsubdirs

[Icons]
Name: "{group}\Desk Pod"; Filename: "{app}\DeskPod.exe"
Name: "{autodesktop}\Desk Pod"; Filename: "{app}\DeskPod.exe"; Tasks: desktopicon

[Run]
; Let the Desk Pod (same Wi-Fi/LAN only) reach the app: web port + discovery/pairing, nothing from the internet.
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""Desk Pod"""; Flags: runhidden
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall add rule name=""Desk Pod"" dir=in action=allow program=""{app}\DeskPod.exe"" enable=yes profile=any remoteip=LocalSubnet"; Flags: runhidden
Filename: "{app}\DeskPod.exe"; Description: "Open Desk Pod"; Flags: nowait postinstall runasoriginaluser skipifsilent

[UninstallRun]
Filename: "{sys}\taskkill.exe"; Parameters: "/F /IM DeskPod.exe"; Flags: runhidden; RunOnceId: "StopApp"
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""Desk Pod"""; Flags: runhidden; RunOnceId: "RemoveFirewall"

[Code]
function InitializeSetup(): Boolean;
var
  Code: Integer;
begin
  Exec(ExpandConstant('{sys}\taskkill.exe'), '/F /IM DeskPod.exe', '', SW_HIDE, ewWaitUntilTerminated, Code);   // update in place
  Result := True;
end;
