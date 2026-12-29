# Run by the setup program (lci.nsi): put %LCI_PREFIX% on the user PATH.
#
# NSIS cuts its strings at 1024 characters, shorter than many a PATH, so the
# setup program does not edit the value itself. The value is read unexpanded and
# written back with its own type, so %VARIABLES% stay as they are.
$ErrorActionPreference = 'Stop'

$dir = $env:LCI_PREFIX
if (-not $dir) { throw 'LCI_PREFIX is not set' }

$key = Get-Item -LiteralPath 'HKCU:\Environment'
$raw = $key.GetValue('Path', $null, 'DoNotExpandEnvironmentNames')
if (($raw -split ';') -contains $dir) { return }

$kind = if ($null -eq $raw) { 'ExpandString' } else { $key.GetValueKind('Path') }
$value = if (-not $raw) { $dir } elseif ($raw.EndsWith(';')) { "$raw$dir" } else { "$raw;$dir" }
Set-ItemProperty -LiteralPath 'HKCU:\Environment' -Name Path -Value $value -Type $kind
# Removing a variable that is not there tells running programs to read the environment again.
[Environment]::SetEnvironmentVariable('LCI_SETUP', $null, 'User')
