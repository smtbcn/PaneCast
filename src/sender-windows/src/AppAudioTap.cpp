// PaneCast — Windows yayıncısı: uygulama bazlı WASAPI loopback yakalayıcısı.
#include "AppAudioTap.h"

#include <audioclient.h>
#include <audiopolicy.h>
#include <mmsystem.h>
#include <mmdeviceapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

namespace atvm {
namespace {

// Aşağıdaki iki alt-biçim, sürücünün karışım tamponundaki örnek biçimini bildirir:
// ilki kayan-nokta (Data1 = 3), ikincisi tamsayı (Data1 = 1); ikisinde de Data3 = 0x0010.
// Buraya kadar Data3 0x0000 ve Data4 öneki 0xC0 yazılmıştı: hiçbir alt-biçim eşleşmedi,
// 32-bit kayan-nokta karışım 16-bit sanıldı ve TV'ye tam ölçekli çöp gitti (ölçülen:
// örnek-tekrar medyanı |Δ| 9840, sağ kanal 15510'da sabit kalırken sol ±32767 zıplıyordu).
REFGUID kFloatSubtype = {0x00000003, 0x0000, 0x0010,
                         {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
REFGUID kPcmSubtype = {0x00000001, 0x0000, 0x0010,
                       {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};

/// Karışım tamponunun örnek biçimi. Etikete GÜVENMEYİP bit sayısıyla birlikte çözümlenir:
/// sürücüler WAVEFORMATEXTENSIBLE'ı cbSize bildirmeden döndürebiliyor; o durumda yalnız
/// etikete bakmak 32-bitlik karışımı 16-bit sanmak anlamına gelir — ortaya tam ölçekli
/// kare-dalga çöpü çıkar (ölçüldü: |Δ| medyanı 9840 örnek, R kanalı 15510'da sabit
/// kalırken L ±32767 arasında zıplıyor; 15510 = float32'nin üst yarısı).
enum class SampleKind { kFloat32, kInt16, kInt32, kUnknown };

const char* KindName(SampleKind k) {
    switch (k) {
        case SampleKind::kFloat32: return "float32";
        case SampleKind::kInt16: return "pcm16";
        case SampleKind::kInt32: return "pcm32";
        default: return "bilinmeyen";
    }
}

SampleKind ClassifyMix(const WAVEFORMATEX* f) {
    if (!f) return SampleKind::kUnknown;
    if (f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT)
        return f->wBitsPerSample == 32 ? SampleKind::kFloat32 : SampleKind::kUnknown;
    if (f->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        const bool headerOk =
            f->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
        if (headerOk) {
            const auto* e = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(f);
            if (IsEqualGUID(e->SubFormat, kFloatSubtype))
                return e->Format.wBitsPerSample == 32 ? SampleKind::kFloat32
                                                      : SampleKind::kUnknown;
            if (IsEqualGUID(e->SubFormat, kPcmSubtype)) {
                if (e->Format.wBitsPerSample == 16) return SampleKind::kInt16;
                if (e->Format.wBitsPerSample == 32) return SampleKind::kInt32;
            }
            return SampleKind::kUnknown;
        }
        // cbSize bildirilmemiş: bit sayısı + blok hizası tek güvenilir ipucu.
        if (f->wBitsPerSample == 32) return SampleKind::kFloat32;
        if (f->wBitsPerSample == 16) return SampleKind::kInt16;
        return SampleKind::kUnknown;
    }
    if (f->wFormatTag == WAVE_FORMAT_PCM) {
        if (f->wBitsPerSample == 16) return SampleKind::kInt16;
        if (f->wBitsPerSample == 32) return SampleKind::kInt32;
    }
    return SampleKind::kUnknown;
}

/// Biçimi tek satırda anlatan tanı: tahmin yerine ölçüm.
std::string DescribeMix(const WAVEFORMATEX* f, SampleKind k) {
    char b[160];
    snprintf(b, sizeof(b), "ses: aygıt karışımı %u Hz %u kanal %u bit etiket=0x%04X cbSize=%u "
                           "blokHizası=%u → %s",
             f->nSamplesPerSec, f->nChannels, f->wBitsPerSample, f->wFormatTag, f->cbSize,
             f->nBlockAlign, KindName(k));
    return b;
}

/// QPC tabanlı saniye: yayın hattının host saatiyle aynı tanım (RTP damgaları buna bağlı).
double QpcSeconds() {
    static const LARGE_INTEGER freq = [] {
        LARGE_INTEGER f {};
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER now {};
    QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart) / static_cast<double>(freq.QuadPart);
}

/// float → int16: kırpma + TPDF dither (Mac'in Dither'ıyla aynı tanım). Düz kesmek
/// sessiz bölümlerde niceleme bozulması üretir; üçgen gürültü onu yayar.
struct Dither {
    unsigned long long state = 0x9E3779B97F4A7C15ULL;

    int16_t quantize(float x) {
        if (!std::isfinite(x) || x == 0.f) return 0;
        state ^= state >> 12;
        state ^= state << 25;
        state ^= state >> 27;                        // xorshift64*
        const unsigned long long r = state * 2685821657736338717ULL;
        const float u1 = static_cast<float>(static_cast<unsigned int>(r >> 32)) * (1.f / 4294967296.f);
        const float u2 = static_cast<float>(static_cast<unsigned int>(r)) * (1.f / 4294967296.f);
        const float v = std::max(-1.f, std::min(1.f, x)) * 32767.f + (u1 - u2);
        return static_cast<int16_t>(std::max(-32768.f, std::min(32767.f, std::nearbyintf(v))));
    }
};

/// root ve tüm çocuklarının pid kümesi. Chrome'da pencere ana süreçte, ses RENDER
/// sürecinde oturur: yalnız ana pid alınırsa yakalama sessiz kalırdı (ölçülecek).
std::unordered_set<DWORD> ProcessTree(DWORD root) {
    std::unordered_set<DWORD> out;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        out.insert(root);
        return out;
    }
    PROCESSENTRY32W pe {};
    pe.dwSize = sizeof(pe);
    std::unordered_map<DWORD, std::vector<DWORD>> children;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ParentProcessID != 0)
                children[pe.th32ParentProcessID].push_back(pe.th32ProcessID);
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    out.insert(root);
    std::vector<DWORD> stack {root};
    while (!stack.empty()) {
        const DWORD p = stack.back();
        stack.pop_back();
        const auto it = children.find(p);
        if (it == children.end()) continue;
        for (const DWORD c : it->second)
            if (out.insert(c).second) stack.push_back(c);
    }
    return out;
}

/// Oturum tanıtıcısından GUID: son '{' parçası oturum GUID'idir (Windows'un biçimi bu).
bool GuidFromSessionId(const WCHAR* id, GUID* out) {
    if (!id) return false;
    const WCHAR* brace = wcsrchr(id, L'{');
    if (!brace) return false;
    return CLSIDFromString(brace, out) == NOERROR;
}

constexpr size_t kBlock = 240;          // 5 ms @48 kHz (Mac AudioRtp.samplesPerPacket)
constexpr size_t kMaxPend = 4800;       // 100 ms: bu taşarsa en eski atılır (kilitlenme değil)

struct Live {
    GUID guid = {};
    DWORD pid = 0;
    IAudioClient* client = nullptr;
    IAudioCaptureClient* cap = nullptr;
    double pos = 0.0;                   // yeniden örnekleme imleci (bir sonraki bloğa taşınır)
    std::vector<float> pend;            // 48 kHz stereo float kuyruğu
    /// Mac'in `.mutedWhenTapped` karşılığı: yalnız YAKALANAN oturum susturulur. Kullanıcının
    /// kendi susturma durumu saklanır ve yayın bitince geri kurulur.
    ISimpleAudioVolume* vol = nullptr;
    BOOL userMuted = FALSE;
};

}  // namespace

AppAudioTap::~AppAudioTap() { Stop(); }

std::vector<AppAudioTap::SessionInfo> AppAudioTap::ProbeSessions(std::string* err) {
    std::vector<SessionInfo> out;
    const HRESULT ci = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(ci)) {
        IMMDeviceEnumerator* en = nullptr;
        IMMDevice* dev = nullptr;
        IAudioSessionManager2* mgr = nullptr;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator),
                                   reinterpret_cast<void**>(&en))) || !en) {
            if (err) *err = "aygıt sayacı";
        } else if (FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) || !dev) {
            if (err) *err = "varsayılan oynatma aygıtı";
        } else if (FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                       reinterpret_cast<void**>(&mgr))) || !mgr) {
            if (err) *err = "oturum yöneticisi";
        } else {
            IAudioSessionEnumerator* se = nullptr;
            if (SUCCEEDED(mgr->GetSessionEnumerator(&se)) && se) {
                int count = 0;
                se->GetCount(&count);
                for (int i = 0; i < count; ++i) {
                    IAudioSessionControl* sc = nullptr;
                    if (FAILED(se->GetSession(i, &sc)) || !sc) continue;
                    IAudioSessionControl2* sc2 = nullptr;
                    if (SUCCEEDED(sc->QueryInterface(__uuidof(IAudioSessionControl2),
                                                     reinterpret_cast<void**>(&sc2))) && sc2) {
                        DWORD pid = 0;
                        sc2->GetProcessId(&pid);
                        // S_FALSE "hayır" demektir ve BAŞARILI sayılır: == S_OK olmalı.
                        const bool sys = (sc2->IsSystemSoundsSession() == S_OK);
                        SessionInfo info;
                        info.pid = pid;
                        info.systemSounds = sys;
                        ISimpleAudioVolume* vol = nullptr;
                        if (SUCCEEDED(sc->QueryInterface(__uuidof(ISimpleAudioVolume),
                                                         reinterpret_cast<void**>(&vol))) &&
                            vol) {
                            BOOL muted = FALSE;
                            if (SUCCEEDED(vol->GetMute(&muted))) info.muted = (muted != FALSE);
                            vol->Release();
                        }
                        out.push_back(info);
                        sc2->Release();
                    }
                    sc->Release();
                }
                se->Release();
            }
            mgr->Release();
        }
        if (dev) dev->Release();
        if (en) en->Release();
        CoUninitialize();
    } else if (err) {
        *err = "COM";
    }
    return out;
}

