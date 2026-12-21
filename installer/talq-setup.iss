[Setup]
; Stable AppId so Inno Setup reliably detects an existing TalQ install and
; treats subsequent runs as upgrades (reuses the prior install dir + the
; previously chosen [Tasks] selections, no re-prompting). This is what
; replaces the old separate "Update" installer — one .exe, both modes.
AppId={{B7E2A6F4-3D14-4F2A-9B5E-0A1C8F4E2D31}}
AppName=TalQ
AppVersion=1.11.12
AppPublisher=TalQ
AppPublisherURL=https://github.com/kalinbogatzevski/talq-desktop
DefaultDirName={localappdata}\Programs\TalQ
PrivilegesRequired=lowest
DefaultGroupName=TalQ
OutputDir=..\dist
OutputBaseFilename=TalQ-v1.11.12-Setup
SetupIconFile=..\resources\talq.ico
UninstallDisplayIcon={app}\talq.exe
WizardImageFile=..\resources\talq-wizard.bmp
WizardSmallImageFile=..\resources\talq-wizard-small.bmp
Compression=lzma2/max
SolidCompression=yes
; Several threads; build-release.sh uses lzma2/fast and more of them for a beta.
LZMANumBlockThreads=3
LZMAUseSeparateProcess=yes
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
WizardStyle=modern
DisableProgramGroupPage=yes
; Upgrade UX — defaults are already "yes" for these, but stating them
; explicitly so the policy isn't a hidden Inno default.
UsePreviousAppDir=yes
UsePreviousTasks=yes
; Auto-updater calls us with /VERYSILENT /CLOSEAPPLICATIONS /RESTARTAPPLICATIONS;
; honour those flags by allowing the kill-and-restart of a running TalQ.
CloseApplications=yes
RestartApplications=yes
; Every run writes "Setup Log <date> #<n>.txt" to the user's %TEMP%, so a
; failed update can be read afterwards instead of guessed at.
SetupLogging=yes
; scripts/build-release.sh defines SIGNED and the "release" sign tool when a
; certificate is configured; a plain compile stays unsigned.
#ifdef SIGNED
SignTool=release
SignedUninstaller=yes
#endif

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "Create a desktop shortcut"; GroupDescription: "Additional shortcuts:"
Name: "startmenuicon"; Description: "Create a Start Menu shortcut"; GroupDescription: "Additional shortcuts:"
Name: "autostart"; Description: "Start TalQ when Windows starts"; GroupDescription: "System:"

; [InstallDelete] — DELIBERATELY EMPTY. Do NOT add a blanket wipe here.
;
; A blanket pre-delete (e.g. Type: files; Name: "{app}\*.dll") bricks an
; in-place auto-update: [InstallDelete] runs BEFORE [Files], so it removes
; libglib-2.0-0.dll & co. first, and if ANYTHING then stops [Files] from
; recopying one of them (the running TalQ still holds a GStreamer DLL lock
; during the updater hand-off → reboot-pending replace; an AV scan; an
; interrupted copy), the app is left with the file DELETED and not yet
; restored → "libglib-2.0-0.dll was not found" = dead app. This is exactly
; what hit 0.51.12 in the field (manual install was fine — no running TalQ
; holding locks — but the auto-update path bricked it).
;
; [Files] with `ignoreversion` overwrites every shipped file in place and,
; for a locked file, schedules a replace-on-reboot WHILE LEAVING THE OLD
; WORKING COPY IN PLACE. So the worst case becomes a slightly-stale-until-
; reboot DLL — never a MISSING one. The invariant we must preserve: never
; delete a working file before its replacement is safely on disk.
;
; Stale files (a DLL a NEW version no longer ships, such as the MinGW64 set
; the UCRT64 switch of 1.0.2 left behind) are removed AFTER the copy, by
; RemoveStaleDlls in [Code]: only names this version does not ship, and only
; at ssPostInstall, which an aborted or failed install never reaches.
;
; 1.0.2 to 1.0.12 shipped exactly the wildcard wipe described above
; ({app}\*.dll and {app}\gst-plugins\*.dll). With one DLL in use, a silent
; update aborts and its rollback deletes every DLL it had copied (151 of 164 in
; a test): a cause that matches an auto-update that ended with "Qt6Gui.dll was
; not found" (2026-12-07). Never reintroduce a wildcard delete of files this
; version still ships.
;
; overwritereadonly: a DLL marked read-only (by a backup or sync tool, say) made
; the silent update abort ("marked read-only"); nothing of ours should be read-only.

