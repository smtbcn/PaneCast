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

#include <string>

namespace atvm {

class VirtualDisplay {
public:
    VirtualDisplay() = default;
    ~VirtualDisplay();
    VirtualDisplay(const VirtualDisplay&) = delete;
    VirtualDisplay& operator=(const VirtualDisplay&) = delete;

    // Sürücünün aygıt arabirimi sistemde var mı (kurulu ve çalışıyor).
    static bool DriverPresent();

    // Monitörü açar ve masaüstüne katılmasını bekler. Başarıda Monitor() geçerlidir.
    bool TurnOn(DWORD timeoutMs = 5000);
    // Monitörü kapatır ve masaüstünden düşmesini bekler. Açık kalmış (çökmüş oturum)
    // monitörü de kapatır; uygulama açılışında bir kez çağrılabilir.
    bool TurnOff(DWORD timeoutMs = 3000);

    HMONITOR Monitor() const { return monitor_; }
    const std::wstring& GdiName() const { return gdiName_; }  // \\.\DISPLAYn
    // Monitör açık ama Windows onu yinelenmiş (klon) düzende tutuyor: ayrı ekran değil.
    bool Cloned() const { return cloned_; }
    DWORD LastError() const { return err_; }

private:
    bool Open();
    bool Send(DWORD code, void* out, DWORD outSize);

    HANDLE dev_ = INVALID_HANDLE_VALUE;
    HMONITOR monitor_ = nullptr;
    std::wstring gdiName_;
    bool on_ = false;
    bool cloned_ = false;
    DWORD err_ = 0;
};

}  // namespace atvm
