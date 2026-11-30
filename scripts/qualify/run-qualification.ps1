# One-command qualification runner. Tests must be explicitly authorized before using the
# long modes; this script only orchestrates existing tools and records logs.
# usage:
#   powershell -File scripts/qualify/run-qualification.ps1 -Mode quick
#   powershell -File scripts/qualify/run-qualification.ps1 -Mode duplex2h
#   powershell -File scripts/qualify/run-qualification.ps1 -Mode stress10h
param(
    [ValidateSet("quick", "duplex2h", "stress10h")][string]$Mode = "quick",
    [string]$Server = "192.0.2.20",
    [string]$Drive = "X:"
)
$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
Set-Location $root
$stamp = Get-Date -Format "yyyyMMdd-HHmmss"
$log = Join-Path $root "build\qualification-$Mode-$stamp.log"
New-Item -ItemType Directory -Force -Path (Split-Path $log) | Out-Null
$failed = $false

function Log([string]$text) {
    $line = "[{0}] {1}" -f (Get-Date -Format "HH:mm:ss"), $text
    $line | Tee-Object -FilePath $log -Append
}

function Run([string]$label, [scriptblock]$body) {
    Log "== $label"
    try { & $body; if ($LASTEXITCODE -ne 0) { throw "$label exit $LASTEXITCODE" } }
    catch { Log "FAIL: $label ($_)"; $script:failed = $true; throw }
}

function Cleanup {
    Log "cleanup"
    Get-Process beegfs_mount -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Seconds 2
    $clean = Join-Path $root "out\build\tests\Debug\live_clean_clients.exe"
    if (Test-Path $clean) { & $clean $Server 'winclient-' | Out-Null }
}

try {
    # The lab has no license library and warns after 5 registered clients. Clear stale
    # winclient-* nodes left by killed tests before registering more.
    $clean = Join-Path $root "out\build\tests\Debug\live_clean_clients.exe"
    if (Test-Path $clean) { & $clean $Server 'winclient-' | Out-Null }

    if ($Mode -eq "quick") {
        Run "unit tests" { & ctest --preset windows-tests --output-on-failure }
        $asanPath = Join-Path $env:VCToolsInstallDir "bin\Hostx64\x64"
        Run "asan build" { & cmake --build --preset windows-asan }
        Run "asan tests" {
            $env:PATH = "$asanPath;$env:PATH"
            & ctest --preset windows-asan --output-on-failure
        }
        foreach ($test in "live_discovery", "live_read", "live_mutation", "live_write",
                           "live_invalidation", "live_twoclient", "live_locks") {
            Run $test { & (Join-Path $root "out\build\tests\Debug\$test.exe") $Server }
        }
        Run "packaged mount" {
            $zip = Get-ChildItem (Join-Path $root "dist\beegfs-client-*-win64.zip") |
                   Where-Object { $_.Name -notmatch 'consistency-tests' } |
                   Sort-Object LastWriteTime | Select-Object -Last 1
            $stage = Join-Path $root "build\qualify-stage"
            Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
            Expand-Archive -Force $zip.FullName $stage
            $mount = Start-Process (Join-Path $stage "beegfs_mount.exe") `
                -ArgumentList $Drive, $Server -PassThru
            Start-Sleep -Seconds 6
            if (-not (Get-PSDrive -Name $Drive.TrimEnd(':'))) { throw "mount failed" }
            try {
                & (Join-Path $root "out\build\tests\Debug\handle_invalidation_test.exe") $Drive $Server
                if ($LASTEXITCODE -ne 0) { throw "handle_invalidation failed" }
                & (Join-Path $root "out\build\tests\Debug\mmap_test.exe") $Drive
                if ($LASTEXITCODE -ne 0) { throw "mmap failed" }
                $tests = Join-Path $root "build\winfsp-src\build\VStudio\testing\build\Release\winfsp-tests-x64.exe"
                & $tests --external --resilient $Drive
                if ($LASTEXITCODE -ne 0) { throw "winfsp-tests failed" }
            } finally {
                if (-not $mount.HasExited) { Stop-Process -Id $mount.Id -Force }
            }
        }
    }
    elseif ($Mode -eq "duplex2h") {
        Run "duplex 2h" {
            $env:BEEGFS_BENCH_CHUNK = "4194304"
            $env:BEEGFS_STORAGE_CONCURRENCY = "24"
            $env:BEEGFS_WRITE_WORKERS = "12"
            $env:BEEGFS_READ_WORKERS = "12"
            & (Join-Path $root "out\build\release\Release\bench.exe") duplex $Server 64 8 7200
        }
    }
    else {
        Run "stress 10h" {
            $env:BEEGFS_STORAGE_CONCURRENCY = "4"
            & (Join-Path $root "out\build\release\Release\stress_fs.exe") $Server 8 36000
        }
    }
}
catch {
    Log "QUALIFICATION FAILED: $_"
}
finally {
    Cleanup
}
if ($failed) { Log "RESULT: FAILED ($log)"; exit 1 }
Log "RESULT: PASSED ($log)"
exit 0
