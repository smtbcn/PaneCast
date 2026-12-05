PaneCast - Virtual display driver (TEST-SIGNED, experimental)
==============================================================

ENGLISH

This package is optional. PaneCast.exe (the main Windows zip) casts a whole monitor without it:
in "TV screen" mode you pick one of your real monitors. This package adds the Mac-style separate
virtual TV display instead. It lowers a Windows protection to do that. Read this first.

What you need
  - Windows 11 (build 22000 or newer). The driver uses UMDF 2.33, which ships with Windows 11.
    Windows 10 is not supported; install-display.ps1 refuses to run there. Not tried on Windows 10.
  - Secure Boot OFF in the firmware (UEFI) and test signing ON. Test signing is what lets Windows
    load a driver signed with a self-made certificate. In an administrator terminal:
        bcdedit /set testsigning on
    then restart. A "Test Mode" watermark appears on the desktop. Test signing weakens the check
    that blocks unsigned drivers for the whole system, not only for this driver.
  - An administrator PowerShell (right-click Start, Terminal (Admin)).

What installing does, exactly
  1. Checks the Windows build and that test signing is active. If not, it stops and changes nothing.
  2. Adds the self-signed certificate "PaneCast Test Driver Signing" (Code Signing usage only) to
     this PC's Trusted Root Certification Authorities AND Trusted Publishers stores. Meaning: this
     PC trusts anything signed with that certificate's private key. The private key is NOT in this
     package; it stays on the developer's build PC. Whoever holds it could sign code that this PC
     accepts for as long as the certificate stays installed. Uninstall removes it.
  3. Creates the device Root\PaneCastDisplay and installs the driver (PaneCastDisplay.dll, user
     mode, no kernel code) into the Windows driver store.
  4. Creates the folder %ProgramData%\PaneCast (driver log; all users may write to it).
  If step 3 fails, the certificates added in step 2 are removed again.
  It does not change Secure Boot or test signing, start anything at boot, or use the network.

Install (administrator PowerShell, in this folder)
    powershell -ExecutionPolicy Bypass -File .\install-display.ps1
  The ExecutionPolicy flag applies to this one call only. The zip came from the internet, so you can
  also run  Unblock-File .\*  in this folder first. install-display.cmd does the same call
  (start it with "Run as administrator").

After installing, PaneCast turns the virtual display on when a TV screen cast starts and off when it
ends. If it cannot be turned on, PaneCast casts the monitor you selected and shows a warning.
If your displays were mirrored (Duplicate) when the cast started, PaneCast extends them for the
cast and puts the earlier layout back when the cast ends.

Uninstall (administrator PowerShell, in this folder)
    powershell -ExecutionPolicy Bypass -File .\install-display.ps1 -Uninstall
  This removes the device, the driver package from the driver store (pnputil /delete-driver), the
  test certificate from both stores, and %ProgramData%\PaneCast. It then reminds you to run
        bcdedit /set testsigning off
  and restart (and to turn Secure Boot back on in the firmware if you turned it off). The script does
  not change test signing or Secure Boot itself.

Honest limits: the driver is test-signed, not production-signed. PaneCast.exe and winCore.exe are not
code-signed. Tested on one Windows 11 PC.

TÜRKÇE

Bu paket isteğe bağlıdır. Ana Windows zip'indeki PaneCast.exe bunsuz da bütün bir monitörü yayınlar:
"TV ekranı" kipinde gerçek monitörlerinden birini seçersin. Bu paket onun yerine Mac'teki gibi ayrı
bir sanal TV ekranı ekler. Bunun için Windows'un bir korumasını zayıflatır. Önce şunu oku.

Gerekenler
  - Windows 11 (derleme 22000 ya da yenisi). Sürücü UMDF 2.33 kullanır; o Windows 11 ile gelir.
    Windows 10 desteklenmez; install-display.ps1 orada çalışmayı reddeder. Windows 10'da denenmedi.
  - Bellenimde (UEFI) Secure Boot KAPALI ve test imzalama AÇIK. Test imzalama, Windows'un kendi
    ürettiğimiz bir sertifikayla imzalı sürücüyü yüklemesini sağlar. Yönetici terminalinde:
        bcdedit /set testsigning on
    sonra yeniden başlat. Masaüstünde "Test Mode" filigranı görünür. Test imzalama, imzasız sürücüyü
    engelleyen denetimi yalnız bu sürücü için değil, bütün sistem için zayıflatır.
  - Yönetici PowerShell (Başlat'a sağ tık, Terminal (Yönetici)).

Kurulum tam olarak ne yapar
  1. Windows sürümünü ve test imzalamanın etkin olduğunu denetler. Değilse durur, hiçbir şey değiştirmez.
  2. "PaneCast Test Driver Signing" kendinden imzalı sertifikasını (yalnız Kod İmzalama kullanımı)
     bu bilgisayarın Güvenilen Kök Sertifika Yetkilileri VE Güvenilen Yayımcılar depolarına ekler.
     Anlamı: bu bilgisayar, o sertifikanın özel anahtarıyla imzalanan her şeye güvenir. Özel anahtar
     pakette YOK; geliştiricinin derleme bilgisayarında kalır. Onu elinde tutan, sertifika kurulu
     kaldığı sürece bu bilgisayarın kabul edeceği kod imzalayabilir. Kaldırma bunu siler.
  3. Root\PaneCastDisplay aygıtını oluşturur ve sürücüyü (PaneCastDisplay.dll, kullanıcı kipi,
     çekirdek kodu yok) Windows sürücü deposuna kurar.
  4. %ProgramData%\PaneCast klasörünü oluşturur (sürücü günlüğü; tüm kullanıcılar yazabilir).
  3. adım başarısız olursa 2. adımda eklenen sertifikalar geri alınır.
  Secure Boot'a ya da test imzalamaya dokunmaz, açılışta bir şey başlatmaz, ağı kullanmaz.

Kurulum (yönetici PowerShell, bu klasörde)
    powershell -ExecutionPolicy Bypass -File .\install-display.ps1
  ExecutionPolicy bayrağı yalnız bu tek çağrı için geçerlidir. Zip internetten geldiği için bu
  klasörde önce  Unblock-File .\*  de çalıştırabilirsin. install-display.cmd aynı çağrıyı yapar
  ("Yönetici olarak çalıştır" ile başlat).

Kurulumdan sonra PaneCast, TV ekranı yayını başlarken sanal ekranı açar, biterken kapatır. Açılamazsa
PaneCast seçili monitörü yayınlar ve uyarı gösterir. Yayın başlarken ekranların yinelenmiş
(Duplicate) düzendeyse PaneCast yayın boyunca onları genişletir ve yayın bitince önceki düzeni geri yükler.

Kaldırma (yönetici PowerShell, bu klasörde)
    powershell -ExecutionPolicy Bypass -File .\install-display.ps1 -Uninstall
  Aygıtı, sürücü deposundaki sürücü paketini (pnputil /delete-driver), test sertifikasını iki
  depodan ve %ProgramData%\PaneCast klasörünü kaldırır. Sonra şunu hatırlatır:
        bcdedit /set testsigning off
  ve yeniden başlat (Secure Boot'u kapattıysan bellenimde geri aç). Betik test imzalamayı ya da
  Secure Boot'u kendisi değiştirmez.

Dürüst sınırlar: sürücü test imzalıdır, üretim imzalı değil. PaneCast.exe ve winCore.exe kod imzalı
değil. Tek bir Windows 11 bilgisayarında denendi.
