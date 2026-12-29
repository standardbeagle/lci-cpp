# Installs and uninstalls lci for real and checks what is left. It changes the
# user PATH and the scheduled tasks of the account, so it runs only on a CI
# machine that is thrown away. release-build.yml runs it.
param(
    [Parameter(Mandatory)] [string]$Setup,
    [Parameter(Mandatory)] [string]$Exe
)
$ErrorActionPreference = 'Stop'
if ($env:GITHUB_ACTIONS -ne 'true') { throw 'this test runs on a CI machine only' }

# A failed check does not end the test: one run shows all of them.
$script:failed = @()
function Check([bool]$ok, [string]$what) {
    if ($ok) { Write-Output "ok: $what"; return }
    $script:failed += $what
    Write-Output "FAILED: $what"
}
function UserPath {
    (Get-Item -LiteralPath 'HKCU:\Environment').GetValue('Path', '', 'DoNotExpandEnvironmentNames')
}
function Run([string]$program, [string]$arguments) {
    $p = Start-Process -FilePath $program -ArgumentList $arguments -Wait -PassThru
    Check ($p.ExitCode -eq 0) "$(Split-Path $program -Leaf) $arguments exits 0"
}

# A PATH longer than the 1024 characters NSIS can hold, with a %VARIABLE% in it.
$entries = @('%USERPROFILE%\lci-test-bin') + (1..40 | ForEach-Object { "C:\lci-test\a-directory-that-is-not-there-$_" })
$before = (@(UserPath) + $entries | Where-Object { $_ }) -join ';'
Set-ItemProperty -LiteralPath 'HKCU:\Environment' -Name Path -Value $before -Type ExpandString
Check ($before.Length -gt 1500) 'the test PATH is long'

$dir = Join-Path $env:LOCALAPPDATA 'Programs\lci'
$uninstaller = Join-Path $dir 'lci-uninstall.exe'
$arp = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\lci'

Run $Setup '/S'
Check (Test-Path (Join-Path $dir 'lci.exe')) 'lci.exe is installed'
& (Join-Path $dir 'lci.exe') --version
Check ($LASTEXITCODE -eq 0) 'the installed lci starts'
Check ((UserPath) -ceq "$before;$dir") 'setup appends its directory to PATH and changes nothing else'
Check (Test-Path $arp) 'lci is listed in Apps'

# A file lci did not put there keeps the directory and the PATH entry.
$foreign = Join-Path $dir 'not-lci.txt'
Set-Content -LiteralPath $foreign -Value 'mine'
Run $uninstaller '/S'
Check (-not (Test-Path (Join-Path $dir 'lci.exe'))) 'the uninstaller removes lci.exe'
Check (-not (Test-Path $uninstaller)) 'the uninstaller removes itself'
Check (Test-Path -LiteralPath $foreign) 'a foreign file stays'
Check ((UserPath) -ceq "$before;$dir") 'the PATH entry stays with the foreign file'
Check (-not (Test-Path $arp)) 'lci is no longer listed in Apps'
Remove-Item -LiteralPath $foreign

# Install again, over an install whose lci runs, and uninstall while that lci,
# now lci.exe.old, still runs. lci mcp needs a project to serve.
$project = Join-Path $env:RUNNER_TEMP 'lci-project'
git init --quiet $project
Check ($LASTEXITCODE -eq 0) 'the project is created'
Run $Setup '/S'
$info = [System.Diagnostics.ProcessStartInfo]::new((Join-Path $dir 'lci.exe'), 'mcp')
$info.UseShellExecute = $false
$info.RedirectStandardInput = $true
$info.WorkingDirectory = $project
$mcp = [System.Diagnostics.Process]::Start($info)
Start-Sleep -Seconds 2
Check (-not $mcp.HasExited) 'lci mcp runs'
Run $Setup '/S'
Check (-not $mcp.HasExited) 'an upgrade leaves the running lci alone'
& (Join-Path $dir 'lci.exe') --version
Check ($LASTEXITCODE -eq 0) 'the upgraded lci starts'
Check ((UserPath) -ceq "$before;$dir") 'an upgrade adds no second PATH entry'
Check ((Get-Item -LiteralPath 'HKCU:\Environment').GetValueKind('Path') -eq 'ExpandString') 'PATH keeps its type'
Run $uninstaller '/S'
Check ($mcp.WaitForExit(10000)) 'the uninstaller stops the running lci'
Check (-not (Test-Path $dir)) 'the install directory is gone'
Check ((UserPath) -ceq $before) 'PATH is as before'

# Uninstall while a command prompt stands in the directory, which keeps the empty
# directory from being removed and nothing else.
Run $Setup '/S'
$info = [System.Diagnostics.ProcessStartInfo]::new("$env:SystemRoot\System32\cmd.exe", '/K')
$info.UseShellExecute = $false
$info.RedirectStandardInput = $true
$info.WorkingDirectory = $dir
$prompt = [System.Diagnostics.Process]::Start($info)
Start-Sleep -Seconds 1
Check (-not $prompt.HasExited) 'a command prompt stands in the install directory'
Run $uninstaller '/S'
$prompt.Kill()
$prompt.WaitForExit()
Check (-not (Get-ChildItem -LiteralPath $dir -Force -ErrorAction SilentlyContinue)) 'no file of lci is left'
Check ((UserPath) -ceq $before) 'the PATH entry is gone'
Check (-not (Test-Path $arp)) 'lci is no longer listed in Apps after that'
if (Test-Path -LiteralPath $dir) { Remove-Item -LiteralPath $dir }

# An older install in another directory leaves without taking the newer one along.
$older = Join-Path $env:RUNNER_TEMP 'lci-older'
Run $Setup "/S /D=$older"
Run $Setup "/S /D=$dir"
Run (Join-Path $older 'lci-uninstall.exe') '/S'
Check (-not (Test-Path $older)) 'the older install is gone'
Check (Test-Path $arp) 'the newer install is still listed in Apps'
Run $uninstaller '/S'
Check (-not (Test-Path $arp)) 'the newer install is no longer listed'
Check ((UserPath) -ceq $before) 'PATH is as before after both'

# uninstall.ps1 on an install as install.ps1 makes it, with Windows PowerShell.
$dir = Join-Path $env:RUNNER_TEMP 'lci-script-install'
New-Item -ItemType Directory -Force $dir | Out-Null
Copy-Item -LiteralPath $Exe -Destination (Join-Path $dir 'lci.exe')
Set-ItemProperty -LiteralPath 'HKCU:\Environment' -Name Path -Value "$before;$dir" -Type ExpandString
schtasks /Create /TN 'lci-update' /TR "`"$(Join-Path $dir 'lci.exe')`" update" /SC WEEKLY /F
Check ($LASTEXITCODE -eq 0) 'the update task is created'
$env:LCI_PREFIX = $dir
powershell -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "$PSScriptRoot\..\uninstall.ps1"
Check ($LASTEXITCODE -eq 0) 'uninstall.ps1 exits 0'
Check (-not (Test-Path $dir)) 'uninstall.ps1 removes the directory'
Check ((UserPath) -ceq $before) 'uninstall.ps1 removes its PATH entry only'
schtasks /Query /TN 'lci-update' 2>$null
Check ($LASTEXITCODE -ne 0) 'uninstall.ps1 removes the update task'
if ($script:failed) { throw "$($script:failed.Count) checks failed: $($script:failed -join '; ')" }
exit 0
