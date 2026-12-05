# PaneCast - virtual display driver build (IddCx / UMDF 2), test-signed.
# Needs no administrator rights. Output: %USERPROFILE%\panecast-build\driver\
# Inputs: MSVC Build Tools (vcvars64) and the WDK / SDK NuGet packages under
# %USERPROFILE%\panecast-wdk\pkgs (override with -PkgRoot).
param(
    [string]$PkgRoot = (Join-Path $env:USERPROFILE "panecast-wdk\pkgs"),
    [string]$OutDir = (Join-Path $env:USERPROFILE "panecast-build\driver"),
    [string]$KitVer = "10.0.28000.0",
    [string]$PkgVer = "10.0.28000.3231",
    [string]$Umdf = "2.33",
    [string]$IddCx = "1.10"
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Get-Item $PSScriptRoot).Parent.FullName
$DrvSrc = Join-Path $RepoRoot "src\sender-windows\driver"
$ObjDir = Join-Path $OutDir "obj"
New-Item -ItemType Directory -Force -Path $OutDir, $ObjDir | Out-Null

$Version = (Get-Content (Join-Path $RepoRoot "VERSION") -Raw).Trim()

$vcvars = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
$Wdk = Join-Path $PkgRoot "Microsoft.Windows.WDK.x64.$PkgVer\c"
$Sdk = Join-Path $PkgRoot "Microsoft.Windows.SDK.CPP.$PkgVer\c"
$SdkX64 = Join-Path $PkgRoot "Microsoft.Windows.SDK.CPP.x64.$PkgVer\c"
foreach ($p in @($vcvars, $Wdk, $Sdk, $SdkX64)) {
    if (-not (Test-Path $p)) { Write-Error "Bulunamadi: $p"; exit 1 }
}

$inc = @(
    "$Sdk\Include\$KitVer\shared",
    "$Sdk\Include\$KitVer\um",
    "$Sdk\Include\$KitVer\ucrt",
    "$Wdk\Include\wdf\umdf\$Umdf",
    "$Wdk\Include\$KitVer\um\iddcx\$IddCx",
    "$Wdk\Include\$KitVer\um",
    "$Wdk\Include\$KitVer\shared"
)
$lib = @(
    "$SdkX64\um\x64",
    "$SdkX64\ucrt\x64",
    "$Wdk\Lib\wdf\umdf\x64\$Umdf",
    "$Wdk\Lib\$KitVer\um\x64\iddcx\$IddCx"
)
$umdfMinor = $Umdf.Split(".")[1]
$iddMinor = $IddCx.Split(".")[1]
$defs = "/D_WIN32_WINNT=0x0A00 /DWINVER=0x0A00 /DNTDDI_VERSION=0x0A000008 /DUNICODE /D_UNICODE " +
        "/DUMDF_VERSION_MAJOR=2 /DUMDF_VERSION_MINOR=$umdfMinor " +
        "/DIDDCX_VERSION_MAJOR=1 /DIDDCX_VERSION_MINOR=$iddMinor /DIDDCX_MINIMUM_VERSION_REQUIRED=4"

$dll = Join-Path $OutDir "PaneCastDisplay.dll"
$cl = "cl /nologo /c /std:c++17 /O2 /MT /W4 /WX /wd4324 /EHsc /GS /guard:cf /Zi $defs " +
      "/Fo`"$ObjDir\\`" /Fd`"$ObjDir\vc.pdb`" `"$DrvSrc\PaneCastDisplay.cpp`""
# /PDBALTPATH: the DLL's debug record keeps only the file name; without it the linker writes the
# absolute PDB path (the builder's user folder) into a binary that gets published.
$link = "link /nologo /DLL /SUBSYSTEM:WINDOWS /DEBUG /OPT:REF /OPT:ICF /guard:cf /NODEFAULTLIB:kernel32.lib " +
        "/OUT:`"$dll`" /PDB:`"$OutDir\PaneCastDisplay.pdb`" /PDBALTPATH:PaneCastDisplay.pdb `"$ObjDir\PaneCastDisplay.obj`" " +
        "WdfDriverStubUm.lib IddCxStub.lib OneCoreUAP.lib ntdll.lib"

Write-Host "=== PaneCastDisplay surucu derlemesi ($Version, UMDF $Umdf, IddCx $IddCx) ===" -ForegroundColor Cyan
$cmd = "call `"$vcvars`" >nul && set `"INCLUDE=!VCToolsInstallDir!include;$($inc -join ';')`" && " +
       "set `"LIB=!VCToolsInstallDir!lib\x64;$($lib -join ';')`" && $cl && $link"
cmd.exe /v:on /c $cmd
if ($LASTEXITCODE -ne 0) { Write-Error "Derleme basarisiz"; exit 2 }

# INF: stamp version into the output copy; the repo copy stays as is. The fourth DriverVer field
# is a build number (two-second ticks since midnight, fits 16 bits) so a rebuild on the same day
# with the same VERSION still ranks newer and `pnputil /add-driver /install` takes it.
$inf = Join-Path $OutDir "PaneCastDisplay.inf"
Copy-Item (Join-Path $DrvSrc "PaneCastDisplay.inf") $inf -Force
$build = [int][math]::Floor((Get-Date).TimeOfDay.TotalSeconds / 2)
& "$Wdk\bin\$KitVer\x64\stampinf.exe" -f $inf -a amd64 -d * -v "$Version.$build"
if ($LASTEXITCODE -ne 0) { Write-Error "stampinf basarisiz"; exit 3 }

# Test certificate in the current user's store (no admin).
$subject = "CN=PaneCast Test Driver Signing"
$cert = Get-ChildItem Cert:\CurrentUser\My | Where-Object { $_.Subject -eq $subject -and $_.NotAfter -gt (Get-Date) } |
        Select-Object -First 1
if (-not $cert) {
    $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $subject -KeyAlgorithm RSA -KeyLength 3072 `
            -HashAlgorithm SHA256 -CertStoreLocation Cert:\CurrentUser\My -NotAfter (Get-Date).AddYears(3)
}
$cer = Join-Path $OutDir "PaneCastTestSigning.cer"
Export-Certificate -Cert $cert -FilePath $cer -Force | Out-Null

$signtool = "$Sdk\bin\$KitVer\x64\signtool.exe"
& $signtool sign /q /fd SHA256 /sha1 $cert.Thumbprint /s My $dll
if ($LASTEXITCODE -ne 0) { Write-Error "DLL imzalanamadi"; exit 4 }

# Catalog from the staged package (dll + inf only), then sign it.
$pkg = Join-Path $OutDir "package"
Remove-Item $pkg -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force -Path $pkg | Out-Null
Copy-Item $dll, $inf $pkg
& "$Wdk\bin\$KitVer\x86\Inf2Cat.exe" /driver:$pkg /os:10_X64 /uselocaltime
if ($LASTEXITCODE -ne 0) { Write-Error "Inf2Cat basarisiz"; exit 5 }
& $signtool sign /q /fd SHA256 /sha1 $cert.Thumbprint /s My (Join-Path $pkg "PaneCastDisplay.cat")
if ($LASTEXITCODE -ne 0) { Write-Error "Katalog imzalanamadi"; exit 6 }
Copy-Item $cer $pkg

Write-Host "Paket: $pkg" -ForegroundColor Green
Get-ChildItem $pkg | Format-Table Name, Length
