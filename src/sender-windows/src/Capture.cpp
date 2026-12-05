// PaneCast — Windows yayıncısı: Windows Graphics Capture (WGC) uygulaması.
//
// Akış: CreateDirect3D11DeviceFromDXGIDevice ile IDirect3DDevice (kodlayıcıyla aynı
// D3D11 aygıt) → IGraphicsCaptureItemInterop::CreateForWindow → Direct3D11CaptureFramePool
// (BGRA, 2 tampon). FrameArrived en son kareyi üçlü halkaya kopyalar ve kare olayını kurar;
// MirrorSession uyanıp Latest() ile boş "yaz/sun/kodla" rolü döndürür: kodlama sırasında WGC tampona
// yazamaz (kopyalar ayırılmış slotlara gider, CopyResource ~0.1 ms).
// Pencere boyutu değişirse slot o ölçüde yeniden yaratılır (ayrıntı: EnsureSlot).
#include "Capture.h"

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <d3d11.h>
#include <dxgi.h>
#include <dwmapi.h>
#include <unknwn.h>

#include <cstdio>

#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <algorithm>
#include <cstdio>
#include <mutex>
#include <vector>

namespace atvm {

namespace {

namespace wf = winrt::Windows::Foundation;
namespace wg = winrt::Windows::Graphics;
namespace wgcap = winrt::Windows::Graphics::Capture;
namespace wgdx = winrt::Windows::Graphics::DirectX;

// ID3D11Device → WinRT IDirect3DDevice (SDK'nın ara yüz köprüsü).
wgdx::Direct3D11::IDirect3DDevice MakeDirect3DDevice(ID3D11Device* dev) {
    IDXGIDevice* dxgi = nullptr;
    dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi));
    if (!dxgi) throw winrt::hresult_error(winrt::hresult(E_POINTER));
    winrt::com_ptr<::IInspectable> insp;
    winrt::check_hresult(::CreateDirect3D11DeviceFromDXGIDevice(dxgi, insp.put()));
    dxgi->Release();
    return insp.as<wgdx::Direct3D11::IDirect3DDevice>();
}

wgcap::GraphicsCaptureItem ItemForWindow(HWND hwnd) {
    auto factory = winrt::get_activation_factory<wgcap::GraphicsCaptureItem>();
    auto interop = factory.as<::IGraphicsCaptureItemInterop>();
    winrt::com_ptr<::IUnknown> unknown;
    winrt::check_hresult(interop->CreateForWindow(
        hwnd, winrt::guid_of<wgcap::GraphicsCaptureItem>(),
        reinterpret_cast<void**>(unknown.put())));
    return unknown.as<wgcap::GraphicsCaptureItem>();
}

wgcap::GraphicsCaptureItem ItemForMonitor(HMONITOR hmon) {
    auto factory = winrt::get_activation_factory<wgcap::GraphicsCaptureItem>();
    auto interop = factory.as<::IGraphicsCaptureItemInterop>();
    winrt::com_ptr<::IUnknown> unknown;
    winrt::check_hresult(interop->CreateForMonitor(
        hmon, winrt::guid_of<wgcap::GraphicsCaptureItem>(),
        reinterpret_cast<void**>(unknown.put())));
    return unknown.as<wgcap::GraphicsCaptureItem>();
}

ID3D11Texture2D* TextureOfFrame(const wgcap::Direct3D11CaptureFrame& frame) {
    auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
    winrt::com_ptr<ID3D11Texture2D> tex;
    access->GetInterface(__uuidof(ID3D11Texture2D), tex.put_void());
    return tex.detach();   // çağıran hemen kopyalar ve Release eder
}

}  // namespace

struct ScreenCapture::Impl {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;

    // Halka: [0] yaz (FrameArrived), [1] sun (son tamam), [2] kodla (Latest).
    static constexpr int kSlots = 3;
    ID3D11Texture2D* slots[kSlots] = {};
    int slotW[kSlots] = { 0, 0, 0 };
    int slotH[kSlots] = { 0, 0, 0 };
    int64_t slotTime[kSlots] = { 0, 0, 0 };   // slottaki karenin SystemRelativeTime'ı (100 ns)
    int iWrite = 0;
    int iReady = 1;
    int iEncode = 2;

    // Teşhis kaynağı: hazır kareler sırayla döner (Mac'te de 4 kare, ölçüldü).
    static constexpr int kSyntheticFrames = 4;
    ID3D11Texture2D* synTex[kSyntheticFrames] = {};
    int synW = 0;
    int synH = 0;
    uint64_t synIdx = 0;
    bool synthetic = false;