[Files]
Source: "..\dist\TalQ-v1.11.12-win64\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs overwritereadonly

[Icons]
Name: "{group}\TalQ"; Filename: "{app}\talq.exe"; Tasks: startmenuicon
Name: "{group}\Uninstall TalQ"; Filename: "{uninstallexe}"; Tasks: startmenuicon
Name: "{autodesktop}\TalQ"; Filename: "{app}\talq.exe"; Tasks: desktopicon

[Registry]
; Starting with Windows is the person's choice: see AutostartWanted.
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueName: "TalQ"; ValueType: string; ValueData: """{app}\talq.exe"""; Flags: uninsdeletevalue; Tasks: autostart; Check: AutostartWanted
; Writes nothing. Removes the value at uninstall also when it was switched on in TalQ's Settings.
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueName: "TalQ"; ValueType: none; Flags: uninsdeletevalue dontcreatekey

[UninstallDelete]
; What GStreamer remembered about the plugins (core/MediaRegistry.h); the person's own data stays.
Type: files; Name: "{localappdata}\TalQ\media-registry-*.bin"
Type: dirifempty; Name: "{localappdata}\TalQ"

[Run]
Filename: "{app}\talq.exe"; Description: "Launch TalQ"; Flags: nowait postinstall

[Code]
// Belt-and-suspenders to /CLOSEAPPLICATIONS. An auto-update launches this
// installer and then asks the running TalQ to quit so its files can be replaced.
// If that quit wedges (a teardown hang) OR the window's minimize-on-close
// swallows the Restart-Manager close, the old process keeps the program files
// locked and the update silently never installs (field: a box left on the old
// version with the new one already downloaded). Force-terminate any lingering
// talq.exe (and an orphaned gst-plugin-scanner.exe) in this install directory
// BEFORE the file copy, then WAIT until no DLL or EXE of the install is held
// open. A file still held when [Files] reaches it makes Setup abort (the silent
// default for Abort/Retry/Ignore) and roll back, which leaves a mix of old and
// new DLLs. If something still holds a file after 30 s, nothing is changed and
// the old TalQ is started again. The [Run] entry relaunches talq.exe after a
// successful install; TalQ's single-instance guard collapses any duplicate
// launch. Runs for silent (auto-update) AND manual installs: closing the target
// app before an upgrade is expected either way.

// --- What this version ships --------------------------------------------------
// Made at COMPILE time from the [Files] source folder, never from what a run
// happened to copy: a file whose copy failed must keep its old copy.
#define StaleDist AddBackslash(SourcePath) + "..\dist\TalQ-v" + SetupSetting("AppVersion") + "-win64"
#if !DirExists(StaleDist)
  #error The [Files] source folder for this version does not exist
#endif
#define StaleSub ""
#define StaleFileH
#define StaleFileR
#define StaleDirH
#define StaleDirR
#define StaleDirName ""

#sub StaleEmitFile
  #emit "  AddShipped('" + LowerCase(StaleSub + FindGetFileName(StaleFileH)) + "');"
#endsub

#sub StaleEmitFolder
  #emit "  AddSweepDir('" + StaleSub + "');"
  #for {StaleFileH = StaleFileR = FindFirst(StaleDist + "\" + StaleSub + "*.dll", 0); StaleFileR; StaleFileR = FindNext(StaleFileH)} StaleEmitFile
  #if StaleFileH
    #expr FindClose(StaleFileH)
  #endif
#endsub

#sub StaleEmitSubfolder
  #define public StaleDirName FindGetFileName(StaleDirH)
  #if StaleDirName != "." && StaleDirName != ".." && DirExists(StaleDist + "\" + StaleDirName)
    #define public StaleSub StaleDirName + "\"
    #expr StaleEmitFolder
  #endif
#endsub

var
  ShippedDlls: String;    // '|name.dll|sub\name.dll|', lower case
  SweepDirs: TStringList; // '' for {app}, 'sub\' for each folder this version ships

procedure AddShipped(const RelPath: String);
begin
  ShippedDlls := ShippedDlls + RelPath + '|';
end;

procedure AddSweepDir(const RelDir: String);
begin
  SweepDirs.Add(RelDir);
end;

procedure LoadShippedDlls;
begin
  if SweepDirs <> nil then
    Exit;
  ShippedDlls := '|';
  SweepDirs := TStringList.Create;
#define public StaleSub ""
#expr StaleEmitFolder
#for {StaleDirH = StaleDirR = FindFirst(StaleDist + "\*", faDirectory); StaleDirR; StaleDirR = FindNext(StaleDirH)} StaleEmitSubfolder
#if StaleDirH
  #expr FindClose(StaleDirH)
