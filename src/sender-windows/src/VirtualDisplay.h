// PaneCast — Windows yayıncısı: "TV ekranı" sanal monitörü.
//
// Mac'teki ayrı TV ekranının karşılığı. Kendi IddCx sürücümüz (src/sender-windows/driver)
// kuruluyken monitör kapalı durur; yayın başlarken TurnOn() 1920x1080@60 sanal monitörü
// sisteme ekler, yayın bitince TurnOff() kaldırır. Yakalama bu monitörü diğer ekranlar gibi
// HMONITOR üzerinden alır; sürücü kare işlemez.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <set>
#include <string>
#include <vector>

namespace atvm {

class VirtualDisplay {
public:
    VirtualDisplay() = default;
    ~VirtualDisplay();
    VirtualDisplay(const VirtualDisplay&) = delete;
    VirtualDisplay& operator=(const VirtualDisplay&) = delete;

    // Sürücünün aygıt arabirimi sistemde var mı (kurulu ve çalışıyor).
    static bool DriverPresent();

    // Tek seferlik kurulum (YÖNETİCİ ister): Root\PaneCastDisplay kök aygıtını yoksa oluşturur
    // ve INF'teki sürücüyü ona bağlar. Aygıt kalıcıdır; sonraki açılışlarda uygulama yalnız
    // IOCTL ile monitörü açar/kapar (yönetici gerekmez). SwDeviceCreate kullanılmadı: belge
    // ("The calling process must have Administrator access") her yayında yönetici isterdi.
    // Dönüş: Win32 hata kodu (ERROR_SUCCESS = tamam).
    static DWORD InstallDevice(const std::wstring& infPath, bool* rebootRequired);
    // Kurulumun tersi (YÖNETİCİ ister): kök aygıtı kaldırır. Kaldırılan aygıt sayısını yazar.
    static DWORD RemoveDevice(int* removed);

    // Monitörü açar ve masaüstüne katılmasını bekler. Başarıda Monitor() geçerlidir.
    bool TurnOn(DWORD timeoutMs = 5000);
    // Monitörü kapatır ve masaüstünden düşmesini bekler. Açık kalmış (çökmüş oturum)
    // monitörü de kapatır; uygulama açılışında bir kez çağrılabilir. TurnOn() ekran düzenini
    // "genişlet"e çevirdiyse, monitör düştükten sonra TurnOn öncesi kaydedilen düzen geri
    // yüklenir (bu durumda zaman aşımı en az 3 sn'dir: düzeni geri yüklemek için monitörün
    // düşmesi beklenir).
    bool TurnOff(DWORD timeoutMs = 3000);

    bool On() const { return on_; }
    HMONITOR Monitor() const { return monitor_; }
    const std::wstring& GdiName() const { return gdiName_; }  // \\.\DISPLAYn
    // Monitör açık ama Windows onu yinelenmiş (klon) düzende tutuyor: ayrı ekran değil.
    bool Cloned() const { return cloned_; }
    DWORD LastError() const { return err_; }

private:
    bool Open();
    bool Send(DWORD code, void* out, DWORD outSize);
    void SaveTopology();
    bool RestoreTopology();

    HANDLE dev_ = INVALID_HANDLE_VALUE;
    HMONITOR monitor_ = nullptr;
    std::wstring gdiName_;
    bool on_ = false;
    bool cloned_ = false;
    bool topologyExtended_ = false;   // TurnOn düzeni "genişlet"e çevirdi: TurnOff geri yükler
    std::set<std::wstring> before_;   // TurnOn öncesi monitör adları
    std::vector<DISPLAYCONFIG_PATH_INFO> savedPaths_;
    std::vector<DISPLAYCONFIG_MODE_INFO> savedModes_;
    DWORD err_ = 0;
};

}  // namespace atvm
