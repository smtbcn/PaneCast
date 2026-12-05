// PaneCast — Windows yayıncısı: async donanım MFT uygulaması.
// mftAsyncProbe.cpp'te ölçülen kazanan kurulum sırası: async kilidi (Activate öncesi +
// GetAttributes üzerinden), SET_D3D_MANAGER, SetOutputType, olay pompası, SetInputType,
// ICodecAPI (LowLatency, B=0, GOP=2sn), BEGIN/START_OF_STREAM. Constrained Baseline SPS
// doğrulaması test aşamasında yapılır (ADR-005: donanım dışına çıkmıyoruz).
#include "H264Encoder.h"
#include "Text.h"            // Narrow: MFT_FRIENDLY_NAME_Attribute UTF-8'e çevriliyor

#include <windows.h>
#include <ole2.h>           // CoInitializeEx: MF async iş kuyruğu COM MTA ister
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mftransform.h>
#include <icodecapi.h>
#include <codecapi.h>
#include <mediaobj.h>
#include <d3d11.h>
#include <d3d11_4.h>     // ID3D11Multithread: d3d11.h'de yok (ölçüldü, C2065)
#include <dxgi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace atvm {

namespace {

std::mutex g_mfMu;
int g_mfRefs = 0;

bool MfStartupOnce() {
    std::lock_guard<std::mutex> lk(g_mfMu);
    if (g_mfRefs == 0) {
        // MF'nin async olay kuyruğu geri çağrıları COM MTA olmadan HİÇ teslim edilmiyor
        // (ölçüldü 01.11.2026: CoInitializeEx yokken evNeed/evHave=0, ProcessOutput
        // E_UNEXPECTED; mftAsyncProbe kazananı da MTA ile başlıyor). CoUninitialize
        // iş parçacığına bağlı olduğundan burada denemez: süreç boyunca kurulu kalır.
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(MFStartup(MF_VERSION))) return false;
    }
    ++g_mfRefs;
    return true;
}

void MfShutdownOnce() {
    std::lock_guard<std::mutex> lk(g_mfMu);
    if (--g_mfRefs == 0) MFShutdown();
}

LONGLONG FrameTick(int fps) {
    return fps > 0 ? 10000000 / fps : 166666;
}

LARGE_INTEGER NowQpc() {
    LARGE_INTEGER c { 0 };
    QueryPerformanceCounter(&c);
    return c;
}

double QpcMs(LARGE_INTEGER a, LARGE_INTEGER b) {
    static LARGE_INTEGER f = [] {
        LARGE_INTEGER q { 0 };
        QueryPerformanceFrequency(&q);
        return q;
    }();
    return static_cast<double>(b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart;
}

// Start code 00 00 01 / 00 00 00 01 ile NAL başlarını bulur.
std::vector<std::pair<size_t, size_t>> Nals(const uint8_t* d, size_t len) {
    std::vector<std::pair<size_t, size_t>> out;
    std::vector<size_t> starts;
    size_t i = 0;
    while (i + 2 < len) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) { starts.push_back(i + 3); i += 3; }
        else if (i + 3 < len && d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 0 && d[i + 3] == 1) {
            starts.push_back(i + 4); i += 4;
        } else {
            ++i;
        }
    }
    for (size_t k = 0; k < starts.size(); ++k) {
        const size_t begin = starts[k];
        const size_t end = (k + 1 < starts.size()) ? starts[k + 1] - 3 : len;
        if (end > begin) out.push_back({ begin, end - begin });
    }
    return out;
}

/// RBSP bit okuyucu (H.264 7.2): öykünme önleme baytları (00 00 03) çıkarılarak okunur.
class BitReader {
public:
    BitReader(const uint8_t* d, size_t n) {
        int zeros = 0;
        for (size_t i = 0; i < n; ++i) {
            if (zeros >= 2 && d[i] == 3) { zeros = 0; continue; }
            rbsp_.push_back(d[i]);
            zeros = d[i] == 0 ? zeros + 1 : 0;
        }
    }
    unsigned Bit() {
        if (pos_ >= rbsp_.size() * 8) return 0;
        const unsigned b = (rbsp_[pos_ >> 3] >> (7 - (pos_ & 7))) & 1u;
        ++pos_;
        return b;
    }
    unsigned Bits(int n) {
        unsigned v = 0;
        while (n-- > 0) v = (v << 1) | Bit();
        return v;
    }
    unsigned Ue() {
        int z = 0;
        while (Bit() == 0 && z < 31) ++z;
        return ((1u << z) - 1) + Bits(z);
    }
    int Se() {
        const unsigned k = Ue();
        return (k & 1) ? static_cast<int>((k + 1) / 2) : -static_cast<int>(k / 2);
    }

private:
    std::vector<uint8_t> rbsp_;
    size_t pos_ = 8;   // NAL başlık baytı atlanır
};

/// SPS'in profil, kısıt bayrakları, seviye ve görüntü boyutu (7.3.2.1.1). ADR-005 kanıtı:
/// Constrained Baseline = profile_idc 66 + constraint_set1_flag.
std::string DescribeSps(const uint8_t* d, size_t n) {
    BitReader r(d, n);
    const unsigned profile = r.Bits(8), flags = r.Bits(8), level = r.Bits(8);
    r.Ue();   // seq_parameter_set_id
    static const unsigned kHigh[] = { 100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135 };
    if (std::find(std::begin(kHigh), std::end(kHigh), profile) != std::end(kHigh)) {
        if (r.Ue() == 3) r.Bit();
        r.Ue();
        r.Ue();
        r.Bit();
        if (r.Bit()) return "SPS profile_idc=" + std::to_string(profile) + " (ölçek matrisi: boyut okunmadı)";
    }
    r.Ue();   // log2_max_frame_num_minus4
    const unsigned poc = r.Ue();
    if (poc == 0) {
        r.Ue();
    } else if (poc == 1) {
        r.Bit();
        r.Se();
        r.Se();
        for (unsigned i = r.Ue(); i > 0; --i) r.Se();
    }
    const unsigned refs = r.Ue();
    r.Bit();
    const unsigned wMbs = r.Ue() + 1, hMap = r.Ue() + 1;
    const unsigned frameMbsOnly = r.Bit();
    if (!frameMbsOnly) r.Bit();
    r.Bit();
    unsigned cl = 0, cr = 0, ct = 0, cb = 0;
    if (r.Bit()) {
        cl = r.Ue();
        cr = r.Ue();
        ct = r.Ue();
        cb = r.Ue();
    }
    const unsigned w = wMbs * 16 - 2 * (cl + cr);
    const unsigned h = (2 - frameMbsOnly) * hMap * 16 - 2 * (2 - frameMbsOnly) * (ct + cb);
    char b[200];
    snprintf(b, sizeof(b),
             "SPS profile_idc=%u kısıt=0x%02X (set0=%u set1=%u set2=%u) seviye=%u.%u boyut=%ux%u "
             "ref=%u poc=%u", profile, flags, (flags >> 7) & 1, (flags >> 6) & 1, (flags >> 5) & 1,
             level / 10, level % 10, w, h, refs, poc);
    return b;
}

/// PPS'in Baseline dışı araç bayrakları: CABAC, dilim grupları (FMO), yedek resim.
/// Üçü de kapalıysa profile_idc 66 akış Constrained Baseline sınırları içindedir (A.2.1/A.2.2).
std::string DescribePps(const uint8_t* d, size_t n) {
    BitReader r(d, n);
    r.Ue();
    r.Ue();
    const unsigned cabac = r.Bit();
    r.Bit();
    const unsigned sliceGroups = r.Ue() + 1;
    if (sliceGroups > 1) return "PPS dilim_grubu=" + std::to_string(sliceGroups) + " (FMO: Constrained Baseline DEĞİL)";
    r.Ue();
    r.Ue();
    const unsigned weighted = r.Bit();
    const unsigned bipred = r.Bits(2);
    r.Se();
    r.Se();
    r.Se();
    r.Bit();
    r.Bit();
    const unsigned redundant = r.Bit();
    char b[160];
    snprintf(b, sizeof(b), "PPS entropi=%s dilim_grubu=1 ağırlıklı=%u/%u yedek_resim=%u",
             cabac ? "CABAC" : "CAVLC", weighted, bipred, redundant);
    return b;
}

