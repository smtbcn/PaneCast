// PaneCast — Windows medya hattı ölçüm aracı: sentetik kaynak → donanım H.264 → RTP.
//
// Neden ayrı araç: WGC etkileşimli oturum ister, SSH oturumu ise Session 0'da koşuyor
// (ölçüldü 31.10.2026: `winCore list-windows` → WIN_COUNT=0, `query user` → kullanıcı
// Session 1). Sentetik kaynakla kodlayıcı + RTP bacağı masaüstü olmadan ölçülür; WGC
// bacağı yalnız gerçek pencerede, kullanıcının oturumunda doğrulanabilir.
//
// Kullanım: mediaProbe [kare] [--fps n] [--width w] [--height h] [--bitrate bps]
//                      [--host ip --port p] [--idr-every n] [--codec aday-numarası]
// Çıktı KEY=değer satırlarıdır; gecikme sayıları kare başına girdi→çıktı ölçümüdür.
#include "../src/Capture.h"
#include "../src/H264Encoder.h"
#include "../src/Net.h"
#include "../src/Rtp.h"
#include "../src/Text.h"

#include <winsock2.h>
#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi.h>
#include <mfapi.h>
#include <mftransform.h>
#include <codecapi.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace atvm;


namespace {

LARGE_INTEGER NowQpc() {
    LARGE_INTEGER c { 0 };
    QueryPerformanceCounter(&c);
    return c;
}

double HostSeconds() {
    static const LARGE_INTEGER f = [] {
        LARGE_INTEGER q { 0 };
        QueryPerformanceFrequency(&q);
        return q;
    }();
    return static_cast<double>(NowQpc().QuadPart) / f.QuadPart;
}

/// Annex-B erişim birimindeki NAL türleri (7=SPS, 8=PPS, 5=IDR, 1=non-IDR, 28=FU-A).
std::string NalTypes(const uint8_t* au, size_t len) {
    std::string out;
    for (size_t i = 0; i + 4 < len;) {
        size_t hdr = 0;
        if (au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 0 && au[i + 3] == 1) hdr = 4;
        else if (au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 1) hdr = 3;
        if (hdr == 0) { ++i; continue; }
        if (i + hdr >= len) break;  // NAL header dışına taşmasın
        char b[12];
        snprintf(b, sizeof(b), "%s%d", out.empty() ? "" : ",", au[i + hdr] & 0x1F);
        out += b;
        i += hdr + 1;
    }
    return out.empty() ? std::string("-") : out;
}

struct Stats {
    std::atomic<int> aus { 0 };
    std::atomic<int> keys { 0 };
    std::atomic<long long> bytes { 0 };
    std::atomic<int> firstFrame { -1 };
    std::mutex mu;
    std::string firstNals;
    std::string lastKeyNals;
    std::vector<std::string> dump;   // ilk N erişim birimi: "nal_tipleri:bayt:k"
    size_t maxAu = 0;
};

/// Aday × ekran kartı matrisi: her DXGI kartında ayrı D3D11 aygıtı açılır, kodlayıcılar hem
/// kart LUID'siyle süzülmüş (MFTEnum2 + MFT_ENUM_ADAPTER_LUID) hem süzülmemiş (MFTEnumEx)
/// listeden tek tek ActivateObject → SET_D3D_MANAGER → SetOutputType(CB) ile denenir.
/// Satır başına bir sonuç: hangi adımda hangi hr ile düştüğü.
HRESULT TryCandidate(IMFActivate* act, IMFDXGIDeviceManager* mgr, int w, int h, int fps,
                     std::string* step) {
    IMFAttributes* pre = nullptr;
    if (SUCCEEDED(act->QueryInterface(__uuidof(IMFAttributes), reinterpret_cast<void**>(&pre))) && pre) {
        pre->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
        pre->Release();
    }
    IMFTransform* t = nullptr;
    HRESULT hr = act->ActivateObject(__uuidof(IMFTransform), reinterpret_cast<void**>(&t));
    *step = "ActivateObject";
    if (FAILED(hr)) {  // MF etkinleştiricisi düşerse sınıf doğrudan COM ile
        GUID clsid = {};
        act->GetGUID(MFT_TRANSFORM_CLSID_Attribute, &clsid);
        const HRESULT hc = CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, __uuidof(IMFTransform), reinterpret_cast<void**>(&t));
        printf("      CoCreateInstance hr=0x%08X\n", static_cast<unsigned>(hc));
        if (SUCCEEDED(hc) && t) hr = hc;
    }
    if (FAILED(hr) || !t) return FAILED(hr) ? hr : E_POINTER;
    IMFAttributes* at = nullptr;
    if (SUCCEEDED(t->GetAttributes(&at)) && at) {
        at->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
        at->Release();
    }
    hr = t->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(mgr));
    *step = "SET_D3D_MANAGER";
    if (SUCCEEDED(hr)) {
        IMFMediaType* o = nullptr;
        MFCreateMediaType(&o);
        o->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        o->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        o->SetUINT32(MF_MT_AVG_BITRATE, 12000000);
        o->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(o, MF_MT_FRAME_SIZE, static_cast<UINT32>(w), static_cast<UINT32>(h));
        MFSetAttributeRatio(o, MF_MT_FRAME_RATE, static_cast<UINT32>(fps), 1);
        MFSetAttributeRatio(o, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        o->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_ConstrainedBase);
        hr = t->SetOutputType(0, o, 0);
        *step = "SetOutputType(CB)";
        if (SUCCEEDED(hr)) {
            IMFMediaType* in = nullptr;
            MFCreateMediaType(&in);
            in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
            in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            MFSetAttributeSize(in, MF_MT_FRAME_SIZE, static_cast<UINT32>(w), static_cast<UINT32>(h));
            MFSetAttributeRatio(in, MF_MT_FRAME_RATE, static_cast<UINT32>(fps), 1);
            hr = t->SetInputType(0, in, 0);
            *step = "SetInputType(NV12)";
            in->Release();
        }
        o->Release();
    }
    t->Release();
    act->ShutdownObject();
    return hr;
}