#endif
end;

procedure DeinitializeSetup;
begin
  if SweepDirs <> nil then
    SweepDirs.Free;
end;

// --- Files held open ------------------------------------------------------------
// Asks Windows for write access to the file with no sharing. That fails while a
// process has the file open, and while it is loaded as an image (a DLL in use, a
// running EXE), which is what makes [Files] fail. DELETE access alone does not
// see a loaded image (tested). The file is not written. Over installed files the
// check takes milliseconds; on files copied a moment earlier an antivirus may
// still be scanning them, which only makes the wait longer.
const
  FILE_WRITE_DATA = $2;
  OPEN_EXISTING = 3;
  ERROR_FILE_NOT_FOUND = 2;
  ERROR_PATH_NOT_FOUND = 3;
  ERROR_ACCESS_DENIED = 5;
  FILE_ATTRIBUTE_READONLY_BIT = 1;

function CreateFileW(lpFileName: String; dwDesiredAccess, dwShareMode, lpSecurityAttributes,
  dwCreationDisposition, dwFlagsAndAttributes: Cardinal; hTemplateFile: Integer): Integer;
  external 'CreateFileW@kernel32.dll stdcall';
function CloseHandle(hObject: Integer): Boolean;
  external 'CloseHandle@kernel32.dll stdcall';

// True when no process holds the file, or when it does not exist. A read-only
// file refuses write access whoever holds it; [Files] overwrites it
// (overwritereadonly), so it counts as free.
function FileIsFree(const Path: String; Attributes: Cardinal): Boolean;
var
  H, Err: Integer;
begin
  H := CreateFileW(Path, FILE_WRITE_DATA, 0, 0, OPEN_EXISTING, $80, 0);  // $80: FILE_ATTRIBUTE_NORMAL
  if H <> -1 then begin
    CloseHandle(H);
    Result := True;
  end else begin
    Err := DLLGetLastError;
    Result := (Err = ERROR_FILE_NOT_FOUND) or (Err = ERROR_PATH_NOT_FOUND) or
              ((Err = ERROR_ACCESS_DENIED) and (Attributes and FILE_ATTRIBUTE_READONLY_BIT <> 0));
  end;
end;

// The first DLL or EXE in {app} or a folder this version installs into that
// another process still holds open; '' when there is none.
function FirstBusyFile: String;
var
  I: Integer;
  Dir, Ext: String;
  Rec: TFindRec;
