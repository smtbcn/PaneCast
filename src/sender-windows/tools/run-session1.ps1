# PaneCast — konsol/teşhis araçlarını KULLANICININ masaüstü oturumunda (Session 1) koşar.
#
# Neden: SSH ile açılan süreç Session 0'da çalışıyor; orada WGC (`GraphicsCaptureItem`)
# `0x80070424` veriyor, D2D hedefleri ölüyor ve EnumWindows boş dönüyor (ölçüldü).
# Tek seferlik Zamanlanmış Görev, süreci kullanıcının oturumunda başlatır; çıktının
# dosyaya yönlendirilmesini biz veriyoruz, biter bitmez geri basıyoruz.
#
# Kullanım: run-session1.ps1 -Exe <yol> [-CmdArgs <satır>] [-TimeoutSec 90]
param(
    [Parameter(Mandatory = $true)][string]$Exe,
    [string]$CmdArgs = '',
    [int]$TimeoutSec = 90
)
$ErrorActionPreference = 'Stop'
$leaf = [System.IO.Path]::GetFileNameWithoutExtension($Exe)
$out = Join-Path $env:TEMP "panecast-session1-$leaf-out.txt"
$bat = Join-Path $env:TEMP "panecast-session1-$leaf-run.cmd"
Remove-Item $out -ErrorAction SilentlyContinue

# .cmd ara katmanı: cmd, GUI süreçlerinde beklemez; etiket satırı çıkışı garantiler.
$cmd = "@echo off`r`n`"$Exe`" $CmdArgs > `"$out`" 2>&1`r`necho BROADCAST_DONE >> `"$out`" 2>&1`r`nexit /b 0`r`n"
Set-Content -Path $bat -Value $cmd -Encoding Ascii

$t = "PaneCastSession1-$leaf"
Unregister-ScheduledTask -TaskName $t -Confirm:$false -ErrorAction SilentlyContinue
$action = New-ScheduledTaskAction -Execute $bat `
    -WorkingDirectory (Split-Path -Parent $Exe)
# Kimliği SSH oturumunun kullanıcısından değil, MASASÜTÜ oturumunun sahibinden al:
# `$env:USERDOMAIN\$env:USERNAME` Microsoft hesabıyla 0x80070534 ("eşleştirme yok") veriyor.
$owner = (Get-CimInstance -ClassName Win32_ComputerSystem).UserName
if (-not $owner) { $owner = $env:USERNAME }
Write-Output "SESSION1_KULLANICI=$owner"
$prin = New-ScheduledTaskPrincipal -UserId $owner -LogonType Interactive
Register-ScheduledTask -TaskName $t -Action $action -Principal $prin | Out-Null
Start-ScheduledTask -TaskName $t

$deadline = (Get-Date).AddSeconds($TimeoutSec)
$done = $false
while ((Get-Date) -lt $deadline) {
    Start-Sleep -Milliseconds 500
    if ((Get-Content $out -Raw -ErrorAction SilentlyContinue) -match 'BROADCAST_DONE') { $done = $true; break }
}
Unregister-ScheduledTask -TaskName $t -Confirm:$false -ErrorAction SilentlyContinue
Write-Output "SESSION1_DONE=$([int]$done) TIMEOUT=$TimeoutSec"
if (Test-Path $out) { Get-Content $out } else { Write-Output 'SESSION1_NO_OUTPUT_DOSYASI' }
