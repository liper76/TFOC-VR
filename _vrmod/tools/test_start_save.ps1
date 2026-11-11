# Like run_test.ps1 -NoContinue, but the game starts on another save: the current saves are backed up first (that
# backup is what test_stop.ps1 puts back), then the files of -From (a _vrmod\backup\saves_* folder) replace them.
# For tests that need an earlier checkpoint (e.g. saves_20261108_221857: chapter II OBJ06, the lever and the turret).
param([Parameter(Mandatory = $true)][string]$From)
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$bin = Join-Path $root 'BinariesVR'
if (Get-Process TFOC -ErrorAction SilentlyContinue) { "TFOC is already running - not starting"; exit 1 }
$src = Join-Path $root ('_vrmod\backup\' + $From)
if (-not (Test-Path $src)) { "no such save backup: $src"; exit 1 }
$saves = Join-Path $root 'TransGame\SaveData'
$bak = Join-Path $root ('_vrmod\backup\saves_' + (Get-Date -Format 'yyyyMMdd_HHmmss'))
Copy-Item $saves $bak -Recurse
Copy-Item (Join-Path $src '*') $saves -Recurse -Force
$cmd = Join-Path $bin 'tfocvr_cmd.txt'
if (Test-Path $cmd) { Remove-Item $cmd }
$psi = New-Object System.Diagnostics.ProcessStartInfo (Join-Path $bin 'TFOC.exe')
$psi.WorkingDirectory = $bin
$psi.UseShellExecute = $false
$psi.EnvironmentVariables['XR_RUNTIME_JSON'] = 'C:\Games\Transformers - War for Cybertron\_vrmod\tools\mockxr\mockxr.json'
$psi.EnvironmentVariables['TFOCVR_OFFSCREEN'] = '1'
$p = [System.Diagnostics.Process]::Start($psi)
"pid $($p.Id), saves backed up to $bak"
"playing the save from $src"
