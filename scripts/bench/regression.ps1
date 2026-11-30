# Performance regression check (M9). Runs the Release bench and fails when throughput
# falls below conservative floors. Thresholds are from the 2026-11-19 lab runs at 4
# threads; adjust only with a new recorded baseline in docs/bench/PERFORMANCE.md.
# usage: powershell -File scripts/bench/regression.ps1 -Exe out/build/release/Release/bench.exe `
#                     [-Server 192.0.2.20] [-Drive X:]
param(
    [Parameter(Mandatory = $true)][string]$Exe,
    [string]$Server = "192.0.2.20",
    [string]$Drive = ""
)

$ErrorActionPreference = "Stop"
$failed = $false

function Get-Throughput([string]$line) {
    if ($line -match '= ([0-9.]+) MiB/s') { return [double]$Matches[1] }
    return $null
}

function Check-Mode([string]$mode, [string]$target, [double]$minWrite, [double]$minRead) {
    Write-Host "== $mode =="
    $output = & $Exe $mode $target 128 4 2>&1
    $output | ForEach-Object { Write-Host $_ }
    $write = $null
    $read = $null
    foreach ($line in $output) {
        if ($line -match '^(proto|drive) write\+flush:') { $write = Get-Throughput $line }
        if ($line -match '^(proto|drive) read:') { $read = Get-Throughput $line }
    }
    if ($null -eq $write -or $null -eq $read) {
        Write-Host "FAIL: could not parse write/read throughput ($mode)" -ForegroundColor Red
        $script:failed = $true
        return
    }
    if ($write -lt $minWrite) {
        Write-Host "FAIL: write $write MiB/s < floor $minWrite ($mode)" -ForegroundColor Red
        $script:failed = $true
    }
    if ($read -lt $minRead) {
        Write-Host "FAIL: read $read MiB/s < floor $minRead ($mode)" -ForegroundColor Red
        $script:failed = $true
    }
}

Check-Mode "proto" $Server 60 95
if ($Drive -ne "") {
    $driveArg = if ($Drive.EndsWith(":")) { $Drive } else { "${Drive}:" }
    Check-Mode "drive" $driveArg 68 90
} else {
    Write-Host "drive mode skipped (no -Drive)"
}

if ($failed) {
    Write-Host "PERFORMANCE REGRESSION" -ForegroundColor Red
    exit 1
}
Write-Host "performance floors met" -ForegroundColor Green
exit 0
