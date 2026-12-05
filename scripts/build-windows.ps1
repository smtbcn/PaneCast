# PaneCast - Windows Yerel Derleme Betigi
param(
    [string]$Target = "winApp",
    [switch]$Run,
    [string]$RunArgs = ""
)

$ErrorActionPreference = "Stop"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8

$RepoRoot = (Get-Item $PSScriptRoot).Parent.FullName
$SenderWinDir = Join-Path $RepoRoot "src\sender-windows"
$BuildDir = Join-Path $RepoRoot "artifacts\build"
New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null

$Version = "0.2.14"
if (Test-Path (Join-Path $RepoRoot "VERSION")) {
    $Version = (Get-Content (Join-Path $RepoRoot "VERSION") -Raw).Trim()
}

Write-Host "=== PaneCast Windows Derleme ===" -ForegroundColor Cyan
Write-Host "Hedef: $Target | Surum: $Version"

# vcvars64.bat yolu
$vcvars = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if (-not (Test-Path $vcvars)) {
    Write-Error "vcvars64.bat bulunamadi: $vcvars"
    exit 1
}

# Kaynaklar
$Sources = @(
    "tools\$Target.cpp",
    "src\AppAudioTap.cpp",
    "src\Capture.cpp",
    "src\ControlClient.cpp",
    "src\Crypto.cpp",
    "src\Discover.cpp",
    "src\H264Encoder.cpp",
    "src\Json.cpp",
    "src\KeyStore.cpp",
    "src\MirrorSession.cpp",
    "src\ModemLoad.cpp",
    "src\Pairing.cpp",
    "src\Presence.cpp",
    "src\Rtp.cpp",
    "src\SenderServer.cpp",
    "src\VirtualDisplay.cpp"
)

# RC derleme
$rcFile = Join-Path $SenderWinDir "res\$Target.rc"
$resFile = Join-Path $BuildDir "$Target.res"
$hasRes = $false
if (Test-Path $rcFile) {
    Write-Host "Kaynak derleniyor ($Target.rc)..."
    $rcCmd = "call `"$vcvars`" && cd /d `"$SenderWinDir\res`" && rc /nologo /fo `"$resFile`" `"$rcFile`""
    cmd.exe /c $rcCmd
    if ($LASTEXITCODE -ne 0) {
        Write-Error "RC derleme basarisiz!"
        exit 2
    }
    $hasRes = $true
}

$Libs = @(
    "bcrypt.lib", "crypt32.lib", "ws2_32.lib", "iphlpapi.lib",
    "d3d11.lib", "dxgi.lib", "mfplat.lib", "mf.lib", "mfuuid.lib", "mfreadwrite.lib",
    "ole32.lib", "oleaut32.lib", "user32.lib", "gdi32.lib", "windowscodecs.lib",
    "ksuser.lib", "dwmapi.lib", "windowsapp.lib", "runtimeobject.lib",
    "dnsapi.lib", "mmdevapi.lib", "winmm.lib", "d2d1.lib", "dwrite.lib", "shell32.lib",
    "setupapi.lib", "cfgmgr32.lib", "newdev.lib"
)

# CL Argumanlari
$ClArgs = @(
    "/nologo",
    "/std:c++17",
    "/EHsc",
    "/utf-8",
    "/W4",
    "/DNOMINMAX",
    "/DWINVER=0x0A00",
    "/D_WIN32_WINNT=0x0A00",
    "/DNTDDI_VERSION=0x0A0000B4",
    "/DPANCAST_VERSION=$Version",
    "/O2", # Performans optimizasyonu
    "/I`"$SenderWinDir\src`""
)

foreach ($s in $Sources) {
    $full = Join-Path $SenderWinDir $s
    if (Test-Path $full) {
        $ClArgs += "`"$full`""
    }
}

if ($hasRes) {
    $ClArgs += "`"$resFile`""
}

$OutExe = Join-Path $BuildDir "$Target.exe"
$ClArgs += "/Fe:`"$OutExe`""
$ClArgs += "/link"
$ClArgs += $Libs

$RspFile = Join-Path $BuildDir "$Target.rsp"
$ClArgs | Set-Content -Path $RspFile -Encoding utf8

Write-Host "Derleniyor: $Target..."
$clCmd = "call `"$vcvars`" && cd /d `"$BuildDir`" && cl @`"$RspFile`""
cmd.exe /c $clCmd

if ($LASTEXITCODE -ne 0) {
    Write-Error "Derleme basarisiz!"
    exit 3
}

Write-Host "Derleme basarili: $OutExe" -ForegroundColor Green

if ($Run) {
    Write-Host "Calistiriliyor: $OutExe $RunArgs" -ForegroundColor Yellow
    & $OutExe ($RunArgs -split ' ')
}