bool HasIdrNal(const uint8_t* d, size_t len) {
    for (const auto& n : Nals(d, len)) {
        if (n.first < len && (d[n.first] & 0x1F) == 5) return true;
    }
    return false;
}

// NVENC çıkışı Annex-B'dir ve 4 BAYT başlangıç kodu kullanır (ölçüldü 01.11.2026:
// ENC_OUT len=106796 nals=9,7,8,5 → ilk baytlar 00 00 00 01). Yalnız 3 baytluk kodu
// tanıyan denetim, 4 baytluk kodlu birimi "uzunluk öneki" sanıyor (BE32(00 00 00 01)=1)
// ve erişim birimini 5 bayta biçiyordu. Uzunluk-önekli sözleşme (yazılım MFT; ADR-005
// gereği yayın yolu değil) yalnız başlangıç kodu yoksa çevrilir.
void ToAnnexB(const uint8_t* src, size_t len, std::vector<uint8_t>& dst) {
    const bool sc3 = len >= 3 && src[0] == 0 && src[1] == 0 && src[2] == 1;
    const bool sc4 = len >= 4 && src[0] == 0 && src[1] == 0 && src[2] == 0 && src[3] == 1;
    if (sc3 || sc4) {
        dst.assign(src, src + len);
        return;
    }
    dst.clear();
    size_t pos = 0;
    while (pos + 4 <= len) {
        const size_t naluLen = (static_cast<size_t>(src[pos]) << 24) |
                               (static_cast<size_t>(src[pos + 1]) << 16) |
                               (static_cast<size_t>(src[pos + 2]) << 8) |
                               static_cast<size_t>(src[pos + 3]);
        if (naluLen < 1 || pos + 4 + naluLen > len) break;
        static const uint8_t sc[4] = { 0, 0, 0, 1 };
        dst.insert(dst.end(), sc, sc + 4);
        dst.insert(dst.end(), src + pos + 4, src + pos + 4 + naluLen);
        pos += 4 + naluLen;
    }
}

template <typename T>
T* Qi(IUnknown* from) {
    T* p = nullptr;
    from->QueryInterface(__uuidof(T), reinterpret_cast<void**>(&p));
    return p;
}

std::string HrOf(const char* what, HRESULT h) {
    char buf[160];
    snprintf(buf, sizeof(buf), "%s hr=0x%08X", what, static_cast<unsigned>(h));
    return std::string(buf);
}

/// Medya tipinin arayüzde okunabilir özeti: donanım MFT'sinin PAZARLIK SONRASI kurduğu
/// tipi görmeden "neden akış değişikliği istediği" çözülemedi (task #20 — ölçülen hata
/// 0xC00D6D61 = MF_E_TRANSFORM_STREAM_CHANGE, NEED_MORE_INPUT sanılıyordu).
std::string DescribeType(IMFMediaType* t) {
    if (!t) return "tip yok";
    GUID sub = {};
    t->GetGUID(MF_MT_SUBTYPE, &sub);
    WCHAR gbuf[40] = {};
    StringFromGUID2(sub, gbuf, 40);
    UINT32 prof = 0, lvl = 0;
    t->GetUINT32(MF_MT_MPEG2_PROFILE, &prof);
    t->GetUINT32(MF_MT_VIDEO_LEVEL, &lvl);
    UINT64 fs = 0, fr = 0;
    UINT32 w = 0, h = 0, rn = 0, rd = 1;
    if (SUCCEEDED(t->GetUINT64(MF_MT_FRAME_SIZE, &fs))) {
        w = static_cast<UINT32>(fs >> 32);
        h = static_cast<UINT32>(fs & 0xFFFFFFFFu);
    }
    if (SUCCEEDED(t->GetUINT64(MF_MT_FRAME_RATE, &fr))) {
        rn = static_cast<UINT32>(fr >> 32);
        rd = static_cast<UINT32>(fr & 0xFFFFFFFFu);
    }
    UINT32 br = 0;
    t->GetUINT32(MF_MT_AVG_BITRATE, &br);
    char b[220];
    snprintf(b, sizeof(b), "%ls %ux%u @%u/%u prof=0x%X seviye=%u bitrate=%u",
             gbuf, w, h, rn, rd, prof, lvl, br);
    return std::string(b);
}

HRESULT MakeType(IMFMediaType** out, bool isOutput, const EncodeProfile& p) {
    IMFMediaType* t = nullptr;
    HRESULT hr = MFCreateMediaType(&t);
    if (FAILED(hr)) return hr;
    t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    t->SetGUID(MF_MT_SUBTYPE, isOutput ? MFVideoFormat_H264 : MFVideoFormat_NV12);
    t->SetUINT64(MF_MT_FRAME_SIZE, (static_cast<UINT64>(p.width) << 32) | p.height);
    t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    t->SetUINT64(MF_MT_FRAME_RATE, (static_cast<UINT64>(p.fps) << 32) | 1);
    t->SetUINT64(MF_MT_PIXEL_ASPECT_RATIO, (static_cast<UINT64>(1) << 32) | 1);
    t->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
    if (isOutput) {
        t->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(p.bitrate));
        // ADR-005 ve Mac ile aynı: Constrained Baseline (Base değil — Mac tarafı
        // `kVTProfileLevel_H264_ConstrainedBaseline_AutoLevel` kullanıyor, ölçüldü).
        t->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_ConstrainedBase);
        // Seviye: donanım MFT'leri seviye olmadan girdiyi yutup çıktı vermeyebiliyor.
        // Değerler eAVEncH264VLevel (sayısal = seviye*10) ve MaxMBPS eşiklerinden seçildi:
        // 3.1 → 240128, 4.1 → 819200, üstü → 5.1 (2457600). 1920x1080p60 = 489600 → 4.1.
        const UINT32 mb = ((p.width + 15) / 16) * ((p.height + 15) / 16);
        const UINT64 mbps = static_cast<UINT64>(mb) * static_cast<UINT32>(p.fps > 0 ? p.fps : 30);
        const UINT32 level = mbps <= 240128ull ? 31 : (mbps <= 819200ull ? 41 : 51);
        t->SetUINT32(MF_MT_VIDEO_LEVEL, level);
    }
    *out = t;
    return S_OK;
}

}  // namespace

struct H264Encoder::Impl {
    EncodeProfile profile;
    OutputFn onOutput;

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11VideoDevice* vdev = nullptr;
    ID3D11VideoContext* vctx = nullptr;
    ID3D11VideoProcessor* vp = nullptr;
    ID3D11VideoProcessorEnumerator* vpe = nullptr;

    IMFTransform* mft = nullptr;
    IMFActivate* act = nullptr;         // seçili etkinleştirici: kapanışta ShutdownObject
    std::string codecName;              // hangi donanım kodlayıcıyla açıldığı (telemetri)
    IMFMediaEventGenerator* gen = nullptr;
    ICodecAPI* codec = nullptr;
    IMFAsyncCallback* callback = nullptr;  // Async callback (mftAsyncProbe kazananı)
    std::atomic<bool> running { false };
    std::atomic<int> inCallback { 0 };   // olay pompasında o anda koşan geri çağrı

