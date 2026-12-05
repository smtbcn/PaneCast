# PaneCast — Windows Sürüm Paketleme Betiği
# AGENTS.md kuralı: VERSION tek kaynaktır; Windows için iki paket üretilir:
#   PaneCast-<sürüm>-Windows.zip                                  PaneCast.exe (sürücüsüz; TV ekranı modu monitör seçici)
#   PaneCast-<sürüm>-Windows-VirtualDisplay-TestSigned.zip        isteğe bağlı sanal ekran sürücüsü + kurulum betiği
# Kullanıcı kararı (05.12.2026): sürücü ana pakete girmez.
param(
    [switch]$SkipBuild,
    # build-driver.ps1 output; the driver package is skipped (with a warning) when this folder is missing.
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

# 3. Dağıtım klasörlerini hazırla
$DistDir = Join-Path $RepoRoot "dist"
New-Item -ItemType Directory -Force -Path $DistDir | Out-Null

$StageDir = Join-Path $RepoRoot "artifacts\stage-windows"
$DriverStageDir = Join-Path $RepoRoot "artifacts\stage-windows-driver"
foreach ($d in @($StageDir, $DriverStageDir)) {
    if (Test-Path $d) { Remove-Item -Recurse -Force $d }
    New-Item -ItemType Directory -Force -Path $d | Out-Null
}

# Ana paket: yalnız PaneCast.exe (sürücüsüz).
Copy-Item $ExePath (Join-Path $StageDir "PaneCast.exe")

# Sürücü paketi (ayrı, uyarılı): driver/ + winCore.exe + kurulum betiği + sarmalayıcı + README.txt.
$DriverFiles = @("PaneCastDisplay.dll", "PaneCastDisplay.inf", "PaneCastDisplay.cat", "PaneCastTestSigning.cer")
$DriverReady = (Test-Path $DriverPackage) -and
    -not ($DriverFiles | Where-Object { -not (Test-Path (Join-Path $DriverPackage $_)) })
$CoreExe = Join-Path $RepoRoot "artifacts\build\winCore.exe"
$PkgSrc = Join-Path $RepoRoot "scripts\windows-driver-package"
$BuildDriverPkg = $DriverReady -and (Test-Path $CoreExe)
if ($BuildDriverPkg) {
    $DriverStage = Join-Path $DriverStageDir "driver"
    New-Item -ItemType Directory -Force -Path $DriverStage | Out-Null
    foreach ($f in $DriverFiles) { Copy-Item (Join-Path $DriverPackage $f) $DriverStage }
    Copy-Item $CoreExe (Join-Path $DriverStageDir "winCore.exe")
    Copy-Item (Join-Path $RepoRoot "scripts\install-display.ps1") (Join-Path $DriverStageDir "install-display.ps1")
    Copy-Item (Join-Path $PkgSrc "install-display.cmd") (Join-Path $DriverStageDir "install-display.cmd")
    Copy-Item (Join-Path $PkgSrc "README.txt") (Join-Path $DriverStageDir "README.txt")
    Write-Host "Sürücü paketi hazırlandı: $DriverPackage"
} else {
    Write-Warning "Sürücü paketi bulunamadı ya da eksik ($DriverPackage); önce scripts\build-driver.ps1 koşulmalı. Yalnız ana zip üretilecek."
}

# 4. Zip arşivlerini üret
$ZipPath = Join-Path $DistDir "PaneCast-$Version-Windows.zip"
$DriverZipPath = Join-Path $DistDir "PaneCast-$Version-Windows-VirtualDisplay-TestSigned.zip"
foreach ($z in @($ZipPath, $DriverZipPath)) { if (Test-Path $z) { Remove-Item -Force $z } }

Write-Host "Arşiv oluşturuluyor: $ZipPath..."
Compress-Archive -Path "$StageDir\*" -DestinationPath $ZipPath -Force
$Zips = @($ZipPath)
if ($BuildDriverPkg) {
    Write-Host "Arşiv oluşturuluyor: $DriverZipPath..."
    Compress-Archive -Path "$DriverStageDir\*" -DestinationPath $DriverZipPath -Force
    $Zips += $DriverZipPath
}

# 4b. Gizlilik taraması: derleyenin kullanıcı adı, profil yolu ve bilgisayar adı (ASCII, UTF-8,
# ANSI ve UTF-16LE) iki zip'in hiçbir dosyasında ya da dosya adında geçmemeli (örn. PDB yolu).
# Değer yazdırılmaz; yalnız hangi dosyada hangi tür iz çıktığı yazılır. İz varsa zip'ler silinir.
Add-Type -AssemblyName System.IO.Compression.FileSystem
function Find-BuilderTraces([string]$ZipFile) {
    $latin1 = [Text.Encoding]::GetEncoding(28591)
    $needles = [ordered]@{ USERNAME = $env:USERNAME; USERPROFILE = $env:USERPROFILE; COMPUTERNAME = $env:COMPUTERNAME }
    $hits = New-Object System.Collections.Generic.List[string]
    $zip = [IO.Compression.ZipFile]::OpenRead($ZipFile)
    try {
        foreach ($e in $zip.Entries) {
            if ($e.Length -eq 0) { continue }
            $ms = New-Object IO.MemoryStream
            $st = $e.Open(); $st.CopyTo($ms); $st.Dispose()
            $bytes = $ms.ToArray(); $ms.Dispose()
            $asLatin1 = $latin1.GetString($bytes)
            $even = $bytes.Length - ($bytes.Length % 2)
            $u16a = [Text.Encoding]::Unicode.GetString($bytes, 0, $even)
            $u16b = if ($bytes.Length -gt 1) { [Text.Encoding]::Unicode.GetString($bytes, 1, $bytes.Length - 1 - ((($bytes.Length - 1) % 2))) } else { "" }
            foreach ($k in $needles.Keys) {
                $v = $needles[$k]
                if ([string]::IsNullOrEmpty($v)) { Write-Warning "$k bos: taranamadi."; continue }
                $asciiForms = @($latin1.GetString([Text.Encoding]::UTF8.GetBytes($v)),
                                $latin1.GetString([Text.Encoding]::Default.GetBytes($v))) | Select-Object -Unique
                $found = $false
                foreach ($f in $asciiForms) { if ($asLatin1.IndexOf($f, [StringComparison]::OrdinalIgnoreCase) -ge 0) { $found = $true } }
                if ($u16a.IndexOf($v, [StringComparison]::OrdinalIgnoreCase) -ge 0 -or
                    $u16b.IndexOf($v, [StringComparison]::OrdinalIgnoreCase) -ge 0) { $found = $true }
                if ($e.FullName.IndexOf($v, [StringComparison]::OrdinalIgnoreCase) -ge 0) { $found = $true }
                if ($found) { $hits.Add("$([IO.Path]::GetFileName($ZipFile)) :: $($e.FullName) :: $k") }
            }
            # Bilgi: başka bir yerel kullanıcı yolu kalıbı (değer yazdırılmaz).
            $m = [regex]::Matches($asLatin1, '[A-Za-z]:\\Users\\(?!Public\\|Default\\|All Users\\|%)[^\\\x00-\x1f%]{1,40}\\')
            if ($m.Count -gt 0) { Write-Warning "Kullanıcı yolu kalıbı ($($m.Count) eşleşme): $($e.FullName) - elle incele." }
        }
    } finally { $zip.Dispose() }
    return $hits.ToArray()
}
$allHits = @()
foreach ($z in $Zips) { $allHits += @(Find-BuilderTraces $z | Where-Object { $_ }) }
if ($allHits.Count -gt 0) {
    foreach ($z in $Zips) { Remove-Item -Force $z }
    $allHits | ForEach-Object { Write-Host "IZ BULUNDU: $_" -ForegroundColor Red }
    Write-Error "Gizlilik taraması başarısız: paketlerde derleyenin kullanıcı adı/yolu/bilgisayar adı var; zip'ler silindi."
    exit 4
}
Write-Host "Gizlilik taraması temiz ($($Zips.Count) zip: USERNAME, USERPROFILE, COMPUTERNAME; ASCII + UTF-16LE)." -ForegroundColor Green

# 5. SHA256 özetleri
$SumsFile = Join-Path $DistDir "SHA256SUMS.txt"
$NewLines = @()
foreach ($z in $Zips) {
    $Hash = (Get-FileHash -Path $z -Algorithm SHA256).Hash.ToLower()
    $Name = Split-Path $z -Leaf
    $NewLines += "$Hash  $Name"
    Write-Host "Dosya: $z"
    Write-Host "Boyut: $((Get-Item $z).Length) bayt"
    Write-Host "SHA256: $Hash"
}
Write-Host "Paketleme tamamlandı!" -ForegroundColor Green

# Checksum dosyasına ekle (eski Windows satırlarını temizle, yenilerini yaz)
$Lines = @()
if (Test-Path $SumsFile) { $Lines = @(Get-Content $SumsFile | Where-Object { $_ -notmatch "PaneCast-.*-Windows(-VirtualDisplay-TestSigned)?\.zip" }) }
($Lines + $NewLines) | Set-Content -Path $SumsFile -Encoding utf8
Write-Host "SHA256SUMS.txt güncellendi."