int AppAudioTap::RestoreMute(DWORD rootPid, std::string* err) {
    // Yakalayan süreç öldürülürse (kapanış temizliği çalışmazsa) oturum susturulmuş kalır.
    // Bunu geri açan tek şey oturum denetimi: burada bilinen durum geri yüklenemez,
    // kullanıcı sesi kendisi istediği için susturma KAPATILIR.
    int restored = 0;
    const auto tree = ProcessTree(rootPid);
    if (tree.empty()) {
        if (err) *err = "süreç ağacı bulunamadı";
        return -1;
    }
    const HRESULT ci = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(ci)) {
        if (err) *err = "COM";
        return -1;
    }
    IMMDeviceEnumerator* en = nullptr;
    IMMDevice* dev = nullptr;
    IAudioSessionManager2* mgr = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator),
                                   reinterpret_cast<void**>(&en))) && en &&
        SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) && dev &&
        SUCCEEDED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(&mgr))) && mgr) {
        IAudioSessionEnumerator* se = nullptr;
        if (SUCCEEDED(mgr->GetSessionEnumerator(&se)) && se) {
            int count = 0;
            se->GetCount(&count);
            for (int i = 0; i < count; ++i) {
                IAudioSessionControl* sc = nullptr;
                if (FAILED(se->GetSession(i, &sc)) || !sc) continue;
                IAudioSessionControl2* sc2 = nullptr;
                DWORD pid = 0;
                if (SUCCEEDED(sc->QueryInterface(__uuidof(IAudioSessionControl2),
                                                 reinterpret_cast<void**>(&sc2))) && sc2) {
                    sc2->GetProcessId(&pid);
                    sc2->Release();
                }
                if (tree.count(pid) > 0) {
                    ISimpleAudioVolume* vol = nullptr;
                    if (SUCCEEDED(sc->QueryInterface(__uuidof(ISimpleAudioVolume),
                                                     reinterpret_cast<void**>(&vol))) && vol) {
                        BOOL muted = FALSE;
                        if (SUCCEEDED(vol->GetMute(&muted)) && muted) {
                            if (SUCCEEDED(vol->SetMute(FALSE, nullptr))) ++restored;
                        }
                        vol->Release();
                    }
                }
                sc->Release();
            }
            se->Release();
        }
        mgr->Release();
    } else if (err) {
        *err = "oturum yöneticisi";
    }
    if (dev) dev->Release();
    if (en) en->Release();
    CoUninitialize();
    return restored;
}

