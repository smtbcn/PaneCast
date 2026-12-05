# PaneCast {{VERSION}}

> İki dil: English below, **Türkçe** sonradan gelir. / Two languages: the Turkish part follows the English one.

Show one Mac or Windows window full-screen on your Android TV, with that app's audio. Local network only.

## What's new

{{CHANGES}}

## Downloads

| File | For |
|---|---|
| `PaneCast-{{VERSION}}-macOS.dmg` | Mac (macOS 14.2+ for per-app audio, 14.0+ video only), universal arm64 + x86_64 |
| `PaneCast-{{VERSION}}-macOS.zip` | Same app as a zip |
| `PaneCast-Receiver-{{VERSION}}.apk` | Android TV (Android 8.0+, API 26) |
| `PaneCast-{{VERSION}}-Windows.zip` | Windows 10 2004+ / 11, x64. Portable: extract and run `PaneCast.exe`. The exe is **unsigned** (see below) |
| `PaneCast-{{VERSION}}-Windows-VirtualDisplay-TestSigned.zip` | **Optional**, Windows 11 only: virtual display driver for a separate "TV screen" display. Test-signed; read the warning below first |
| `SHA256SUMS.txt` | Checksums of the files above |

Windows sender: new in this release. The exe is not code-signed, so SmartScreen shows "Windows protected your PC / unknown publisher": click More info, then Run anyway. Some antivirus programs may warn as well. Check the download against `SHA256SUMS.txt` first.

Virtual display driver (optional): it needs Windows 11 (build 22000+), Secure Boot **off** and Windows test-signing mode **on** (`bcdedit /set testsigning on`, then restart; a "Test Mode" watermark appears). Its installer, `install-display.ps1`, adds a self-signed code-signing certificate ("PaneCast Test Driver Signing") to this PC's Trusted Root and Trusted Publishers stores, so this PC then trusts anything signed with that certificate's key, until you uninstall. Without the driver, TV screen mode on Windows works too: you pick one of your real monitors and that monitor is cast. To remove everything the driver package installed, run `install-display.ps1 -Uninstall` in an administrator PowerShell (it removes the device, the driver package and both certificates; then turn test signing off again with `bcdedit /set testsigning off` and restart).

macOS build: {{MACOS_STATUS}}.

## Install

- Mac: open the `.dmg`, drag PaneCast to Applications, start it, allow Screen Recording and System Audio Recording.
- Windows: extract `PaneCast-{{VERSION}}-Windows.zip` and run `PaneCast.exe` (unsigned: More info, then Run anyway). Per-app audio capture needs Windows build 20348 or newer; on older builds the stream is silent.
- Windows, optional driver: only if you want a separate virtual TV display. Extract the VirtualDisplay-TestSigned zip, read its `README.txt`, then run `powershell -ExecutionPolicy Bypass -File .\install-display.ps1` in an administrator PowerShell (Windows 11, test signing on, Secure Boot off). The script stops without changing anything if those are not met.
- TV: sideload the `.apk` (file manager or `adb install`), open PaneCast; it shows a pairing code.

Details: see the README.

## Verify the download

```
shasum -a 256 -c SHA256SUMS.txt
```

SHA-256:

```
{{CHECKSUMS}}
```

## Known limitations

- Media stream is not encrypted on the local network.
- Minimized windows and some Spaces can stop capture.
- One TV, one session at a time.
- The Android APK from GitHub and a Google Play build are signed with different keys; they cannot update each other (uninstall first when switching).
- Windows: `PaneCast.exe` is unsigned (SmartScreen and antivirus may warn). Video uses the hardware H.264 encoder through Media Foundation, with no software fallback. On some laptops with hybrid graphics (for example NVIDIA Optimus) only the Microsoft DX12 encoder opens, and the picture can show a short hitch every few seconds. Tested on one Windows 11 PC.
- Windows: without the driver, TV screen mode casts a real monitor you pick instead of a separate display. The driver is test-signed (not production-signed), Windows 11 only, and needs test-signing mode with Secure Boot off.
- Windows: no audio on builds older than 20348.

---

# PaneCast {{VERSION}} — Türkçe

Bir Mac veya Windows penceresini Android TV'de tam ekran, o uygulamanın kendi sesiyle gösterin. Yalnızca yerel ağda çalışır.

## Neler yeni

{{CHANGES_TR}}

## İndirmeler

| Dosya | Ne için |
|---|---|
| `PaneCast-{{VERSION}}-macOS.dmg` | Mac (uygulama başına ses için macOS 14.2+, yalnız görüntü için 14.0+), evrensel arm64 + x86_64 |
| `PaneCast-{{VERSION}}-macOS.zip` | Aynı uygulamanın zip hâli |
| `PaneCast-Receiver-{{VERSION}}.apk` | Android TV (Android 8.0+, API 26) |
| `PaneCast-{{VERSION}}-Windows.zip` | Windows 10 2004+ / 11, x64. Taşınabilir: açın, `PaneCast.exe` çalıştırın. Exe **imzasızdır** (aşağıya bakın) |
| `PaneCast-{{VERSION}}-Windows-VirtualDisplay-TestSigned.zip` | **İsteğe bağlı**, yalnız Windows 11: ayrı bir "TV ekranı" için sanal ekran sürücüsü. Test imzalıdır; önce aşağıdaki uyarıyı okuyun |
| `SHA256SUMS.txt` | Yukarıdaki dosyaların sağlama toplamları |