    /// Bir yakalama kaynağı: öğe + havuz + oturum ve iki olay kaydı birlikte açılır ve kapanır.
    struct Source {
        wgcap::GraphicsCaptureItem item { nullptr };
        wgcap::Direct3D11CaptureFramePool pool { nullptr };
        wgcap::GraphicsCaptureSession session { nullptr };
        winrt::event_token frameToken {};
        winrt::event_token closedToken {};

        void Close() {
            if (session) {
                try { session.Close(); } catch (...) {}
                session = nullptr;
            }
            if (pool) {
                if (frameToken.value != 0) {
                    try { pool.FrameArrived(frameToken); } catch (...) {}   // token aşırı yükü kaydı kaldırır
                    frameToken = {};
                }
                try { pool.Close(); } catch (...) {}
                pool = nullptr;
            }
            if (item) {
                if (closedToken.value != 0) {
                    try { item.Closed(closedToken); } catch (...) {}
                    closedToken = {};
                }
                item = nullptr;
            }
        }
    };

    wgdx::Direct3D11::IDirect3DDevice dxDev { nullptr };
    Source src;

    std::mutex mu;
    // Kare geri çağrısı gövdesini bu kilit altında koşar; Stop `closing`'i aynı kilitle kurar,
    // yani koşmakta olan geri çağrı bitmeden doku ve bağlam bırakılmaz, sonrakiler hiç girmez.
    std::mutex cbMu;
    bool closing = false;
    uint64_t seq = 0;      // mu altında artan kare no
    uint64_t servedSeq = 0;  // Latest'e verilen son kare no: dönüş ancak yeniyse
    bool stopReq = false;
    std::string firstErr;  // FrameArrived'daki ilk istisna: "kare gelmiyor" sessiz kalmasın
    std::string diag;      // item/rect/iconic/cloaked — kare gelmeme sebeplerini ayırır
    // Yeni kare olayı (otomatik sıfırlanır): MirrorSession kareyi tik beklemeden, geldiği an kodlar.
    HANDLE frameEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    // WGC asgari kare aralığı: açılıştaki varsayılan ve kurulan değer (100 ns; -1 = API yok).
    long long minUpdDefault = -1;
    long long minUpdSet = -1;

    Impl() = default;
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    ~Impl() {
        if (frameEvt) CloseHandle(frameEvt);
    }

