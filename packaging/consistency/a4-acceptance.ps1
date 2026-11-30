# One-command A4 acceptance for a freshly installed BeeGFS WinFsp client.
# Run on the target machine from an elevated PowerShell:
#   powershell -ExecutionPolicy Bypass -File a4-acceptance.ps1 -PackageDir D:\beegfs-win64 `
#       -TestsDir . -Server 192.0.2.20 -Drive X:
# Writes A4-REPORT.txt in the current directory and exits non-zero if any check fails.
param(
    [Parameter(Mandatory = $true)][string]$PackageDir,
    [string]$TestsDir = ".",
    [string]$Server = "192.0.2.20",
    [string]$Drive = "X:",
    [string]$ExpectedVersion = "0.3.28",
    [string]$ExpectedSysHash = "6EAD58F42984FF95B0D20DF7F3EFB66E0BEBC73ABFFF060EAA28B143B4F9E31B"
)
$ErrorActionPreference = "Stop"
$report = Join-Path (Get-Location) "A4-REPORT.txt"
$failures = 0

function Say([string]$text) {
    $text | Tee-Object -FilePath $report -Append
}
function Check([string]$label, [scriptblock]$body) {
    try {
        $result = & $body
        Say ("PASS {0}: {1}" -f $label, $result)
    } catch {
        $script:failures++
        Say ("FAIL {0}: {1}" -f $label, $_)
    }
}

"" | Out-File -Encoding utf8 $report
Say ("BeeGFS A4 acceptance {0}" -f (Get-Date -Format o))
Say ("host={0} package={1} tests={2} server={3} drive={4}" -f `
    $env:COMPUTERNAME, $PackageDir, $TestsDir, $Server, $Drive)

$mountExe = Join-Path $PackageDir "beegfs_mount.exe"
$tests = (Resolve-Path $TestsDir).Path

Check "package files" {
    foreach ($f in "beegfs_mount.exe", "winfsp-x64.dll", "winfsp-x64.sys") {
        if (-not (Test-Path (Join-Path $PackageDir $f))) { throw "missing $f" }
    }
    "beegfs_mount.exe, winfsp-x64.dll, winfsp-x64.sys present"
}
Check "mount version" {
    $version = (& $mountExe --version) -join ""
    if ($version -notmatch [regex]::Escape($ExpectedVersion)) {
        throw "version '$version' does not contain $ExpectedVersion"
    }
    $version
}
Check "driver hash" {
    $hash = (Get-FileHash (Join-Path $PackageDir "winfsp-x64.sys") -Algorithm SHA256).Hash
    if ($hash -ne $ExpectedSysHash) { throw "driver hash $hash != $ExpectedSysHash" }
    $hash
}
Check "WinFsp service" {
    $state = (sc.exe query WinFsp | Select-String "STATE").Line.Trim()
    if ($state -notmatch "RUNNING") { throw $state }
    $state
}
Check "loaded driver" {
    # The file hash above only proves what is shipped. The mount uses the service
    # image, so hash that file too: a stock driver silently leaves mapped pages stale.
    $qc = (& sc.exe qc WinFsp) -join "`n"
    $line = ($qc -split "`n" | Where-Object { $_ -match "BINARY_PATH_NAME" } |
             Select-Object -First 1)
    if (-not $line) { throw "no BINARY_PATH_NAME in sc qc WinFsp" }
    $image = ($line -replace '^\s*BINARY_PATH_NAME\s*:\s*', '').Trim()
    if ($image -match '^\\\?\?\\') { $image = $image.Substring(4) }
    if (-not (Test-Path -LiteralPath $image)) { throw "service image $image not found" }
    $hash = (Get-FileHash -LiteralPath $image -Algorithm SHA256).Hash
    if ($hash -ne $ExpectedSysHash) {
        throw "service loads $image with hash $hash, not the patched driver"
    }
    "loaded $image ($hash)"
}

