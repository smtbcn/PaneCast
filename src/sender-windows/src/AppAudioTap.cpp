// PaneCast — Windows yayıncısı: uygulama bazlı ses yakalayıcısı (process loopback).
#include "AppAudioTap.h"

#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <mmsystem.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>

namespace atvm {
namespace {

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

std::string Hex(HRESULT hr) {
    char b[16];
    snprintf(b, sizeof b, "0x%08X", static_cast<unsigned>(hr));
    return b;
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
/// sürecinde oturur: kısılacak oturumlar bu kümeden seçilir.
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

constexpr size_t kBlock = 240;          // 5 ms @48 kHz (Mac AudioRtp.samplesPerPacket)
constexpr size_t kMaxPend = 4800;       // 100 ms: bu taşarsa en eski atılır (kilitlenme değil)

/// Yerel susturmanın Windows karşılığı. Oturum susturması (SetMute) ve ses düzeyi 0, process
/// loopback'in de, uç nokta loopback'inin de ÖNÜNDE uygulanır: yakalama sıfır gelir (ölçüldü
/// 05.12.2026, TV'de -240 dBFS). Oturum düzeyi ise doğrusal çarpandır (0,001 → tam -60,0 dB)
/// ve hat float32'dir: oturum bu çarpanla kısılır, yakalanan örnekler 1/kDuck ile geri
/// büyütülür. Hoparlöre giden ses kaynağın 100 dB altında kalır, TV kaynağın kendisini alır.
/// Karıştırıcıda kaydırıcı 0 görünür; yayın bitince kullanıcının düzeyi geri kurulur.
constexpr float kDuck = 1e-5f;
/// Kısılmamış bir ses yakalamaya karışırsa 1/kDuck onu 100 dB büyütür. Doğru kazançla
/// tam ölçeği aşmayan örnek bu eşiği geçemez; geçen paket TV'ye gitmez, sessizliğe çevrilir.
constexpr float kGuard = 2.0f;
/// Düzey değişince ses motoru rampa uygular: rampanın içindeki örneklerin kazancı belirsizdir.
constexpr double kHoldSec = 0.08;

/// (0, kDuck] aralığındaki oturum düzeyi bizim kısmamızdır (karıştırıcının en küçük adımı
/// 0,01): çöken bir koşumun bıraktığı düzey buradan geri hesaplanır.
bool LooksDucked(float v) { return v > 0.f && v <= kDuck * 1.001f; }

class ActivateWaiter final : public IActivateAudioInterfaceCompletionHandler, public IAgileObject {
public:
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ~ActivateWaiter() { if (done) CloseHandle(done); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IActivateAudioInterfaceCompletionHandler)) {
            *out = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
        } else if (riid == __uuidof(IAgileObject)) {
            *out = static_cast<IAgileObject*>(this);
        } else {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = InterlockedDecrement(&refs_);
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation*) override {
        SetEvent(done);
        return S_OK;
    }

private:
    LONG refs_ = 1;
};

/// Yeni oturum doğunca taramayı hemen tetikler: uygulama yayın sürerken sese başlarsa
/// kısılmadan geçen süre (yerelde duyulur, TV'de sessizliğe çevrilir) en aza iner.
class SessionWatch final : public IAudioSessionNotification {
public:
    explicit SessionWatch(std::atomic<bool>* flag) : flag_(flag) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioSessionNotification)) {
            *out = static_cast<IAudioSessionNotification*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = InterlockedDecrement(&refs_);
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE OnSessionCreated(IAudioSessionControl*) override {
        flag_->store(true);
        return S_OK;
    }

private:
    std::atomic<bool>* flag_;
    LONG refs_ = 1;
};

/// Bir oynatma uç noktasının oturum yöneticisi. Uygulama varsayılan dışı bir aygıta
/// yönlendirilmiş olabilir; kısma bütün etkin uç noktalarda aranır.
struct Endpoint {
    std::wstring id;
    IAudioSessionManager2* mgr = nullptr;
    SessionWatch* watch = nullptr;
    bool seen = false;
};

void CloseEndpoint(Endpoint& e) {
    if (e.mgr && e.watch) e.mgr->UnregisterSessionNotification(e.watch);
    if (e.watch) e.watch->Release();
    if (e.mgr) e.mgr->Release();
    e.watch = nullptr;
    e.mgr = nullptr;
}

/// Etkin uç nokta listesini tazeler; yeni uç noktaya oturum bildirimi kaydeder.
void RefreshEndpoints(IMMDeviceEnumerator* en, std::vector<Endpoint>& eps,
                      std::atomic<bool>* flag) {
    for (Endpoint& e : eps) e.seen = false;
    IMMDeviceCollection* col = nullptr;
    if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col)) && col) {
        UINT n = 0;
        col->GetCount(&n);
        for (UINT i = 0; i < n; ++i) {
            IMMDevice* d = nullptr;
            if (FAILED(col->Item(i, &d)) || !d) continue;
            LPWSTR id = nullptr;
            if (SUCCEEDED(d->GetId(&id)) && id) {
                bool known = false;
                for (Endpoint& e : eps)
                    if (e.id == id) e.seen = known = true;
                if (!known) {
                    Endpoint e;
                    e.id = id;
                    e.seen = true;
                    if (SUCCEEDED(d->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                              reinterpret_cast<void**>(&e.mgr))) && e.mgr) {
                        if (flag) {
                            // Bildirim kaydından önce sayaç bir kez alınmalı (WASAPI belgesi).
                            IAudioSessionEnumerator* se = nullptr;
                            if (SUCCEEDED(e.mgr->GetSessionEnumerator(&se)) && se) se->Release();
                            e.watch = new SessionWatch(flag);
                            if (FAILED(e.mgr->RegisterSessionNotification(e.watch))) {
                                e.watch->Release();
                                e.watch = nullptr;
                            }
                        }
                        eps.push_back(std::move(e));
                    }
                }
                CoTaskMemFree(id);
            }
            d->Release();
        }
        col->Release();
    }
    for (auto it = eps.begin(); it != eps.end();) {
        if (!it->seen) {
            CloseEndpoint(*it);
            it = eps.erase(it);
        } else {
            ++it;
        }
    }
}