    // NV12 havuzu: VP hedef dokusu (blt) ve kodlayıcı girdi dokusu (kopya) ayrı;
    // girdi dokusunda D3D11_BIND_VIDEO_ENCODER şart (mftAsyncProbe kurulumu).
    // NV12 havuzu derinliği: kodlayıcının boru derinliği kadar olmalı, yoksa besleme
    // üretime yetişemez. Ölçüldü 01.11.2026: kPool=4 @1080p60 → 180 kare 7,57 sn (23,8 fps);
    // NVENC ilk anda 12 girdi kredisi veriyor. 16 = derinlik + pay (~100 MB VRAM).
    static constexpr int kPool = 16;
    ID3D11Texture2D* vpTex[kPool] = {};
    ID3D11Texture2D* nv12[kPool] = {};
    ID3D11VideoProcessorOutputView* outViews[kPool] = {};
    LONGLONG frameTick = FrameTick(60);

    /// YENİDEN-GİRİLEBİLİR: donanım MFT'si ProcessInput/ProcessOutput çağrısı sırasında
    /// olay geri çağrısını AYNI iş parçacığında tetikleyebiliyor; std::mutex'te bu
    /// "resource deadlock would occur" istisnası üretip süreci düşürüyordu (ölçüldü
    /// 0.2.14, durdur→başlat döngülerinde). condition_variable_any bu kilit türüyle çalışır.
    std::recursive_mutex mu;
    std::condition_variable_any cv;
    int fed = 0;
    int accepted = 0;               // ProcessInput'i GERÇEKTEN geçen kare (fed ≠ accepted)
    int produced = 0;
    int needCredits = 0;              // METransformNeedInput biriktirir; Encode bunu tüketir
    std::vector<IMFSample*> pending;  // kredisi gelene dek bekleyen örnek (en çok 1, sıra korunur)
    bool pumping = false;             // PumpPending kuyruktan aldığı örneği o anda veriyor
    std::atomic<int> evNeed { 0 };
    std::atomic<int> evHave { 0 };
    int outLogged = 0;
    int otherEvents = 0;              // NeedInput/HaveOutput dışı olaylar (sınırlı log)
    int renegotiates = 0;             // akış değişikliği yeniden pazarlık sayısı (sınırlı)
    std::string lastSps, lastPps;     // son günlüğe yazılan parametre kümeleri (ham NAL)
    std::function<void(const std::string&)> log;
    std::unordered_map<int, LARGE_INTEGER> fedAt;
    std::mutex latMu;
    std::vector<double> latMs;

    ~Impl() {
        Stop();
        MfShutdownOnce();
    }

    /// MFT'i durdurur, sonra COM nesnelerini bırakır.
    /// BIRAKMADAN ÖNCE: olay pompasının o anda koşan geri çağrısının bitmesi beklenir —
    /// ölçülen çökme (0xc0000409, 0.2.14): durdur→yeniden başlat döngüsünde MF iş kuyruğu
    /// geri çağrısı mft/gen bırakıldıktan sonra da içeri giriyordu.
    void Stop() {
        const bool wasRunning = running.exchange(false);
        cv.notify_all();                    // kredi bekleyen Encode uyansın
        if (wasRunning && mft) mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        const ULONGLONG deadline = GetTickCount64() + 1000;
        while (inCallback.load() > 0 && GetTickCount64() < deadline) Sleep(2);
        if (inCallback.load() > 0 && log)
            log(codecName + ": geri çağrı 1 sn içinde boşalmadı — bırakma yine de yapılıyor");
        ReleaseAll();
    }

    void ReleaseAll() {
        for (int i = 0; i < kPool; ++i) {
            if (outViews[i]) { outViews[i]->Release(); outViews[i] = nullptr; }
            if (nv12[i]) { nv12[i]->Release(); nv12[i] = nullptr; }
            if (vpTex[i]) { vpTex[i]->Release(); vpTex[i] = nullptr; }
        }
        if (codec) { codec->Release(); codec = nullptr; }
        for (IMFSample* s : pending) s->Release();   // kredi beklerken kalan örnekler
        pending.clear();
        if (callback) { callback->Release(); callback = nullptr; }
        if (gen) { gen->Release(); gen = nullptr; }
        if (mft) {
            mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            mft->Release();
            mft = nullptr;
        }
        if (vp) { vp->Release(); vp = nullptr; }
        if (act) { act->ShutdownObject(); act->Release(); act = nullptr; }
        if (vpe) { vpe->Release(); vpe = nullptr; }
        if (vctx) { vctx->Release(); vctx = nullptr; }
        if (vdev) { vdev->Release(); vdev = nullptr; }
        if (ctx) { ctx->Release(); ctx = nullptr; }
        if (dev) { dev->Release(); dev = nullptr; }
    }

    /// Bekleyen örnekleri kodlayıcıya vermeye çalışır. KREDİ BEKLEMEZ: kodlayıcı
    /// MF_E_NOTACCEPTING derse örnek kuyrukta kalır ve sonraki olayda yeniden denenir.
    /// (Kredi-token modeli Intel QSV'de kilitleniyordu — ölçüldü: evNeed=1, fed=15,
    /// produced=0, ProcessOutput MF_E_TRANSFORM_NEED_MORE_INPUT; NVIDIA baştan ~12
    /// kredi verdiği için aynı kod mediaProbe'ta çalışıyordu.)
    /// KİLİT TUTULARAK ÇAĞRILMAZ. Ölçülen çökme (0xc0000409, 0.2.14): MFT'ye girdi
    /// verirken kilit tutuluyordu; QSV aynı iş parçacığında olay geri çağrısını
    /// tetikleyince geri çağrı aynı kilidi tekrar istedi → std::system_error
    /// "resource deadlock would occur" → yakalanmayan istisna → terminate → süreç düştü.
    /// Bu yüzden örnek KİLİT ALTINDAN alınır, ProcessInput KİLİT DIŞINDA çağrılır.
    void PumpPending() {
        while (running.load()) {
            IMFSample* s = nullptr;
            int needAtPop = 0;
            {
                std::lock_guard<std::recursive_mutex> lk(mu);
                // Tek pompalayıcı: kare sırası korunur, iki iş parçacığı aynı anda girdi vermez.
                if (pending.empty() || pumping) return;
                s = pending.front();
                pending.erase(pending.begin());
                pumping = true;
                needAtPop = evNeed.load();
            }
            const HRESULT hr = mft->ProcessInput(0, s, 0);
            if (log) {
                char buf[128];
                snprintf(buf, sizeof(buf), "[PUMP] ProcessInput hr=0x%08X pending=%zu accepted=%d fed=%d",
                         static_cast<unsigned>(hr), pending.size(), accepted, fed);
                log(buf);
            }
            if (hr == MF_E_NOTACCEPTING) {
                std::lock_guard<std::recursive_mutex> lk(mu);
                pending.insert(pending.begin(), s);      // örnek kuyrukta kalır
                pumping = false;
                cv.notify_all();
                // ProcessInput sürerken NeedInput geldiyse geri çağrı pompalayamadı (pumping):
                // kredi şimdi var, bir kez daha dene. Gelmediyse sonraki NeedInput pompalar.
                if (evNeed.load() != needAtPop) continue;
                return;
            }
            {
                std::lock_guard<std::recursive_mutex> lk(mu);
                pumping = false;
                if (FAILED(hr)) {
                    --fed;                               // slot boş kaldı
                } else {
                    ++accepted;
                    if (needCredits > 0) --needCredits;
                }
                cv.notify_all();
            }
            s->Release();
            if (FAILED(hr) && log) log(HrOf("ProcessInput(kuyruk)", hr));
        }
    }