    ID3D11Texture2D* CreateSlot(int w, int h) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = static_cast<UINT>(w);
        td.Height = static_cast<UINT>(h);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        ID3D11Texture2D* tex = nullptr;
        dev->CreateTexture2D(&td, nullptr, &tex);
        return tex;
    }

    void EnsureSlot(int idx, int w, int h) {
        if (slots[idx] && slotW[idx] == w && slotH[idx] == h) return;
        if (slots[idx]) { slots[idx]->Release(); slots[idx] = nullptr; }
        slots[idx] = CreateSlot(w, h);
        slotW[idx] = slots[idx] ? w : 0;
        slotH[idx] = slots[idx] ? h : 0;
    }

    void ReleaseTextures() {
        for (auto& s : slots) { if (s) { s->Release(); s = nullptr; } }
        for (auto& s : synTex) { if (s) { s->Release(); s = nullptr; } }
    }

    void OnFrame(wgcap::Direct3D11CaptureFramePool const& pool) {
        std::lock_guard<std::mutex> cb(cbMu);
        if (closing) return;
        // Kare, olayı getiren havuzdan alınır: SwitchTarget havuzu değiştirirken eski
        // havuzun geç gelen olayı yeni nesneye dokunmasın.
        try {
            wgcap::Direct3D11CaptureFrame frame = pool.TryGetNextFrame();
            ID3D11Texture2D* tex = frame ? TextureOfFrame(frame) : nullptr;
            if (tex) {
                D3D11_TEXTURE2D_DESC td;
                tex->GetDesc(&td);
                // Havuz dokusu kurulduğu boyutta kalır; pencere büyüyünce içerik kırpılır,
                // küçülünce sol üstte durur (ölçüldü: 832x656 → 1888x1040 büyütmede kare
                // 832x656 kaldı, yayın boyutu hiç değişmedi). Kopya içerik kadar alınır,
                // havuz yeni boyutla yeniden kurulur; sonraki kareler tam boyutta gelir.
                const wg::SizeInt32 cs = frame.ContentSize();
                const int cw = std::max(1, std::min(cs.Width, static_cast<int>(td.Width)));
                const int ch = std::max(1, std::min(cs.Height, static_cast<int>(td.Height)));
                if (cs.Width > 0 && cs.Height > 0 &&
                    (cs.Width != static_cast<int>(td.Width) ||
                     cs.Height != static_cast<int>(td.Height)))
                    pool.Recreate(dxDev, wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, cs);
                ID3D11Texture2D* dst = nullptr;
                int slot = -1;
                {   // slot seçimi + kurma: indeksler iki iş parçacığınca döndürülüyor
                    std::lock_guard<std::mutex> lk(mu);
                    slot = iWrite;
                    EnsureSlot(slot, cw, ch);
                    dst = slots[slot];
                }
                if (dst) {
                    // GPU kopyası mu kilidi DIŞINDA
                    if (cw == static_cast<int>(td.Width) && ch == static_cast<int>(td.Height)) {
                        ctx->CopyResource(dst, tex);
                    } else {
                        const D3D11_BOX box { 0, 0, 0, static_cast<UINT>(cw), static_cast<UINT>(ch), 1 };
                        ctx->CopySubresourceRegion(dst, 0, 0, 0, 0, tex, 0, &box);
                    }
                    std::lock_guard<std::mutex> lk(mu);
                    slotTime[slot] = frame.SystemRelativeTime().count();
                    const int next = iReady;
                    iReady = slot;
                    iWrite = next;
                }
                tex->Release();
            }
            // Havuz tamponu çabuk serbest: kareyi derhâl kapat.
            if (frame) try { frame.Close(); } catch (...) {}
        } catch (winrt::hresult_error const& e) {
            std::lock_guard<std::mutex> lk(mu);
            if (firstErr.empty()) firstErr = "kare havuzu: " + winrt::to_string(e.message());
        } catch (...) {
            std::lock_guard<std::mutex> lk(mu);
            if (firstErr.empty()) firstErr = "kare havuzu: bilinmeyen istisna";
        }
        {
            std::lock_guard<std::mutex> lk(mu);
            ++seq;
        }
        if (frameEvt) SetEvent(frameEvt);
    }

    /// Öğe için havuz + oturum kurar, olaylara abone olur ve yakalamayı başlatır. Hata
    /// istisna olarak çıkar ve yarım kurulan parçalar kapatılır; çağıranın elindeki eski
    /// kaynak bu sürede hiç değişmez.
    static Source Open(const std::shared_ptr<Impl>& impl, wgcap::GraphicsCaptureItem const& item,
                       const char** step) {
        Source s;
        s.item = item;
        try {
            *step = "kare havuzu";
            // CreateFreeThreaded: Create() FrameArrived'ı kurucu iş parçacığının MESAJ POMPASINA
            // bağlar; pompa olmayan iş parçacığında kurulduğunda hiç kare gelmiyordu
            // (ölçüldü: `arrived=0 err=-`, istisna yok).
            s.pool = wgcap::Direct3D11CaptureFramePool::CreateFreeThreaded(
                impl->dxDev, wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                2,  // havuz tampon sayısı: SDK örneğiyle aynı
                item.Size());
            *step = "oturum";
            s.session = s.pool.CreateCaptureSession(item);
            // WGC varsayılanı en sık 16 ms'de bir kare veriyor ve bu süre ekranın tazeleme
            // adımına yukarı yuvarlanıyor: 144 Hz panelde her 3. tazeleme = 48 kare/sn; sanal
            // TV ekranında da 48 (ölçüldü, 60 ve 144 kare/sn kaynakla). Alt sınır 1 ms'ye
            // indirilir; kare hızını MirrorSession'ın kare bütçesi belirler. API Windows 11
            // 24H2'den önce yok: istisna yutulur, varsayılan davranış sürer.
            try {
                const long long before = s.session.MinUpdateInterval().count();
                s.session.MinUpdateInterval(wf::TimeSpan { 10000 });
                const long long after = s.session.MinUpdateInterval().count();
                std::lock_guard<std::mutex> lk(impl->mu);
                impl->minUpdDefault = before;
                impl->minUpdSet = after;
            } catch (...) {
            }
            // Geri çağrılar zayıf tutar: yayın kapandıktan sonra gelen olay bırakılmış Impl'e
            // yazmasın (ölçülen çökme 0xc0000409).
            std::weak_ptr<Impl> weak = impl;
            s.frameToken = s.pool.FrameArrived(
                [weak](wgcap::Direct3D11CaptureFramePool const& pool, wf::IInspectable const&) {
                    if (auto keep = weak.lock()) keep->OnFrame(pool);
                });
            s.closedToken = s.item.Closed(
                [weak](wgcap::GraphicsCaptureItem const&, wf::IInspectable const&) {
                    auto keep = weak.lock();
                    if (!keep) return;
                    std::lock_guard<std::mutex> lk(keep->mu);
                    keep->stopReq = true;   // kaynak kapandı: MirrorSession sourceClosed() ile görür
                });
            *step = "başlatma";
            s.session.StartCapture();
            return s;
        } catch (...) {
            s.Close();
            throw;
        }
    }
};

