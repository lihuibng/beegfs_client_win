# Restart probe: hold a written-but-unflushed handle across a BeeGFS server restart.
# Run while the server is restarted by the operator, then read the log:
#   powershell -ExecutionPolicy Bypass -File scripts/verify/restart-probe.ps1 -Drive X: -Server 192.0.2.20
# Readiness checks mgmtd 8008, meta 8005 and storage 8003 directly (not the mount cache).
# Exit codes: 0 = outage seen and recovery verified; 2 = no outage detected (test did not
# run); 1 = setup or post-restart recovery failed.
param(
    [string]$Drive = "X:",
    [string]$Server = "192.0.2.20",
    [string]$ProbeExe = "",
    [int]$TimeoutMinutes = 30
)
$ErrorActionPreference = "Continue"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
$log = Join-Path $root "build\restart-probe.log"
if (-not $ProbeExe) { $ProbeExe = Join-Path $root "tests\protocol\probe\probe.exe" }

function Log([string]$text) {
    ("{0} {1}" -f (Get-Date -Format o), $text) | Tee-Object -FilePath $log -Append
}
function PortUp([int]$port) {
    $client = New-Object System.Net.Sockets.TcpClient
    try {
        $task = $client.ConnectAsync($Server, $port)
        if (-not $task.Wait(1000) -or -not $client.Connected) { return $false }
        return $true
    } catch {
        return $false
    } finally {
        $client.Close()
    }
}
function ServerUp {
    return (PortUp 8008) -and (PortUp 8005) -and (PortUp 8003)
}

for ($i = 0; $i -lt 120; ++$i) {
    if (Test-Path ($Drive + "\")) { break }
    Start-Sleep -Milliseconds 500
}
if (-not (Test-Path ($Drive + "\"))) { Log "mount never appeared"; exit 1 }
if (-not (Test-Path $ProbeExe)) { Log "missing probe: $ProbeExe"; exit 1 }

$path = Join-Path ($Drive + "\") "win-mut\restart-probe.bin"
try {
    $fs = [System.IO.File]::Open($path, "Create", "ReadWrite", "ReadWrite")
    $base = New-Object byte[] (1MB)
    for ($i = 0; $i -lt $base.Length; ++$i) { $base[$i] = 0x41 }
    $fs.Write($base, 0, $base.Length)
    $fs.Flush($true)
    $fs.Close()
    Log "baseline 1MiB write+flush OK"
} catch {
    Log "baseline FAILED: $($_.Exception.Message)"
    exit 1
}

try {
    $dirty = [System.IO.File]::Open($path, "Open", "ReadWrite", "ReadWrite")
    $pending = New-Object byte[] (256KB)
    for ($i = 0; $i -lt $pending.Length; ++$i) { $pending[$i] = 0x42 }
    $dirty.Write($pending, 0, $pending.Length)
    $dirty.Flush($false)  # hand to the OS, do not fsync
    Log "wrote 256KiB without fsync; handle stays open"
} catch {
    Log "dirty setup FAILED: $($_.Exception.Message)"
    exit 1
}

$downStreak = 0
$seenOutage = $false
$recovered = $false
$deadline = (Get-Date).AddMinutes($TimeoutMinutes)
while ((Get-Date) -lt $deadline) {
    if (ServerUp) {
        $downStreak = 0
        if ($seenOutage) { $recovered = $true; break }
    } else {
        ++$downStreak
        if ($downStreak -ge 2 -and -not $seenOutage) {
            Log "server ports unavailable for two probes; outage detected"
            $seenOutage = $true
        }
    }
    Start-Sleep -Seconds 2
}

if (-not $seenOutage) {
    Log "no outage detected within $TimeoutMinutes min; nothing verified"
    try { $dirty.Close() } catch { }
    Remove-Item $path -Force -ErrorAction SilentlyContinue
    exit 2
}

try {
    $dirty.Flush($true)
    Log "dirty flush after restart: OK"
} catch {
    Log "dirty flush after restart: FAILED -> $($_.Exception.Message)"
}
try { $dirty.Close() } catch { }

$exitCode = 0
if ($recovered) {
    try {
        $r = [System.IO.File]::Open($path, "Open", "ReadWrite", "ReadWrite")
        $rb = New-Object byte[] (4096)
        for ($i = 0; $i -lt $rb.Length; ++$i) { $rb[$i] = 0x43 }
        $r.Write($rb, 0, $rb.Length)
        $r.Flush($true)
        $r.Close()
        $all = [System.IO.File]::ReadAllBytes($path)
        Log ("post-restart write+flush OK length={0} first=0x{1}" -f $all.Length,
             [Convert]::ToString($all[0], 16))
    } catch {
        Log "post-restart write FAILED -> $($_.Exception.Message)"
        $exitCode = 1
    }
} else {
    Log "outage seen but server did not become ready before the deadline"
    $exitCode = 1
}
Remove-Item $path -Force -ErrorAction SilentlyContinue
Log ("probe done (exit {0})" -f $exitCode)
exit $exitCode
