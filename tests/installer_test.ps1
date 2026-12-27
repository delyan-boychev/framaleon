# Installs dist\*-setup.exe by hand, with pictures of each page, updates it and removes it. Then the same without pages, for a
# user with a Cyrillic name. For GitHub's machines: it changes the user's PATH and the theme, and adds a user.
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing, System.Windows.Forms
Add-Type @'
using System; using System.Runtime.InteropServices; using System.Text;
public static class Win {
  public struct Rect { public int Left, Top, Right, Bottom; }
  delegate bool Each(IntPtr window, IntPtr unused);
  [DllImport("user32")] static extern bool EnumWindows(Each each, IntPtr unused);
  [DllImport("user32")] static extern bool IsWindowVisible(IntPtr window);
  [DllImport("user32")] static extern bool EnumChildWindows(IntPtr window, Each each, IntPtr unused);
  [DllImport("user32", CharSet = CharSet.Unicode)] static extern int GetClassName(IntPtr window, StringBuilder name, int size);
  [DllImport("user32", CharSet = CharSet.Unicode)] static extern int GetWindowText(IntPtr window, StringBuilder text, int size);
  [DllImport("user32")] public static extern bool SetForegroundWindow(IntPtr window);
  [DllImport("user32")] public static extern bool SetProcessDPIAware();
  [DllImport("dwmapi")] public static extern int DwmGetWindowAttribute(IntPtr window, int what, out Rect rect, int size);
  public static IntPtr Setup() {
    IntPtr found = IntPtr.Zero;
    EnumWindows((window, unused) => {
      var name = new StringBuilder(99);
      GetClassName(window, name, 99);
      if (IsWindowVisible(window) && name.ToString() == "TWizardForm") found = window;
      return found == IntPtr.Zero;
    }, IntPtr.Zero);
    return found;
  }
  public static bool HasButton(IntPtr window, string wanted) {
    bool found = false;
    EnumChildWindows(window, (child, unused) => {
      var text = new StringBuilder(99);
      GetWindowText(child, text, 99);
      if (IsWindowVisible(child) && text.ToString().Replace("&", "") == wanted) found = true;
      return !found;
    }, IntPtr.Zero);
    return found;
  }
}
'@
[Win]::SetProcessDPIAware() | Out-Null
$setup = (Get-Item dist\*-setup.exe).FullName
$pictures = New-Item -ItemType Directory pictures -Force
$quiet = '/VERYSILENT', '/SUPPRESSMSGBOXES'

function Check($what, $good) { if (!$good) { throw "FAILED: $what" }; "ok: $what" }
function UserPath { (Get-Item HKCU:\Environment).GetValue('Path', '', 'DoNotExpandEnvironmentNames') }
function Window {
  for ($i = 0; $i -lt 200; $i++) {
    $window = [Win]::Setup()
    if ($window -ne [IntPtr]::Zero) { return $window }
    Start-Sleep -Milliseconds 100
  }
  throw 'FAILED: the installer shows no window'
}
function Picture($window, $name) {
  $rect = New-Object Win+Rect
  [Win]::DwmGetWindowAttribute($window, 9, [ref]$rect, 16) | Out-Null
  $picture = New-Object Drawing.Bitmap ($rect.Right - $rect.Left), ($rect.Bottom - $rect.Top)
  $screen = [Drawing.Graphics]::FromImage($picture)
  $screen.CopyFromScreen($rect.Left, $rect.Top, 0, 0, $picture.Size)
  $picture.Save("$pictures\$name.png")
}
function Press($window, $keys) {
  [Win]::SetForegroundWindow($window) | Out-Null
  Start-Sleep -Milliseconds 300
  [Windows.Forms.SendKeys]::SendWait($keys)
}
function Remove($app) {
  Start-Process "$app\unins000.exe" $quiet -Wait
  for ($i = 0; $i -lt 100 -and (Test-Path "$app\framaleon-live.exe"); $i++) { Start-Sleep -Milliseconds 100 }
}

$app = "$env:LOCALAPPDATA\Programs\Framaleon"
$settings = "$env:APPDATA\framaleon\live\live.cfg"
$before = UserPath
$theme = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Themes\Personalize'
New-Item $theme -Force | Out-Null
foreach ($look in 'light', 'dark') {
  Set-ItemProperty $theme AppsUseLightTheme ([int]($look -eq 'light')) -Type DWord
  if (Test-Path "$app\unins000.exe") { Remove $app }
  $process = Start-Process $setup -PassThru
  $window = Window
  Start-Sleep 1
  Picture $window "$look-1-choices"
  Press $window '{ENTER}'
  Start-Sleep 1
  Picture $window "$look-2-installing"
  for ($i = 0; $i -lt 120 -and ![Win]::HasButton($window, 'Finish'); $i++) { Start-Sleep 1 }
  Check "$look`: the last page comes" ([Win]::HasButton($window, 'Finish'))
  Start-Sleep 1
  Picture $window "$look-3-end"
  Press $window ' '        # do not start Framaleon
  Press $window '{ENTER}'
  Check "$look`: the installer ends" ($process.WaitForExit(30000) -and $process.ExitCode -eq 0)
}
Check 'the program is there' (Test-Path "$app\framaleon-live.exe")
Check 'it is in the Start menu' (Test-Path "$env:APPDATA\Microsoft\Windows\Start Menu\Programs\Framaleon.lnk")
Check 'PATH has it once' (((UserPath) -split ';' -eq $app).Count -eq 1)
& "$app\framaleon-live.exe" --version
Check 'it starts' ($LASTEXITCODE -eq 0)
foreach ($command in 'framaleon-live.exe" --version', 'framaleon.cmd" --version', 'ffmpeg.exe" -version', 'ffprobe.exe" -version') {
  $answer = & cmd /c "set PATH=%SystemRoot%\System32&& `"$app\$command"
  $answer | Select-Object -First 1
  Check "nothing else is needed for $($command.Split('.')[0])" ($LASTEXITCODE -eq 0)
}