struct SessionRef {
    IAudioSessionControl* sc;
    DWORD pid;
    bool systemSounds;
    const WCHAR* instance;
};

/// Bütün uç noktalardaki oturumları gezer. `fn` oturumu kendisi tutacaksa AddRef etmelidir.
template <class Fn>
void ForEachSession(const std::vector<Endpoint>& eps, Fn fn) {
    for (const Endpoint& e : eps) {
        IAudioSessionEnumerator* se = nullptr;
        if (FAILED(e.mgr->GetSessionEnumerator(&se)) || !se) continue;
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
                // SDK'da imzası BOOL yok, HRESULT döner: S_OK = sistem sesleri, S_FALSE = değil.
                const bool sys = (sc2->IsSystemSoundsSession() == S_OK);
                LPWSTR inst = nullptr;
                sc2->GetSessionInstanceIdentifier(&inst);
                fn(SessionRef {sc, pid, sys, inst ? inst : L""});
                if (inst) CoTaskMemFree(inst);
                sc2->Release();
            }
            sc->Release();
        }
        se->Release();
    }
}

/// Bu bilgisayarda kısılan oturum: kullanıcının düzeyi yayın bitince geri kurulur.
struct Duck {
    std::wstring key;               // oturum örnek kimliği (GUID çoğu uygulamada GUID_NULL)
    DWORD pid = 0;
    ISimpleAudioVolume* vol = nullptr;
    float user = 1.f;               // kullanıcının düzeyi
    float set = kDuck;              // bizim uyguladığımız (user * kDuck)
    bool seen = false;
};

}  // namespace

AppAudioTap::~AppAudioTap() { Stop(); }

std::vector<AppAudioTap::SessionInfo> AppAudioTap::ProbeSessions(std::string* err) {
    std::vector<SessionInfo> out;
    const HRESULT ci = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(ci)) {
        if (err) *err = "COM";
        return out;
    }
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&en))) ||
        !en) {
        if (err) *err = "aygıt sayacı";
    } else {
        std::vector<Endpoint> eps;
        RefreshEndpoints(en, eps, nullptr);
        ForEachSession(eps, [&](const SessionRef& s) {
            SessionInfo info;
            info.pid = s.pid;
            info.systemSounds = s.systemSounds;
            ISimpleAudioVolume* vol = nullptr;
            if (SUCCEEDED(s.sc->QueryInterface(__uuidof(ISimpleAudioVolume),
                                               reinterpret_cast<void**>(&vol))) && vol) {
                BOOL muted = FALSE;
                if (SUCCEEDED(vol->GetMute(&muted))) info.muted = (muted != FALSE);
                vol->GetMasterVolume(&info.volume);
                vol->Release();
            }
            out.push_back(info);
        });
        for (Endpoint& e : eps) CloseEndpoint(e);
        en->Release();
    }
    CoUninitialize();
    return out;
}

