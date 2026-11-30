# Preflight checks for a Windows client host before installing or testing.
# Run from an elevated PowerShell:
#   powershell -ExecutionPolicy Bypass -File scripts/verify/preflight.ps1 `
#       -PackageDir D:\beegfs-win64 -Server 192.0.2.20 -Drive X:
# Exit 0 = no FAIL; WARN lines are the platform limits to read.
param(
    [string]$PackageDir = "",
    [string]$Server = "192.0.2.20",
    [string]$Drive = ""
)
$ErrorActionPreference = "Stop"
$script:failures = @()
$script:warnings = @()

function Pass([string]$message) { Write-Host "[PASS] $message" -ForegroundColor Green }
function Warn([string]$message) {
    Write-Host "[WARN] $message" -ForegroundColor Yellow
    $script:warnings += $message
}
function Fail([string]$message) {
    Write-Host "[FAIL] $message" -ForegroundColor Red
    $script:failures += $message
}

$os = Get-CimInstance Win32_OperatingSystem
$build = [int]$os.BuildNumber
Write-Host "OS: $($os.Caption) $($os.Version) build $build"
if ($build -eq 20348) {
    Pass "Windows Server 2022 (10.0.20348): the validated platform"
} elseif ($build -ge 22000) {
    Warn "Windows 11 build $build is not validated; run A4, the semantics suite and winfsp-tests"
} elseif ($build -ge 19041) {
    Warn "Windows 10 build $build is not validated; run A4, the semantics suite and winfsp-tests"
} elseif ($build -ge 17763) {
    Warn "Windows 10 1809 / Server 2019 build $build is not validated; run A4, the semantics suite and winfsp-tests"
} else {
    Fail "Windows build $build predates Windows 10 1809 / Server 2019 and is unsupported"
}

$bcd = (& bcdedit /enum "{current}" 2>$null) -join "`n"
if ($bcd -match "testsigning\s+Yes") {
    Pass "testsigning is on (required by the self-built WinFsp driver)"
} else {
    Warn "testsigning is off; the self-built WinFsp driver will not load"
}

$service = Get-Service WinFsp -ErrorAction SilentlyContinue
if ($null -eq $service) {
    Fail "the WinFsp service is not installed"
} elseif ($service.Status -eq "Running") {
    Pass "the WinFsp service is running"
} else {
    Warn "the WinFsp service state is $($service.Status)"
}
$serviceConfig = (& sc.exe qc WinFsp 2>$null) -join "`n"
$imageLine = ($serviceConfig -split "`n" | Where-Object { $_ -match "BINARY_PATH_NAME" } |
              Select-Object -First 1)
if ($imageLine) {
    $image = ($imageLine -replace '^\s*BINARY_PATH_NAME\s*:\s*', '').Trim()
    if ($image -match '^\\\?\?\\') { $image = $image.Substring(4) }
    if (Test-Path -LiteralPath $image) {
        Pass "the WinFsp service loads $image"
        if ($PackageDir) {
            $shippedSys = Join-Path $PackageDir "winfsp-x64.sys"
            if (Test-Path $shippedSys) {
                $loadedHash = (Get-FileHash -LiteralPath $image -Algorithm SHA256).Hash
                $shippedHash = (Get-FileHash $shippedSys -Algorithm SHA256).Hash
                if ($loadedHash -ne $shippedHash) {
                    Warn "the service loads $image, not the package's winfsp-x64.sys; mapped-page purge needs the package driver"
                } else {
                    Pass "the service loads the package's patched driver"
                }
            }
        }
    } else {
        Warn "the WinFsp service image $image does not exist"
    }
}

$dll = Join-Path $env:ProgramFiles "WinFsp\bin\winfsp-x64.dll"
if (-not (Test-Path $dll)) {
    $dll = Join-Path ${env:ProgramFiles(x86)} "WinFsp\bin\winfsp-x64.dll"
}
if (Test-Path $dll) {
    $hash = (Get-FileHash $dll -Algorithm SHA256).Hash
    Pass "installed WinFsp DLL $hash"
} elseif ($PackageDir -and (Test-Path (Join-Path $PackageDir "winfsp-x64.dll"))) {
    $shipped = Join-Path $PackageDir "winfsp-x64.dll"
    $hash = (Get-FileHash $shipped -Algorithm SHA256).Hash
    Pass "package ships WinFsp DLL $hash"
} else {
    Warn "no installed winfsp-x64.dll; install.bat must register the package's copy"
}

$principal = New-Object Security.Principal.WindowsPrincipal(
    [Security.Principal.WindowsIdentity]::GetCurrent())
if ($principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Pass "the session is elevated"
} else {
    Warn "not elevated; driver install and the firewall outage probes need Administrator"
}

if ($Server) {
    $tcp = New-Object Net.Sockets.TcpClient
    try {
        $task = $tcp.ConnectAsync($Server, 8008)
        if ($task.Wait(3000) -and $tcp.Connected) {
            Pass "mgmtd $Server`:8008 is reachable"
        } else {
            Fail "mgmtd $Server`:8008 is unreachable"
        }
    } catch {
        Fail "mgmtd $Server`:8008 is unreachable: $($_.Exception.Message)"
    } finally {
        $tcp.Dispose()
    }
}

if ($PackageDir) {
    $exe = Join-Path $PackageDir "beegfs_mount.exe"
    if (Test-Path $exe) {
        $version = (& $exe --version) -join ""
        Pass "package $version at $PackageDir"
    } else {
        Fail "beegfs_mount.exe is missing from $PackageDir"
    }
}

if ($Drive) {
    if (Test-Path "$Drive\") {
        Pass "drive $Drive is mounted"
    } else {
        Fail "drive $Drive is not available"
    }
}

Write-Host ""
Write-Host "warnings: $($script:warnings.Count), failures: $($script:failures.Count)"
if ($script:failures.Count -gt 0) {
    foreach ($failure in $script:failures) { Write-Host "FAIL: $failure" }
    exit 1
}
Write-Host "PREFLIGHT PASS (read the WARN lines; they name the untested surface)"
exit 0
