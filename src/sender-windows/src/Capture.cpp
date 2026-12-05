// PaneCast — Windows yayıncısı: Windows Graphics Capture (WGC) uygulaması.
//
// Akış: CreateDirect3D11DeviceFromDXGIDevice ile IDirect3DDevice (kodlayıcıyla aynı
// D3D11 aygıt) → IGraphicsCaptureItemInterop::CreateForWindow → Direct3D11CaptureFramePool
// (BGRA, 2 tampon). FrameArrived en son kareyi üçlü halkaya kopyalar; MirrorSession 60 Hz
// döngüde Latest() ile boş "yaz/sun/kodla" rolü döndürür: kodlama sırasında WGC tampona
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
    int maxDim = 0;

    // Halka: [0] yaz (FrameArrived), [1] sun (son tamam), [2] kodla (Latest).
    static constexpr int kSlots = 3;
    ID3D11Texture2D* slots[kSlots] = {};
    int slotW[kSlots] = { 0, 0, 0 };
    int slotH[kSlots] = { 0, 0, 0 };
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

    wgdx::Direct3D11::IDirect3DDevice dxDev { nullptr };
    wgcap::GraphicsCaptureItem item { nullptr };
    wgcap::Direct3D11CaptureFramePool pool { nullptr };
    wgcap::GraphicsCaptureSession session { nullptr };
    winrt::event_token frameToken {};
    winrt::event_token closedToken {};

    std::mutex mu;
    std::atomic<int> inCb { 0 };   // o anda koşan WGC geri çağrısı
    uint64_t seq = 0;      // mu altında artan kare no
    uint64_t servedSeq = 0;  // Latest'e verilen son kare no: dönüş ancak yeniyse
    bool stopReq = false;
    std::string firstErr;  // FrameArrived'daki ilk istisna: "kare gelmiyor" sessiz kalmasın
    std::string diag;      // item/rect/iconic/cloaked — kare gelmeme sebeplerini ayırır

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

    void TeardownSession() {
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
        dxDev = nullptr;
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
        step = "öğe";
        impl_->item = ItemForWindow(hwnd);
        {   // Teşhis: kare gelmemesinin en olası sebebi küçültülmüş/ölçüsü bozuk pencere.
            RECT wr {};
            GetWindowRect(hwnd, &wr);
            const wg::SizeInt32 sz = impl_->item.Size();
            char b[192];
            snprintf(b, sizeof(b),
                     "item=%dx%d rect=%ldx%ld iconic=%d cloaked=%d", sz.Width, sz.Height,
                     static_cast<long>(wr.right - wr.left), static_cast<long>(wr.bottom - wr.top),
                     IsIconic(hwnd) ? 1 : 0, [&] {
                         int c = 0;
                         DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &c, sizeof(c));
                         return c;
                     }());
            impl_->diag = b;
        }
        // CreateFreeThreaded: Create() FrameArrived'ı kurucu iş parçacığının MESAJ POMPASINA
        // bağlar; yayın işçisi/pompa olmayan iş parçacığında kurulduğunda hiç kare
        // gelmiyordu (ölçüldü: `arrived=0 err=-`, istisna yok).
        step = "kare havuzu";
        impl_->pool = wgcap::Direct3D11CaptureFramePool::CreateFreeThreaded(
            impl_->dxDev, wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized,
            2,  // havuz tampon sayısı: SDK örneğiyle aynı
            impl_->item.Size());
        step = "oturum";
        impl_->session = impl_->pool.CreateCaptureSession(impl_->item);

        const wg::SizeInt32 baseSize = impl_->item.Size();
        Impl* self = impl_.get();
        self->maxDim = baseSize.Width > baseSize.Height ? baseSize.Width : baseSize.Height;

        std::weak_ptr<Impl> weak = impl_;
        impl_->frameToken = impl_->pool.FrameArrived(
            [weak](wgcap::Direct3D11CaptureFramePool const&, wf::IInspectable const&) {
                auto keep = weak.lock();
                if (!keep) return;                 // yayın çoktan kapatıldı
                Impl* self = keep.get();
                self->inCb.fetch_add(1);
                struct Guard {
                    Impl* p;
                    ~Guard() { p->inCb.fetch_sub(1); }
                } guard {self};
                // Gerçek kare havuzdan alınır: event yalnız bildirim taşır.
                try {
                    wgcap::Direct3D11CaptureFrame frame = self->pool.TryGetNextFrame();
                    ID3D11Texture2D* tex = TextureOfFrame(frame);
                    if (tex) {
                        D3D11_TEXTURE2D_DESC td;
                        tex->GetDesc(&td);
                        ID3D11Texture2D* dst = nullptr;
                        int slot = -1;
                        {   // slot seçimi + kurma: indeksler iki iş parçacığınca döndürülüyor
                            std::lock_guard<std::mutex> lk(self->mu);
                            slot = self->iWrite;
                            self->EnsureSlot(slot, static_cast<int>(td.Width),
                                             static_cast<int>(td.Height));
                            dst = self->slots[slot];
                        }
                        if (dst) {
                            self->ctx->CopyResource(dst, tex);   // GPU kopyası kilit DIŞINDA
                            std::lock_guard<std::mutex> lk(self->mu);
                            const int next = self->iReady;
                            self->iReady = slot;
                            self->iWrite = next;
                        }
                        tex->Release();
                    }
                    // Havuz tamponu çabuk serbest: kareyi derhâl kapat.
                    try { frame.Close(); } catch (...) {}
                } catch (winrt::hresult_error const& e) {
                    std::lock_guard<std::mutex> lk(self->mu);
                    if (self->firstErr.empty())
                        self->firstErr = "kare havuzu: " + winrt::to_string(e.message());
                } catch (...) {
                    std::lock_guard<std::mutex> lk(self->mu);
                    if (self->firstErr.empty()) self->firstErr = "kare havuzu: bilinmeyen istisna";
                }
                std::lock_guard<std::mutex> lk(self->mu);
                ++self->seq;
            });

        impl_->closedToken = impl_->item.Closed(
            [weak](wf::IInspectable const&, wf::IInspectable const&) {
                auto keep = weak.lock();
                if (!keep) return;
                Impl* self = keep.get();
                std::lock_guard<std::mutex> lk(self->mu);
                self->stopReq = true;   // pencere kapandı: MirrorSession Latest'te görür
            });

        impl_->session.StartCapture();
        return true;
    } catch (winrt::hresult_error const& e) {
        char code[24];
        snprintf(code, sizeof(code), " (0x%08X)", static_cast<unsigned>(e.code().value));
        if (err) *err = std::string(step) + ": " + winrt::to_string(e.message()) + code;
        impl_->TeardownSession();
        impl_->ctx->Release();
        impl_.reset();
        return false;
    } catch (...) {
        if (err) *err = "WGC başlatılamadı";
        impl_->TeardownSession();
        impl_->ctx->Release();
        impl_.reset();
        return false;
    }
}

