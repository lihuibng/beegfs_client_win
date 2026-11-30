# Runs the fs_semantics suites against NTFS and the BeeGFS mount with the same seed,
# writes JSONL/JUnit/logs and a status comparison. Exit code 1 if either run failed.
#
#   powershell -File scripts/semantics/run-suite.ps1 -Suite all -Seed 1
#   powershell -File scripts/semantics/run-suite.ps1 -Config scripts/semantics/targets.example.json
param(
    [string]$Exe = "",
    [string]$Suite = "all",
    [string]$NtfsRoot = "C:\fs_test\ntfs",
    [string]$BeeGfsRoot = "X:\fs_test\beegfs",
    [uint64]$Seed = 1,
    [int]$StressSeconds = 3,
    [string]$OutDir = "build\semantics",
    [string]$Config = ""
)

$ErrorActionPreference = "Stop"

if ($Config -ne "") {
    $cfg = Get-Content -LiteralPath $Config -Raw | ConvertFrom-Json
    if ($cfg.exe) { $Exe = $cfg.exe }
    if ($cfg.suite) { $Suite = $cfg.suite }
    if ($cfg.ntfs_root) { $NtfsRoot = $cfg.ntfs_root }
    if ($cfg.beegfs_root) { $BeeGfsRoot = $cfg.beegfs_root }
    if ($cfg.seed) { $Seed = [uint64]$cfg.seed }
    if ($cfg.stress_seconds) { $StressSeconds = [int]$cfg.stress_seconds }
    if ($cfg.out_dir) { $OutDir = $cfg.out_dir }
}

$repo = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
if ($Exe -eq "") {
    $Exe = Join-Path $repo "out\build\tests\Debug\fs_semantics.exe"
}
if (-not (Test-Path -LiteralPath $Exe)) {
    throw "fs_semantics.exe not found at $Exe (build the windows-tests preset first)"
}

$stamp = Get-Date -Format "yyyyMMdd-HHmmss"
$runDir = Join-Path $repo (Join-Path $OutDir $stamp)
New-Item -ItemType Directory -Force -Path $runDir, $NtfsRoot | Out-Null

function Invoke-Target {
    param([string]$Name, [string]$Root)
    if (-not (Test-Path -LiteralPath $Root)) {
        New-Item -ItemType Directory -Force -Path $Root | Out-Null
    }
    $jsonl = Join-Path $runDir "$Name-$Suite.jsonl"
    $junit = Join-Path $runDir "$Name-$Suite.xml"
    $log = Join-Path $runDir "$Name-$Suite.log"
    $arguments = @(
        "--target", $Name,
        "--root", $Root,
        "--suite", $Suite,
        "--seed", "$Seed",
        "--stress-seconds", "$StressSeconds",
        "--jsonl", $jsonl,
        "--junit", $junit
    )
    Write-Host "== $Name $Suite (root $Root) =="
    & $Exe @arguments 2>&1 | Tee-Object -FilePath $log | Out-Host
    $code = $LASTEXITCODE
    Write-Host "$Name exit code: $code"
    return [pscustomobject]@{ Name = $Name; Code = $code; Jsonl = $jsonl; Junit = $junit; Log = $log }
}

$results = @()
$results += Invoke-Target -Name "ntfs" -Root $NtfsRoot
$beeGfsRan = $false
$beeGfsQualifier = Split-Path -Qualifier $BeeGfsRoot
if (Test-Path -LiteralPath ($beeGfsQualifier + "\")) {
    $results += Invoke-Target -Name "beegfs" -Root $BeeGfsRoot
    $beeGfsRan = $true
} else {
    Write-Host "BeeGFS mount not present at $beeGfsQualifier; skipped."
}

function Read-Results([string]$path) {
    $map = @{}
    if (-not (Test-Path -LiteralPath $path)) { return $map }
    foreach ($line in Get-Content -LiteralPath $path -Encoding UTF8) {
        if ($line.Trim() -eq "") { continue }
        $obj = $line | ConvertFrom-Json
        $map["$($obj.suite).$($obj.case)"] = $obj
    }
    return $map
}

if ($beeGfsRan) {
    $ntfs = Read-Results (Join-Path $runDir "ntfs-$Suite.jsonl")
    $beegfs = Read-Results (Join-Path $runDir "beegfs-$Suite.jsonl")
    $keys = @($ntfs.Keys + $beegfs.Keys | Sort-Object -Unique)
    $lines = New-Object System.Collections.Generic.List[string]
    $lines.Add("# fs_semantics comparison ($Suite, seed $Seed)")
    $lines.Add("")
    $lines.Add("| case | NTFS | BeeGFS | note |")
    $lines.Add("|---|---|---|---|")
    $differences = 0
    foreach ($key in $keys) {
        $a = if ($ntfs.ContainsKey($key)) { $ntfs[$key].status } else { "-" }
        $b = if ($beegfs.ContainsKey($key)) { $beegfs[$key].status } else { "-" }
        $note = ""
        if ($a -ne $b) {
            $differences++
            $note = "status differs"
            if ($beegfs.ContainsKey($key) -and $beegfs[$key].message) { $note += ": " + $beegfs[$key].message }
        }
        $lines.Add("| $key | $a | $b | $note |")
    }
    $lines.Add("")
    $lines.Add("Differences: $differences of $($keys.Count) cases.")
    Set-Content -LiteralPath (Join-Path $runDir "comparison.md") -Value $lines -Encoding UTF8
    Write-Host "Comparison: $(Join-Path $runDir 'comparison.md')"
}

$failed = @($results | Where-Object { $_.Code -ne 0 })
if ($failed.Count -gt 0) {
    Write-Host "FAILED targets: $($failed.Name -join ', ')"
    exit 1
}
Write-Host "All executed targets passed. Reports under $runDir"
exit 0
