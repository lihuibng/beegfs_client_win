# Waits for the lab server to be idle, then runs the performance floor regression.
# The single-file write floor is meaningless while another process on the server is writing:
# require two consecutive 10-minute windows with |free-space change| <= 1 GiB and no other
# winclient-* client registered. usage:
#   powershell -File scripts/bench/wait-idle-and-regress.ps1 [-MaxHours 12] [-Drive X:]
param(
    [string]$Server = "192.0.2.20",
    [string]$Drive = "X:",
    [int]$MaxHours = 12,
    [string]$Exe = "out\build\release\Release\bench.exe"
)
$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
Set-Location $root
$statExe = Join-Path $root "out\build\tests\Debug\live_statfs.exe"
$clientExe = Join-Path $root "out\build\tests\Debug\live_targets.exe"
$mountExe = Join-Path $root "dist\beegfs-win64\beegfs_mount.exe"
$log = Join-Path $root "build\perf-wait.log"

function Log([string]$text) {
    "[{0}] {1}" -f (Get-Date -Format "HH:mm:ss"), $text | Tee-Object -FilePath $log -Append
}

$deadline = (Get-Date).AddHours($MaxHours)
$previous = $null
$stable = 0
while ((Get-Date) -lt $deadline) {
    $free = $null
    foreach ($line in (& $statExe $Server 2>$null)) {
        if ($line -match 'free=(\d+)') { $free = [double]$Matches[1] }
    }
    if ($null -eq $free) {
        Log "statfs failed; retry"
        Start-Sleep -Seconds 600
        continue
    }
    $testClients = [bool](& $clientExe $Server --clients 2>$null | Select-String 'winclient-')
    $delta = 0
    if ($null -ne $previous) {
        $delta = $free - $previous
        if ([math]::Abs($delta) -le 1GB -and -not $testClients) { $stable++ } else { $stable = 0 }
    }
    Log ("free={0:N0} GiB delta={1:N1} GiB stable={2} clients={3}" -f `
        ($free / 1GB), ($delta / 1GB), $stable, $testClients)
    if ($stable -ge 2) { break }
    $previous = $free
    Start-Sleep -Seconds 600
}
if ($stable -lt 2) {
    Log "TIMEOUT: server did not go idle"
    exit 2
}

$mountedHere = Test-Path ($Drive + "\")
$mount = $null
if (-not $mountedHere) {
    Log "mounting $Drive"
    $mount = Start-Process $mountExe -ArgumentList $Drive, $Server -PassThru -WindowStyle Hidden
    $ready = $false
    for ($i = 0; $i -lt 20; ++$i) {
        Start-Sleep -Seconds 1
        if (Test-Path ($Drive + "\")) { $ready = $true; break }
    }
    if (-not $ready) {
        Log "mount failed"
        if (-not $mount.HasExited) { Stop-Process -Id $mount.Id -Force }
        exit 3
    }
}

try {
    & powershell -NoProfile -ExecutionPolicy Bypass -File `
        (Join-Path $root "scripts\bench\regression.ps1") -Exe $Exe -Server $Server -Drive $Drive |
        Tee-Object -FilePath $log -Append
    $code = $LASTEXITCODE
    Log "regression exit=$code"
    exit $code
}
finally {
    if ($null -ne $mount -and -not $mount.HasExited) {
        Stop-Process -Id $mount.Id -Force
    }
}
