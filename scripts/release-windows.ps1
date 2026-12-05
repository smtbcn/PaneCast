# PaneCast — Windows Sürüm Paketleme Betiği
# AGENTS.md kuralı: VERSION tek kaynaktır; Windows için "PaneCast-<sürüm>-Windows.zip" üretilir.
param(
    [switch]$SkipBuild,
    # build-driver.ps1 output; the zip ships without a driver when this folder is missing.
    [string]$DriverPackage = (Join-Path $env:USERPROFILE "panecast-build/driver/package")
)

$ErrorActionPreference = "Stop"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8

$RepoRoot = (Get-Item $PSScriptRoot).Parent.FullName
$Version = (Get-Content (Join-Path $RepoRoot "VERSION") -Raw).Trim()

Write-Host "=== PaneCast Windows Paketleme ===" -ForegroundColor Cyan
Write-Host "Sürüm: $Version"

# 1. winApp.rc dosyasını VERSION ile güncelle/doğrula
Write-Host "Kaynak dosyası doğrulanıyor (gen-win-res.py)..."
py (Join-Path $RepoRoot "scripts\gen-win-res.py")

# 2. winApp.exe derle
if (-not $SkipBuild) {
    Write-Host "Windows yayıncısı derleniyor (build-windows.ps1)..."
    & (Join-Path $RepoRoot "scripts\build-windows.ps1") -Target "winApp"
    & (Join-Path $RepoRoot "scripts\build-windows.ps1") -Target "winCore"
}

$ExePath = Join-Path $RepoRoot "artifacts\build\winApp.exe"
if (-not (Test-Path $ExePath)) {
    Write-Error "Derlenmiş exe bulunamadı: $ExePath"
    exit 1
}

# 3. Dağıtım klasörünü hazırla
$DistDir = Join-Path $RepoRoot "dist"
New-Item -ItemType Directory -Force -Path $DistDir | Out-Null

$StageDir = Join-Path $RepoRoot "artifacts\stage-windows"
if (Test-Path $StageDir) { Remove-Item -Recurse -Force $StageDir }
New-Item -ItemType Directory -Force -Path $StageDir | Out-Null

# Exe adını PaneCast.exe olarak kopyala
Copy-Item $ExePath (Join-Path $StageDir "PaneCast.exe")

# Sanal ekran sürücüsü (TV ekranı modu): driver/ klasörü + kurulum betiği + winCore.exe.
# Sürücü paketi yoksa uyar ve sürücüsüz paketle (uygulama monitör seçiciye döner).
$DriverFiles = @("PaneCastDisplay.dll", "PaneCastDisplay.inf", "PaneCastDisplay.cat", "PaneCastTestSigning.cer")
$DriverReady = (Test-Path $DriverPackage) -and
    -not ($DriverFiles | Where-Object { -not (Test-Path (Join-Path $DriverPackage $_)) })
$CoreExe = Join-Path $RepoRoot "artifacts\build\winCore.exe"
if ($DriverReady -and (Test-Path $CoreExe)) {
    $DriverStage = Join-Path $StageDir "driver"
    New-Item -ItemType Directory -Force -Path $DriverStage | Out-Null
    foreach ($f in $DriverFiles) { Copy-Item (Join-Path $DriverPackage $f) $DriverStage }
    Copy-Item $CoreExe (Join-Path $StageDir "winCore.exe")
    Copy-Item (Join-Path $RepoRoot "scripts\install-display.ps1") (Join-Path $StageDir "install-display.ps1")
    Write-Host "Sürücü paketi zip'e eklendi: $DriverPackage"
} else {
    Write-Warning "Sürücü paketi bulunamadı ya da eksik ($DriverPackage); önce scripts\build-driver.ps1 koşulmalı. Zip sürücüsüz paketleniyor (TV ekranı modu monitör seçiciye döner)."
}

# 4. Zip arşivini üret
$ZipPath = Join-Path $DistDir "PaneCast-$Version-Windows.zip"
if (Test-Path $ZipPath) { Remove-Item -Force $ZipPath }

Write-Host "Arşiv oluşturuluyor: $ZipPath..."
Compress-Archive -Path "$StageDir\*" -DestinationPath $ZipPath -Force

# 5. SHA256 Özeti hesapla
$Hash = (Get-FileHash -Path $ZipPath -Algorithm SHA256).Hash.ToLower()
$Length = (Get-Item $ZipPath).Length

Write-Host "Paketleme tamamlandı!" -ForegroundColor Green
Write-Host "Dosya: $ZipPath"
Write-Host "Boyut: $Length bayt"
Write-Host "SHA256: $Hash"

# Checksum dosyasına ekle
$SumsFile = Join-Path $DistDir "SHA256SUMS.txt"
$Line = "$Hash  PaneCast-$Version-Windows.zip"
if (Test-Path $SumsFile) {
    # Eğer varsa eski satırı temizle ve yenisini ekle
    $Lines = Get-Content $SumsFile | Where-Object { $_ -notmatch "PaneCast-.*-Windows\.zip" }
    $Lines += $Line
    $Lines | Set-Content -Path $SumsFile -Encoding utf8
} else {
    $Line | Set-Content -Path $SumsFile -Encoding utf8
}

Write-Host "SHA256SUMS.txt güncellendi."