begin
  Result := '';
  for I := 0 to SweepDirs.Count - 1 do begin
    if Result <> '' then
      Break;
    Dir := ExpandConstant('{app}\') + SweepDirs[I];
    if FindFirst(Dir + '*', Rec) then
      try
        repeat
          Ext := Lowercase(ExtractFileExt(Rec.Name));
          if (Rec.Attributes and FILE_ATTRIBUTE_DIRECTORY = 0) and
             ((Ext = '.dll') or (Ext = '.exe')) and
             not FileIsFree(Dir + Rec.Name, Rec.Attributes) then
            Result := SweepDirs[I] + Rec.Name;
        until (Result <> '') or not FindNext(Rec);
      finally
        FindClose(Rec);
      end;
  end;
end;

// "Start TalQ when Windows starts" is ticked in the wizard, where people see it. A silent run shows
// no wizard, so it must not switch it on by itself: it only keeps a value that is already there.
// (It used to write it on every silent update, also after it was switched off in Settings.)
// An administrator can still ask for it with /TASKS or /MERGETASKS.
function AutostartWanted: Boolean;
var
  Asked: String;
begin
  Asked := Lowercase(ExpandConstant('{param:TASKS}') + ',' + ExpandConstant('{param:MERGETASKS}'));
  Result := not WizardSilent or
            RegValueExists(HKCU, 'Software\Microsoft\Windows\CurrentVersion\Run', 'TalQ') or
            (Pos('autostart', Asked) > 0);
end;

// Ends the TalQ (and its plugin scanner) that runs from this install folder, no other copy.
procedure CloseRunningTalq;
var
  ResultCode: Integer;
  Dir, Script: String;
begin
  Dir := ExpandConstant('{app}');
  StringChangeEx(Dir, #39, #39 + #39, True);
  Script := '$dir = ' + #39 + Dir + #39 +
    '; Get-CimInstance Win32_Process' +
    ' | Where-Object { ($_.Name -eq ''talq.exe'' -or $_.Name -eq ''gst-plugin-scanner.exe'')' +
    ' -and $_.ExecutablePath -and ((Split-Path -Parent $_.ExecutablePath) -ieq $dir) }' +
    ' | ForEach-Object { Stop-Process -Id $_.ProcessId -Force }';
  Log('Closing TalQ if it still runs from ' + ExpandConstant('{app}') + '.');
  Exec(ExpandConstant('{sys}\WindowsPowerShell\v1.0\powershell.exe'),
       '-NoProfile -NonInteractive -Command ' + AddQuotes(Script),
       '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
end;

// Uninstalling does not close a running program by itself: TalQ stayed in the tray and its DLLs on
// the disk. This step comes after the person has confirmed.
procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  Waited: Integer;
begin
  if CurUninstallStep <> usUninstall then
    Exit;
  CloseRunningTalq;
  Waited := 0;
  while not FileIsFree(ExpandConstant('{app}\talq.exe'), 0) and (Waited < 10000) do begin
    Sleep(250);
    Waited := Waited + 250;
  end;
  Sleep(1000);  // the DLLs follow the program a moment later
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  ResultCode, Waited: Integer;
  Busy: String;
begin
  Result := '';  // empty string = proceed with the install
  CloseRunningTalq;
  // A killed process lets go of its files a moment later, longer on a slow PC.
  LoadShippedDlls;
  Log('Checking that no DLL or EXE of the install is in use.');
  Waited := 0;
  Busy := FirstBusyFile;
  while (Busy <> '') and (Waited < 30000) do begin
    Sleep(500);
    Waited := Waited + 500;
    Busy := FirstBusyFile;
  end;
  if Busy = '' then begin
    Log(Format('No file of the install is in use (waited %d ms).', [Waited]));
    Exit;
  end;
  Log('Still in use after 30 s, so nothing was changed: ' + Busy);
  Result := 'TalQ was not updated, because another program is using ' + Busy +
    '. Nothing was changed. Restart the PC and run this installer again.';
  // The auto-update closed TalQ; give the user the version that is still there.
  if WizardSilent and FileExists(ExpandConstant('{app}\talq.exe')) then
    Exec(ExpandConstant('{app}\talq.exe'), '', '', SW_SHOWNORMAL, ewNoWait, ResultCode);
end;

// --- Stale DLLs -----------------------------------------------------------------
// Remove the DLLs this version no longer ships, from {app} and from each folder
// this version installs into. ssPostInstall comes after [Files] has finished;
// an aborted or failed install never gets here, so nothing is removed before the
// new set is on disk.
procedure RemoveStaleDlls;
var
  I: Integer;
  Dir: String;
  Rec: TFindRec;
begin
  LoadShippedDlls;
  for I := 0 to SweepDirs.Count - 1 do begin
    Dir := ExpandConstant('{app}\') + SweepDirs[I];
    if FindFirst(Dir + '*.dll', Rec) then
      try
        repeat
          if (Rec.Attributes and FILE_ATTRIBUTE_DIRECTORY = 0) and
             (Pos('|' + Lowercase(SweepDirs[I] + Rec.Name) + '|', ShippedDlls) = 0) then begin
            if DeleteFile(Dir + Rec.Name) then
              Log('Removed a DLL this version no longer ships: ' + SweepDirs[I] + Rec.Name)
            else
              Log('Could not remove a DLL this version no longer ships: ' + SweepDirs[I] + Rec.Name);
          end;
        until not FindNext(Rec);
      finally
        FindClose(Rec);
      end;
  end;
end;

// On an update the wizard's tick shows how autostart is now, not how the last run of the wizard left
// it: it can be switched in TalQ's Settings in between.
var
  AutostartShown: Boolean;

procedure CurPageChanged(CurPageID: Integer);
begin
  if (CurPageID <> wpSelectTasks) or AutostartShown then
    Exit;
  AutostartShown := True;
  if WizardSilent or not FileExists(ExpandConstant('{app}\talq.exe')) then
    Exit;
  if RegValueExists(HKCU, 'Software\Microsoft\Windows\CurrentVersion\Run', 'TalQ') then
    WizardSelectTasks('autostart')
  else
    WizardSelectTasks('!autostart');
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if CurStep <> ssPostInstall then
    Exit;
  RemoveStaleDlls;
  // Unticked where people see the tick: switched off.
  if not WizardSilent and not WizardIsTaskSelected('autostart') then
    RegDeleteValue(HKCU, 'Software\Microsoft\Windows\CurrentVersion\Run', 'TalQ');
end;