New-Item $settings -Force -Value 'overlay.level=2' | Out-Null
# As if a much older version had been there.
foreach ($old in 'avcodec-1.dll', 'shaders\old.spv', 'third_party\Old\LICENSE.txt') { New-Item "$app\$old" -Force | Out-Null }
Check 'an update works' ((Start-Process $setup $quiet -Wait -PassThru).ExitCode -eq 0)
Check 'an update keeps the settings' ((Get-Content $settings) -eq 'overlay.level=2')
Check 'nothing old is left' (!(Get-ChildItem $app -Recurse | Where-Object Name -Match '^(avcodec-1\.dll|old.*)$'))
& "$app\framaleon-live.exe" --version
Check 'the new version starts' ($LASTEXITCODE -eq 0)
# The way the app does it: the installer waits until the app has closed, and starts the new version.
# There is no graphics card here, so the app would close at once: this holds what shows the installer that it runs.
$open = New-Object Threading.Mutex $false, 'FramaleonLive'
$fromApp = Start-Process $setup '/SILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/FROMAPP=start' -PassThru
Remove-Item "$app\VERSION"
Start-Sleep 20   # longer than an installation takes
Check 'the installer waits for the app' (!$fromApp.HasExited -and !(Test-Path "$app\VERSION"))
$open.Dispose()
Check 'an update from the app works' ($fromApp.WaitForExit(120000) -and $fromApp.ExitCode -eq 0 -and (Test-Path "$app\VERSION"))
for ($i = 0; $i -lt 50 -and !($new = Get-Process framaleon-live -ErrorAction Ignore); $i++) { Start-Sleep -Milliseconds 100 }
"started again: $($new.Path)"
Check 'the installer starts the new version' ($new.Path -eq "$app\framaleon-live.exe")
$new | Stop-Process -Force
Check 'PATH still has it once' (((UserPath) -split ';' -eq $app).Count -eq 1)
Remove $app
Check 'it is removed' (!(Test-Path "$app\framaleon-live.exe"))
for ($i = 0; $i -lt 100 -and (UserPath) -ne $before; $i++) { Start-Sleep -Milliseconds 100 }   # the uninstaller's last step
"PATH before: $before"
"PATH now:    $(UserPath)"
Check 'PATH is as before' ((UserPath) -eq $before)
Check 'the settings stay' (Test-Path $settings)

# Everything of this user is in C:\Users\Делян.
$name = 'Делян'
$secret = 'A1!' + [guid]::NewGuid()
New-LocalUser $name -Password (ConvertTo-SecureString $secret -AsPlainText -Force) | Out-Null
Add-LocalGroupMember 'Users' $name
Add-LocalGroupMember 'Performance Log Users' $name   # may run tasks
$shared = New-Item -ItemType Directory 'C:\Users\Public\Проба' -Force
Copy-Item $setup "$shared\setup.exe"
icacls $shared /grant '*S-1-5-32-545:(OI)(CI)M' | Out-Null
@'
$app = "$env:LOCALAPPDATA\Programs\Framaleon"
& {
  $env:USERPROFILE
  Start-Process "$PSScriptRoot\setup.exe" '/VERYSILENT', '/SUPPRESSMSGBOXES' -Wait
  & "$app\framaleon-live.exe" --list-devices
  "started: $LASTEXITCODE"
  Start-Process "$app\unins000.exe" '/VERYSILENT', '/SUPPRESSMSGBOXES' -Wait
  'end'
} *>&1 | Out-File "$PSScriptRoot\result.txt" -Encoding utf8
'@ | Set-Content "$shared\try.ps1" -Encoding utf8BOM
$action = New-ScheduledTaskAction (Get-Command pwsh).Source "-NoProfile -ExecutionPolicy Bypass -File `"$shared\try.ps1`""
Register-ScheduledTask 'framaleon' -User "$env:COMPUTERNAME\$name" -Password $secret -Action $action | Out-Null
Start-ScheduledTask 'framaleon'
for ($i = 0; $i -lt 90; $i++) {
  Start-Sleep 1
  $result = Get-Content "$shared\result.txt" -ErrorAction Ignore
  if ($result -contains 'end') { break }
}
$result
Check 'it works for a user with a Cyrillic name' ($result -contains "C:\Users\$name" -and $result -contains 'started: 0')