bool ScreenCapture::StartMonitor(HMONITOR hmon, ID3D11Device* dev, std::string* err) {
    impl_ = std::make_shared<Impl>();
    impl_->dev = dev;
    dev->GetImmediateContext(&impl_->ctx);
    if (!impl_->ctx) { impl_.reset(); if (err) *err = "device context yok"; return false; }

    const char* step = "?";
    try {
        step = "D3D aygıtı";
        impl_->dxDev = MakeDirect3DDevice(dev);
        step = "monitör";
        impl_->item = ItemForMonitor(hmon);
        const wg::SizeInt32 sz = impl_->item.Size();
        char b[128];
        snprintf(b, sizeof(b), "monitor item=%dx%d", sz.Width, sz.Height);
        impl_->diag = b;

        step = "kare havuzu";
        impl_->pool = wgcap::Direct3D11CaptureFramePool::CreateFreeThreaded(
            impl_->dxDev, wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, impl_->item.Size());
        step = "oturum";
        impl_->session = impl_->pool.CreateCaptureSession(impl_->item);

        const wg::SizeInt32 baseSize = impl_->item.Size();
        Impl* self = impl_.get();
        self->maxDim = baseSize.Width > baseSize.Height ? baseSize.Width : baseSize.Height;

        std::weak_ptr<Impl> weak = impl_;
        impl_->frameToken = impl_->pool.FrameArrived(
            [weak](wgcap::Direct3D11CaptureFramePool const&, wf::IInspectable const&) {
                auto keep = weak.lock();
                if (!keep) return;
                Impl* self = keep.get();
                self->inCb.fetch_add(1);
                struct Guard {
                    Impl* p;
                    ~Guard() { p->inCb.fetch_sub(1); }
                } guard {self};
                try {
                    wgcap::Direct3D11CaptureFrame frame = self->pool.TryGetNextFrame();
                    ID3D11Texture2D* tex = TextureOfFrame(frame);
                    if (tex) {
                        D3D11_TEXTURE2D_DESC td;
                        tex->GetDesc(&td);
                        ID3D11Texture2D* dst = nullptr;
                        int slot = -1;
                        {
                            std::lock_guard<std::mutex> lk(self->mu);
                            slot = self->iWrite;
                            self->EnsureSlot(slot, static_cast<int>(td.Width),
                                             static_cast<int>(td.Height));
                            dst = self->slots[slot];
                        }
                        if (dst) {
                            self->ctx->CopyResource(dst, tex);
                            std::lock_guard<std::mutex> lk(self->mu);
                            const int next = self->iReady;
                            self->iReady = slot;
                            self->iWrite = next;
                        }
                        tex->Release();
                    }
                    try { frame.Close(); } catch (...) {}
                } catch (winrt::hresult_error const& e) {
                    std::lock_guard<std::mutex> lk(self->mu);
                    if (self->firstErr.empty())
                        self->firstErr = "kare havuzu: " + winrt::to_string(e.message());
                } catch (...) {
                    std::lock_guard<std::mutex> lk(self->mu);
                    if (self->firstErr.empty()) self->firstErr = "kare havuzu: bilinmeyen istisna";
                }
                std::lock_guard<std::mutex> lk(self->mu);
                ++self->seq;
            });

        impl_->closedToken = impl_->item.Closed(
            [weak](wf::IInspectable const&, wf::IInspectable const&) {
                auto keep = weak.lock();
                if (!keep) return;
                Impl* self = keep.get();
                std::lock_guard<std::mutex> lk(self->mu);
                self->stopReq = true;
            });

        impl_->session.StartCapture();
        return true;
    } catch (winrt::hresult_error const& e) {
        char code[24];
        snprintf(code, sizeof(code), " (0x%08X)", static_cast<unsigned>(e.code().value));
        if (err) *err = std::string(step) + ": " + winrt::to_string(e.message()) + code;
        impl_->TeardownSession();
        impl_->ctx->Release();
        impl_.reset();
        return false;
    } catch (...) {
        if (err) *err = "WGC başlatılamadı";
        impl_->TeardownSession();
        impl_->ctx->Release();
        impl_.reset();
        return false;
    }
}