ID3D11Device* OpenVideoDevice(const std::function<void(const std::string&)>& log) {
    const D3D_FEATURE_LEVEL want[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                       D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    ID3D11Device* dev = nullptr;

    // Optimus / Çift GPU: NVIDIA/AMD harici GPU varsa donanım kodlayıcı için tercih edilir
    IDXGIFactory1* fact = nullptr;
    IDXGIAdapter1* bestAdapter = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&fact))) && fact) {
        IDXGIAdapter1* ad = nullptr;
        for (UINT i = 0; fact->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; ++i) {
            DXGI_ADAPTER_DESC1 d = {};
            ad->GetDesc1(&d);
            if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
                ad->Release();
                continue;
            }
            if (d.VendorId == 0x10DE || d.VendorId == 0x1002) { // NVIDIA veya AMD
                bestAdapter = ad; // sahiplik devralınır
                break;
            }
            if (!bestAdapter && i == 0) {
                bestAdapter = ad; // varsayılan birincil
                continue;
            }
            ad->Release();
        }
        fact->Release();
    }

    HRESULT hr = E_FAIL;
    if (bestAdapter) {
        hr = D3D11CreateDevice(bestAdapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                               D3D11_CREATE_DEVICE_VIDEO_SUPPORT, want, 4,
                               D3D11_SDK_VERSION, &dev, nullptr, nullptr);
        bestAdapter->Release();
    }
    if (FAILED(hr) || !dev) {
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                               D3D11_CREATE_DEVICE_VIDEO_SUPPORT, want, 4,
                               D3D11_SDK_VERSION, &dev, nullptr, nullptr);
    }
    if (FAILED(hr) || !dev) {
        char b[32];
        snprintf(b, sizeof(b), "0x%08X", static_cast<unsigned>(hr));
        if (log) log(std::string("D3D11 aygıtı açılamadı hr=") + b);
        return nullptr;
    }
    // Hangi ekran kartında açıldığı: donanım kodlayıcı girdisi AYNI kartın dokularıyla
    // beslenmek zorunda; farklı kartta MFT girdiyi yutuyor ve çıktı vermiyor (task #20
    // birincil şüphesi) → kart adı ve LUID günlüğe düşürülüyor.
    if (log) {
        IDXGIDevice* gd = nullptr;
        if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&gd)))) {
            IDXGIAdapter* ad = nullptr;
            if (SUCCEEDED(gd->GetAdapter(&ad))) {
                DXGI_ADAPTER_DESC d {};
                if (SUCCEEDED(ad->GetDesc(&d))) {
                    char b[220];
                    snprintf(b, sizeof(b), "D3D11 aygıt: %ls (id=%04X:%04X) LUID=%u:%u",
                             d.Description, d.VendorId, d.DeviceId,
                             static_cast<unsigned>(d.AdapterLuid.HighPart),
                             static_cast<unsigned>(d.AdapterLuid.LowPart));
                    log(b);
                }
                ad->Release();
            }
            gd->Release();
        }
    }
    return dev;
}

ScreenCapture::ScreenCapture() = default;ScreenCapture::~ScreenCapture() = default;

bool ScreenCapture::Start(HWND hwnd, ID3D11Device* dev, std::string* err) {
    return StartItem(hwnd, nullptr, dev, err);
}

bool ScreenCapture::StartMonitor(HMONITOR hmon, ID3D11Device* dev, std::string* err) {
    return StartItem(nullptr, hmon, dev, err);
}