    /// Donanım MFT'si akış değişikliği istediğinde (MF_E_TRANSFORM_STREAM_CHANGE ya da
    /// MEStreamChangeEventRequested) uygulanacak yeniden pazarlık: MFT'nin KENDİ güncel
    /// çıktı tipini okuyup geri kurar ve çıktı stream bilgisini tazeler. Bu yapılmazsa
    /// kilitlenme ölçüldü: girdi MF_E_NOTACCEPTING, çıktı 0xC00D6D61, üretim sıfır.
    /// MU KİLİDİ DIŞINDA çağrılır.
    void RenegotiateOutput() {
        if (!mft) return;
        IMFMediaType* cur = nullptr;
        const HRESULT hg = mft->GetOutputCurrentType(0, &cur);
        if (FAILED(hg) || !cur) {
            if (log) log(codecName + ": " + HrOf("akış değişikliği ama güncel çıktı tipi yok", hg));
            return;
        }
        if (log) log(codecName + ": yeniden pazarlık tipi = " + DescribeType(cur));
        const HRESULT hs = mft->SetOutputType(0, cur, 0);
        cur->Release();
        MFT_OUTPUT_STREAM_INFO si {};
        const HRESULT hi = mft->GetOutputStreamInfo(0, &si);
        if (log) {
            char b[160];
            snprintf(b, sizeof(b), "%s: SetOutputType(yeniden) hr=0x%08X çıktı hr=0x%08X "
                     "boyut=%u bayrak=0x%X", codecName.c_str(), static_cast<unsigned>(hs),
                     static_cast<unsigned>(hi), si.cbSize, si.dwFlags);
            log(b);
        }
    }

    HRESULT ProcessOutputOnce() {
        MFT_OUTPUT_DATA_BUFFER odb = {};
        odb.dwStreamID = 0;
        odb.pSample = nullptr;          // donanım MFT'si çıktı örneğini kendisi tahsis eder
        ULONG status = 0;
        const HRESULT hr = mft->ProcessOutput(0, 1, &odb, &status);
        if (FAILED(hr)) {
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE && renegotiates < 4) {
                ++renegotiates;
                if (odb.pSample) { odb.pSample->Release(); odb.pSample = nullptr; }
                if (odb.pEvents) { odb.pEvents->Release(); odb.pEvents = nullptr; }
                if (log) log(codecName + ": akış değişikliği (STREAM_CHANGE) → yeniden pazarlık");
                RenegotiateOutput();
                return S_OK;      // çağıran pompalamaya devam eder
            }
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                // "HaveOutput olayı var ama MFT girdi istiyor": kilit noktası budur.
                // Ölçüldü 01.11.2026 Intel QSV: accepted=15 produced=0 evNeed=1 evHave=1.
                if (log && outLogged < 10) {
                    ++outLogged;
                    std::lock_guard<std::recursive_mutex> lk(mu);
                    char diag[160];
                    snprintf(diag, sizeof(diag),
                             "%s: NEED_MORE_INPUT accepted=%d fed=%d bekleyen=%zu produced=%d "
                             "evNeed=%d evHave=%d kredi=%d",
                             codecName.c_str(), accepted, fed, pending.size(), produced,
                             evNeed.load(), evHave.load(), needCredits);
                    log(diag);
                }
            } else {
                if (log && outLogged < 10) {
                    ++outLogged;
                    char diag[128];
                    snprintf(diag, sizeof(diag), "ENC_PROCESS_OUTPUT_FAIL hr=0x%08X", static_cast<unsigned>(hr));
                    log(diag);
                }
                // E_UNEXPECTED gibi hatalar için kısa bekleme yap
                if (hr == E_UNEXPECTED || hr == E_FAIL) {
                    Sleep(1);
                }
            }
            if (odb.pSample) odb.pSample->Release();
            if (odb.pEvents) odb.pEvents->Release();
            // Ham hr döner: çağaran sürüş modelini bilir (eşli boşaltma NEED_MORE_INPUT'de
            // durur, olay pompası ise sonraki HaveOutput'u bekler).
            return hr;
        }
        if (odb.pSample) {
            IMFMediaBuffer* buf = nullptr;
            if (SUCCEEDED(odb.pSample->GetBufferByIndex(0, &buf)) && buf) {
                BYTE* d = nullptr;
                DWORD len = 0;
                if (SUCCEEDED(buf->Lock(&d, nullptr, &len)) && d && len > 0) {
                    LONGLONG t = 0;
                    odb.pSample->GetSampleTime(&t);
                    if (log && outLogged < 10) {
                        ++outLogged;
                        DWORD nb = 0;
                        odb.pSample->GetBufferCount(&nb);
                        std::string nalList;
                        for (const auto& n : Nals(d, len)) {
                            char b[12];
                            snprintf(b, sizeof(b), "%s%d", nalList.empty() ? "" : ",",
                                     d[n.first] & 0x1F);
                            nalList += b;
                        }
                        char diag[224];
                        snprintf(diag, sizeof(diag),
                                 "ENC_OUT #%d bufs=%u len=%u nals=%s pts=%lld evNeed=%d evHave=%d",
                                 outLogged, static_cast<unsigned>(nb), static_cast<unsigned>(len),
                                 nalList.empty() ? "-" : nalList.c_str(), static_cast<long long>(t),
                                 evNeed.load(), evHave.load());
                        log(diag);
                    }
                    const int idx = frameTick > 0 ? static_cast<int>(t / frameTick) : 0;
                    const bool key = HasIdrNal(d, len);
                    // Parametre kümeleri değiştiğinde (açılış, yeniden kurulum) bir kez yazılır.
                    for (const auto& n : log ? Nals(d, len) : std::vector<std::pair<size_t, size_t>>()) {
                        const int type = d[n.first] & 0x1F;
                        if (type != 7 && type != 8) continue;
                        std::string& seen = type == 7 ? lastSps : lastPps;
                        const std::string raw(reinterpret_cast<const char*>(d + n.first), n.second);
                        if (raw == seen) continue;
                        seen = raw;
                        log(codecName + ": " + (type == 7 ? DescribeSps(d + n.first, n.second)
                                                          : DescribePps(d + n.first, n.second)));
                    }
                    std::vector<uint8_t> au;
                    ToAnnexB(d, len, au);
                    LARGE_INTEGER at {};
                    {
                        std::lock_guard<std::recursive_mutex> lk(mu);
                        ++produced;
                        const auto it = fedAt.find(idx);
                        if (it != fedAt.end()) { at = it->second; fedAt.erase(it); }
                        cv.notify_all();
                    }
                    buf->Unlock();
                    if (!au.empty() && running.load()) {
                        if (at.QuadPart != 0) {
                            std::lock_guard<std::mutex> lk(latMu);
                            latMs.push_back(QpcMs(at, NowQpc()));
                            if (latMs.size() > 4096)
                                latMs.erase(latMs.begin(), latMs.begin() + 2048);
                        }
                        if (onOutput) onOutput(au.data(), au.size(), idx, key);
                    }
                }
                buf->Release();
            }
            odb.pSample->Release();
        }
        if (odb.pEvents) odb.pEvents->Release();
        return S_OK;
    }

    HRESULT CreateTextures() {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = profile.width;
        td.Height = profile.height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        HRESULT hr = 0;
        for (int i = 0; i < kPool; ++i) {
            hr = dev->CreateTexture2D(&td, nullptr, &vpTex[i]);
            if (FAILED(hr)) return hr;
        }
        // Siyah başlangıç: ilk karede hedef dikdörtgen dışındaki kenarlar boş kalmasın.
        std::vector<uint8_t> zeros(static_cast<size_t>(profile.width) * profile.height * 3 / 2, 0);
        D3D11_SUBRESOURCE_DATA sd = {};
        sd.pSysMem = zeros.data();
        sd.SysMemPitch = static_cast<UINT>(profile.width);
        {
            // VP hedefine bir kez Y=0 yaz: ilk frame'i tam yıkar.
            D3D11_TEXTURE2D_DESC st = td;
            st.Usage = D3D11_USAGE_STAGING;
            st.BindFlags = 0;
            st.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            ID3D11Texture2D* stage = nullptr;
            hr = dev->CreateTexture2D(&st, &sd, &stage);
            if (FAILED(hr)) return hr;
            for (int i = 0; i < kPool; ++i) ctx->CopyResource(vpTex[i], stage);
            stage->Release();
        }
        td.BindFlags = D3D11_BIND_VIDEO_ENCODER;    // kodlayıcı girdisi ayrı doku
        for (int i = 0; i < kPool; ++i) {
            hr = dev->CreateTexture2D(&td, nullptr, &nv12[i]);
            if (FAILED(hr)) return hr;
        }
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd = {};
        ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        for (int i = 0; i < kPool; ++i) {
            hr = vdev->CreateVideoProcessorOutputView(vpTex[i], vpe, &ovd, &outViews[i]);
            if (FAILED(hr)) return hr;
        }
        return S_OK;
    }

    HRESULT ConvertAndFeed(ID3D11Texture2D* bgra, int bw, int bh, int slot) {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd = {};
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ID3D11VideoProcessorInputView* inView = nullptr;
        HRESULT hr = vdev->CreateVideoProcessorInputView(bgra, vpe, &ivd, &inView);
        if (FAILED(hr) || !inView) return FAILED(hr) ? hr : E_FAIL;

        const RECT src { 0, 0, bw, bh };
        // En-boy korumalı hedef dikdörtgen; köşeler çift (NV12 kromaya hizalı).
        const double s = std::min(static_cast<double>(profile.width) / bw,
                                  static_cast<double>(profile.height) / bh);
        int dw = static_cast<int>(bw * s + 0.5);
        int dh = static_cast<int>(bh * s + 0.5);
        if (dw > profile.width) dw = profile.width;
        if (dh > profile.height) dh = profile.height;
        const int x = (profile.width - dw) & ~1;
        const int y = (profile.height - dh) & ~1;
        const RECT dst { x, y, x + dw, y + dh };

        D3D11_VIDEO_PROCESSOR_COLOR_SPACE cs = {};
        cs.Usage = 0;
        cs.RGB_Range = 0;               // WGC kaynağı tam aralık RGB
        cs.YCbCr_Matrix = 1;            // BT.709
        cs.Nominal_Range = 1;           // çıkış 16-235 sınırlı (çözücü varsayımıyla eşleşir)
        vctx->VideoProcessorSetStreamColorSpace(vp, 0, &cs);
        vctx->VideoProcessorSetStreamFrameFormat(vp, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        vctx->VideoProcessorSetStreamSourceRect(vp, 0, TRUE, &src);
        vctx->VideoProcessorSetStreamDestRect(vp, 0, TRUE, &dst);
        vctx->VideoProcessorSetOutputColorSpace(vp, &cs);
        const RECT whole { 0, 0, profile.width, profile.height };
        vctx->VideoProcessorSetOutputTargetRect(vp, TRUE, &whole);

        D3D11_VIDEO_PROCESSOR_STREAM st = {};
        st.Enable = TRUE;
        // OutputIndex stereo işlem içindir; monoskopik çıktıda 0 olmak ZORUNDA. Kare
        // numarası verilince ilk kare geçiyor, sonrası E_INVALIDARG (0x80070057) dönüyordu
        // (ölçüldü 31.10.2026: mediaProbe FED=1 encFail=59).
        st.OutputIndex = 0;
        st.InputFrameOrField = 0;         // progresif girdi: tek kare
        st.pInputSurface = inView;
        hr = vctx->VideoProcessorBlt(vp, outViews[slot], 0, 1, &st);
        inView->Release();
        if (FAILED(hr)) return hr;
        ctx->CopyResource(nv12[slot], vpTex[slot]);
        return S_OK;
    }
};

