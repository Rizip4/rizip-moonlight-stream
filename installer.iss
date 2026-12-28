; ============================================================================
; RizipMoonlightStream — Inno Setup installer script
;
; Build (requires Inno Setup 6+):
;   iscc installer.iss
;
; Output: installer_output\RizipMoonlightStream-v1.0-Setup.exe
; ============================================================================

[Setup]
AppName=RizipMoonlightStream
AppVersion=1.0.0
AppPublisher=Rizip
DefaultDirName={autopf}\obs-studio
DefaultGroupName=RizipMoonlightStream
OutputDir=installer_output
OutputBaseFilename=RizipMoonlightStream-v1.0-Setup
Compression=lzma2
SolidCompression=yes
ArchitecturesInstallIn64BitMode=x64
DisableProgramGroupPage=yes
PrivilegesRequired=admin
UninstallDisplayIcon={app}\obs-plugins\64bit\RizipMoonlightStream.dll

[Files]
Source: "build_x64\RelWithDebInfo\RizipMoonlightStream.dll"; DestDir: "{app}\obs-plugins\64bit"; Flags: ignoreversion
Source: "data\locale\en-US.ini"; DestDir: "{app}\data\obs-plugins\RizipMoonlightStream\locale"; Flags: ignoreversion

[Code]
function IsOBSInstalled: Boolean;
begin
  Result := DirExists(ExpandConstant('{autopf}\obs-studio'));
end;

function InitializeSetup: Boolean;
var
  ResultCode: Integer;
begin
  if IsOBSInstalled then
  begin
    if MsgBox('OBS Studio detected. Would you like to continue installation?',
              mbConfirmation, MB_YESNO) = IDNO then
    begin
      Result := False;
      Exit;
    end;
  end;
  Exec('taskkill', '/F /IM obs64.exe', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Sleep(2000);
  Result := True;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  ResultCode: Integer;
begin
  if CurUninstallStep = usUninstall then
  begin
    Exec('taskkill', '/F /IM obs64.exe', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
    Sleep(2000);
  end;
end;
