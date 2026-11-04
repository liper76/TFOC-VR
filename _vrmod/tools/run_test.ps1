# Test run on MockXR: backs up the saves, starts BinariesVR\TFOC.exe off screen, presses A at the title / Continue
# so the last checkpoint loads (about 75 s to gameplay). Prints the game's PID.
# run_test.ps1 [-NoContinue] [-ContinueAt 70]
param([switch]$NoContinue, [int]$ContinueAt = 70, [switch]$OnScreen)
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$bin = Join-Path $root 'BinariesVR'
if (Get-Process TFOC -ErrorAction SilentlyContinue) { "TFOC is already running - not starting"; exit 1 }
# Fall of Cybertron keeps its saves in the game folder (Documents\My Games\Transformers is War for Cybertron's)
$saves = Join-Path $root 'TransGame\SaveData'
$bak = Join-Path $root ('_vrmod\backup\saves_' + (Get-Date -Format 'yyyyMMdd_HHmmss'))
Copy-Item $saves $bak -Recurse
$cmd = Join-Path $bin 'tfocvr_cmd.txt'
if (Test-Path $cmd) { Remove-Item $cmd }
$psi = New-Object System.Diagnostics.ProcessStartInfo (Join-Path $bin 'TFOC.exe')
$psi.WorkingDirectory = $bin
$psi.UseShellExecute = $false
$psi.EnvironmentVariables['XR_RUNTIME_JSON'] = 'C:\Games\Transformers - War for Cybertron\_vrmod\tools\mockxr\mockxr.json'
if (-not $OnScreen) { $psi.EnvironmentVariables['TFOCVR_OFFSCREEN'] = '1' }
$p = [System.Diagnostics.Process]::Start($psi)
"pid $($p.Id), saves backed up to $bak"
if ($NoContinue) { exit 0 }
Start-Sleep $ContinueAt
[IO.File]::WriteAllText($cmd, "wait 1`npress A 300`n")
"continue pressed"
