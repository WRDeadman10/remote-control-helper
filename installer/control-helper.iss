; Inno Setup script for the LAN Camera Remote Desktop Control Helper
; Output: control-helper-setup.exe (standalone native helper installer)

#ifndef AppVersion
  #define AppVersion "0.0.0"
#endif
#ifndef BuildDir
  #define BuildDir "..\build\Release"
#endif
#ifndef OutDir
  #define OutDir "..\build\installer"
#endif

[Setup]
AppId={{E68A91F2-4C3D-4A7F-8B52-92D0315891CD}}
AppName=LAN Camera Remote Desktop Control Helper
AppVersion={#AppVersion}
AppVerName=LAN Camera Remote Desktop Control Helper {#AppVersion}
AppPublisher=LAN Camera Streaming
; The updater of an installed helper reads these two fields, see include/ReleaseUpdater.h
VersionInfoVersion={#AppVersion}
VersionInfoProductName=LAN Camera Remote Desktop Control Helper
DefaultDirName={autopf}\LanCameraRemoteControl
DisableDirPage=yes
DisableProgramGroupPage=yes
PrivilegesRequired=admin
PrivilegesRequiredOverridesAllowed=commandline
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
OutputDir={#OutDir}
OutputBaseFilename=control-helper-setup
Compression=lzma2/ultra
SolidCompression=yes
WizardStyle=modern
UninstallDisplayName=LAN Camera Remote Desktop Control Helper
CloseApplications=no
RestartIfNeededByRun=no

[Registry]
; Register lancam-control:// protocol handler in HKCU (runs without admin elevation)
Root: HKCU; Subkey: "Software\Classes\lancam-control"; ValueType: string; ValueName: ""; ValueData: "URL:LAN Camera Remote Control Protocol"; Flags: uninsdeletekey
Root: HKCU; Subkey: "Software\Classes\lancam-control"; ValueType: string; ValueName: "URL Protocol"; ValueData: ""; Flags: uninsdeletekey
Root: HKCU; Subkey: "Software\Classes\lancam-control\shell\open\command"; ValueType: string; ValueName: ""; ValueData: """{app}\remote-control-helper.exe"" ""%1"""; Flags: uninsdeletekey

; Servers the user approved for background streaming (written by the service, see ServiceHost::IsServerApproved)
Root: HKLM; Subkey: "Software\LanCameraRemoteControl"; Flags: uninsdeletekey dontcreatekey

[Tasks]
Name: "virtualdisplay"; Description: "Add a virtual display. Only for a PC without a monitor: it keeps the screen available for streaming after RDP is released. On other PCs it appears as an extra, invisible screen."; Flags: unchecked

[Files]
Source: "{#BuildDir}\remote-control-helper.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "vdd\*"; DestDir: "{app}\vdd"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{autoprograms}\LAN Camera Remote Control Helper"; Filename: "{app}\remote-control-helper.exe"

[Run]
Filename: "{app}\remote-control-helper.exe"; Parameters: "--register"; Flags: runhidden waituntilterminated
Filename: "{app}\remote-control-helper.exe"; Parameters: "--install-service"; Flags: runhidden waituntilterminated; StatusMsg: "Installing LAN Camera Remote Service..."

[UninstallDelete]
Type: filesandordirs; Name: "{app}\update"

[UninstallRun]
Filename: "{app}\remote-control-helper.exe"; Parameters: "--uninstall-service"; Flags: runhidden waituntilterminated; RunOnceId: "UninstallLanCamRemoteService"
Filename: "{app}\remote-control-helper.exe"; Parameters: "--remove-display"; Flags: runhidden waituntilterminated; RunOnceId: "RemoveLanCamVirtualDisplay"

[Code]
{ Started by the service of the installed version (ServiceHost::UpdateLoop): nobody sees or answers anything. }
function IsAutoUpdate(): Boolean;
begin
  Result := ExpandConstant('{param:AUTOUPDATE|0}') = '1';
end;

function InitializeSetup(): Boolean;
begin
  if not IsAdmin then
  begin
    MsgBox('Administrator privileges (UAC) are required to install the LAN Camera Windows Service. Please grant the UAC prompt to continue.', mbError, MB_OK);
    Result := False;
  end
  else
  begin
    Result := True;
  end;
end;

{ RDP shows up as DEFAULT_MONITOR, which says nothing about the PC itself. When Windows does not answer, assume a monitor:
  nobody should get an extra screen without having asked for it. }
function HasMonitor(): Boolean;
var
  Locator, Service, Items: Variant;
begin
  Result := True;
  try
    Locator := CreateOleObject('WbemScripting.SWbemLocator');
    Service := Locator.ConnectServer('.', 'root\cimv2');
    Items := Service.ExecQuery('SELECT DeviceID FROM Win32_PnPEntity WHERE PNPClass = ''Monitor'' AND Present = TRUE AND NOT DeviceID LIKE ''DISPLAY\\DEFAULT_MONITOR%''');
    Result := Items.Count > 0;
  except
  end;
end;

procedure InitializeWizard();
begin
  if (not IsAutoUpdate()) and (not HasMonitor()) then
    WizardSelectTasks('virtualdisplay');
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  ResultCode: Integer;
begin
  if (CurStep = ssPostInstall) and (not IsAutoUpdate()) and WizardIsTaskSelected('virtualdisplay') then
  begin
    if not Exec(ExpandConstant('{app}\remote-control-helper.exe'), '--install-display', '', SW_HIDE, ewWaitUntilTerminated, ResultCode) or (ResultCode <> 0) then
      SuppressibleMsgBox('The virtual display could not be added. Everything else is installed. Without a monitor or a display plug the background stream stays black after RDP is released.', mbError, MB_OK, IDOK);
  end;
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  ResultCode: Integer;
begin
  { net.exe waits until the service has stopped. Killing it instead makes Windows start the old version again. }
  Exec(ExpandConstant('{sys}\net.exe'), 'stop LanCamRemoteService', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Exec(ExpandConstant('{sys}\taskkill.exe'), '/F /IM remote-control-helper.exe', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Sleep(400);
  Result := '';
end;

{ An update that fails must not leave the PC without remote control. Does nothing when the service runs already. }
procedure DeinitializeSetup();
var
  ResultCode: Integer;
begin
  if IsAutoUpdate() then
    Exec(ExpandConstant('{sys}\sc.exe'), 'start LanCamRemoteService', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
end;
