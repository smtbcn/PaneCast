# PaneCast — Windows tarafını PC'de derleyip koşan hat (derleme PC'de yapılır, ADR-008).
#
# Bu betik yalnız build-host üzerinde çalışır; Mac tarafı scripts/win-build.sh ile çağırır.
# Kişisel değer taşımaz: dev shell yolu vswhere'den çözülür, çıktı klasörü kullanıcı profilidir.
#
# Kullanım: build-win.ps1 <exe-adi> <kaynak dosyaları (panecast-src'ye göre göreli)>
#   örn: build-win.ps1 pairingVectors tools/pairingVectors.cpp src/Crypto.cpp src/Pairing.cpp
param(
    [Parameter(Mandatory = $true)][string]$Name,
    [Parameter(Mandatory = $true)][string[]]$Sources,
    [string]$Libs = 'bcrypt.lib crypt32.lib ws2_32.lib d3d11.lib dxgi.lib mfplat.lib mf.lib mfuuid.lib mfreadwrite.lib ole32.lib oleaut32.lib user32.lib gdi32.lib windowscodecs.lib ksuser.lib dwmapi.lib windowsapp.lib runtimeobject.lib dnsapi.lib',
    [string]$RunArgs = '',
    [string]$Defines = '',
    [switch]$BuildOnly
)