AppAudioTap::Snapshot AppAudioTap::snapshot() const {
    std::lock_guard<std::mutex> lk(mu_);
    return snap_;
}

void AppAudioTap::Stop() {
    stop_.store(true);
    if (worker_.joinable()) worker_.join();
}

bool AppAudioTap::Start(DWORD rootPid, PcmFn onPcm, LogFn log, std::string* err,
                          bool muteLocal) {
    if (worker_.joinable()) {
        if (err) *err = "yakalayıcı zaten koşuyor";
        return false;
    }
    if (rootPid == 0) {
        if (err) *err = "hedef süreç kimliği yok";
        return false;
    }
    rootPid_ = rootPid;
    muteLocal_ = muteLocal;
    onPcm_ = std::move(onPcm);
    log_ = std::move(log);
    stop_.store(false);
    {
        std::lock_guard<std::mutex> lk(mu_);
        snap_ = Snapshot {};
        snap_.running = true;
    }
    worker_ = std::thread([this] { Loop(); });
    return true;
}

void AppAudioTap::Loop() {
    auto note = [this](const std::string& s) { if (log_) log_(s); };
    const HRESULT ci = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(ci)) {
        char b[12];
        snprintf(b, sizeof b, "0x%08X", static_cast<unsigned>(ci));
        note("ses: COM başlatılamadı hr=" + std::string(b));
        return;
    }

    IMMDeviceEnumerator* en = nullptr;
    IMMDevice* dev = nullptr;
    IAudioSessionManager2* mgr = nullptr;
    WAVEFORMATEX* mix = nullptr;
    std::vector<Live> lives;
    std::string why;

    const auto openDevice = [&]() -> bool {
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                    __uuidof(IMMDeviceEnumerator),
                                    reinterpret_cast<void**>(&en))) || !en) {
            why = "aygıt sayacı açılamadı";
            return false;
        }
        if (FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) || !dev) {
            why = "varsayılan oynatma aygıtı yok";
            return false;
        }
        IAudioClient* probe = nullptr;
        if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                 reinterpret_cast<void**>(&probe))) || !probe) {
            why = "IAudioClient etkinleştirilemedi";
            return false;
        }
        const HRESULT hm = probe->GetMixFormat(&mix);
        probe->Release();
        if (FAILED(hm) || !mix) {
            why = "karışım biçimi okunamadı";
            return false;
        }
        if (FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                 reinterpret_cast<void**>(&mgr))) || !mgr) {
            why = "oturum yöneticisi açılamadı";
            return false;
        }
        return true;
    };

    const auto closeLive = [](Live& l) {
        if (l.vol) {
            l.vol->SetMute(l.userMuted, nullptr);      // kullanıcının kendi susturma durumuna dön
            l.vol->Release();
            l.vol = nullptr;
        }
        if (l.client) {
            l.client->Stop();
            l.client->Release();
        }
        if (l.cap) l.cap->Release();
        l.client = nullptr;
        l.cap = nullptr;
    };

    if (!openDevice()) {
        note("ses: " + why);
        std::lock_guard<std::mutex> lk(mu_);
        snap_.running = false;
        snap_.lastError = why;
        if (mix) CoTaskMemFree(mix);
        if (mgr) mgr->Release();
        if (dev) dev->Release();
        if (en) en->Release();
        CoUninitialize();
        return;
    }
    const SampleKind kind = ClassifyMix(mix);
    note(DescribeMix(mix, kind));
    if (kind == SampleKind::kUnknown) {
        // Bilinmeyen biçimi tahmin ederek okumak TV'ye çöp ses gönderir; reddedilir.
        why = "aygıt karışım biçimi çözümlenemedi";
        note("ses: " + why);
        std::lock_guard<std::mutex> lk(mu_);
        snap_.running = false;
        snap_.lastError = why;
        if (mix) CoTaskMemFree(mix);
        if (mgr) mgr->Release();
        if (dev) dev->Release();
        if (en) en->Release();
        CoUninitialize();
        return;
    }

    const double step = static_cast<double>(mix->nSamplesPerSec) / AppAudioTap::kRate;
    const int ch = static_cast<int>(mix->nChannels > 0 ? mix->nChannels : 1);
    const int blockAlign = static_cast<int>(mix->nBlockAlign);
    const int bytesPerSample = ch > 0 ? blockAlign / ch : 2;
    // (çerçeve, kanal) → [-1,1] float. Adım sürücünün blok hizasından alınır; kanal
    // sayısını varsaymak (16 bit sanmak gibi) TV'ye çöp ses gönderir.
    auto sampleAt = [kind, blockAlign, bytesPerSample](const BYTE* d, size_t fr,
                                                      int c) -> float {
        const BYTE* p = d + fr * static_cast<size_t>(blockAlign) +
                        static_cast<size_t>(c * bytesPerSample);
        switch (kind) {
            case SampleKind::kFloat32: {
                float v;
                memcpy(&v, p, sizeof(v));
                return v;
            }
            case SampleKind::kInt32: {
                int32_t v;
                memcpy(&v, p, sizeof(v));
                return static_cast<float>(static_cast<double>(v) / 2147483648.0);
            }
            default: {
                int16_t v;
                memcpy(&v, p, sizeof(v));
                return static_cast<float>(v) / 32768.0f;
            }
        }
    };
    // Süreç ağacı + oturum sayımı pahalıdır (Toolhelp tüm süreçleri dolaşır). Tur sayısıyla
    // değil zamanla yenilenir: yoklama döngüsü hızlanınca 200 tur ≈ 0,4 sn'ye düşüyordu ve
    // her sayım yayın akışını durdurup demet yaratıyordu.
    double lastRescan = -1e9;
    bool firstTree = true;
    bool driftLogged = false;
    bool discontinuityLogged = false;
    Dither dither;
    // Sleep(2) varsayılan zamanlayıcı çözünürlüğüyle (~15,6 ms) gerçekte 15 ms'de bir uyanır:
    // 5 ms'lik paketler o zaman 3'lü demetler hâlinde yola çıkar ve alıcı onları "geç" sayar.
    timeBeginPeriod(1);

    while (!stop_.load()) {
        // 1) Oturum kümesini ~1 sn'de bir tazele: tarayıcıların ses süreçleri doğar/ölür.
        if (firstTree || QpcSeconds() - lastRescan >= 1.0) {
            firstTree = false;
            lastRescan = QpcSeconds();
            const auto tree = ProcessTree(rootPid_);
            IAudioSessionEnumerator* se = nullptr;
            if (SUCCEEDED(mgr->GetSessionEnumerator(&se)) && se) {
                int count = 0;
                se->GetCount(&count);
                for (int i = 0; i < count; ++i) {
                    IAudioSessionControl* sc = nullptr;
                    if (FAILED(se->GetSession(i, &sc)) || !sc) continue;
                    IAudioSessionControl2* sc2 = nullptr;
                    if (FAILED(sc->QueryInterface(__uuidof(IAudioSessionControl2),
                                                 reinterpret_cast<void**>(&sc2))) || !sc2) {
                        sc->Release();
                        continue;
                    }
                    DWORD pid = 0;
                    sc2->GetProcessId(&pid);
                    // SDK'da imzası BOOL yok, HRESULT döner: S_OK = sistem sesleri oturumu,
                    // S_FALSE = değil. SUCCEEDED() kullanmak her oturumu "sistem sesi" sayıp
                    // yakalamayı sıfıra indiriyordu (ölçüldü: oturum sayısı 2, yakalanan 0).
                    const bool sysSounds = (sc2->IsSystemSoundsSession() == S_OK);
                    WCHAR* id = nullptr;
                    GUID guid {};
                    bool want = false;
                    if (SUCCEEDED(sc2->GetSessionIdentifier(&id))) {
                        want = !sysSounds && tree.count(pid) > 0 && GuidFromSessionId(id, &guid);
                        CoTaskMemFree(id);
                    }
                    // Oturumun ses denetimi (susturma) için `sc` gerekiyor: yakalama
                    // istemcisi kurulana kadar canlı tutulur, her çıkış yolunda bırakılır.
                    const auto drop = [&] {
                        sc2->Release();
                        sc->Release();
                    };
                    if (!want) {
                        drop();
                        continue;
                    }
                    bool known = false;
                    for (const Live& l : lives)
                        if (IsEqualGUID(l.guid, guid)) known = true;
                    if (known) {
                        drop();
                        continue;
                    }

                    IAudioClient* c = nullptr;
                    if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                            reinterpret_cast<void**>(&c))) || !c) {
                        drop();
                        continue;
                    }
                    // Oturum-loopback'i: son parametre HEDEF sürecin oturum GUID'i.
                    HRESULT hi = c->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                               AUDCLNT_STREAMFLAGS_LOOPBACK, 100000, 0, mix,
                                               &guid);
                    if (FAILED(hi))
                        hi = c->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                           AUDCLNT_STREAMFLAGS_LOOPBACK, 0, 0, mix, &guid);
                    if (FAILED(hi)) {
                        char b[16];
                        snprintf(b, sizeof b, "0x%08X", static_cast<unsigned>(hi));
                        note("ses: oturum başlatılamadı pid=" + std::to_string(pid) + " hr=" + b);
                        c->Release();
                        drop();
                        continue;
                    }
                    IAudioCaptureClient* cap = nullptr;
                    if (FAILED(c->GetService(__uuidof(IAudioCaptureClient),
                                             reinterpret_cast<void**>(&cap))) || !cap) {
                        c->Release();
                        drop();
                        continue;
                    }
                    if (FAILED(c->Start())) {
                        cap->Release();
                        c->Release();
                        drop();
                        continue;
                    }
                    Live l;
                    l.guid = guid;
                    l.pid = pid;
                    l.client = c;
                    l.cap = cap;
                    l.pend.reserve(4096);
                    if (muteLocal_ &&
                        SUCCEEDED(sc->QueryInterface(__uuidof(ISimpleAudioVolume),
                                                     reinterpret_cast<void**>(&l.vol))) &&
                        l.vol) {
                        if (FAILED(l.vol->GetMute(&l.userMuted))) l.userMuted = FALSE;
                        if (!l.userMuted) {
                            if (FAILED(l.vol->SetMute(TRUE, nullptr))) {
                                l.vol->Release();
                                l.vol = nullptr;
                            } else {
                                std::lock_guard<std::mutex> lk(mu_);
                                ++snap_.mutedSessions;
                            }
                        }
                    } else {
                        l.vol = nullptr;
                    }
                    drop();
                    const bool mutedHere = (l.vol != nullptr && !l.userMuted);
                    lives.push_back(std::move(l));
                    note("ses: oturum yakalanıyor pid=" + std::to_string(pid) + " (toplam " +
                         std::to_string(lives.size()) + ")" +
                         (mutedHere ? " · bu bilgisayarda susturuldu" : ""));
                }
                se->Release();
            }
            for (auto it = lives.begin(); it != lives.end();) {
                if (tree.count(it->pid) == 0) {
                    note("ses: oturum kapandı pid=" + std::to_string(it->pid));
                    closeLive(*it);
                    it = lives.erase(it);
                } else {
                    ++it;
                }
            }
            // Susturma tap yaşadığı sürece geçerlidir (Mac'in `.mutedWhenTapped` anlamı):
            // kullanıcı ses karıştırıcısından açarsa bir sonraki yoklamada yeniden uygulanır.
            for (Live& l : lives) {
                if (!l.vol || l.userMuted) continue;
                BOOL cur = FALSE;
                if (SUCCEEDED(l.vol->GetMute(&cur)) && !cur) (void)l.vol->SetMute(TRUE, nullptr);
            }
            std::lock_guard<std::mutex> lk(mu_);
            snap_.sessions = static_cast<int>(lives.size());
            snap_.mutedSessions = 0;
            for (const Live& l : lives)
                if (l.vol && !l.userMuted) ++snap_.mutedSessions;
            snap_.treePids = static_cast<int>(tree.size());
        }

        // 2) Her oturumun yeni örneklerini 48 kHz stereo float kuyruğuna çevir.
        for (Live& l : lives) {
            UINT32 avail = 0;
            if (FAILED(l.cap->GetNextPacketSize(&avail))) continue;
            while (avail > 0 && !stop_.load()) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                if (FAILED(l.cap->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;
                const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
                if (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) {
                    // Aygıt süreksizlik bildiriyor: kuyruktaki eski örneklerle yeniler bitişik
                    // değil. Bitişik olmayan iki parçayı üst üste kaynatmak duyulur tık üretir.
                    l.pend.clear();
                    l.pos = 0.0;
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        ++snap_.discontinuities;
                    }
                    if (!discontinuityLogged) {
                        discontinuityLogged = true;
                        note("ses: aygıt süreksizliği (pid=" + std::to_string(l.pid) +
                             "), kuyruk sıfırlandı");
                    }
                }
                for (double pos = l.pos; pos < frames; pos += step) {
                    const size_t i0 = static_cast<size_t>(pos);
                    const size_t i1 = std::min(i0 + 1, static_cast<size_t>(frames) - 1);
                    const double a = pos - i0;
                    float left = 0.f, right = 0.f;
                    if (!silent && data) {
                        left = static_cast<float>(sampleAt(data, i0, 0) * (1 - a) +
                                                  sampleAt(data, i1, 0) * a);
                        right = ch > 1 ? static_cast<float>(sampleAt(data, i0, 1) * (1 - a) +
                                                            sampleAt(data, i1, 1) * a)
                                       : left;
                    }
                    l.pend.push_back(left);
                    l.pend.push_back(right);
                }
                // Kesirli konum bir SONRAKİ pakete taşınır. Eski sınır `pos + step < frames`
                // idi: adım 1 iken (48 kHz karışım, ölçüldü) her paketin SON karesi hiç
                // üretilmiyordu — 480'de 1 örnek kaybı = periyodik tık ve %0,2 hız açığı.
                const double iters = std::ceil((static_cast<double>(frames) - l.pos) / step);
                if (iters > 0) l.pos += step * iters - static_cast<double>(frames);
                l.cap->ReleaseBuffer(frames);
                if (FAILED(l.cap->GetNextPacketSize(&avail))) break;
            }
            if (l.pend.size() > kMaxPend * 2) {           // taşma: en eski atılır, gecikme birikmez
                const size_t drop = l.pend.size() - kMaxPend * 2;   // birim: float çifti = çerçeve
                l.pend.erase(l.pend.begin(), l.pend.begin() + static_cast<long>(drop));
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    snap_.droppedFrames += static_cast<long long>(drop);
                }
                if (!driftLogged) {
                    driftLogged = true;
                    note("ses: oturum kuyruğu taştı (pid=" + std::to_string(l.pid) +
                         "), en eski atıldı — hiza koruması");
                }
            }
        }

        // 3) Her turda EN FAZLA bir 5 ms'lik blok karıştırılır. Döngü "ne kadar veri birikmişse
        // o kadar" gönderirse paketler demet hâlinde yola çıkar; alıcı geç kalan paketleri
        // gizlemeye başlar ve ses boğuk/çatlak duyulur (ölçüldü: titreşim payı 60 ms tavan,
        // gizlenen paket 113). Kuyruk taşıyarak yakalanan tur, birikmeyi sönümler.
        if (!lives.empty() && !stop_.load()) {
            size_t ready = kMaxPend;
            for (const Live& l : lives)
                ready = std::min(ready, l.pend.size() / 2);
            if (ready >= kBlock) {
            int16_t block[kBlock * 2];
            double peak = 0.0;
            for (size_t i = 0; i < kBlock; ++i) {
                float left = 0.f, right = 0.f;
                for (Live& l : lives) {
                    left += l.pend[i * 2];
                    right += l.pend[i * 2 + 1];
                }
                left = std::max(-1.f, std::min(1.f, left));
                right = std::max(-1.f, std::min(1.f, right));
                block[i * 2] = dither.quantize(left);
                block[i * 2 + 1] = dither.quantize(right);
                peak = std::max(peak, std::max<double>(std::abs(left), std::abs(right)));
            }
            for (Live& l : lives)
                l.pend.erase(l.pend.begin(), l.pend.begin() + static_cast<long>(kBlock * 2));
            // Blok başının yakalanma anı = şimdi - (kalan + bu blok) örnek. Eskiden yalnız
            // "kalan" kadar geri gidiliyordu: her blok 5 ms ileri çapalanıyordu (sabit A/V önyargısı).
            size_t leftOver = kMaxPend;
            for (const Live& l : lives) leftOver = std::min(leftOver, l.pend.size() / 2);
            const double blockHost = QpcSeconds() -
                                     static_cast<double>(leftOver + kBlock) / AppAudioTap::kRate;
            if (onPcm_) onPcm_(block, kBlock, blockHost);
            std::lock_guard<std::mutex> lk(mu_);
            ++snap_.blocks;
            snap_.peak = peak;
            if (peak == 0.0) ++snap_.silentBlocks;
            }
        }
        Sleep(2);
    }

    timeEndPeriod(1);
    for (Live& l : lives) closeLive(l);
    lives.clear();
    {
        std::lock_guard<std::mutex> lk(mu_);
        snap_.running = false;
        snap_.sessions = 0;
    }
    if (mix) CoTaskMemFree(mix);
    mgr->Release();
    dev->Release();
    en->Release();
    CoUninitialize();
    note("ses: yakalayıcı kapatıldı");
}

}  // namespace atvm