// Olay pompasının async geri çağrısı. Impl TAMAMLANDIKTAN sonra tanımlanmalı: gövde
// impl->gen/mu/ProcessOutputOnce'a dokunuyor, önce tanımlanınca MSVC "tanımsız Impl"
// veriyor (ölçüldü 01.11.2026: C2027 + C2248).
class H264Callback : public IMFAsyncCallback {
public:
    /// Zayıf referans: Impl yok edildiği anda geri çağrı sessizce düşer. Sayım GERÇEK:
    /// sabit dönen AddRef/Release nesneyi hiç serbest bırakmıyor, ham Impl pointer'ı da
    /// kullanılmamış belleğe dokanıyordu (ölçüldü 0.2.14: durdur→başlat döngüsünde çökme).
    std::weak_ptr<H264Encoder::Impl> weak;
    std::atomic<ULONG> refs { 1 };
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = --refs;
        if (left == 0) delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFAsyncCallback)) {
            *pp = this;
            AddRef();
            return S_OK;
        }
        *pp = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Invoke(IMFAsyncResult* ar) override {
        auto impl = weak.lock();
        if (!impl) return S_OK;              // yayın çoktan kapandı: dokunulacak şey yok
        impl->inCallback.fetch_add(1);
        struct Guard {
            H264Encoder::Impl* p;
            ~Guard() { p->inCallback.fetch_sub(1); }
        } guard {impl.get()};
        IMFMediaEvent* ev = nullptr;
        MediaEventType mt = MEUnknown;
        if (impl->gen && SUCCEEDED(impl->gen->EndGetEvent(ar, &ev)) && ev) {
            ev->GetType(&mt);
            ev->Release();
        }
        if (impl->gen) impl->gen->BeginGetEvent(this, nullptr);
        if (mt == METransformNeedInput) ++impl->evNeed;
        if (mt == METransformHaveOutput) ++impl->evHave;
        if (impl->log) {
            char b[128];
            snprintf(b, sizeof(b), "[CB_EVENT] mt=%d (Need=%d Have=%d)", static_cast<int>(mt),
                     impl->evNeed.load(), impl->evHave.load());
            impl->log(b);
        }
        if (mt != METransformNeedInput && mt != METransformHaveOutput && impl->log &&
            impl->otherEvents < 8) {
            ++impl->otherEvents;
            char b[48];
            snprintf(b, sizeof(b), "%s: olay #%d", impl->codecName.c_str(), static_cast<int>(mt));
            impl->log(b);
        }
        if (mt == METransformNeedInput) {
            {
                std::lock_guard<std::recursive_mutex> lk(impl->mu);
                ++impl->needCredits;
            }
            impl->cv.notify_all();
            impl->PumpPending();   // Encode krediyi beklemeden kuyruğa koyduysa şimdi verilir
        } else if (mt == METransformHaveOutput) {
            // Tam BİR ProcessOutput: mftAsyncProbe'un sözleşmesi bu. Olay başına döngüyle
            // (64'e dek) tekrar aramak E_UNEXPECTED üretiyor ve async sarmalayıcının durum
            // makinesini kilitliyor — ölçüldü: 12 kareden sonra kredi akışı kesildi.
            impl->ProcessOutputOnce();
        } else if (mt != METransformNeedInput && mt != METransformHaveOutput) {
            // Diğer olaylar yalnız sayılır/yazılır: SDK'da MFT akış-değişikliği olayı için
            // isim yok (grep ölçüldü) → akış değişikliği ProcessOutput'un dönüş kodundan
            // yakalanıyor. Beklenmedik bir olay tipi burada görünür.
        }
        return S_OK;
    }
};

std::vector<std::wstring> H264Encoder::EnumerateHardware() {
    std::vector<std::wstring> names;
    if (!MfStartupOnce()) return names;
    MFT_REGISTER_TYPE_INFO inInfo = { MFMediaType_Video, MFVideoFormat_NV12 };
    MFT_REGISTER_TYPE_INFO outInfo = { MFMediaType_Video, MFVideoFormat_H264 };
    IMFActivate** acts = nullptr;
    UINT32 count = 0;
    const HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                                 MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE |
                                 MFT_ENUM_FLAG_SORTANDFILTER,
                                 &inInfo, &outInfo, &acts, &count);
    if (SUCCEEDED(hr) && acts) {
        for (UINT32 i = 0; i < count; ++i) {
            WCHAR buf[256] = { 0 };
            if (SUCCEEDED(acts[i]->GetString(MFT_FRIENDLY_NAME_Attribute, buf, 256, nullptr)))
                names.push_back(buf);
            acts[i]->Release();
        }
        CoTaskMemFree(acts);
    }
    MfShutdownOnce();
    return names;
}