$ErrorActionPreference = 'Stop'
# Ürün ve derleyici Türkçe metni UTF-8 yazıyor; PowerShell aksi halde OEM kod sayfasıyla
# çözüp uzak kabuğa bozuk gönderiyor (ölçüldü: hata iletileri okunamıyordu).
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
# `-products *` olmadan Build Tools görünmüyor (ölçüldü: installationPath boş döndü).
$vsPath = (& $vswhere -latest -products * -property installationPath | Out-String).Trim()
if ($vsPath) {
    Import-Module (Join-Path $vsPath 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll')
    Enter-VsDevShell -VsInstallPath $vsPath -SkipAutomaticLocation -DevCmdArguments '-arch=x64' | Out-Null
} else {
    # Kurulum kaydı olmayan Build Tools'ta vswhere boş döner (`_Instances` klasörü yok; ölçüldü
    # 05.12.2026) ama araçlar yerinde durur: vcvars64.bat ortamını bu oturuma aktar.
    $vcvars = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat'
    if (-not (Test-Path $vcvars)) { Write-Output 'HATA=VS_BuildTools_yok'; exit 2 }
    cmd.exe /c "`"$vcvars`" >nul && set" | ForEach-Object {
        if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] }
    }
}

$src = Join-Path $env:USERPROFILE 'panecast-src'
$out = Join-Path $env:USERPROFILE 'panecast-build'
New-Item -ItemType Directory -Force -Path $out | Out-Null
Set-Location $out

# Bayat exe testi yanıltır: derleme başarısızsa eski haliyle koşabilir (ölçüldü).
# Daha sinsi olanı: exe KOŞUYORKEN Remove-Item sessizce başarısız olur, `cl` de yazamaz,
# ama dosya hâlâ var olduğu için Test-Path yeşil veriyordu (ölçüldü 01.11.2026: eski
# winCore.exe ile uçtan uca test koşuldu). Bu yüzden silme artık yüksek sesle hata verir.
$exe = Join-Path $out "$Name.exe"
try { Remove-Item $exe -Force -ErrorAction Stop } catch {
    if (Test-Path $exe) {
        Write-Output "SONUC=exe_kilitli_calisiyor: $exe"
        exit 3
    }
}

# Kitap listesi `-Libs` ile gelir; `-File` konumsal bağlamada ikinci parametre ilk kaynağı
# yutuyordu (ölçüldü) — bu yüzden çağıran adlandırılmış parametre kullanmak zorunda.
# /DNOMINMAX: windows.h'ın min/max makroları std::min({…})'yi parçalıyordu (ölçüldü
# 31.10.2026: VideoGeometry.h'de C4002 + 'namespace' zinciri).
$libs = $Libs -split ' '
# NTDDI_WIN10_CO (0x0A0000B4 = 21H2): C++/WinRT projeksiyonu WinRT üyelerini NTDDI'e göre
# filtreliyor; varsayılan hedefte GraphicsCaptureAccess::GetStatus görünmüyordu (ölçüldü
# 01.11.2026: C2039 'GetStatus' üye değil) ve ekran kaydı izin durumu sorulamıyordu.
$clArgs = @('/nologo', '/std:c++17', '/EHsc', '/utf-8', '/W4', '/DNOMINMAX',
            '/DWINVER=0x0A00', '/D_WIN32_WINNT=0x0A00', '/DNTDDI_VERSION=0x0A0000B4')
# Sürüm tek kaynaktan (kökteki VERSION) gelir: arayüz ve VERSIONINFO aynı sayıyı taşısın
# (AGENTS.md: sürüm etiketsiz artefakt üretilmiş sayılmaz).
$clArgs += @($Defines -split ' ' | Where-Object { $_ -ne '' })
# `-File` ile virgülle geçen liste TEK dize olarak gelir (diziye ayrılmaz — ölçüldü); burada bölüyoruz.
$files = @($Sources | ForEach-Object { $_ -split ',' } | Where-Object { $_ -ne '' })
foreach ($s in $files) { $clArgs += (Join-Path $src ($s -replace '/', '\')) }
# Sürüm kaynağı (ikon + VERSIONINFO) varsa derleyip bağla: res\<ad>.rc → res\<ad>.res.
$rcSrc = Join-Path $src "res\$Name.rc"
if (Test-Path $rcSrc) {
    Push-Location (Split-Path $rcSrc -Parent)
    $rcLog = & rc /nologo /fo "$Name.res" "$Name.rc" 2>&1
    $rcRc = $LASTEXITCODE
    Pop-Location
    if ($rcRc -ne 0) { Write-Output 'SONUC=rc_basarisiz'; $rcLog | ForEach-Object { Write-Output $_ }; exit 4 }
    $clArgs += (Join-Path $src "res\$Name.res")
}
$clArgs += @('/Fe:' + (Join-Path $out "$Name.exe"))
$clArgs += '/link'
$clArgs += $libs

Write-Output ('CL=' + ($clArgs -join ' '))
# Argümanlar PowerShell'den `cl`ye tek tek geçilse de link'e `/link` sonrası toplu gidiyordu
# (ölçüldü: LNK1181 'bcrypt.lib crypt32.lib ws2_32.lib' tek dosya olarak aranıyor).
# MSVC'nin kendi yanıt dosyası kullanılıyor: her satır bir argüman, alıntı sorunu yok.
$rsp = Join-Path $out "$Name.rsp"
Set-Content -Path $rsp -Value ($clArgs -join "`r`n") -Encoding Ascii
# cl banner'ı stderr'e yazıyor; PowerShell onu hat kaydı yapar. Derlemeyi duraklatmamak için
# hata tercihi geçici olarak bırakılır ve çıktı düz metin olarak toplanır.
$ErrorActionPreference = 'Continue'
$log = Join-Path $out "$Name.build.log"
& cl "@$rsp" 2>&1 | ForEach-Object { "$_" } | Out-File -Encoding utf8 $log
if (-not (Test-Path (Join-Path $out "$Name.exe"))) {
    Write-Output 'SONUC=derleme_basarisiz'
    Get-Content $log | Select-Object -First 25
    exit 1
}
Write-Output 'DERLEME=tamam'
# Arayüz exe'si Session 0'da (SSH) koşarsa pencere görünmez ve mesaj döngüsü oturumu
# kilitler: yalnız derle ve bırak.
if ($BuildOnly) { Write-Output 'RUN=atlandı(build_only)'; exit 0 }
$runList = @($RunArgs -split ' ' | Where-Object { $_ -ne '' })
& (Join-Path $out "$Name.exe") @runList
Write-Output ('CIKIS=' + $LASTEXITCODE)
exit $LASTEXITCODE
