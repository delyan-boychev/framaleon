; SPDX-License-Identifier: GPL-3.0-or-later
; The Windows installer, made with Inno Setup 6.7. scripts/package.py gives the version and the folder with the program.

#ifndef Version
  #error Version is missing
#endif
#ifndef Folder
  #error Folder is missing
#endif

[Setup]
AppId={{6E0C6E5B-6A1B-4B7E-9C55-3D1C8F0A7F11}
AppName=Framaleon
AppVersion={#Version}
AppVerName=Framaleon {#Version}
AppPublisher=Framaleon
AppPublisherURL=https://github.com/delyan-boychev/framaleon
AppSupportURL=https://github.com/delyan-boychev/framaleon/issues
; For this user only, so nobody needs an administrator: %LOCALAPPDATA%\Programs\Framaleon.
PrivilegesRequired=lowest
DefaultDirName={autopf}\Framaleon
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
; The first Windows on which the program can use file names in any language.
MinVersion=10.0.18362
; One page with the choices, then the installation.
DisableDirPage=yes
DisableProgramGroupPage=yes
DisableReadyPage=yes
ShowLanguageDialog=no
ChangesEnvironment=yes
CloseApplications=yes
RestartApplications=no
VersionInfoVersion={#Copy(Version, 1, Pos("-", Version + "-") - 1)}
OutputBaseFilename=Framaleon-{#Version}-windows-x64-setup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern dynamic windows11
WizardImageFile=side.png
WizardImageFileDynamicDark=side.png
WizardSmallImageFile=..\assets\icon.png
WizardSmallImageFileDynamicDark=..\assets\icon.png
SetupIconFile=..\assets\icon.ico
UninstallDisplayIcon={app}\framaleon-live.exe
UninstallDisplayName=Framaleon

[Languages]
Name: "en"; MessagesFile: "compiler:Default.isl"

; Our own words in place of the standard ones. The first page has the only choices, so its button says "Install".
[Messages]
SetupWindowTitle=%1 Setup
WizardSelectTasks=Install Framaleon
SelectTasksDesc=Real-time frame generation for consoles and gameplay videos.
SelectTasksLabel2=It is installed only for you, so no administrator is needed. If you had an older version, your settings stay as they are.
WizardInstalling=Installing
InstallingLabel=This takes a few seconds.
StatusExtractFiles=Copying files...
FinishedHeadingLabel=Framaleon is installed
FinishedLabel=You can find it in the Start menu.
FinishedLabelNoIcons=You can find it in the Start menu.
ClickFinish=In Framaleon, F2 opens the settings and F11 is fullscreen.
ConfirmUninstall=Remove %1 from this computer?

[CustomMessages]
Desktop=Put an icon on the desktop
Path=Let me start Framaleon from a terminal (PATH)
Start=Start Framaleon now
DeleteSettings=Delete your Framaleon settings too?

[Tasks]
Name: "desktop"; Description: "{cm:Desktop}"; Flags: unchecked
Name: "path"; Description: "{cm:Path}"

[Files]
Source: "{#Folder}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

; What the older version had and this one may not have any more. The settings are somewhere else.
[InstallDelete]
Type: files; Name: "{app}\*.dll"; Check: IsUpdate
Type: filesandordirs; Name: "{app}\shaders"; Check: IsUpdate
Type: filesandordirs; Name: "{app}\models"; Check: IsUpdate
Type: filesandordirs; Name: "{app}\python"; Check: IsUpdate
Type: filesandordirs; Name: "{app}\third_party"; Check: IsUpdate

[Icons]
Name: "{autoprograms}\Framaleon"; Filename: "{app}\framaleon-live.exe"
Name: "{autodesktop}\Framaleon"; Filename: "{app}\framaleon-live.exe"; Tasks: desktop

[Run]
Filename: "{app}\framaleon-live.exe"; Description: "{cm:Start}"; Flags: nowait postinstall skipifsilent
Filename: "{app}\framaleon-live.exe"; Flags: nowait; Check: FromApp('start')

[Code]
const
  EnvironmentKey = 'Environment';

var
  Installed: Boolean;

// The app has started this installer (src/live/install.cpp): /FROMAPP=start or /FROMAPP=close.
function FromApp(Wanted: String): Boolean;
begin
  Result := ExpandConstant('{param:FROMAPP}') = Wanted;
end;

function InitializeSetup: Boolean;
var
  Waited: Integer;
begin
  Result := True;
  if ExpandConstant('{param:FROMAPP}') = '' then Exit;
  while CheckForMutexes('FramaleonLive') and (Waited < 300) do begin   // it is closing
    Sleep(100);
    Waited := Waited + 1;
  end;
end;

// When it did not work, the old version starts again and says so.
procedure DeinitializeSetup;
var
  Code: Integer;
begin
  if FromApp('start') and not Installed then
    Exec(ExpandConstant('{autopf}\Framaleon\framaleon-live.exe'), '', '', SW_SHOWNORMAL, ewNoWait, Code);
end;

function IsUpdate: Boolean;
begin
  Result := FileExists(ExpandConstant('{app}\framaleon-live.exe'));
end;

// The user's PATH without our folder. Everything else stays as it is, also an empty entry at the end.
function PathWithoutUs(Path: String): String;
var
  Ours: String;
  At: Integer;
begin
  Ours := ';' + Lowercase(ExpandConstant('{app}'));
  Path := ';' + Path + ';';
  At := Pos(Ours + ';', Lowercase(Path));
  while At > 0 do begin
    Delete(Path, At, Length(Ours));
    At := Pos(Ours + ';', Lowercase(Path));
  end;
  Result := Copy(Path, 2, Length(Path) - 2);
end;

procedure SetPath(Wanted: Boolean);
var
  Before, After: String;
begin
  if not RegQueryStringValue(HKCU, EnvironmentKey, 'Path', Before) then Before := '';
  After := PathWithoutUs(Before);
  if Wanted then begin
    if After <> Before then Exit;   // it is there already
    if After = '' then After := ExpandConstant('{app}')
    else if After[Length(After)] = ';' then After := After + ExpandConstant('{app}') + ';'
    else After := After + ';' + ExpandConstant('{app}');
  end;
  if After <> Before then RegWriteExpandStringValue(HKCU, EnvironmentKey, 'Path', After);
end;

procedure CurPageChanged(Page: Integer);
begin
  if Page = wpSelectTasks then WizardForm.NextButton.Caption := SetupMessage(msgButtonInstall);
end;

procedure CurStepChanged(Step: TSetupStep);
begin
  if Step = ssPostInstall then SetPath(WizardIsTaskSelected('path'));
  if Step = ssDone then Installed := True;
end;

procedure CurUninstallStepChanged(Step: TUninstallStep);
begin
  if Step <> usPostUninstall then Exit;
  SetPath(False);
  // Asked last, and No unless the user says otherwise. A silent uninstall keeps the settings.
  if DirExists(ExpandConstant('{userappdata}\framaleon')) and
     (SuppressibleMsgBox(CustomMessage('DeleteSettings'), mbConfirmation, MB_YESNO or MB_DEFBUTTON2, IDNO) = IDYES) then
    DelTree(ExpandConstant('{userappdata}\framaleon'), True, True, True);
end;
