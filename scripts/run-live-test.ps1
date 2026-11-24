Write-Host "=== PaneCast Canli TV Yayin Dogrulama Testi Basliyor ==="
$tvPid = & .\scripts\tv.local.ps1 shell pidof app.panecast.receiver
Write-Host "TV Alici PID: $tvPid"

# TV logcat tamponunu temizle
& .\scripts\tv.local.ps1 shell logcat -c

# Windows yayincisini baslat
Write-Host "Windows winApp --autocast --autostop 20 baslatiliyor..."
$RepoRoot = (Get-Item $PSScriptRoot).Parent.FullName
$Exe = Join-Path $RepoRoot "artifacts\build\winApp.exe"
$proc = Start-Process -FilePath $Exe -ArgumentList "--autocast", "--autostop", "20" -PassThru

# El sikisma ve yayinin baslamasi icin 13 saniye bekle
Start-Sleep -Seconds 13

# Yayin sirasinda TV ekran goruntusunu al
Write-Host "Yayin sirasinda TV ekran goruntusu yakalaniyor..."
& .\scripts\tv.local.ps1 screenshot artifacts/tv_live_stream_active.png

# winApp'in bitmesini bekle
Write-Host "winApp surecinin bitmesi bekleniyor..."
$proc.WaitForExit(30000)
Write-Host "winApp cikis kodu: $($proc.ExitCode)"

# TV alici istatistiklerini al
Write-Host "=== TV ALICI LOGCAT CIKTISI ==="
& .\scripts\tv.local.ps1 shell logcat -d --pid=$tvPid | Select-String -Pattern "ATVM"

# Yerel yayinci loglarini al
Write-Host "=== WINDOWS YAYINCI LOG CIKTISI ==="
Get-Content "$env:TEMP\PaneCast-ui.log" -Tail 40