$mountedHere = Test-Path ($Drive + "\")
$mount = $null
$asyncMount = $null
if ($failures -eq 0 -and -not $mountedHere) {
    Say "mounting $Drive"
    $mount = Start-Process $mountExe -ArgumentList $Drive, $Server -PassThru -WindowStyle Hidden
    $ready = $false
    for ($i = 0; $i -lt 30; ++$i) {
        Start-Sleep -Seconds 1
        if (Test-Path ($Drive + "\")) { $ready = $true; break }
    }
    if (-not $ready) { $failures++; Say "FAIL mount: drive did not appear" }
}

try {
    if ($failures -eq 0) {
        Check "mount log readable while mounted" {
            $log = "C:\ProgramData\beegfs-win-mount.log"
            if (-not (Test-Path -LiteralPath $log)) { throw "missing $log" }
            $tail = Get-Content -LiteralPath $log -Tail 1 -ErrorAction Stop
            if (-not $tail) { throw "mount log is empty" }
            "readable: " + $tail.Substring(0, [Math]::Min(40, $tail.Length))
        }
        Check "hello.txt" {
            $text = Get-Content (Join-Path ($Drive + "\") "win-test\hello.txt") -Raw
            if ($text.Trim() -ne "hello") { throw "unexpected content '$text'" }
            $text.Trim()
        }
        foreach ($test in "handle_invalidation_test", "acl_invalidation_test", "mmap_test",
                         "mmap_dirty_conflict_test", "append_race_test") {
            $exe = Join-Path $tests "$test.exe"
            if (-not (Test-Path $exe)) { $failures++; Say "FAIL ${test}: missing $exe"; continue }
            Check $test {
                $output = & $exe $Drive $Server 2>&1
                if ($LASTEXITCODE -ne 0) { throw (($output | Select-Object -Last 4) -join "; ") }
                ($output | Select-Object -Last 1)
            }
        }
        $cross = Join-Path $tests "mmap_cross_client_test.exe"
        if (Test-Path $cross) {
            Check "mmap_cross_client_test" {
                $output = & $cross $Drive $Server 2>&1
                if ($LASTEXITCODE -ne 0) { throw (($output | Select-Object -Last 4) -join "; ") }
                ($output | Select-Object -Last 1)
            }
        }
        $conformance = Join-Path $tests "winfsp-tests-x64.exe"
        if (Test-Path $conformance) {
            Check "winfsp-tests" {
                # The external suite uses the current directory and creates its own
                # fixed names; a path argument is a test filter (zero tests, exit 0).
                # Run it in a fresh directory so leftovers and the package's data do not
                # collide with its create tests.
                $testRoot = Join-Path ($Drive + "\") ("winfsp-tests-" + [guid]::NewGuid().ToString("N").Substring(0, 8))
                New-Item -ItemType Directory -Path $testRoot | Out-Null
                # Declared divergences (docs/KNOWN_LIMITATIONS.md): ADS/streams, byte-based
                # name limit, external-suite case-insensitive lookup, non-symlink reparse
                # tags, 100 ns timestamp precision, exact NTFS SDDL, and the symlink buffer
                # conformance tests. Everything else must pass.
                $skip = @(
                    "-stream_*", "-create_namelen_test", "-querydir_namelen_test",
                    "-getfileinfo_name_test", "-reparse_guid_test", "-reparse_nfs_test",
                    "-getfileinfo_test", "-setfileinfo_test", "-setsecurity_test",
                    "-reparse_symlink_test", "-reparse_symlink_relative_test"
                )
                try {
                    Push-Location $testRoot
                    try {
                        $output = & $conformance --external --resilient --no-abort --tap @skip 2>&1
                        $code = $LASTEXITCODE
                    } finally {
                        Pop-Location
                    }
                } finally {
                    Remove-Item $testRoot -Recurse -Force -ErrorAction SilentlyContinue
                }
                $notOk = @($output | Where-Object { $_ -match '^not ok' })
                if ($code -ne 0 -or $notOk.Count -gt 0) {
                    throw (($notOk + $output | Select-Object -Last 6) -join "; ")
                }
                "applicable conformance suite passed ($($skip.Count) declared exceptions)"
            }
        }
        # Flush-vs-queued-write needs a mount with an injected async write delay, so use a
        # short-lived second mount and keep the delay away from the conformance run above.
        $asyncExe = Join-Path $tests "async_flush_test.exe"
        if (-not (Test-Path $asyncExe)) {
            $failures++
            Say "FAIL async_flush_test: missing $asyncExe"
        } elseif (Test-Path "Y:\") {
            $failures++
            Say "FAIL async_flush_test: Y: is in use; free it and rerun"
        } else {
            Say "mounting Y: with BEEGFS_ASYNC_WRITE_DELAY_MS=1000"
            $env:BEEGFS_ASYNC_WRITE_DELAY_MS = "1000"
            $asyncMount = Start-Process $mountExe -ArgumentList "Y:", $Server -PassThru -WindowStyle Hidden
            $ready = $false
            for ($i = 0; $i -lt 30; ++$i) {
                Start-Sleep -Seconds 1
                if (Test-Path "Y:\") { $ready = $true; break }
            }
            if ($ready) {
                Check "async_flush_test" {
                    $output = & $asyncExe "Y:" $Server 2>&1
                    if ($LASTEXITCODE -ne 0) { throw (($output | Select-Object -Last 4) -join "; ") }
                    ($output | Select-Object -Last 1)
                }
            } else {
                $failures++
                Say "FAIL async mount: Y: did not appear"
            }
            Remove-Item Env:\BEEGFS_ASYNC_WRITE_DELAY_MS -ErrorAction SilentlyContinue
        }
    }
}
finally {
    if ($null -ne $asyncMount -and -not $asyncMount.HasExited) {
        Stop-Process -Id $asyncMount.Id -Force
    }
    if ($null -ne $mount -and -not $mount.HasExited) { Stop-Process -Id $mount.Id -Force }
}

Say ("RESULT: {0} ({1} failure(s))" -f ($(if ($failures -eq 0) { "PASS" } else { "FAIL" })), $failures)
Say ("report: {0}" -f $report)
if ($failures -ne 0) { exit 1 }
exit 0