int MftMatrix(int w, int h, int fps) {
    // NVIDIA çalışma zamanı yükleniyor mu: MFT ActivateObject'ten bağımsız taban kontrolü.
    if (HMODULE nv = LoadLibraryW(L"nvEncodeAPI64.dll")) {
        using MaxVer = int(__stdcall*)(unsigned*);
        unsigned v = 0;
        const auto fn = reinterpret_cast<MaxVer>(GetProcAddress(nv, "NvEncodeAPIGetMaxSupportedVersion"));
        const int st = fn ? fn(&v) : -1;
        printf("NVENC_RUNTIME=1 durum=%d sürüm=%u.%u\n", st, v >> 4, v & 0xF);
        FreeLibrary(nv);
    } else {
        printf("NVENC_RUNTIME=0 hata=%lu\n", GetLastError());
    }
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);  // doğrudan COM denemesi için
    MFStartup(MF_VERSION, MFSTARTUP_FULL);
    IDXGIFactory1* fact = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&fact))) || !fact)
        return 1;
    const D3D_FEATURE_LEVEL want[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    MFT_REGISTER_TYPE_INFO inInfo = { MFMediaType_Video, MFVideoFormat_NV12 };
    MFT_REGISTER_TYPE_INFO outInfo = { MFMediaType_Video, MFVideoFormat_H264 };
    const UINT32 flags = MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER;
    IDXGIAdapter1* ad = nullptr;
    for (UINT ai = 0; fact->EnumAdapters1(ai, &ad) != DXGI_ERROR_NOT_FOUND; ++ai) {
        DXGI_ADAPTER_DESC1 d = {};
        ad->GetDesc1(&d);
        printf("KART[%u] %ls ven=%04X dev=%04X sw=%d LUID=%u:%u\n", ai, d.Description, d.VendorId,
               d.DeviceId, (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ? 1 : 0,
               static_cast<unsigned>(d.AdapterLuid.HighPart), static_cast<unsigned>(d.AdapterLuid.LowPart));
        if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) { ad->Release(); continue; }
        ID3D11Device* dev = nullptr;
        HRESULT hr = D3D11CreateDevice(ad, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                       D3D11_CREATE_DEVICE_VIDEO_SUPPORT, want, 2,
                                       D3D11_SDK_VERSION, &dev, nullptr, nullptr);
        if (FAILED(hr) || !dev) {
            printf("  aygıt hr=0x%08X\n", static_cast<unsigned>(hr));
            ad->Release();
            continue;
        }
        ID3D11DeviceContext* ctx = nullptr;
        dev->GetImmediateContext(&ctx);
        ID3D11Multithread* mt = nullptr;
        if (ctx && SUCCEEDED(ctx->QueryInterface(__uuidof(ID3D11Multithread),
                                                 reinterpret_cast<void**>(&mt))) && mt) {
            mt->SetMultithreadProtected(TRUE);
            mt->Release();
        }
        if (ctx) ctx->Release();
        for (int filtered = 1; filtered >= 0; --filtered) {
            IMFActivate** acts = nullptr;
            UINT32 count = 0;
            if (filtered) {
                IMFAttributes* ea = nullptr;
                MFCreateAttributes(&ea, 1);
                ea->SetBlob(MFT_ENUM_ADAPTER_LUID, reinterpret_cast<const UINT8*>(&d.AdapterLuid),
                            sizeof(d.AdapterLuid));
                hr = MFTEnum2(MFT_CATEGORY_VIDEO_ENCODER, flags, &inInfo, &outInfo, ea, &acts, &count);
                ea->Release();
            } else {
                hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, &inInfo, &outInfo, &acts, &count);
            }
            printf("  %s hr=0x%08X aday=%u\n", filtered ? "MFTEnum2(LUID)" : "MFTEnumEx", static_cast<unsigned>(hr), count);
            for (UINT32 i = 0; SUCCEEDED(hr) && i < count; ++i) {
                WCHAR nm[128] = {}, ven[64] = {};
                acts[i]->GetString(MFT_FRIENDLY_NAME_Attribute, nm, 128, nullptr);
                acts[i]->GetString(MFT_ENUM_HARDWARE_VENDOR_ID_Attribute, ven, 64, nullptr);
                UINT32 lb = 0;
                LUID al = {};
                const bool hasLuid = SUCCEEDED(acts[i]->GetBlob(MFT_ENUM_ADAPTER_LUID,
                    reinterpret_cast<UINT8*>(&al), sizeof(al), &lb));
                UINT token = 0;
                IMFDXGIDeviceManager* mgr = nullptr;
                MFCreateDXGIDeviceManager(&token, &mgr);
                mgr->ResetDevice(dev, token);
                std::string step;
                const HRESULT th = TryCandidate(acts[i], mgr, w, h, fps, &step);
                mgr->Release();
                printf("    [%u] %s ven=%s luid=%s -> %s %s hr=0x%08X\n", i, Narrow(nm).c_str(),
                       ven[0] ? Narrow(ven).c_str() : "?",
                       hasLuid ? (std::to_string(al.HighPart) + ":" + std::to_string(al.LowPart)).c_str() : "-",
                       SUCCEEDED(th) ? "OK" : "FAIL", step.c_str(), static_cast<unsigned>(th));
                acts[i]->Release();
            }
            if (acts) CoTaskMemFree(acts);
        }
        dev->Release();
        ad->Release();
    }
    fact->Release();
    MFShutdown();
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    setvbuf(stdout, nullptr, _IONBF, 0);

    int frames = 300;
    int fps = 60;
    int width = 1920;
    int height = 1080;
    long long bitrate = 12000000;
    int idrEvery = 0;              // 0 = yalnız ilk kare anahtar (kodlayıcının kendi GOP'u)
    int codec = -1;                // donanım adayının sıra numarası (-1: aygıtla açılan ilk)
    std::string host;
    int port = 7602;
    bool matrix = false;           // --mft-matrix: aday × ekran kartı açılış matrisi
    for (int i = 1; i < argc; ++i) {
        if (_stricmp(argv[i], "--fps") == 0 && i + 1 < argc) fps = atoi(argv[++i]);
        else if (_stricmp(argv[i], "--width") == 0 && i + 1 < argc) width = atoi(argv[++i]);
        else if (_stricmp(argv[i], "--height") == 0 && i + 1 < argc) height = atoi(argv[++i]);
        else if (_stricmp(argv[i], "--bitrate") == 0 && i + 1 < argc) bitrate = atoll(argv[++i]);
        else if (_stricmp(argv[i], "--idr-every") == 0 && i + 1 < argc) idrEvery = atoi(argv[++i]);
        else if (_stricmp(argv[i], "--codec") == 0 && i + 1 < argc) codec = atoi(argv[++i]);
        else if (_stricmp(argv[i], "--host") == 0 && i + 1 < argc) host = argv[++i];
        else if (_stricmp(argv[i], "--port") == 0 && i + 1 < argc) port = atoi(argv[++i]);
        else if (_stricmp(argv[i], "--mft-matrix") == 0) matrix = true;
        else if (argv[i][0] != '-') frames = atoi(argv[i]);
    }
    if (fps < 1) fps = 60;
    if (matrix) return MftMatrix(width, height, fps);

    const auto hw = H264Encoder::EnumerateHardware();
    printf("HW_MFT=%zu", hw.size());
    for (size_t i = 0; i < hw.size(); ++i) printf(" [%zu]%s", i, Narrow(hw[i]).c_str());
    printf("\n");
    printf("CODEK_SECIMI=%s\n", codec < 0 ? "otomatik" : std::to_string(codec).c_str());

    // Aygıtı yayın yoluyla aynı yardımcından aç: hangi kartta açıldığı günlüğe düşüyor
    // (kodalayıcı adayı ≠ kart LUID'si ise girdi yutulmasının kanıtı burada).
    ID3D11Device* dev = OpenVideoDevice([](const std::string& m) { printf("DEV %s\n", m.c_str()); });
    printf("D3D=%d dev=%d\n", dev ? 1 : 0, dev ? 1 : 0);
    if (!dev) return 1;

    ScreenCapture cap;
    std::string err;
    if (!cap.StartSynthetic(width, height, dev, &err)) {
        printf("CAP=0 FAIL=%s\n", err.c_str());
        dev->Release();
        return 1;
    }
    printf("CAP=1 source=synthetic %dx%d\n", width, height);

    SOCKET sock = INVALID_SOCKET;
    std::unique_ptr<MediaUdpSender> media;
    std::unique_ptr<RtpVideoSender> rtp;
    SessionEpoch epoch = SessionEpoch::Now(HostSeconds());
    if (!host.empty()) {
        EnsureWinsock();
        sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        sockaddr_in dst = {};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(static_cast<u_short>(port));
        if (sock == INVALID_SOCKET ||
            InetPtonA(AF_INET, host.c_str(), &dst.sin_addr) != 1 ||
            connect(sock, reinterpret_cast<sockaddr*>(&dst), sizeof(dst)) != 0) {
            printf("RTP=0 FAIL=soket_açılmadı host=%s port=%d\n", host.c_str(), port);
            cap.Stop();
            dev->Release();
            return 1;
        }
        media = std::make_unique<MediaUdpSender>(sock, 0x5EED0001u, bitrate, nullptr);
        rtp = std::make_unique<RtpVideoSender>(*media, 0x5EED0001u,
                                               RtpVideoSender::kVideoPayloadType, epoch);
        printf("RTP=1 target=%s:%d base=%08x\n", host.c_str(), port, epoch.videoBase());
    }

    Stats st;
    EncodeProfile profile;
    profile.width = width;
    profile.height = height;
    profile.fps = fps;
    profile.bitrate = bitrate;
    H264Encoder enc;
    enc.SetLog([](const std::string& msg) { printf("%s\n", msg.c_str()); });
    const bool opened = enc.Open(dev, profile,
        [&](const uint8_t* au, size_t len, int frameIndex, bool key) {
            ++st.aus;
            st.bytes += static_cast<long long>(len);
            if (key) ++st.keys;
            if (st.firstFrame.load() < 0) st.firstFrame.store(frameIndex);
            {
                std::lock_guard<std::mutex> lk(st.mu);
                if (st.maxAu < len) st.maxAu = len;
                const std::string nals = NalTypes(au, len);
                if (st.firstNals.empty()) st.firstNals = nals;
                if (key) st.lastKeyNals = nals;
                if (st.dump.size() < 12) {
                    char b[96];
                    snprintf(b, sizeof(b), "%s:%zu:%s", nals.c_str(), len, key ? "k" : "-");
                    st.dump.push_back(b);
                }
            }
            if (rtp) rtp->SendAnnexB(au, len, HostSeconds());
        }, &err, codec);
    printf("ENC=%d%s%s\n", opened ? 1 : 0, opened ? "" : " FAIL=", opened ? "" : err.c_str());
    if (!opened) {
        cap.Stop();
        dev->Release();
        return 1;
    }

    // Hızlandırıcı döngü: MirrorSession::PaceLoop ile aynı iskelet (sabit aralık, geri
    // birikme olursa sıçra).
    const auto tick = std::chrono::microseconds(1000000 / fps);
    auto nextTick = std::chrono::steady_clock::now();
    const double t0 = HostSeconds();
    int fed = 0;
    int capMiss = 0;
    int encFail = 0;
    std::string firstFail;
    for (int i = 0; i < frames; ++i) {
        CapturedFrame cf;
        std::string loopErr;
        if (!cap.Latest(&cf, &loopErr)) { ++capMiss; continue; }
        if (idrEvery > 0 && i > 0 && i % idrEvery == 0) enc.ForceKeyframe();
        if (enc.Encode(cf.bgra, cf.width, cf.height, i, &loopErr)) {
            ++fed;
        } else {
            ++encFail;
            if (firstFail.empty()) firstFail = loopErr;
        }
        nextTick += tick;
        std::this_thread::sleep_until(nextTick);
        if (std::chrono::steady_clock::now() - nextTick > tick)
            nextTick = std::chrono::steady_clock::now();
    }
    // Async MFT: çıktılar pompa iş parçacığında gelir, besleme bitti diye bitmiş değildir.
    const double drainStart = HostSeconds();
    while (enc.produced() < fed && HostSeconds() - drainStart < 3.0)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const double wall = HostSeconds() - t0;

    std::string firstNals, keyNals;
    std::vector<std::string> dump;
    size_t maxAu = 0;
    {
        std::lock_guard<std::mutex> lk(st.mu);
        firstNals = st.firstNals;
        keyNals = st.lastKeyNals;
        dump = st.dump;
        maxAu = st.maxAu;
    }
    printf("FED=%d capMiss=%d encFail=%d wall=%.2fs\n", fed, capMiss, encFail, wall);
    printf("ACCEPTED=%d bekleyen=%d\n", enc.acceptedCount(), enc.fedCount() - enc.acceptedCount());
    if (!firstFail.empty()) printf("ENC_FAIL_FIRST=%s\n", firstFail.c_str());
    printf("AU=%d keys=%d bytes=%lld maxAu=%zu firstFrame=%d\n", st.aus.load(), st.keys.load(),
           st.bytes.load(), maxAu, st.firstFrame.load());
    printf("NALS_first=%s NALS_key=%s\n", firstNals.c_str(), keyNals.c_str());
    printf("AU_DUMP(nal:bayt:kilit)=");
    for (const auto& d : dump) printf(" %s", d.c_str());
    printf("\n");
    printf("EV need=%d have=%d\n", enc.eventsNeed(), enc.eventsHave());
    printf("ENC_P50=%.2fms ENC_P95=%.2fms produced=%d fps=%.1f\n", enc.encodeP50Ms(),
           enc.encodeP95Ms(), enc.produced(), wall > 0 ? fed / wall : 0.0);
    printf("ENC_MAX=%.2fms\n", enc.encodeMaxMs(static_cast<size_t>(enc.produced())));
    if (rtp) printf("RTP_PKT=%u RTP_BYTES=%zu\n", rtp->packetsSent(), rtp->bytesSent());

    enc.Stop();
    cap.Stop();
    rtp.reset();
    media.reset();
    if (sock != INVALID_SOCKET) closesocket(sock);
    dev->Release();
    printf("STOPPED=1\n");
    return st.aus.load() > 0 ? 0 : 1;
}