int AppAudioTap::RestoreLocal(DWORD rootPid, std::string* err) {
    // Yakalayan süreç öldürülürse (kapanış temizliği çalışmazsa) oturum kısık kalır ve
    // Windows bu düzeyi uygulamanın ayarı olarak saklar. Kısık düzey kullanıcının düzeyini
    // taşır (user * kDuck): geri hesaplanıp kurulur. Eski sürümlerin bıraktığı susturma
    // yalnız hedef ağaçta kaldırılır (kullanıcının kendi susturmalarına dokunulmaz).
    const HRESULT ci = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(ci)) {
        if (err) *err = "COM";
        return -1;
    }
    const auto tree = rootPid ? ProcessTree(rootPid) : std::unordered_set<DWORD> {};
    int restored = 0;
    IMMDeviceEnumerator* en = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&en))) &&
        en) {
        std::vector<Endpoint> eps;
        RefreshEndpoints(en, eps, nullptr);
        ForEachSession(eps, [&](const SessionRef& s) {
            const bool inTree = tree.count(s.pid) > 0;
            if (rootPid && !inTree) return;
            ISimpleAudioVolume* vol = nullptr;
            if (FAILED(s.sc->QueryInterface(__uuidof(ISimpleAudioVolume),
                                            reinterpret_cast<void**>(&vol))) || !vol)
                return;
            float v = 1.f;
            if (SUCCEEDED(vol->GetMasterVolume(&v)) && LooksDucked(v) &&
                SUCCEEDED(vol->SetMasterVolume(std::min(1.f, v / kDuck), nullptr)))
                ++restored;
            BOOL muted = FALSE;
            if (inTree && SUCCEEDED(vol->GetMute(&muted)) && muted &&
                SUCCEEDED(vol->SetMute(FALSE, nullptr)))
                ++restored;
            vol->Release();
        });
        for (Endpoint& e : eps) CloseEndpoint(e);
        en->Release();
    } else if (err) {
        *err = "aygıt sayacı";
    }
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
    auto fail = [this, &note](const std::string& why) {
        note("ses: " + why);
        std::lock_guard<std::mutex> lk(mu_);
        snap_.running = false;
        snap_.lastError = why;
    };
    const HRESULT ci = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(ci)) {
        fail("COM başlatılamadı hr=" + Hex(ci));
        return;
    }

    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&en))) ||
        !en) {
        fail("aygıt sayacı açılamadı");
        CoUninitialize();
        return;
    }
    std::atomic<bool> sessionBorn {false};
    std::vector<Endpoint> eps;
    RefreshEndpoints(en, eps, &sessionBorn);

    // Önceki bir koşum çöktüyse kısık bıraktığı oturumları aç. Yerel susturma açıksa hedef
    // ağacınkiler aşağıda kısık kalır; kullanıcının düzeyi kısık değerden geri hesaplanır.
    {
        const auto tree = ProcessTree(rootPid_);
        int fixed = 0;
        ForEachSession(eps, [&](const SessionRef& s) {
            if (muteLocal_ && tree.count(s.pid) > 0) return;
            ISimpleAudioVolume* vol = nullptr;
            if (FAILED(s.sc->QueryInterface(__uuidof(ISimpleAudioVolume),
                                            reinterpret_cast<void**>(&vol))) || !vol)
                return;
            float v = 1.f;
            if (SUCCEEDED(vol->GetMasterVolume(&v)) && LooksDucked(v) &&
                SUCCEEDED(vol->SetMasterVolume(std::min(1.f, v / kDuck), nullptr)))
                ++fixed;
            vol->Release();
        });
        if (fixed > 0)
            note("ses: önceki koşumdan kısık kalan " + std::to_string(fixed) +
                 " oturum geri açıldı");
    }

    // Process loopback: yalnız hedef süreç ağacının sesi (ADR-007). Oturum GUID'iyle açılan
    // LOOPBACK bunu YAPMAZ: o parametre yalnız yakalama akışımızın katılacağı oturumu seçer,
    // yakalanan şey uç noktanın bütün karışımıdır (ölçüldü: hedef dışı 1 kHz ton da geliyordu).
    IAudioClient* client = nullptr;
    IAudioCaptureClient* cap = nullptr;
    HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    {
        AUDIOCLIENT_ACTIVATION_PARAMS ap {};
        ap.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
        ap.ProcessLoopbackParams.TargetProcessId = rootPid_;
        ap.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
        PROPVARIANT pv {};
        pv.vt = VT_BLOB;
        pv.blob.cbSize = sizeof(ap);
        pv.blob.pBlobData = reinterpret_cast<BYTE*>(&ap);
        auto* waiter = new ActivateWaiter();
        IActivateAudioInterfaceAsyncOperation* op = nullptr;
        HRESULT hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
                                                 __uuidof(IAudioClient), &pv, waiter, &op);
        if (SUCCEEDED(hr)) {
            if (WaitForSingleObject(waiter->done, 5000) == WAIT_OBJECT_0) {
                HRESULT ar = E_FAIL;
                IUnknown* u = nullptr;
                hr = op->GetActivateResult(&ar, &u);
                if (SUCCEEDED(hr)) hr = ar;
                if (SUCCEEDED(hr) && u)
                    hr = u->QueryInterface(__uuidof(IAudioClient), reinterpret_cast<void**>(&client));
                if (u) u->Release();
            } else {
                hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            }
        }
        if (op) op->Release();
        waiter->Release();
        if (SUCCEEDED(hr) && client) {
            // Biçimi yayın biçimi seçer: 48 kHz stereo float. Motor dönüştürür; float şart,
            // çünkü kısılmış sinyal 1/kDuck ile geri büyütülür (16 bit'te sıfıra yuvarlanırdı).
            WAVEFORMATEX wf {};
            wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
            wf.nChannels = static_cast<WORD>(kChannels);
            wf.nSamplesPerSec = kRate;
            wf.wBitsPerSample = 32;
            wf.nBlockAlign = static_cast<WORD>(kChannels * 4);
            wf.nAvgBytesPerSec = kRate * wf.nBlockAlign;
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                    AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                        AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                        AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                    200000, 0, &wf, nullptr);
            if (SUCCEEDED(hr)) hr = client->SetEventHandle(ready);
            if (SUCCEEDED(hr))
                hr = client->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(&cap));
            if (SUCCEEDED(hr)) hr = client->Start();
        }
        if (FAILED(hr) || !cap) {
            // Windows 11 / Server 2022 (derleme 20348) öncesinde bu yol yok (Beyan, SDK).
            // Sistem karışımına düşülmez: TV'ye bildirimler ve başka uygulamalar giderdi.
            if (cap) cap->Release();
            if (client) client->Release();
            CloseHandle(ready);
            for (Endpoint& e : eps) CloseEndpoint(e);
            en->Release();
            fail("uygulama sesi yakalanamadı (process loopback) hr=" + Hex(hr));
            CoUninitialize();
            return;
        }
    }
    note(std::string("ses: uygulama sesi yakalanıyor (process loopback, pid=") +
         std::to_string(rootPid_) + " ağacı, 48 kHz float)" +
         (muteLocal_ ? " · bu bilgisayarda kısılacak" : " · yerel susturma kapalı"));

    std::vector<Duck> ducks;
    bool ducking = muteLocal_;
    double holdUntil = 0.0;
    double lastDuckChange = -1e9;
    double tripWindow = 0.0;
    int trips = 0;
    bool tripLogged = false;
    bool userChangeLogged = false;

    const auto restoreDucks = [&ducks] {
        for (Duck& d : ducks) {
            if (d.vol) {
                d.vol->SetMasterVolume(d.user, nullptr);
                d.vol->Release();
            }
        }
        ducks.clear();
    };
    const auto publish = [this, &ducks](int sessions, int treePids) {
        std::lock_guard<std::mutex> lk(mu_);
        if (sessions >= 0) snap_.sessions = sessions;
        if (treePids >= 0) snap_.treePids = treePids;
        snap_.mutedSessions = static_cast<int>(ducks.size());
    };

    // Süreç ağacı + oturum sayımı pahalıdır (Toolhelp tüm süreçleri dolaşır). Tur sayısıyla
    // değil zamanla yenilenir; yeni oturum bildirimi taramayı beklemeden tetikler.
    double lastRescan = -1e9;
    double lastVolCheck = 0.0;
    bool driftLogged = false;
    bool discontinuityLogged = false;
    Dither dither;
    std::vector<float> pend;
    pend.reserve(kMaxPend * 2 + 4096);
    // Sleep(2) varsayılan zamanlayıcı çözünürlüğüyle (~15,6 ms) gerçekte 15 ms'de bir uyanır:
    // 5 ms'lik paketler o zaman 3'lü demetler hâlinde yola çıkar ve alıcı onları "geç" sayar.
    timeBeginPeriod(1);

    while (!stop_.load()) {
        const double now = QpcSeconds();
        // 1) Hedef ağacın oturumlarını bul, yerel susturma açıksa kıs.
        if ((sessionBorn.load() && now - lastRescan >= 0.02) || now - lastRescan >= 1.0) {
            sessionBorn.store(false);
            lastRescan = now;
            RefreshEndpoints(en, eps, &sessionBorn);
            const auto tree = ProcessTree(rootPid_);
            int sessions = 0;
            bool changed = false;
            for (Duck& d : ducks) d.seen = false;
            ForEachSession(eps, [&](const SessionRef& s) {
                if (s.systemSounds || tree.count(s.pid) == 0) return;
                ++sessions;
                if (!ducking) return;
                for (Duck& d : ducks) {
                    if (d.key == s.instance) {
                        d.seen = true;
                        return;
                    }
                }
                Duck d;
                d.key = s.instance;
                d.pid = s.pid;
                d.seen = true;
                if (FAILED(s.sc->QueryInterface(__uuidof(ISimpleAudioVolume),
                                                reinterpret_cast<void**>(&d.vol))) || !d.vol)
                    return;
                float v = 1.f;
                d.vol->GetMasterVolume(&v);
                d.user = LooksDucked(v) ? std::min(1.f, v / kDuck) : v;
                d.set = d.user * kDuck;
                if (v != d.set) d.vol->SetMasterVolume(d.set, nullptr);
                changed = true;
                note("ses: oturum pid=" + std::to_string(s.pid) + " bu bilgisayarda kısıldı");
                ducks.push_back(std::move(d));
            });
            for (auto it = ducks.begin(); it != ducks.end();) {
                if (!it->seen) {
                    note("ses: oturum kapandı pid=" + std::to_string(it->pid));
                    it->vol->SetMasterVolume(it->user, nullptr);
                    it->vol->Release();
                    it = ducks.erase(it);
                } else {
                    ++it;
                }
            }
            if (changed) {
                holdUntil = QpcSeconds() + kHoldSec;
                lastDuckChange = QpcSeconds();
            }
            publish(sessions, static_cast<int>(tree.size()));
        }
        // 2) Kullanıcı karıştırıcıdan düzeyi değiştirirse: yeni düzey TV'nin düzeyi olur,
        // yerel yine kısılır (Mac'in `.mutedWhenTapped`'ı da tap yaşadıkça susturur).
        if (ducking && now - lastVolCheck >= 0.05) {
            lastVolCheck = now;
            for (Duck& d : ducks) {
                float cur = d.set;
                if (FAILED(d.vol->GetMasterVolume(&cur))) continue;
                if (std::fabs(cur - d.set) <= d.set * 0.01f + 1e-9f) continue;
                d.user = LooksDucked(cur) ? std::min(1.f, cur / kDuck) : cur;
                d.set = d.user * kDuck;
                d.vol->SetMasterVolume(d.set, nullptr);
                holdUntil = QpcSeconds() + kHoldSec;
                lastDuckChange = QpcSeconds();
                if (!userChangeLogged) {
                    userChangeLogged = true;
                    note("ses: uygulamanın düzeyi değişti; TV yeni düzeyi alır, yerel kısık kalır");
                }
            }
        }

        // 3) Yeni örnekleri kuyruğa al (biçim zaten 48 kHz stereo float).
        UINT32 avail = 0;
        if (SUCCEEDED(cap->GetNextPacketSize(&avail))) {
            while (avail > 0 && !stop_.load()) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                if (FAILED(cap->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;
                if (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) {
                    // Aygıt süreksizlik bildiriyor: kuyruktaki eski örneklerle yeniler bitişik
                    // değil. Bitişik olmayan iki parçayı üst üste kaynatmak duyulur tık üretir.
                    pend.clear();
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        ++snap_.discontinuities;
                    }
                    if (!discontinuityLogged) {
                        discontinuityLogged = true;
                        note("ses: aygıt süreksizliği, kuyruk sıfırlandı");
                    }
                }
                const size_t base = pend.size();
                const size_t n = static_cast<size_t>(frames) * kChannels;
                const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || !data;
                if (silent || QpcSeconds() < holdUntil) {
                    pend.resize(base + n, 0.f);
                } else {
                    const float* src = reinterpret_cast<const float*>(data);
                    const float gain = ducking ? 1.f / kDuck : 1.f;
                    float peak = 0.f;
                    pend.resize(base + n);
                    for (size_t i = 0; i < n; ++i) {
                        const float v = src[i] * gain;
                        pend[base + i] = v;
                        peak = std::max(peak, std::fabs(v));
                    }
                    if (ducking && !(peak <= kGuard)) {
                        // Kısılmamış ses karışmış (yeni oturum, başka uç nokta, rampa):
                        // 100 dB büyütülmüş hâli TV'ye gitmez.
                        std::fill(pend.begin() + static_cast<long>(base), pend.end(), 0.f);
                        sessionBorn.store(true);
                        lastVolCheck = 0.0;
                        {
                            std::lock_guard<std::mutex> lk(mu_);
                            ++snap_.guardDrops;
                        }
                        const double t = QpcSeconds();
                        if (t - tripWindow > 2.0) {
                            tripWindow = t;
                            trips = 0;
                        }
                        ++trips;
                        if (!tripLogged) {
                            tripLogged = true;
                            note("ses: kısılmamış ses yakalamaya karıştı, paket sessize çevrildi");
                        }
                        // Bulunamayan bir kaynak sürekli karışıyorsa kısma tutmuyor demektir:
                        // TV'yi susturmak yerine yerel kısma bırakılır (ses iki yerde de çalar).
                        if (trips >= 5 && t - lastDuckChange > 1.0) {
                            restoreDucks();
                            ducking = false;
                            holdUntil = t + kHoldSec;
                            publish(-1, -1);
                            note("ses: yerel kısma tutmadı (kısılamayan ses kaynağı); ses bu "
                                 "bilgisayarda da çalacak");
                        }
                    }
                }
                cap->ReleaseBuffer(frames);
                if (FAILED(cap->GetNextPacketSize(&avail))) break;
            }
        }
        if (pend.size() > kMaxPend * 2) {           // taşma: en eski atılır, gecikme birikmez
            const size_t drop = pend.size() - kMaxPend * 2;
            pend.erase(pend.begin(), pend.begin() + static_cast<long>(drop));
            {
                std::lock_guard<std::mutex> lk(mu_);
                snap_.droppedFrames += static_cast<long long>(drop / kChannels);
            }
            if (!driftLogged) {
                driftLogged = true;
                note("ses: kuyruk taştı, en eski atıldı — hiza koruması");
            }
        }

        // 4) Her turda EN FAZLA bir 5 ms'lik blok gönderilir. Döngü "ne kadar veri birikmişse
        // o kadar" gönderirse paketler demet hâlinde yola çıkar; alıcı geç kalan paketleri
        // gizlemeye başlar ve ses boğuk/çatlak duyulur (ölçüldü: titreşim payı 60 ms tavan,
        // gizlenen paket 113). Kuyruk taşıyarak yakalanan tur, birikmeyi sönümler.
        if (pend.size() >= kBlock * kChannels && !stop_.load()) {
            int16_t block[kBlock * kChannels];
            double peak = 0.0;
            for (size_t i = 0; i < kBlock * kChannels; ++i) {
                const float v = std::max(-1.f, std::min(1.f, pend[i]));
                block[i] = dither.quantize(v);
                peak = std::max(peak, static_cast<double>(std::fabs(v)));
            }
            pend.erase(pend.begin(), pend.begin() + static_cast<long>(kBlock * kChannels));
            // Blok başının yakalanma anı = şimdi - (kalan + bu blok) örnek.
            const double blockHost = QpcSeconds() -
                                     static_cast<double>(pend.size() / kChannels + kBlock) / kRate;
            if (onPcm_) onPcm_(block, kBlock, blockHost);
            std::lock_guard<std::mutex> lk(mu_);
            ++snap_.blocks;
            snap_.peak = peak;
            if (peak == 0.0) ++snap_.silentBlocks;
        }
        Sleep(2);
    }

    timeEndPeriod(1);
    // Önce yakalama durur, sonra yerel düzey geri gelir: tersi TV'ye 100 dB büyütülmüş
    // rampa gönderirdi.
    client->Stop();
    cap->Release();
    client->Release();
    CloseHandle(ready);
    restoreDucks();
    for (Endpoint& e : eps) CloseEndpoint(e);
    en->Release();
    {
        std::lock_guard<std::mutex> lk(mu_);
        snap_.running = false;
        snap_.sessions = 0;
        snap_.mutedSessions = 0;
    }
    CoUninitialize();
    note("ses: yakalayıcı kapatıldı");
}

}  // namespace atvm
