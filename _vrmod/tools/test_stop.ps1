# Ends a test run started by test_start.bat: stops only the test game (its PID from backup\test_start.out), puts the
# saves back from that run's backup and checks them, deletes the MockXR dumps, resets the MockXR pose and the command file.
# (The PowerShell twin of vrstop.sh, for sessions that can only start files.)
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$out = Join-Path $root '_vrmod\backup\test_start.out'
$text = if (Test-Path $out) { Get-Content $out -Raw } else { '' }
if ($text -match 'pid (\d+), saves backed up to (.+)') {
    $id = [int]$Matches[1]; $bak = $Matches[2].Trim()
    $p = Get-Process -Id $id -ErrorAction SilentlyContinue
    if ($p -and $p.ProcessName -eq 'TFOC') { Stop-Process -Id $id -Force; "killed $id"; Start-Sleep 3 } else { "the test game ($id) is not running" }
    $saves = Join-Path $root 'TransGame\SaveData'
    if (Test-Path $bak) {
        Copy-Item (Join-Path $bak '*') $saves -Recurse -Force
        $bad = 0
        Get-ChildItem $bak -Recurse -File | ForEach-Object {
            $rel = $_.FullName.Substring($bak.Length).TrimStart('\')
            $dst = Join-Path $saves $rel
            if (-not (Test-Path $dst) -or (Get-FileHash $_.FullName).Hash -ne (Get-FileHash $dst).Hash) { $bad++; "DIFFERS: $rel" }
        }
        if ($bad -eq 0) { "saves restored from $bak (hashes match)" } else { "saves NOT fully restored: $bad files differ" }
    } else { "no save backup at $bak" }
} else { "no test run recorded in $out" }
$cmd = Join-Path $root 'BinariesVR\tfocvr_cmd.txt'
if (Test-Path $cmd) { Remove-Item $cmd }
$mock = 'C:\Games\Transformers - War for Cybertron\_vrmod\tools\mockxr'
$n = @(Get-ChildItem $mock -Filter *.bmp -ErrorAction SilentlyContinue).Count
Remove-Item (Join-Path $mock '*.bmp') -ErrorAction SilentlyContinue
[IO.File]::WriteAllText((Join-Path $mock 'mockxr_pose.txt'), "head 0 0 0 0 0`r`n")
"$n MockXR dumps removed, pose reset"
"done"