Windows yayıncısı: bu sürümde yeni. Exe kod imzalı değildir; SmartScreen "Windows bilgisayarınızı korudu / yayımcı bilinmiyor" uyarısı gösterir: Ek bilgi'ye, sonra Yine de çalıştır'a tıklayın. Bazı antivirüs programları da uyarabilir. Önce indirdiğinizi `SHA256SUMS.txt` ile doğrulayın.

Sanal ekran sürücüsü (isteğe bağlı): Windows 11 (derleme 22000+), Secure Boot **kapalı** ve Windows test imzalama kipi **açık** olmalı (`bcdedit /set testsigning on`, sonra yeniden başlatma; masaüstünde "Test Mode" filigranı çıkar). Kurulum betiği `install-display.ps1`, bu bilgisayarın Güvenilen Kök ve Güvenilen Yayımcılar depolarına kendinden imzalı bir kod imzalama sertifikası ("PaneCast Test Driver Signing") ekler; kaldırana kadar bu bilgisayar, o sertifikanın anahtarıyla imzalanan her şeye güvenir. Sürücü olmadan da Windows'ta TV ekranı modu çalışır: gerçek monitörlerinizden birini seçersiniz ve o monitör yayınlanır. Sürücü paketinin kurduğu her şeyi kaldırmak için yönetici PowerShell'de `install-display.ps1 -Uninstall` çalıştırın (aygıtı, sürücü paketini ve iki sertifikayı kaldırır; sonra `bcdedit /set testsigning off` ile test imzalamayı kapatıp yeniden başlatın).

macOS derlemesi: {{MACOS_STATUS_TR}}.

## Kurulum

- Mac: `.dmg` dosyasını açın, PaneCast'i Uygulamalar'a sürükleyin, başlatın; **Ekran Kaydı** ve **Sistem Ses Kaydı** izinlerine izin verin.
- Windows: `PaneCast-{{VERSION}}-Windows.zip` dosyasını açın ve `PaneCast.exe` çalıştırın (imzasız: Ek bilgi, sonra Yine de çalıştır). Uygulama başına ses yakalama Windows derleme 20348 veya üstünü ister; daha eski derlemelerde yayın sessizdir.
- Windows, isteğe bağlı sürücü: yalnız ayrı bir sanal TV ekranı istiyorsanız. VirtualDisplay-TestSigned zip'ini açın, içindeki `README.txt` dosyasını okuyun, sonra yönetici PowerShell'de `powershell -ExecutionPolicy Bypass -File .\install-display.ps1` çalıştırın (Windows 11, test imzalama açık, Secure Boot kapalı). Bunlar sağlanmıyorsa betik hiçbir şeyi değiştirmeden durur.
- TV: `.apk` dosyasını yan yükleyin (dosya yöneticisi ya da `adb install`), PaneCast'i açın; ekranda bir eşleştirme kodu görünür.

Ayrıntılar README'de.

## İndirmeyi doğrula

```
shasum -a 256 -c SHA256SUMS.txt
```

Sağlama toplamları yukarıdaki İngilizce bölümde listelenmiştir; aynı dosyalardır.

## Bilinen sınırlar

- Medya akışı yerel ağda şifrelenmez.
- Küçültülmüş pencereler ve bazı Space'ler yakalamayı durdurabilir.
- Tek TV, aynı anda tek oturum.
- GitHub'daki APK ile Google Play derlemesi farklı anahtarlarla imzalanır; birbirinin üzerine güncellenemez (geçiş yaparken önce kaldırın).
- Windows: `PaneCast.exe` imzasızdır (SmartScreen ve antivirüs uyarabilir). Görüntü, Media Foundation üzerinden donanım H.264 kodlayıcısıyla kodlanır; yazılım yedeği yoktur. Hibrit grafikli bazı dizüstülerde (örneğin NVIDIA Optimus) yalnız Microsoft DX12 kodlayıcısı açılır ve görüntüde birkaç saniyede bir kısa bir takılma görülebilir. Tek bir Windows 11 bilgisayarında denendi.
- Windows: sürücü olmadan TV ekranı modu ayrı bir ekran yerine seçtiğiniz gerçek bir monitörü yayınlar. Sürücü test imzalıdır (üretim imzalı değil), yalnız Windows 11'de çalışır ve Secure Boot kapalıyken test imzalama kipini ister.
- Windows: 20348'den eski derlemelerde ses yok.