H264Encoder::H264Encoder() = default;
H264Encoder::~H264Encoder() = default;

void H264Encoder::SetLog(std::function<void(const std::string&)> log) {
    log_ = std::move(log);
    if (impl_) impl_->log = log_;
}

bool H264Encoder::Open(ID3D11Device* dev, const EncodeProfile& profile, OutputFn onOutput,
                       std::string* err, int candidate) {
    if (!MfStartupOnce()) {
        if (err) *err = "MFStartup";
        return false;
    }
    impl_ = std::make_shared<Impl>();
    impl_->profile = profile;
    impl_->onOutput = std::move(onOutput);
    impl_->log = log_;
    impl_->frameTick = FrameTick(profile.fps);

    dev->AddRef();
    impl_->dev = dev;
    dev->GetImmediateContext(&impl_->ctx);
    impl_->vdev = Qi<ID3D11VideoDevice>(dev);
    // ID3D11VideoContext aygıttan DEĞİL aygıt bağlamından sorulur (ölçüldü 31.10.2026:
    // dev'den QI boş döndü, "D3D11 video arabirimleri yok" ile kodlayıcı hiç açılmadı).
    impl_->vctx = impl_->ctx ? Qi<ID3D11VideoContext>(impl_->ctx) : nullptr;
    if (!impl_->vdev || !impl_->vctx) {
        if (err) {
            *err = std::string("D3D11 video arabirimleri yok vdev=") + (impl_->vdev ? "1" : "0") +
                   " vctx=" + (impl_->vctx ? "1" : "0") + " ctx=" + (impl_->ctx ? "1" : "0");
        }
        impl_->ReleaseAll();
        return false;
    }

    // Donanım kodlayıcıyı yokla ve AYGITLA GERÇEKTEN AÇILABİLENİ seç. acts[0] kör
    // seçimi gerçek oturumda düştü: sıralamada NVIDIA ilk, ama D3D11 aygıtı dahili GPU'yu
    // seçmişse NVIDIA MFT'si E_UNEXPECTED veriyor (ölçüldü 01.11.2026 arayüzde:
    // `cap_error: ActivateObject hr=0x8000FFFF`; SSH/Session 0'da ise çalışıyordu).
    MFT_REGISTER_TYPE_INFO inInfo = { MFMediaType_Video, MFVideoFormat_NV12 };
    MFT_REGISTER_TYPE_INFO outInfo = { MFMediaType_Video, MFVideoFormat_H264 };
    IMFActivate** acts = nullptr;
    UINT32 count = 0;
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                           MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE |
                           MFT_ENUM_FLAG_SORTANDFILTER,
                           &inInfo, &outInfo, &acts, &count);
    if (impl_->log) impl_->log("açılış: adaylar sayıldı (" + std::to_string(count) + ")");
    if (FAILED(hr) || !acts || count == 0) {
        if (err) *err = "async donanım H.264 kodlayıcı bulunamadı";
        impl_->ReleaseAll();
        return false;
    }
    ID3D11Multithread* mt2 = nullptr;
    if (SUCCEEDED(impl_->ctx->QueryInterface(__uuidof(ID3D11Multithread),
                                             reinterpret_cast<void**>(&mt2))) && mt2) {
        mt2->SetMultithreadProtected(TRUE);
        mt2->Release();
    }
    UINT token = 0;
    IMFDXGIDeviceManager* mgr = nullptr;
    hr = MFCreateDXGIDeviceManager(&token, &mgr);
    if (FAILED(hr) || !mgr) {
        if (err) *err = HrOf("D3D aygıt yöneticisi", hr);
        CoTaskMemFree(acts);
        impl_->ReleaseAll();
        return false;
    }
    hr = mgr->ResetDevice(impl_->dev, token);
    if (impl_->log) impl_->log("açılış: aygıt yöneticisi (" + HrOf("ResetDevice", hr) + ")");
    if (SUCCEEDED(hr)) {
        const UINT32 first = candidate >= 0 ? static_cast<UINT32>(candidate) : 0;
        const UINT32 last = candidate >= 0 ? static_cast<UINT32>(candidate) + 1 : count;
        for (UINT32 i = first; i < last && !impl_->mft; ++i) {
            WCHAR nm[128] = {};
            acts[i]->GetString(MFT_FRIENDLY_NAME_Attribute, nm, 128, nullptr);
            const std::string name = Narrow(nm);
            // Kilit-açma mftAsyncProbe ölçümü: hem Activate deposunda hem de nesnede.
            IMFAttributes* pre = nullptr;
            if (SUCCEEDED(acts[i]->QueryInterface(__uuidof(IMFAttributes),
                                                  reinterpret_cast<void**>(&pre))) && pre) {
                pre->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
                pre->Release();
            }
            IMFTransform* cand = nullptr;
            const HRESULT ha = acts[i]->ActivateObject(__uuidof(IMFTransform),
                                                       reinterpret_cast<void**>(&cand));
            if (FAILED(ha) || !cand) {
                hr = ha;
                if (impl_->log) impl_->log("aday " + std::to_string(i) + " " + name + ": " +
                                           HrOf("ActivateObject", ha));
                continue;
            }
            IMFAttributes* at = nullptr;
            if (SUCCEEDED(cand->GetAttributes(&at)) && at) {
                at->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
                at->Release();
            }
            const HRESULT hd = cand->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                                    reinterpret_cast<ULONG_PTR>(mgr));
            if (FAILED(hd)) {
                cand->Release();
                acts[i]->ShutdownObject();
                hr = hd;
                if (impl_->log) impl_->log("aday " + std::to_string(i) + " " + name + ": " +
                                           HrOf("SET_D3D_MANAGER", hd));
                continue;
            }
            impl_->mft = cand;
            impl_->act = acts[i];              // kapanışta ShutdownObject bununla yapılır
            impl_->codecName = name;
            if (impl_->log) {
                // Kimlik: satıcı (VEN_xxxx), donanım URL'si varsa hw, MFT'nin kendi async bayrağı.
                WCHAR ven[64] = {};
                acts[i]->GetString(MFT_ENUM_HARDWARE_VENDOR_ID_Attribute, ven, 64, nullptr);
                UINT32 hwLen = 0;
                const bool hw = SUCCEEDED(acts[i]->GetStringLength(MFT_ENUM_HARDWARE_URL_Attribute, &hwLen));
                UINT32 async = 0;
                IMFAttributes* ma = nullptr;
                if (SUCCEEDED(cand->GetAttributes(&ma)) && ma) {
                    ma->GetUINT32(MF_TRANSFORM_ASYNC, &async);
                    ma->Release();
                }
                impl_->log("kodlayıcı: " + impl_->codecName + " satıcı=" +
                           (ven[0] ? Narrow(ven) : std::string("?")) + " hw=" + (hw ? "1" : "0") +
                           " async=" + (async ? "1" : "0") + " aday=" + std::to_string(i) + "/" +
                           std::to_string(count));
            }
        }
    }
    mgr->Release();
    for (UINT32 i = 0; i < count; ++i) {
        if (acts[i] != impl_->act) acts[i]->Release();
    }
    CoTaskMemFree(acts);
    if (!impl_->mft) {
        if (err) *err = HrOf("donanım kodlayıcı açılabilen aday vermedi", hr);
        impl_->ReleaseAll();
        return false;
    }

    // Video işlemcisi önce: havuz dokuları çıktı görünümünü vpe ile yaratır.
    // İçerik tanımı `_In_` (zorunlu): nullptr ile E_INVALIDARG dönüyor. Alan listesi
    // SDK 10.0.26100 d3d11.h:10539'dan ölçüldü (sıra: format, hız, genişlik, yükseklik,
    // çıktı hızı, çıktı genişlik/yükseklik, usage).
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd = {};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputFrameRate.Numerator = static_cast<UINT>(profile.fps);
    cd.InputFrameRate.Denominator = 1;
    cd.InputWidth = static_cast<UINT>(profile.width);
    cd.InputHeight = static_cast<UINT>(profile.height);
    cd.OutputFrameRate = cd.InputFrameRate;
    cd.OutputWidth = cd.InputWidth;
    cd.OutputHeight = cd.InputHeight;
    hr = impl_->vdev->CreateVideoProcessorEnumerator(&cd, &impl_->vpe);
    if (SUCCEEDED(hr) && impl_->vpe) {
        hr = impl_->vdev->CreateVideoProcessor(impl_->vpe, 0, &impl_->vp);
    }
    if (FAILED(hr) || !impl_->vp) {
        if (err) *err = HrOf("video işlemcisi", hr);
        impl_->ReleaseAll();
        return false;
    }
    if (impl_->log) impl_->log("açılış: video işlemci kuruldu");
    hr = impl_->CreateTextures();
    if (FAILED(hr)) {
        if (err) *err = HrOf("NV12 havuzu", hr);
        impl_->ReleaseAll();
        return false;
    }

    // mftAsyncProbe kazananı: çıkış tipi, olay pompası, girdi tipi.
    // Kodalayıcının kendi çıktı tipleri: hangi profil/seviye/ölçek kombinasyonunu
    // gerçekten sunduğunu görmeden tip pazarlığı kör deneme oluyor (task #20).
    if (impl_->log) {
        for (DWORD idx = 0; idx < 6; ++idx) {
            IMFMediaType* t = nullptr;
            if (FAILED(impl_->mft->GetOutputAvailableType(0, idx, &t)) || !t) break;
            GUID sub = {};
            t->GetGUID(MF_MT_SUBTYPE, &sub);
            WCHAR gbuf[40] = {};
            StringFromGUID2(sub, gbuf, 40);
            UINT32 prof = 0, lvl = 0;
            t->GetUINT32(MF_MT_MPEG2_PROFILE, &prof);
            t->GetUINT32(MF_MT_VIDEO_LEVEL, &lvl);
            UINT64 fs = 0, fr = 0;
            UINT32 w = 0, h = 0, rn = 0, rd = 1;
            if (SUCCEEDED(t->GetUINT64(MF_MT_FRAME_SIZE, &fs))) {
                w = static_cast<UINT32>(fs >> 32);
                h = static_cast<UINT32>(fs & 0xFFFFFFFFu);
            }
            if (SUCCEEDED(t->GetUINT64(MF_MT_FRAME_RATE, &fr))) {
                rn = static_cast<UINT32>(fr >> 32);
                rd = static_cast<UINT32>(fr & 0xFFFFFFFFu);
            }
            char b[200];
            snprintf(b, sizeof(b), "çıktı tipi %u: %ls %ux%u @%u/%u prof=0x%X seviye=%u",
                     idx, gbuf, w, h, rn, rd, prof, lvl);
            impl_->log(impl_->codecName + ": " + b);
            t->Release();
        }
    }
    // Seviyeli tip denenir; MFT seviyeyi reddederse seviyesiz veya Base haliyle denenir
    IMFMediaType* outType = nullptr;
    if (FAILED(MakeType(&outType, true, profile))) {
        if (err) *err = "çıkış medya tipi kurulamadı";
        impl_->ReleaseAll();
        return false;
    }
    hr = impl_->mft->SetOutputType(0, outType, 0);
    if (FAILED(hr)) {
        if (impl_->log) impl_->log(HrOf("SetOutputType(ConstrainedBase+seviyeli)", hr));
        outType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Base);
        hr = impl_->mft->SetOutputType(0, outType, 0);
    }
    if (FAILED(hr)) {
        if (impl_->log) impl_->log(HrOf("SetOutputType(Base+seviyeli)", hr));
        outType->DeleteItem(MF_MT_VIDEO_LEVEL);
        hr = impl_->mft->SetOutputType(0, outType, 0);
    }
    if (FAILED(hr)) {
        if (impl_->log) impl_->log(HrOf("SetOutputType(Base seviyesiz)", hr));
        outType->DeleteItem(MF_MT_MPEG2_PROFILE);
        hr = impl_->mft->SetOutputType(0, outType, 0);
        if (impl_->log) impl_->log(HrOf("SetOutputType(profilsiz)", hr));
    }
    outType->Release();
    if (FAILED(hr)) {
        if (err) *err = HrOf("SetOutputType", hr);
        impl_->ReleaseAll();
        return false;
    }
    // Boru derinliği tanıları: QSV "girdi istiyorum" deyip çıktı vermeyebiliyor. Bu
    // yapılmadıysa hangi kodalayıcının kaç kare beklediği ölçülemez (task #20).
    // SDK 10.0.26100 mftransform.h:189 → girdi: {hnsMaxLatency, dwFlags, cbSize,
    // cbMaxLookahead, cbAlignment}; çıktı: {dwFlags, cbSize, cbAlignment}.
    {
        MFT_INPUT_STREAM_INFO in {};
        MFT_OUTPUT_STREAM_INFO out {};
        const HRESULT hi = impl_->mft->GetInputStreamInfo(0, &in);
        const HRESULT ho = impl_->mft->GetOutputStreamInfo(0, &out);
        if (impl_->log) {
            char buf[280];
            snprintf(buf, sizeof(buf),
                     "%s: girdi hr=0x%08X boyut=%u beklenen-görünüm=%u gecikme=%.1fms "
                     "bayrak=0x%X | çıktı hr=0x%08X boyut=%u bayrak=0x%X",
                     impl_->codecName.c_str(), static_cast<unsigned>(hi), in.cbSize,
                     in.cbMaxLookahead, in.hnsMaxLatency / 10000.0, in.dwFlags,
                     static_cast<unsigned>(ho), out.cbSize, out.dwFlags);
            impl_->log(buf);
        }
    }
    hr = impl_->mft->QueryInterface(__uuidof(IMFMediaEventGenerator),
                                    reinterpret_cast<void**>(&impl_->gen));
    if (FAILED(hr) || !impl_->gen) {
        if (err) *err = HrOf("olay üretecine erişilemedi", hr);
        impl_->ReleaseAll();
        return false;
    }
    impl_->running.store(true);
    // Olay pompası AKIŞ MESAJLARINDAN ÖNCE kollar: mftAsyncProbe'un kazanan sırası bu
    // (startEvents() → BEGIN_STREAMING → START_OF_STREAM, satır 409). Bizde kollar en
    // sondaydı ve METransformNeedInput hiç gelmedi — ölçüldü: evNeed=evHave=0, 180 karenin
    // 12'si beslenebildi. İlk BeginGetEvent'i buradan kollarız; geri çağrı sıradakini ister.
    {
        auto* cb = new H264Callback();
        cb->weak = impl_;
        impl_->callback = cb;
        const HRESULT armed = impl_->gen->BeginGetEvent(cb, nullptr);
        if (FAILED(armed)) {
            if (err) *err = HrOf("BeginGetEvent", armed);
            impl_->ReleaseAll();
            return false;
        }
    }

    if (impl_->log) impl_->log("açılış: olay pompası kolu, girdi tipi kuruluyor");
    IMFMediaType* inType = nullptr;
    if (FAILED(MakeType(&inType, false, profile))) {
        if (err) *err = "girdi medya tipi kurulamadı";
        impl_->Stop();
        return false;
    }
    hr = impl_->mft->SetInputType(0, inType, 0);
    inType->Release();
    if (FAILED(hr)) {
        if (err) *err = HrOf("SetInputType", hr);
        impl_->Stop();
        return false;
    }
    hr = impl_->mft->QueryInterface(__uuidof(ICodecAPI),
                                    reinterpret_cast<void**>(&impl_->codec));
    if (FAILED(hr) || !impl_->codec) {
        // Düşük gecikme kiralıksa QSV girdi kabul edip çıktı üretmiyor (ölçülen şüphe).
        if (impl_->log) impl_->log(HrOf("ICodecAPI erişilemedi", hr));
    } else {
        struct Set {
            const GUID* id; const char* label;
        };
        VARIANT lowLat {}, bpics {}, gop {};
        lowLat.vt = VT_BOOL;
        lowLat.boolVal = VARIANT_TRUE;
        bpics.vt = VT_UI4;
        bpics.ulVal = 0;   // B kare yok (ADR-005)
        gop.vt = VT_UI4;
        gop.ulVal = profile.fps * 2;   // GOP 2 sn (Mac GOP ile aynı)
        const Set sets[] = {
            { &CODECAPI_AVLowLatencyMode, "AVLowLatencyMode" },
            { &CODECAPI_AVEncMPVDefaultBPictureCount, "BPictureCount=0" },
            { &CODECAPI_AVEncMPVGOPSize, "GOP" },
        };
        VARIANT* val[] = { &lowLat, &bpics, &gop };
        for (size_t i = 0; i < 3; ++i) {
            const HRESULT h = impl_->codec->SetValue(sets[i].id, val[i]);
            if (impl_->log && FAILED(h))
                impl_->log(std::string(sets[i].label) + ": " + HrOf("SetValue", h));
        }
        VariantClear(&lowLat);
        VariantClear(&bpics);
        VariantClear(&gop);
    }
    if (impl_->log) impl_->log("açılış: akış mesajları");
    impl_->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    impl_->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return true;
}