bool ScreenCapture::SwitchTarget(HWND hwnd, HMONITOR hmon) {
    if (!impl_ || !impl_->dev) return false;
    try {
        wgcap::GraphicsCaptureItem newItem = (hwnd != nullptr) ? ItemForWindow(hwnd) : ItemForMonitor(hmon);
        if (!newItem) return false;

        impl_->TeardownSession();
        {
            // Eski kaynağın "kapandı" bayrağı yeni hedefe taşınmasın (ölü pencereden aynı
            // uygulamanın başka penceresine geçişte yayın kendini durdurmasın).
            std::lock_guard<std::mutex> lk(impl_->mu);
            impl_->stopReq = false;
        }
        impl_->dxDev = MakeDirect3DDevice(impl_->dev);
        impl_->item = newItem;
        impl_->pool = wgcap::Direct3D11CaptureFramePool::CreateFreeThreaded(
            impl_->dxDev, wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, impl_->item.Size());
        impl_->session = impl_->pool.CreateCaptureSession(impl_->item);

        const wg::SizeInt32 baseSize = impl_->item.Size();
        impl_->maxDim = baseSize.Width > baseSize.Height ? baseSize.Width : baseSize.Height;

        std::weak_ptr<Impl> weak = impl_;
        impl_->frameToken = impl_->pool.FrameArrived(
            [weak](wgcap::Direct3D11CaptureFramePool const&, wf::IInspectable const&) {
                auto keep = weak.lock();
                if (!keep) return;
                Impl* self = keep.get();
                self->inCb.fetch_add(1);
                struct Guard {
                    Impl* p;
                    ~Guard() { p->inCb.fetch_sub(1); }
                } guard {self};
                try {
                    wgcap::Direct3D11CaptureFrame frame = self->pool.TryGetNextFrame();
                    ID3D11Texture2D* tex = TextureOfFrame(frame);
                    if (tex) {
                        D3D11_TEXTURE2D_DESC td;
                        tex->GetDesc(&td);
                        ID3D11Texture2D* dst = nullptr;
                        int slot = -1;
                        {
                            std::lock_guard<std::mutex> lk(self->mu);
                            slot = self->iWrite;
                            self->EnsureSlot(slot, static_cast<int>(td.Width),
                                             static_cast<int>(td.Height));
                            dst = self->slots[slot];
                        }
                        if (dst) {
                            self->ctx->CopyResource(dst, tex);
                            std::lock_guard<std::mutex> lk(self->mu);
                            const int next = self->iReady;
                            self->iReady = slot;
                            self->iWrite = next;
                        }
                        tex->Release();
                    }
                    try { frame.Close(); } catch (...) {}
                } catch (...) {}
                std::lock_guard<std::mutex> lk(self->mu);
                ++self->seq;
            });

        impl_->closedToken = impl_->item.Closed(
            [weak](wf::IInspectable const&, wf::IInspectable const&) {
                auto keep = weak.lock();
                if (!keep) return;
                Impl* self = keep.get();
                std::lock_guard<std::mutex> lk(self->mu);
                self->stopReq = true;
            });

        impl_->session.StartCapture();
        return true;
    } catch (...) {
        return false;
    }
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
    // Bırakmadan önce o anda koşan kare/kapanma geri çağrısının bitmesi beklenir.
    const ULONGLONG deadline = GetTickCount64() + 1000;
    while (impl_->inCb.load() > 0 && GetTickCount64() < deadline) Sleep(2);
    impl_->TeardownSession();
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
    return true;
}

}  // namespace atvm
