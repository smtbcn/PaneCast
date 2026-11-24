# PaneCast — Windows Sürüm Paketleme Betiği
# AGENTS.md kuralı: VERSION tek kaynaktır; Windows için "PaneCast-<sürüm>-Windows.zip" üretilir.
param(
    [switch]$SkipBuild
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