bool ScreenCapture::StartItem(HWND hwnd, HMONITOR hmon, ID3D11Device* dev, std::string* err) {
    impl_ = std::make_shared<Impl>();
    impl_->dev = dev;   // AddRef yok — ömür MirrorSession (aynı sahibi yazar) aşar
    dev->GetImmediateContext(&impl_->ctx);
    if (!impl_->ctx) { impl_.reset(); if (err) *err = "device context yok"; return false; }

    // Adım adı tutulur: "Could not capture the given window." Windows'un genel
    // yakalama yazısı — hangi çağrının ve hangi HRESULT'in attığı olmadan ayırt
    // edilemiyor (yükseltilmiş/DRM korumalı pencere ayrımı burada kayboluyordu).
    const char* step = "?";
    try {
        step = "D3D aygıtı";
        impl_->dxDev = MakeDirect3DDevice(dev);
        step = hwnd ? "öğe" : "monitör";
        const wgcap::GraphicsCaptureItem item = hwnd ? ItemForWindow(hwnd) : ItemForMonitor(hmon);
        const wg::SizeInt32 sz = item.Size();
        char b[192];
        if (hwnd) {   // Teşhis: kare gelmemesinin en olası sebebi küçültülmüş/ölçüsü bozuk pencere.
            RECT wr {};
            GetWindowRect(hwnd, &wr);
            int cloaked = 0;
            DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
            snprintf(b, sizeof(b), "item=%dx%d rect=%ldx%ld iconic=%d cloaked=%d", sz.Width,
                     sz.Height, static_cast<long>(wr.right - wr.left),
                     static_cast<long>(wr.bottom - wr.top), IsIconic(hwnd) ? 1 : 0, cloaked);
        } else {
            snprintf(b, sizeof(b), "monitor item=%dx%d", sz.Width, sz.Height);
        }
        impl_->diag = b;
        impl_->src = Impl::Open(impl_, item, &step);
        return true;
    } catch (winrt::hresult_error const& e) {
        char code[24];
        snprintf(code, sizeof(code), " (0x%08X)", static_cast<unsigned>(e.code().value));
        if (err) *err = std::string(step) + ": " + winrt::to_string(e.message()) + code;
    } catch (...) {
        if (err) *err = "WGC başlatılamadı";
    }
    impl_->dxDev = nullptr;
    impl_->ctx->Release();
    impl_.reset();
    return false;
}

bool ScreenCapture::SwitchTarget(HWND hwnd, HMONITOR hmon) {
    if (!impl_ || impl_->synthetic) return false;
    // Yeni kaynak önce tamamen kurulur; kurulamazsa eski kaynak yakalamayı sürdürür.
    Impl::Source next;
    try {
        const char* step = "?";
        next = Impl::Open(impl_, hwnd ? ItemForWindow(hwnd) : ItemForMonitor(hmon), &step);
    } catch (...) {
        return false;
    }
    impl_->src.Close();
    impl_->src = next;
    // Eski kaynağın "kapandı" bayrağı yeni hedefe taşınmasın (ölü pencereden aynı
    // uygulamanın başka penceresine geçişte yayın kendini durdurmasın).
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->stopReq = false;
    return true;
}

bool ScreenCapture::StartSynthetic(int width, int height, ID3D11Device* dev, std::string* err) {
    impl_ = std::make_shared<Impl>();
    impl_->dev = dev;
    dev->GetImmediateContext(&impl_->ctx);
    if (!impl_->ctx) { impl_.reset(); if (err) *err = "device context yok"; return false; }
    if (width < 2 || height < 2) {
        impl_->ctx->Release();
        impl_.reset();
        if (err) *err = "sentetik boyut geçersiz";
        return false;
    }
    // Mac syntheticFrame deseni: yüksek frekanslı luma (kodlayıcıyı zorlar), 4 hazır kare.
    std::vector<uint8_t> img(static_cast<size_t>(width) * height * 4);
    for (int i = 0; i < Impl::kSyntheticFrames; ++i) {
        ID3D11Texture2D* tex = impl_->CreateSlot(width, height);
        if (!tex) {
            impl_->ReleaseTextures();
            impl_->ctx->Release();
            impl_.reset();
            if (err) *err = "sentetik doku oluşturulamadı";
            return false;
        }
        const int seed = i * 61;
        for (int y = 0; y < height; ++y) {
            uint8_t* row = img.data() + static_cast<size_t>(y) * width * 4;
            for (int x = 0; x < width; ++x) {
                const uint8_t v = static_cast<uint8_t>((x + y * 3 + seed) & 0xFF);
                row[x * 4 + 0] = v;
                row[x * 4 + 1] = v;
                row[x * 4 + 2] = v;
                row[x * 4 + 3] = 0xFF;
            }
        }
        impl_->ctx->UpdateSubresource(tex, 0, nullptr, img.data(),
                                      static_cast<UINT>(width * 4), 0);
        impl_->synTex[i] = tex;
    }
    impl_->synW = width;
    impl_->synH = height;
    impl_->synthetic = true;
    return true;
}

