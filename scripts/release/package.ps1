# Builds dist\beegfs-client-<Version>-win64.zip from the Release build and the
# staged self-built WinFsp runtime. Run after:
#   cmake --preset windows-msvc-release
#   cmake --build --preset windows-msvc-release --target beegfs_mount
param([string]$Version = "0.3.28")
$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
$stage = Join-Path $root "dist\beegfs-win64"
$zip = Join-Path $root "dist\beegfs-client-$Version-win64.zip"
$exe = Join-Path $root "out\build\release\Release\beegfs_mount.exe"
$rt = Join-Path $root "runtime\winfsp"

New-Item -ItemType Directory -Force -Path $stage | Out-Null
Remove-Item (Join-Path $stage "*") -Force -Recurse
$actual = (& $exe --version) -join ""
if ($actual -notmatch [regex]::Escape($Version)) {
    throw "beegfs_mount reports '$actual', expected version $Version; rebuild before packaging"
}
Copy-Item $exe $stage
Copy-Item (Join-Path $rt "winfsp-x64.dll") $stage
Copy-Item (Join-Path $rt "winfsp-x64.sys") $stage
Copy-Item (Join-Path $rt "winfsp-x64.cer") $stage
# beegfs_mount.exe links the VC++ runtime dynamically. Ship it app-local so a clean
# Windows install works without the VC++ 2015-2022 redistributable.
foreach ($dll in "msvcp140.dll", "msvcp140_1.dll", "msvcp140_2.dll",
                 "msvcp140_atomic_wait.dll", "vcruntime140.dll", "vcruntime140_1.dll") {
    Copy-Item (Join-Path $env:WINDIR "System32\$dll") $stage
}
Copy-Item (Join-Path $root "packaging\win64\*") $stage
Compress-Archive -Path (Join-Path $stage "*") -DestinationPath $zip -Force
Write-Host "Created $zip"
