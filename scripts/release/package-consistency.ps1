# Builds dist\beegfs-client-<Version>-consistency-tests-win64.zip from the Release
# test tools, the A4 script and the self-built WinFsp runtime. Build the tools first:
#   cmake --preset windows-msvc-release
#   cmake --build --preset windows-msvc-release
param(
    [string]$Version = "0.3.28",
    [string]$TestsDir = "out\build\release\Release",
    [string]$WinFspTests = "build\winfsp-runtime\winfsp-tests-x64.exe",
    [string]$WinFspRuntime = "runtime\winfsp"
)
$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
$stage = Join-Path $root "dist\beegfs-client-$Version-consistency-tests"
$zip = Join-Path $root "dist\beegfs-client-$Version-consistency-tests-win64.zip"
$tests = Join-Path $root $TestsDir

New-Item -ItemType Directory -Force -Path $stage | Out-Null
Remove-Item (Join-Path $stage "*") -Force -Recurse

Copy-Item (Join-Path $root "packaging\consistency\a4-acceptance.ps1") $stage
Copy-Item (Join-Path $root "packaging\consistency\README-CONSISTENCY-TESTS.txt") $stage
foreach ($test in "acl_invalidation_test", "append_race_test", "async_flush_test",
                  "handle_invalidation_test", "mmap_cross_client_test",
                  "mmap_dirty_conflict_test", "mmap_test") {
    Copy-Item (Join-Path $tests "$test.exe") $stage
}
Copy-Item (Join-Path $root $WinFspTests) $stage
Copy-Item (Join-Path (Join-Path $root $WinFspRuntime) "winfsp-x64.dll") $stage
foreach ($dll in "msvcp140.dll", "msvcp140_1.dll", "msvcp140_2.dll",
                 "msvcp140_atomic_wait.dll", "vcruntime140.dll", "vcruntime140_1.dll") {
    Copy-Item (Join-Path $env:WINDIR "System32\$dll") $stage
}
Compress-Archive -Path (Join-Path $stage "*") -DestinationPath $zip -Force
Write-Host "Created $zip"
