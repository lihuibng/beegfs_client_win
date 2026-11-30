# Post-reboot / post-install verification for the BeeGFS Windows client.
# usage:
#   powershell -File scripts/verify/after-reboot.ps1 -CheckOnly
#   powershell -File scripts/verify/after-reboot.ps1 -Drive X: -Server 192.0.2.20
param(
    [string]$Drive = "X:",
    [string]$Server = "192.0.2.20",
    [switch]$CheckOnly
)
$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
Set-Location $root
$failed = $false

function Check([string]$label, [scriptblock]$body) {
    try { & $body; Write-Host "PASS $label" }
    catch { Write-Host "FAIL $label ($_)"; $script:failed = $true }
}

Check "driver service running" {
    $state = (sc.exe query WinFsp | Select-String "STATE").ToString()
    if ($state -notmatch "RUNNING") { throw $state.Trim() }
}
Check "driver hash (cache-purge build)" {
    $sys = Join-Path $root "runtime\winfsp\winfsp-x64.sys"
    $hash = (Get-FileHash $sys -Algorithm SHA256).Hash
    if ($hash -ne "6EAD58F42984FF95B0D20DF7F3EFB66E0BEBC73ABFFF060EAA28B143B4F9E31B") {
        throw "unexpected hash $hash"
    }
}
Check "beegfs_mount version" {
    $exe = Join-Path $root "out\build\release\Release\beegfs_mount.exe"
    if (-not (Test-Path $exe)) { $exe = Join-Path $root "dist\beegfs-win64\beegfs_mount.exe" }
    $version = (& $exe --version)
    if ($version -notmatch "0\.3\.8") { throw $version }
    Write-Host "  $version"
}
if ($CheckOnly) {
    if ($failed) { exit 1 }
    Write-Host "check-only: PASS"
    exit 0
}

$exe = Join-Path $root "out\build\release\Release\beegfs_mount.exe"
if (-not (Test-Path $exe)) { $exe = Join-Path $root "dist\beegfs-win64\beegfs_mount.exe" }
$mount = Start-Process -FilePath $exe -ArgumentList $Drive, $Server -PassThru `
    -RedirectStandardOutput "build\verify-mount.log" -RedirectStandardError "build\verify-mount.err"
try {
    Start-Sleep -Seconds 6
    Check "mount and hello.txt" {
        $text = Get-Content "$Drive\win-test\hello.txt" -ErrorAction Stop
        if ($text -ne "hello") { throw "unexpected content '$text'" }
    }
    $invalidation = Join-Path $root "out\build\tests\Debug\handle_invalidation_test.exe"
    if (Test-Path $invalidation) {
        Check "handle invalidation" {
            & $invalidation $Drive $Server
            if ($LASTEXITCODE -ne 0) { throw "exit $LASTEXITCODE" }
        }
    }
    $mmap = Join-Path $root "out\build\tests\Debug\mmap_cross_client_test.exe"
    if (Test-Path $mmap) {
        Check "cross-client mmap freshness" {
            $output = & $mmap $Drive $Server
            if ($LASTEXITCODE -ne 0 -or ($output -join "`n") -match "STALE") {
                throw ($output -join " ")
            }
        }
    }
} finally {
    if (-not $mount.HasExited) { Stop-Process -Id $mount.Id -Force }
}
if ($failed) { Write-Host "RESULT: FAILED"; exit 1 }
Write-Host "RESULT: PASSED"
exit 0
