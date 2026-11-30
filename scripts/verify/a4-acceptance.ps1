# Compatibility wrapper: the shipped acceptance script is the single source of truth.
# Run on the target machine from an elevated PowerShell:
#   powershell -ExecutionPolicy Bypass -File a4-acceptance.ps1 -PackageDir D:\beegfs-win64 `
#       -TestsDir . -Server 192.0.2.20 -Drive X:
# Version and driver hash defaults live in the shipped script only.
param(
    [Parameter(Mandatory = $true)][string]$PackageDir,
    [string]$TestsDir = ".",
    [string]$Server = "192.0.2.20",
    [string]$Drive = "X:"
)
$ErrorActionPreference = "Stop"
$shipped = Join-Path $PSScriptRoot "..\..\packaging\consistency\a4-acceptance.ps1"
if (-not (Test-Path $shipped)) {
    Write-Error "shipped acceptance script not found: $shipped"
    exit 1
}
& $shipped -PackageDir $PackageDir -TestsDir $TestsDir -Server $Server -Drive $Drive
if ($null -eq $LASTEXITCODE) {
    Write-Error "shipped acceptance script returned no exit code"
    exit 1
}
exit $LASTEXITCODE