bool H264Encoder::Encode(ID3D11Texture2D* bgra, int bgraWidth, int bgraHeight, int frameIndex,
                         std::string* err) {
    if (!impl_ || !impl_->running.load()) {
        if (err) *err = "kodlayıcı kapalı";
        return false;
    }
    // Kredi yokken kare beklemeden 1 derinlikli kuyruğa girer, NeedInput gelince geri çağrı
    // verir. Önceden burada 35 ms'ye dek kredi bekleniyordu: tek karede geç kalan NeedInput
    // pace döngüsünü durdurup tik sıfırlatıyordu (encMax 40-50 ms, üretim 58 fps).
    // Yalnız kuyrukta hâlâ kare varsa beklenir (ardışık iki kare verilemiyor = gerçekten meşgul).
    int slot = 0;
    bool direct = false;
    {
        std::unique_lock<std::recursive_mutex> lk(impl_->mu);
        if (!impl_->cv.wait_for(lk, std::chrono::milliseconds(35), [&] {
                return (impl_->pending.empty() && !impl_->pumping) || !impl_->running.load();
            })) {
            if (err) *err = "kodlayıcı meşgul (kredi yok)";
            return false;
        }
        if (!impl_->running.load()) return false;
        direct = impl_->needCredits > 0;
        if (direct) --impl_->needCredits;
        slot = impl_->fed % Impl::kPool;
        ++impl_->fed;
        impl_->fedAt[frameIndex] = NowQpc();
    }
    const HRESULT hr = impl_->ConvertAndFeed(bgra, bgraWidth, bgraHeight, slot);
    if (FAILED(hr)) {
        {
            std::lock_guard<std::recursive_mutex> lk(impl_->mu);
            impl_->fedAt.erase(frameIndex);
            --impl_->fed;
            if (direct) ++impl_->needCredits;
        }
        if (err) *err = HrOf("VideoProcessorBlt", hr);
        return false;
    }
    IMFMediaBuffer* buf = nullptr;
    HRESULT h = MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), impl_->nv12[slot], 0,
                                          FALSE, &buf);
    if (FAILED(h) || !buf) {
        {
            std::lock_guard<std::recursive_mutex> lk(impl_->mu);
            impl_->fedAt.erase(frameIndex);
            --impl_->fed;
            if (direct) ++impl_->needCredits;
        }
        if (err) *err = HrOf("DXGI yüzey örneği", h);
        return false;
    }
    IMFSample* s = nullptr;
    h = MFCreateSample(&s);
    if (FAILED(h) || !s) {
        buf->Release();
        {
            std::lock_guard<std::recursive_mutex> lk(impl_->mu);
            impl_->fedAt.erase(frameIndex);
            --impl_->fed;
            if (direct) ++impl_->needCredits;
        }
        if (err) *err = HrOf("örnek oluşturulamadı", h);
        return false;
    }
    s->AddBuffer(buf);
    buf->Release();
    s->SetSampleTime(static_cast<LONGLONG>(frameIndex) * impl_->frameTick);
    s->SetSampleDuration(impl_->frameTick);

    const HRESULT hIn = direct ? impl_->mft->ProcessInput(0, s, 0) : MF_E_NOTACCEPTING;
    if (hIn == MF_E_NOTACCEPTING) {
        // Kuyruğa: sahiplik pending'e geçer. Kilit bırakıldıktan sonra gelen NeedInput'un
        // geri çağrısı kuyruğu boş görmüş olabilir → kredi varsa burada hemen pompalanır.
        bool tryNow = false;
        {
            std::lock_guard<std::recursive_mutex> lk(impl_->mu);
            if (direct) impl_->needCredits = 0;   // kredi bayattı: MFT girdi istemiyor
            impl_->pending.push_back(s);
            tryNow = impl_->needCredits > 0;
        }
        if (tryNow) impl_->PumpPending();
        return true;
    }
    s->Release();
    if (FAILED(hIn)) {
        {
            std::lock_guard<std::recursive_mutex> lk(impl_->mu);
            impl_->fedAt.erase(frameIndex);
            --impl_->fed;
            ++impl_->needCredits;
        }
        if (err) *err = HrOf("ProcessInput", hIn);
        return false;
    }
    {
        std::lock_guard<std::recursive_mutex> lk(impl_->mu);
        ++impl_->accepted;
    }
    return true;
}

