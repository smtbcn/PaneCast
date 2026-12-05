# PaneCast - virtual display driver setup (Windows 11). Run in an ADMINISTRATOR PowerShell from
# the extracted folder of the VirtualDisplay-TestSigned package:
#   powershell -ExecutionPolicy Bypass -File .\install-display.ps1              install
#   powershell -ExecutionPolicy Bypass -File .\install-display.ps1 -Uninstall   remove everything
# (install-display.cmd does the same; or run Unblock-File on the extracted files first.)
#
# The driver is signed with a self-made TEST certificate: Windows loads it only with test signing
# on (`bcdedit /set testsigning on`, Secure Boot off, restart). Install adds that certificate
# (Code Signing usage only) to this PC's Trusted Root and Trusted Publishers stores; -Uninstall
# removes it again together with the driver package, the device and %ProgramData%\PaneCast.
# Kurulum: surucu test imzalidir; Windows 11, test imzalama acik, yonetici PowerShell gerekir.
param(
    [switch]$Uninstall
)

$ErrorActionPreference = "Stop"
$CertSubject = "CN=PaneCast Test Driver Signing"
$Stores = @("Root", "TrustedPublisher")

function Say([string]$en, [string]$tr) { Write-Host $en; Write-Host "  $tr" }
function Fail([string]$en, [string]$tr, [int]$code) {
    Write-Host "ERROR: $en" -ForegroundColor Red
    Write-Host "  HATA: $tr" -ForegroundColor Red
    exit $code
}

$principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Fail "Run this script in an administrator PowerShell." "Bu betigi yonetici PowerShell'de calistirin." 1
}

$winCore = Join-Path $PSScriptRoot "winCore.exe"
$driverDir = Join-Path $PSScriptRoot "driver"
$inf = Join-Path $driverDir "PaneCastDisplay.inf"
$cer = Join-Path $driverDir "PaneCastTestSigning.cer"
foreach ($p in @($winCore, $inf, $cer)) {
    if (-not (Test-Path $p)) { Fail "Missing: $p" "Eksik: $p" 2 }
}

$thumb = (New-Object System.Security.Cryptography.X509Certificates.X509Certificate2($cer)).Thumbprint

function Remove-PaneCastCerts([string[]]$thumbs, [bool]$bySubject) {
    foreach ($store in $Stores) {
        $path = "Cert:\LocalMachine\$store"
        Get-ChildItem $path | Where-Object {
            $thumbs -contains $_.Thumbprint -or ($bySubject -and $_.Subject -eq $CertSubject)
        } | ForEach-Object { Remove-Item -LiteralPath $_.PSPath -Force }
    }
}

if ($Uninstall) {
    # 1) device, 2) driver package(s) in the driver store, 3) certificates, 4) log folder.
    & $winCore uninstall-display
    $rc = $LASTEXITCODE
    try {
        $pkgs = Get-WindowsDriver -Online -All | Where-Object {
            (Split-Path $_.OriginalFileName -Leaf) -ieq "PaneCastDisplay.inf"
        }
        foreach ($d in $pkgs) {
            pnputil /delete-driver $d.Driver /uninstall /force | Out-Null
            if ($LASTEXITCODE -ne 0) { Write-Warning "Could not delete driver package $($d.Driver) (pnputil $LASTEXITCODE)." }
        }
        Say "Driver packages removed: $(@($pkgs).Count)" "Kaldirilan surucu paketi: $(@($pkgs).Count)"
    } catch {
        Write-Warning "Driver package listing failed: $($_.Exception.Message)"
        if ($rc -eq 0) { $rc = 1 }
    }
    Remove-PaneCastCerts @($thumb) $true
    Say "Test certificate removed from the Trusted Root and Trusted Publishers stores." `
        "Test sertifikasi Guvenilen Kok ve Guvenilen Yayimcilar depolarindan kaldirildi."
    $logDir = Join-Path $env:ProgramData "PaneCast"
    if (Test-Path $logDir) { Remove-Item -LiteralPath $logDir -Recurse -Force -ErrorAction SilentlyContinue }
    if (Test-Path $logDir) { Write-Warning "Could not remove $logDir (a file may still be in use); delete it after a restart." }
    else { Say "Removed $logDir" "Kaldirildi: $logDir" }
    Write-Host ""
    Say "If you turned test signing on only for this driver, turn it off again: bcdedit /set testsigning off (then restart; re-enable Secure Boot in the firmware if you disabled it)." `
        "Test imzalamayi yalniz bu surucu icin actiysaniz kapatin: bcdedit /set testsigning off (sonra yeniden baslatin; bellenimde Secure Boot'u kapattiysaniz geri acin)."
    exit $rc
}

# Windows 11 only: the driver needs UMDF 2.33 (Windows 11 / build 22000+).
$build = [int](Get-ItemProperty "HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion").CurrentBuildNumber
if ($build -lt 22000) {
    Fail "This driver needs Windows 11 (build 22000 or newer); this PC is on build $build. Nothing was changed." `
         "Bu surucu Windows 11 ister (derleme 22000 ve uzeri); bu PC derleme $build. Hicbir sey degistirilmedi." 4
}

# Test signing must be ACTIVE in the running system (locale-independent: boot options in the registry).
$startOptions = (Get-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Control").SystemStartOptions
if (-not ($startOptions -match "(?i)TESTSIGNING")) {
    Fail ("Test signing is not active, so Windows would refuse this test-signed driver. Nothing was changed. " +
          "Turn Secure Boot off in the firmware, run 'bcdedit /set testsigning on', restart, then run this script again.") `
         ("Test imzalama etkin degil; Windows bu test imzali surucuyu reddeder. Hicbir sey degistirilmedi. " +
          "Bellenimde Secure Boot'u kapatin, 'bcdedit /set testsigning on' calistirin, yeniden baslatin, sonra bu betigi tekrar calistirin.") 3
}

# Certificates: remember what was added so a failed install can undo exactly that.
$added = @()
function Has-Cert([string]$store) {
    [bool](Get-ChildItem "Cert:\LocalMachine\$store" | Where-Object { $_.Thumbprint -eq $thumb })
}
try {
    foreach ($store in $Stores) {
        if (Has-Cert $store) { continue }
        certutil -addstore -f $store $cer | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "Could not add the certificate to $store (certutil $LASTEXITCODE)." }
        $added += $store
    }
    & $winCore install-display $inf
    if ($LASTEXITCODE -ne 0) { throw "winCore install-display failed (exit $LASTEXITCODE)." }
} catch {
    foreach ($store in $added) {
        Get-ChildItem "Cert:\LocalMachine\$store" | Where-Object { $_.Thumbprint -eq $thumb } |
            ForEach-Object { Remove-Item -LiteralPath $_.PSPath -Force }
    }
    Fail ("$($_.Exception.Message) The certificate additions of this run were rolled back.") `
         ("Kurulum basarisiz; bu calistirmada eklenen sertifikalar geri alindi.") 5
}
Say "Installed. PaneCast now offers the virtual TV screen. Remove everything with: powershell -ExecutionPolicy Bypass -File .\install-display.ps1 -Uninstall" `
    "Kuruldu. Her seyi kaldirmak icin: powershell -ExecutionPolicy Bypass -File .\install-display.ps1 -Uninstall"
exit 0
