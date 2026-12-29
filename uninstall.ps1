# lci uninstaller for Windows: takes away what install.ps1 added.
#
#   irm https://raw.githubusercontent.com/standardbeagle/lci-cpp/main/uninstall.ps1 | iex
#
# Environment:
#   LCI_PREFIX    the directory lci was installed to; default: %LOCALAPPDATA%\Programs\lci
#
# It removes lci.exe (and the lci.exe.old an update can leave), then the directory
# and its user PATH entry if nothing else is in the directory, and the weekly
# update task and the slop-mcp registration if they run this lci.exe. It stops
# running processes of this lci.exe first. It removes no settings and no project
# files, and needs no elevation.
#
# An install made by lci-<version>-win64-setup.exe has its own uninstaller (in
# Settings > Apps), which runs this script.
$ErrorActionPreference = 'Stop'

if ($env:LCI_PREFIX) {
    $prefix = $env:LCI_PREFIX
} else {
    $prefix = Join-Path $env:LOCALAPPDATA 'Programs\lci'
}
$exe = Join-Path $prefix 'lci.exe'
$fromSetup = $env:LCI_FROM_SETUP -eq '1'

$setup = Get-ItemProperty -LiteralPath 'HKCU:\Software\lci' -Name InstallDir -ErrorAction SilentlyContinue
if (-not $fromSetup -and $setup -and $setup.InstallDir -eq $prefix) {
    Write-Output "lci in $prefix was installed by the setup program. Remove it in Settings > Apps,"
    Write-Output "or run $prefix\lci-uninstall.exe. Nothing was changed."
    return
}

# Windows PowerShell 5.1 turns a program's stderr into a terminating error under
# 'Stop'. The exit code is what counts, so run such a program without it.
function Invoke-Quietly([scriptblock]$command) {
    $ErrorActionPreference = 'Continue'
    & $command 2>$null
}

# A running program cannot be deleted on Windows.
$running = @(Get-Process -Name 'lci' -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $exe })
foreach ($process in $running) {
    Write-Output "Stopping lci (pid $($process.Id))"
    Stop-Process -InputObject $process -Force -ErrorAction SilentlyContinue
    Wait-Process -InputObject $process -Timeout 10 -ErrorAction SilentlyContinue
}

# Files first: if one cannot be removed, the script stops here and the rest of the
# install is still in place.
$files = @('lci.exe', 'lci.exe.old')
if ($fromSetup) { $files += 'lci-uninstall.exe' }
foreach ($name in $files) {
    $file = Join-Path $prefix $name
    if (Test-Path -LiteralPath $file -PathType Leaf) {
        Remove-Item -LiteralPath $file -Force
        Write-Output "Removed $file"
    }
}

# The weekly update task (LCI_AUTO_UPDATE=1).
$taskXml = (Invoke-Quietly { schtasks /Query /TN 'lci-update' /XML }) | Out-String
if ($LASTEXITCODE -eq 0) {
    $command = ([xml]$taskXml).Task.Actions.Exec.Command
    if ($command.Trim('"') -eq $exe) {
        Invoke-Quietly { schtasks /Delete /TN 'lci-update' /F } | Out-Null
        if ($LASTEXITCODE -eq 0) { Write-Output "Removed the scheduled task 'lci-update'." }
        else { Write-Warning "could not delete the scheduled task 'lci-update'" }
    } else {
        Write-Output "Kept the scheduled task 'lci-update': it runs $command."
    }
}

# The slop-mcp registration.
if (Get-Command slop-mcp -ErrorAction SilentlyContinue) {
    $entry = (Invoke-Quietly { slop-mcp mcp get lci --json }) | Out-String
    if ($LASTEXITCODE -eq 0 -and ($entry | ConvertFrom-Json).command -eq $exe) {
        Invoke-Quietly { slop-mcp mcp remove lci --user } | Out-Null
        if ($LASTEXITCODE -eq 0) { Write-Output 'Unregistered lci from slop-mcp.' }
        else { Write-Warning 'could not unregister lci; run: slop-mcp mcp remove lci --user' }
    }
}

if ((Test-Path -LiteralPath $prefix) -and -not (Get-ChildItem -LiteralPath $prefix -Force)) {
    Remove-Item -LiteralPath $prefix -Force
    Write-Output "Removed $prefix"
}

# The user PATH entry, only when the directory is gone: a directory that holds
# other files may have been on PATH before lci came. The registry value is read
# unexpanded and written back with its own type, so %VARIABLES% stay as they are.
if (Test-Path -LiteralPath $prefix) {
    Write-Output "Kept $prefix and its PATH entry: the directory holds files lci did not install."
} else {
    $key = Get-Item -LiteralPath 'HKCU:\Environment'
    $raw = $key.GetValue('Path', $null, 'DoNotExpandEnvironmentNames')
    if ($null -ne $raw) {
        $entries = @($raw -split ';')
        $kept = @($entries | Where-Object { $_ -ne $prefix })
        if ($kept.Count -ne $entries.Count) {
            Set-ItemProperty -LiteralPath 'HKCU:\Environment' -Name Path -Value ($kept -join ';') -Type $key.GetValueKind('Path')
            # Removing a variable that is not there tells running programs to read the environment again.
            [Environment]::SetEnvironmentVariable('LCI_UNINSTALL', $null, 'User')
            Write-Output "Removed $prefix from your user PATH."
        }
    }
}

Write-Output 'lci is uninstalled. Your settings (.config\lci in your home directory) and .lci.kdl files are still there.'