void H264Encoder::ForceKeyframe() {
    if (!impl_ || !impl_->codec) return;
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_UI4;
    v.ulVal = 1;
    HRESULT hr = impl_->codec->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &v);
    if (FAILED(hr)) {
        v.vt = VT_BOOL;
        v.boolVal = VARIANT_TRUE;
        impl_->codec->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &v);
    }
    VariantClear(&v);
}

void H264Encoder::Stop() {
    if (!impl_) return;
    impl_->Stop();      // tek bırakma yolu: kredi bekleyen Encode'u uyandırır, flush eder
}

double H264Encoder::encodeMaxMs(size_t n) const {
    if (!impl_) return 0;
    std::lock_guard<std::mutex> lk(impl_->latMu);
    const auto& v = impl_->latMs;
    double m = 0;
    for (size_t i = v.size() > n ? v.size() - n : 0; i < v.size(); ++i) m = std::max(m, v[i]);
    return m;
}

double H264Encoder::encodeP50Ms() const {
    if (!impl_ || impl_->latMs.empty()) return 0;
    std::vector<double> v = impl_->latMs;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

double H264Encoder::encodeP95Ms() const {
    if (!impl_ || impl_->latMs.empty()) return 0;
    std::vector<double> v = impl_->latMs;
    std::sort(v.begin(), v.end());
    const size_t i = static_cast<size_t>(v.size() * 0.95);
    return v[i < v.size() ? i : v.size() - 1];
}

int H264Encoder::produced() const {
    if (!impl_) return 0;
    std::lock_guard<std::recursive_mutex> lk(impl_->mu);
    return impl_->produced;
}

int H264Encoder::fedCount() const {
    if (!impl_) return 0;
    std::lock_guard<std::recursive_mutex> lk(impl_->mu);
    return impl_->fed;
}

int H264Encoder::acceptedCount() const {
    if (!impl_) return 0;
    std::lock_guard<std::recursive_mutex> lk(impl_->mu);
    return impl_->accepted;
}

int H264Encoder::eventsNeed() const { return impl_ ? impl_->evNeed.load() : 0; }
int H264Encoder::eventsHave() const { return impl_ ? impl_->evHave.load() : 0; }
std::string H264Encoder::codecName() const { return impl_ ? impl_->codecName : std::string(); }

}  // namespace atvm
