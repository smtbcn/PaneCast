# PaneCast - virtual display driver setup (Windows). Run in an ADMINISTRATOR PowerShell from the
# extracted release folder:
#   ./install-display.ps1              install
#   ./install-display.ps1 -Uninstall   remove
# The driver in this build is signed with a self-made test certificate: Windows loads it only with
# test signing on (`bcdedit /set testsigning on`, Secure Boot off, then restart). See README.
param(
    [switch]$Uninstall
)

$ErrorActionPreference = "Stop"

$principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Write-Error "Run this script in an administrator PowerShell."
    exit 1
}

$winCore = Join-Path $PSScriptRoot "winCore.exe"
$driverDir = Join-Path $PSScriptRoot "driver"
$inf = Join-Path $driverDir "PaneCastDisplay.inf"
$cer = Join-Path $driverDir "PaneCastTestSigning.cer"
foreach ($p in @($winCore, $inf, $cer)) {
    if (-not (Test-Path $p)) { Write-Error "Missing: $p"; exit 2 }
}

$thumb = (New-Object System.Security.Cryptography.X509Certificates.X509Certificate2($cer)).Thumbprint

if ($Uninstall) {
    & $winCore uninstall-display
    $rc = $LASTEXITCODE
    foreach ($store in @("Root", "TrustedPublisher")) { certutil -delstore $store $thumb | Out-Null }
    Write-Host "Test certificate removed from the machine stores."
    exit $rc
}

$testSigning = (bcdedit /enum "{current}" | Select-String -Pattern "testsigning\s+Yes" -Quiet)
if (-not $testSigning) {
    Write-Warning "Test signing is off: Windows will refuse this test-signed driver."
    Write-Warning "Run 'bcdedit /set testsigning on' (Secure Boot must be off), restart, then run this script again."
}

# The test certificate is trusted machine-wide only for as long as the driver is installed.
foreach ($store in @("Root", "TrustedPublisher")) {
    certutil -addstore -f $store $cer | Out-Null
    if ($LASTEXITCODE -ne 0) { Write-Error "Could not add the certificate to $store."; exit 3 }
}

& $winCore install-display $inf
exit $LASTEXITCODE
