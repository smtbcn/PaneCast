// PaneCast — Windows yayıncısı: Windows Graphics Capture pencere yakalama.
//
// Yakalama, MirrorSession'ın sağladığı D3D11 aygıtın ÜZERİNDE oluşturulur (ADR-003
// pencere-özel yakalama; Mac'deki gibi tam ekranı yakalayıp kırpmıyoruz). Çözünürlük
// kopyalama yoluyla sunulur: FrameArrived en son kareyi iç dokuya kopyalar, Latest()
// da MirrorSession'ın hızlandırıcı iş parçacığından çağrıldığında onu yerine atar —
// birkaç mikro saniyelik kilit ile; kodlama kilitleme zincirine girmez.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace atvm {

/// Yayın hattının ortak D3D11 aygıtı: WGC yüzeyleri, VideoProcessorBlt ve kodlayıcı aynı
/// aygıtı paylaşmak zorunda (aygıt yöneticisi üzerinden). VIDEO_SUPPORT bayrağı zorunlu —
/// ID3D11VideoDevice ancak böyle sorulabiliyor. Aygıtı çağıran bırakır.
ID3D11Device* OpenVideoDevice(const std::function<void(const std::string&)>& log);

/// Latest() tarafından döndürülen ÇERÇEVE: sahiplik RAII ile biter. Doku sayacı
/// Latest'te artırılır; kopya Destroy'da bırakılır. Böylece kodlayıcı çerçeveyi
/// elinde tutarken halka o slotu yeniden kurabilir (ölçülen çökme: 0xc0000409 —
/// ödünç işaretçi iken doku serbest bırakılıyordu).
struct CapturedFrame {
    ID3D11Texture2D* bgra = nullptr;
    int width = 0;
    int height = 0;
    uint64_t seq = 0;
    /// WGC karesinin `SystemRelativeTime` değeri (QPC, 100 ns); 0 = bilinmiyor (sentetik).
    int64_t time100ns = 0;

    CapturedFrame() = default;
    ~CapturedFrame() { if (bgra) bgra->Release(); }
    CapturedFrame(const CapturedFrame&) = delete;
    CapturedFrame& operator=(const CapturedFrame&) = delete;
    CapturedFrame(CapturedFrame&& o) noexcept
        : bgra(o.bgra), width(o.width), height(o.height), seq(o.seq), time100ns(o.time100ns) {
        o.bgra = nullptr;
    }
    CapturedFrame& operator=(CapturedFrame&& o) noexcept {
        if (this != &o) {
            if (bgra) bgra->Release();
            bgra = o.bgra; width = o.width; height = o.height; seq = o.seq;
            time100ns = o.time100ns;
            o.bgra = nullptr;
        }
        return *this;
    }
};

class ScreenCapture {
public:
    ScreenCapture();
    ~ScreenCapture();
    ScreenCapture(const ScreenCapture&) = delete;
    ScreenCapture& operator=(const ScreenCapture&) = delete;

    /// Pencere yakalama oturumu başlatır; aygıt, kodlayıcı ile paylaşılan aygıttır.
    bool Start(HWND hwnd, ID3D11Device* dev, std::string* err);
    /// Monitör/ekran yakalama oturumu başlatır (TV ekranı modu / sanal ekran).
    bool StartMonitor(HMONITOR hmon, ID3D11Device* dev, std::string* err);
    /// Yayın sırasında hedefi kesintisiz değiştirir (pencere veya monitör). Yeni hedef
    /// kurulamazsa false döner ve eski hedef yakalanmaya devam eder.
    bool SwitchTarget(HWND hwnd, HMONITOR hmon = nullptr);
    /// Teşhis kaynağı (Mac `mirror --source synthetic` karşılığı): WGC ve pencere yok,
    /// hazır BGRA kareler döner. Etkileşimli oturum gerektirmediği için SSH'tan ölçülür.
    bool StartSynthetic(int width, int height, ID3D11Device* dev, std::string* err);
    /// Oturumu durdurur; koşmakta olan kare geri çağrısı bitene dek bekler.
    void Stop();

    /// En son yakalanan çerçevenin ödünç BGRA yüzeyi; seq: kare no (artmazsa yeni kare
    /// gelmemiştir — MirrorSession aynı seq'i yeniden kodlar veya atlar).
    bool Latest(CapturedFrame* out, std::string* err);

    /// Kaynak pencere kapandı mı (WGC `Closed` olayı)? Yayın kendi kendine durmalı:
    /// aksi hâlde sonsuz "yakalama yok" denemesine dönüyordu (ölçüldü: tekrar 9181).
    bool sourceClosed() const;
    /// FrameArrived kaç kez koştu: 0 ise havuz hiç tetiklenmedi (oturum/izin farkı),
    /// >0 ama Latest başarısızsa kare alınırken sorun var demektir.
    uint64_t framesArrived() const;
    /// Havuz geri çağrısında yakalanan ilk istisnanın metni (boş = istisna yok).
    std::string lastError() const;
    /// item/rect/iconic/cloaked özeti — "kare yok"un sebebini ayırmak için.
    std::string diagnostics() const;
    /// Yeni kare geldikçe işaretlenen otomatik sıfırlanan olay (sentetik kaynakta nullptr).
    HANDLE frameEvent() const;
    /// WGC asgari kare aralığının varsayılanı ve kurulan değeri (günlük için).
    std::string cadenceNote() const;

private:
    bool StartItem(HWND hwnd, HMONITOR hmon, ID3D11Device* dev, std::string* err);

    struct Impl;
    // Paylaşımlı: WGC kare geri çağrısı kendi iş parçacığında GEC gelebilir;
    // lambda zayıf tutar, yayın kapanmışsa dokunmaz (ölçülen çökme 0xc0000409:
    // temiz durdurmadan sonra gelen kare olayı bırakılmış Impl'e yazıyordu).
    std::shared_ptr<Impl> impl_;
};

}  // namespace atvm