void ScreenCapture::Stop() {
    if (!impl_) return;
    // Koşan kare geri çağrısı bitene dek beklenir; sonra gelenler `closing` görüp çıkar.
    {
        std::lock_guard<std::mutex> cb(impl_->cbMu);
        impl_->closing = true;
    }
    impl_->src.Close();
    impl_->dxDev = nullptr;
    impl_->ReleaseTextures();
    impl_->ctx->Release();
    impl_.reset();
}

uint64_t ScreenCapture::framesArrived() const {
    if (!impl_) return 0;
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->seq;
}

std::string ScreenCapture::lastError() const {
    if (!impl_) return {};
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->firstErr;
}

HANDLE ScreenCapture::frameEvent() const {
    return impl_ && !impl_->synthetic ? impl_->frameEvt : nullptr;
}

std::string ScreenCapture::cadenceNote() const {
    if (!impl_ || impl_->synthetic) return {};
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->minUpdSet < 0) return "WGC asgari kare aralığı ayarlanamadı (API yok), varsayılan sürüyor";
    char b[96];
    snprintf(b, sizeof(b), "WGC asgari kare aralığı %.1f ms → %.1f ms",
             static_cast<double>(impl_->minUpdDefault) / 10000.0,
             static_cast<double>(impl_->minUpdSet) / 10000.0);
    return b;
}

std::string ScreenCapture::diagnostics() const {
    if (!impl_) return {};
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->diag;
}

bool ScreenCapture::sourceClosed() const {
    if (!impl_) return false;
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->stopReq;
}

bool ScreenCapture::Latest(CapturedFrame* out, std::string* err) {
    if (!impl_ || !out) {
        if (err && !out) *err = "out yok";
        else if (err) *err = "yakalama yok";
        return false;
    }
    Impl* self = impl_.get();
    if (self->synthetic) {
        const int idx = static_cast<int>(self->synIdx % Impl::kSyntheticFrames);
        ++self->synIdx;
        ID3D11Texture2D* t = self->synTex[idx];
        if (!t) { if (err) *err = "sentetik yüzey yok"; return false; }
        t->AddRef();                 // RAII bırakır: havuz referansı eksilmesin
        out->bgra = t;
        out->width = self->synW;
        out->height = self->synH;
        out->seq = self->synIdx;
        return true;
    }
    {
        std::lock_guard<std::mutex> lk(self->mu);
        if (self->stopReq) {
            if (err) *err = "yakalama kaynak kapandı";
            return false;
        }
    }
    int eIdx = -1;
    int w = 0;
    int h = 0;
    uint64_t s = 0;
    int64_t t = 0;
    ID3D11Texture2D* held = nullptr;
    {
        std::lock_guard<std::mutex> lk(self->mu);
        if (self->seq == 0) {
            if (err) *err = self->firstErr.empty() ? "henüz çerçeve gelmedi" : self->firstErr;
            return false;
        }
        // Halka YALNIZ yeni kare geldiğinde döner. Her çağrıda döndürmek, sabit pencerede
        // (WGC tek kare verdi) hiç doldurulmamış slota bakmaya yol açıyordu — ölçüldü:
        // "çerçeve yüzeyi yok" kısırdöngüsü.
        if (self->seq != self->servedSeq) {
            const int tmp = self->iEncode;
            self->iEncode = self->iReady;
            self->iReady = tmp;
            self->servedSeq = self->seq;
        }
        eIdx = self->iEncode;
        w = self->slotW[eIdx];
        h = self->slotH[eIdx];
        s = self->seq;
        t = self->slotTime[eIdx];
        if (self->slots[eIdx] && w > 0 && h > 0) {
            held = self->slots[eIdx];
            held->AddRef();          // çağıran bitirene dek yaşar (CapturedFrame RAII)
        }
    }
    if (!held) {
        if (err) *err = "çerçeve yüzeyi yok";
        return false;
    }
    out->bgra = held;
    out->width = w;
    out->height = h;
    out->seq = s;
    out->time100ns = t;
    return true;
}

}  // namespace atvm
