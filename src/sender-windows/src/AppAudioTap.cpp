// PaneCast — Windows yayıncısı: uygulama bazlı ses yakalayıcısı (process loopback).
#include "AppAudioTap.h"

#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <mmsystem.h>
#include <tlhelp32.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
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

ULONGLONG CreationTime(DWORD pid, std::unordered_map<DWORD, ULONGLONG>& cache) {
    const auto it = cache.find(pid);
    if (it != cache.end()) return it->second;
    ULONGLONG t = 0;
    if (const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        FILETIME c {}, e {}, k {}, u {};
        if (GetProcessTimes(h, &c, &e, &k, &u))
            t = (static_cast<ULONGLONG>(c.dwHighDateTime) << 32) | c.dwLowDateTime;
        CloseHandle(h);
    }
    cache[pid] = t;
    return t;
}

/// root ve tüm çocuklarının pid kümesi. Chrome'da pencere ana süreçte, ses RENDER
/// sürecinde oturur: kısılacak oturumlar bu kümeden seçilir. Toolhelp'in ebeveyn kimliği
/// ebeveyn öldükten sonra başka bir sürece verilmiş olabilir (pid yeniden kullanımı): ebeveyni
/// çocuğundan SONRA oluşmuş kenar ağaca girmez. Süreç zamanı okunamayan kenar kabul edilir.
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
    std::unordered_map<DWORD, ULONGLONG> born;
    out.insert(root);
    std::vector<DWORD> stack {root};
    while (!stack.empty()) {
        const DWORD p = stack.back();
        stack.pop_back();
        const auto it = children.find(p);
        if (it == children.end()) continue;
        for (const DWORD c : it->second) {
            if (out.count(c) != 0) continue;
            const ULONGLONG tp = CreationTime(p, born);
            const ULONGLONG tc = CreationTime(c, born);
            if (tp != 0 && tc != 0 && tp > tc) continue;
            out.insert(c);
            stack.push_back(c);
        }
    }
    return out;
}

bool ImageIs(DWORD pid, const wchar_t* exe) {
    bool match = false;
    if (const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t path[MAX_PATH] = {};
        DWORD n = MAX_PATH;
        if (QueryFullProcessImageNameW(h, 0, path, &n)) {
            const wchar_t* base = wcsrchr(path, L'\\');
            match = _wcsicmp(base ? base + 1 : path, exe) == 0;
        }
        CloseHandle(h);
    }
    return match;
}

/// UWP çerçevesinin çekirdek penceresi adayı: sahibi çerçeve sürecinden farklı bir süreçse
/// `found` olur; iki aday farklı süreçteyse belirsizdir.
struct CoreFind {
    DWORD host;
    DWORD found;
    const wchar_t* title;
    bool ambiguous;
};

void ConsiderCoreWindow(HWND w, CoreFind* f, bool matchTitle) {
    wchar_t cls[64] = {};
    GetClassNameW(w, cls, 64);
    if (wcscmp(cls, L"Windows.UI.Core.CoreWindow") != 0) return;
    if (matchTitle) {
        wchar_t t[256] = {};
        GetWindowTextW(w, t, 256);
        if (!IsWindowVisible(w) || wcscmp(t, f->title) != 0) return;
    }
    DWORD cp = 0;
    GetWindowThreadProcessId(w, &cp);
    if (cp == 0 || cp == f->host) return;
    if (f->found != 0 && f->found != cp) f->ambiguous = true;
    f->found = cp;
}

constexpr size_t kBlock = 240;          // 5 ms @48 kHz (Mac AudioRtp.samplesPerPacket)
constexpr size_t kMaxPend = 4800;       // 100 ms: bu taşarsa en eski atılır (kilitlenme değil)
constexpr size_t kCatchUp = 960;        // 20 ms: birikme bunu aşarsa turda birden çok blok
constexpr size_t kRamp = 144;           // 3 ms: sessizliğe giriş/çıkış rampası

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

/// Kendi düzey yazımlarımızın bağlamı: OnSimpleVolumeChanged'de kullanıcının değişikliğinden
/// ayırt edilir.
const GUID kOwnContext = {0x7d1c5b0e, 0x3a42, 0x4f6b, {0x9c, 0x1d, 0x5e, 0x8a, 0x2f, 0x40, 0xb7, 0x13}};

/// (0, kDuck] aralığındaki oturum düzeyi bizim kısmamızdır (karıştırıcının en küçük adımı
/// 0,01): çöken bir koşumun bıraktığı düzey buradan geri hesaplanır.
bool LooksDucked(float v) { return v > 0.f && v <= kDuck * 1.001f; }

/// Yakalama iş parçacığı, tarama iş parçacığı ve COM geri çağrıları arasındaki ortak durum.
/// Geri çağrılar yakalayıcı bittikten sonra da gelebilir: nesne referans sayılıdır ve her
/// geri çağrı nesnesi bir referans tutar.
struct Shared {
    std::atomic<long> refs { 1 };
    HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::atomic<bool> born { false };        // yeni/kopan oturum ya da eşik aşımı: tarama gerek
    std::atomic<bool> ducking { false };     // yerel kısma etkin: yakalama 1/kDuck ile büyütülür
    std::atomic<bool> reopen { false };      // varsayılan çıkış aygıtı değişti
    std::atomic<double> hold { 0.0 };        // bu ana (QPC sn) dek yakalanan paketler sessize
    std::atomic<double> lastChange { 0.0 };  // son kısma/düzeltme anı
    std::mutex treeMu;
    std::unordered_set<DWORD> tree;          // son bilinen süreç ağacı
    /// true → yakalanan küme ağacın DIŞI (EXCLUDE kipi: ekran yayınında bizim süreç dışındaki
    /// bütün uygulamalar); false → ağacın kendisi (pencere yayını).
    bool exclude = false;

    ~Shared() {
        if (wake) CloseHandle(wake);
    }
    void AddRef() { refs.fetch_add(1); }
    void Release() {
        if (refs.fetch_sub(1) == 1) delete this;
    }
    void Poke() {
        if (wake) SetEvent(wake);
    }
    void Hold(double until) {
        double cur = hold.load();
        while (cur < until && !hold.compare_exchange_weak(cur, until)) {}
    }
    /// Oturumun sesi yakalamaya giriyor mu (kısılacak küme). EXCLUDE kipinde her sistem sesleri
    /// oturumu yakalamaya girer: sanal ekran açılırken Explorer'ın çaldığı "aygıt bağlandı" sesi
    /// kısılmadan karışıyor, koruma tetikleniyor ve yerel kısma bütün yayın için bırakılıyordu
    /// (ölçüldü 05.12.2026: ses hem PC'den hem TV'den). Pencere yayınında sistem sesleri
    /// oturumu da süreç kimliğiyle karar verir: hedefin kendi uyarı sesi ağacın içindedir.
    bool Captured(DWORD pid, bool systemSounds) {
        if (systemSounds && exclude) return true;
        std::lock_guard<std::mutex> lk(treeMu);
        return (tree.count(pid) != 0) != exclude;
    }
};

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

/// Tek arayüzlü, referans sayılı COM geri çağrı nesnesi için ortak gövde.
template <class Derived, class Iface>
class ComImpl : public Iface {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(Iface)) {
            *out = static_cast<Iface*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = InterlockedDecrement(&refs_);
        if (r == 0) delete static_cast<Derived*>(this);
        return r;
    }

private:
    LONG refs_ = 1;
};

/// Yeni oturum doğunca taramayı hemen tetikler: uygulama yayın sürerken sese başlarsa
/// kısılmadan geçen süre (yerelde duyulur, TV'de sessizliğe çevrilir) en aza iner. Oturum
/// hedef ağaçtansa (ya da sahibi bilinmiyorsa) yakalama o anda susturulur: ilk milisaniyelerin
/// kısılmamış hışırtısı 1/kDuck ile büyütülüp TV'ye gitmesin.
class SessionWatch final : public ComImpl<SessionWatch, IAudioSessionNotification> {
public:
    explicit SessionWatch(Shared* sh) : sh_(sh) { sh_->AddRef(); }
    ~SessionWatch() { sh_->Release(); }
    HRESULT STDMETHODCALLTYPE OnSessionCreated(IAudioSessionControl* created) override {
        bool hold = sh_->ducking.load();
        if (hold && created) {
            IAudioSessionControl2* c2 = nullptr;
            if (SUCCEEDED(created->QueryInterface(__uuidof(IAudioSessionControl2),
                                                  reinterpret_cast<void**>(&c2))) && c2) {
                DWORD pid = 0;
                if (SUCCEEDED(c2->GetProcessId(&pid)))
                    hold = sh_->Captured(pid, c2->IsSystemSoundsSession() == S_OK);
                c2->Release();
            }
        }
        if (hold) sh_->Hold(QpcSeconds() + kHoldSec);
        sh_->born.store(true);
        sh_->Poke();
        return S_OK;
    }

private:
    Shared* sh_;
};

/// Kısılan/izlenen oturumun olayları: kullanıcı karıştırıcıdan düzeyi ya da susturmayı
/// değiştirince tarama iş parçacığı uyanır. Kendi yazımlarımız bağlam GUID'iyle ayrılır.
class SessionEvents final : public ComImpl<SessionEvents, IAudioSessionEvents> {
public:
    explicit SessionEvents(Shared* sh) : sh_(sh) { sh_->AddRef(); }
    ~SessionEvents() { sh_->Release(); }
    /// Oturumda şu an olmasını beklediğimiz düzey (kısıksa kısık değer).
    std::atomic<float> expect { -1.f };

    HRESULT STDMETHODCALLTYPE OnDisplayNameChanged(LPCWSTR, LPCGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnIconPathChanged(LPCWSTR, LPCGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnSimpleVolumeChanged(float v, BOOL, LPCGUID ctx) override {
        if (ctx && IsEqualGUID(*ctx, kOwnContext)) return S_OK;
        const float e = expect.load();
        // Kullanıcının düzeyi bizim kısmamızla uyuşmaz: düzeltilene dek yakalama sessiz.
        if (sh_->ducking.load() && e >= 0.f && std::fabs(v - e) > e * 0.01f + 1e-9f)
            sh_->Hold(QpcSeconds() + kHoldSec);
        sh_->Poke();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnChannelVolumeChanged(DWORD, float[], DWORD, LPCGUID) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnGroupingParamChanged(LPCGUID, LPCGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnStateChanged(AudioSessionState) override {
        sh_->Poke();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnSessionDisconnected(AudioSessionDisconnectReason) override {
        sh_->born.store(true);
        sh_->Poke();
        return S_OK;
    }

private:
    Shared* sh_;
};

/// Varsayılan çıkış aygıtı değişince yakalama istemcisi yeniden açılır.
class DeviceWatch final : public ComImpl<DeviceWatch, IMMNotificationClient> {
public:
    explicit DeviceWatch(Shared* sh) : sh_(sh) { sh_->AddRef(); }
    ~DeviceWatch() { sh_->Release(); }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && role == eConsole) sh_->reopen.store(true);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override {
        return S_OK;
    }

private:
    Shared* sh_;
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

/// Etkin uç nokta listesini tazeler; `sh` verilmişse yeni uç noktaya oturum bildirimi kaydeder.
void RefreshEndpoints(IMMDeviceEnumerator* en, std::vector<Endpoint>& eps, Shared* sh) {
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
                        if (sh) {
                            // Bildirim kaydından önce sayaç bir kez alınmalı (WASAPI belgesi).
                            IAudioSessionEnumerator* se = nullptr;
                            if (SUCCEEDED(e.mgr->GetSessionEnumerator(&se)) && se) se->Release();
                            e.watch = new SessionWatch(sh);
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

/// Kısık düzey (LooksDucked) taşıyan oturumları açar; kullanıcının düzeyi kısık değerden geri
/// hesaplanır. Geri alma döngüsünün tek yeri: RestoreLocal, yayın taraması ve açılış bunu kullanır.
/// `skip` true dönen oturuma dokunulmaz. `unmuteTree` verilirse o ağaçtaki susturulmuş
/// oturumlar da açılır (eski sürümlerin bıraktığı susturma).
int UnduckAll(const std::vector<Endpoint>& eps, const std::unordered_set<DWORD>* unmuteTree,
              const std::function<bool(const SessionRef&)>& skip) {
    int restored = 0;
    ForEachSession(eps, [&](const SessionRef& s) {
        if (skip(s)) return;
        ISimpleAudioVolume* vol = nullptr;
        if (FAILED(s.sc->QueryInterface(__uuidof(ISimpleAudioVolume),
                                        reinterpret_cast<void**>(&vol))) || !vol)
            return;
        float v = 1.f;
        if (SUCCEEDED(vol->GetMasterVolume(&v)) && LooksDucked(v) &&
            SUCCEEDED(vol->SetMasterVolume(std::min(1.f, v / kDuck), &kOwnContext)))
            ++restored;
        BOOL muted = FALSE;
        if (unmuteTree && unmuteTree->count(s.pid) > 0 && SUCCEEDED(vol->GetMute(&muted)) &&
            muted && SUCCEEDED(vol->SetMute(FALSE, &kOwnContext)))
            ++restored;
        vol->Release();
    });
    return restored;
}

/// Process loopback istemcisini açar (başlatmaz): yalnız hedef süreç ağacının sesi (ADR-007).
/// Oturum GUID'iyle açılan LOOPBACK bunu YAPMAZ: o parametre yalnız yakalama akışımızın
/// katılacağı oturumu seçer, yakalanan şey uç noktanın bütün karışımıdır (ölçüldü: hedef dışı
/// 1 kHz ton da geliyordu). Başarısızlıkta çıkışlar null kalır.
HRESULT OpenCapture(DWORD pid, bool exclude, HANDLE ready, IAudioClient** outClient,
                    IAudioCaptureClient** outCap) {
    *outClient = nullptr;
    *outCap = nullptr;
    AUDIOCLIENT_ACTIVATION_PARAMS ap {};
    ap.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    ap.ProcessLoopbackParams.TargetProcessId = pid;
    ap.ProcessLoopbackParams.ProcessLoopbackMode =
        exclude ? PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE
                : PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
    PROPVARIANT pv {};
    pv.vt = VT_BLOB;
    pv.blob.cbSize = sizeof(ap);
    pv.blob.pBlobData = reinterpret_cast<BYTE*>(&ap);
    auto* waiter = new ActivateWaiter();
    IActivateAudioInterfaceAsyncOperation* op = nullptr;
    IAudioClient* client = nullptr;
    IAudioCaptureClient* cap = nullptr;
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
        // Olay kipi process loopback örneğindeki gibi açık kalır; döngü olayı beklemez, yoklar.
        WAVEFORMATEX wf {};
        wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        wf.nChannels = static_cast<WORD>(AppAudioTap::kChannels);
        wf.nSamplesPerSec = AppAudioTap::kRate;
        wf.wBitsPerSample = 32;
        wf.nBlockAlign = static_cast<WORD>(AppAudioTap::kChannels * 4);
        wf.nAvgBytesPerSec = AppAudioTap::kRate * wf.nBlockAlign;
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                    AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                    AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                200000, 0, &wf, nullptr);
        if (SUCCEEDED(hr)) hr = client->SetEventHandle(ready);
        if (SUCCEEDED(hr))
            hr = client->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(&cap));
    }
    if (FAILED(hr) || !cap || !client) {
        if (cap) cap->Release();
        if (client) client->Release();
        return FAILED(hr) ? hr : E_FAIL;
    }
    *outClient = client;
    *outCap = cap;
    return S_OK;
}

/// Tarama iş parçacığının yakalama iş parçacığına bildirdikleri.
struct KeeperStats {
    int sessions = 0;
    int treePids = 0;
    int ducked = 0;
    bool mixerMuted = false;
};

/// Bu bilgisayarda izlenen oturum: kısılıyorsa kullanıcının düzeyi yayın bitince geri kurulur.
struct Tracked {
    std::wstring key;               // oturum örnek kimliği (GUID çoğu uygulamada GUID_NULL)
    DWORD pid = 0;
    IAudioSessionControl* sc = nullptr;
    ISimpleAudioVolume* vol = nullptr;
    SessionEvents* ev = nullptr;
    bool ducked = false;            // oturum şu an kısık
    bool duckFailed = false;        // kısma yazılamadı: yeniden denenmez (koruma devreye girer)
    bool muted = false;             // kullanıcı karıştırıcıdan susturmuş
    bool active = false;            // oturumda akış çalışıyor
    bool systemSounds = false;      // sistem sesleri oturumu (EXCLUDE kipinde hep, pencere yayınında hedef ağacındaysa izlenir)
    float user = 1.f;               // kullanıcının düzeyi
    float set = kDuck;              // bizim uyguladığımız (user * kDuck)
    bool seen = false;
};

/// Oturum tarama ve kısma iş parçacığı. Toolhelp taraması ve oturum dolaşımı pahalıdır
/// (milisaniyeler): yakalama döngüsünü bekletmesin diye ayrı koşar; yakalama tarafı yalnız
/// `Shared` üzerinden sinyal verir (yeni oturum, eşik aşımı, kullanıcı düzey değişimi).
class Keeper {
public:
    Keeper(DWORD root, Shared* sh, const std::atomic<bool>* stop, AppAudioTap::LogFn log,
           std::function<void(const KeeperStats&)> publish, HANDLE firstScan)
        : root_(root), sh_(sh), stop_(stop), log_(std::move(log)), publish_(std::move(publish)),
          firstScan_(firstScan) {}

    void Run() {
        const HRESULT ci = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(ci) ||
            FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                    __uuidof(IMMDeviceEnumerator),
                                    reinterpret_cast<void**>(&en_))) || !en_) {
            Note("ses: oturum izleyici açılamadı (COM/aygıt sayacı); yerel kısma yok");
            SetEvent(firstScan_);
            if (SUCCEEDED(ci)) CoUninitialize();
            return;
        }
        double lastScan = -1e9;
        bool first = true;
        sh_->born.store(true);
        while (!stop_->load()) {
            if (!first) WaitForSingleObject(sh_->wake, 1000);
            if (stop_->load()) break;
            double now = QpcSeconds();
            const bool born = sh_->born.load();
            if (born && now - lastScan < 0.02) {
                Sleep(static_cast<DWORD>((0.02 - (now - lastScan)) * 1000.0) + 1);
                now = QpcSeconds();
            }
            if (born || now - lastScan >= 1.0) {
                sh_->born.store(false);
                lastScan = now;
                Scan();
            }
            ReconcileAll();
            if (!sh_->ducking.load()) ReleaseDucked();
            Publish();
            if (first) {
                first = false;
                SetEvent(firstScan_);
            }
        }
        // Yakalama durduktan sonra yerel düzey geri gelir: tersi TV'ye 100 dB büyütülmüş
        // rampa gönderirdi.
        ReleaseDucked();
        for (Tracked& t : tracked_) Untrack(t);
        tracked_.clear();
        for (Endpoint& e : eps_) CloseEndpoint(e);
        eps_.clear();
        en_->Release();
        en_ = nullptr;
        CoUninitialize();
    }

private:
    void Note(const std::string& s) {
        if (log_) log_(s);
    }

    HRESULT Write(Tracked& t, float v) {
        const float prev = t.ev ? t.ev->expect.load() : -1.f;
        if (t.ev) t.ev->expect.store(v);
        const HRESULT hr = t.vol->SetMasterVolume(v, &kOwnContext);
        if (FAILED(hr) && t.ev) t.ev->expect.store(prev);
        return hr;
    }

    /// Oturumu kısar. Yakalama bu sırada sessize alınır: rampanın içindeki örnekler belirsiz.
    bool Duck(Tracked& t) {
        sh_->Hold(QpcSeconds() + kHoldSec);
        t.set = t.user * kDuck;
        const HRESULT hr = Write(t, t.set);
        sh_->Hold(QpcSeconds() + kHoldSec);
        sh_->lastChange.store(QpcSeconds());
        if (FAILED(hr)) {
            t.ducked = false;
            t.duckFailed = true;
            Note("ses: oturum pid=" + std::to_string(t.pid) + " kısılamadı hr=" + Hex(hr) +
                 "; kısılmamış ses yakalamaya karışırsa TV'ye gitmez");
            return false;
        }
        t.ducked = true;
        return true;
    }

    /// Kısık oturumun düzeyini kullanıcınınkine döndürür. Oturum kapanmışsa yazım başarısız
    /// olabilir; Windows düzeyi uygulamanın ayarı olarak sakladığından kısık kalan değer
    /// uygulama yeniden ses açınca (yayın taramasında ya da winApp açılışında) geri alınır.
    void ReleaseDuck(Tracked& t) {
        if (!t.ducked) return;
        t.ducked = false;
        const HRESULT hr = Write(t, t.user);
        if (FAILED(hr))
            Note("ses: oturum pid=" + std::to_string(t.pid) + " düzeyi geri kurulamadı hr=" +
                 Hex(hr) + "; oturum yeniden açılınca düzeltilecek");
    }

    void ReleaseDucked() {
        for (Tracked& t : tracked_) ReleaseDuck(t);
    }

    void Untrack(Tracked& t) {
        if (t.ev) {
            t.sc->UnregisterAudioSessionNotification(t.ev);
            t.ev->Release();
            t.ev = nullptr;
        }
        if (t.vol) t.vol->Release();
        if (t.sc) t.sc->Release();
        t.vol = nullptr;
        t.sc = nullptr;
    }

    void Track(const SessionRef& s) {
        Tracked t;
        t.key = s.instance;
        t.pid = s.pid;
        t.systemSounds = s.systemSounds;
        t.seen = true;
        if (FAILED(s.sc->QueryInterface(__uuidof(ISimpleAudioVolume),
                                        reinterpret_cast<void**>(&t.vol))) || !t.vol)
            return;
        s.sc->AddRef();
        t.sc = s.sc;
        float v = 1.f;
        BOOL m = FALSE;
        t.vol->GetMasterVolume(&v);
        t.vol->GetMute(&m);
        t.muted = (m != FALSE);
        const bool leftover = LooksDucked(v);
        t.user = leftover ? std::min(1.f, v / kDuck) : v;
        t.set = t.user * kDuck;
        t.ev = new SessionEvents(sh_);
        t.ev->expect.store(v);
        if (FAILED(t.sc->RegisterAudioSessionNotification(t.ev))) {
            t.ev->Release();
            t.ev = nullptr;
        }
        if (sh_->ducking.load()) {
            if (Duck(t))
                Note("ses: oturum pid=" + std::to_string(s.pid) +
                     (s.systemSounds ? " (sistem sesleri)" : "") + " bu bilgisayarda kısıldı");
        } else if (leftover) {
            const HRESULT hr = Write(t, t.user);
            if (FAILED(hr))
                Note("ses: kısık kalmış oturum pid=" + std::to_string(s.pid) +
                     " açılamadı hr=" + Hex(hr));
        }
        tracked_.push_back(std::move(t));
    }

    void Scan() {
        RefreshEndpoints(en_, eps_, sh_);
        const auto tree = ProcessTree(root_);
        {
            std::lock_guard<std::mutex> lk(sh_->treeMu);
            sh_->tree = tree;
        }
        treePids_ = static_cast<int>(tree.size());
        const bool exclude = sh_->exclude;
        // Shared::Captured ile aynı kural (ağaç burada kilitsiz, yerel kopyadan okunur).
        auto captured = [&](const SessionRef& s) {
            return (s.systemSounds && exclude) || (tree.count(s.pid) > 0) != exclude;
        };
        // Yakalanan küme dışında kısık görünen oturum (çöken önceki koşum, ağaçtan çıkan süreç)
        // kullanıcının uygulamasıdır: açılır.
        const int freed = UnduckAll(eps_, nullptr, captured);
        if (freed > 0)
            Note("ses: kısık kalmış " + std::to_string(freed) + " oturum geri açıldı");
        for (Tracked& t : tracked_) t.seen = false;
        sessions_ = 0;
        ForEachSession(eps_, [&](const SessionRef& s) {
            if (!captured(s)) return;
            ++sessions_;
            for (Tracked& t : tracked_) {
                if (t.key == s.instance) {
                    t.seen = true;
                    return;
                }
            }
            Track(s);
        });
        for (auto it = tracked_.begin(); it != tracked_.end();) {
            if (!it->seen) {
                Note("ses: oturum kapandı pid=" + std::to_string(it->pid));
                ReleaseDuck(*it);
                Untrack(*it);
                it = tracked_.erase(it);
            } else {
                ++it;
            }
        }
    }

    /// Oturumların gerçek düzeyini/susturmasını okur: olay kaçsa da (ya da kaydı başarısızsa da)
    /// kullanıcı değişiklikleri en geç bir saniyede yakalanır.
    void ReconcileAll() {
        int playing = 0, playingMuted = 0;
        for (Tracked& t : tracked_) {
            float cur = 0.f;
            if (FAILED(t.vol->GetMasterVolume(&cur))) continue;   // oturum ölmüş: tarama temizler
            BOOL m = FALSE;
            t.vol->GetMute(&m);
            t.muted = (m != FALSE);
            AudioSessionState st = AudioSessionStateInactive;
            t.sc->GetState(&st);
            t.active = (st == AudioSessionStateActive);
            if (t.active && !t.systemSounds) {
                ++playing;
                if (t.muted) ++playingMuted;
            }
            if (sh_->ducking.load() && !t.ducked && !t.duckFailed) {
                Duck(t);
                continue;
            }
            const float expect = t.ducked ? t.set : t.user;
            if (std::fabs(cur - expect) <= expect * 0.01f + 1e-9f) continue;
            // Düzey dışarıdan değişti. Yeni düzey TV'nin düzeyi olur, yerel yine kısılır
            // (Mac'in `.mutedWhenTapped`'ı da tap yaşadıkça susturur).
            t.user = LooksDucked(cur) ? std::min(1.f, cur / kDuck) : cur;
            if (t.ducked && FightingVolume(cur)) {
                sh_->ducking.store(false);
                sh_->Hold(QpcSeconds() + kHoldSec);
                ReleaseDucked();
                Note("ses: bir uygulama düzeyi sürekli geri alıyor; yerel kısma bırakıldı, ses bu "
                     "bilgisayarda da çalacak");
                continue;
            }
            if (t.ducked) {
                if (!userChangeLogged_) {
                    userChangeLogged_ = true;
                    Note("ses: uygulamanın düzeyi değişti; TV yeni düzeyi alır, yerel kısık kalır");
                }
                Duck(t);
            } else if (LooksDucked(cur)) {
                Write(t, t.user);
            }
        }
        // Pencere yayınında tek uygulama var: o susturulmuşsa TV sessiz kalır. Ekran yayınında
        // susturulmuş bir uygulama ötekilerin sesini kesmez; uyarı ancak çalan hepsi susturulmuşsa.
        const bool anyMuted = sh_->exclude ? (playing > 0 && playingMuted == playing)
                                           : playingMuted > 0;
        if (anyMuted && !mixerMuted_ && !mutedLogged_) {
            mutedLogged_ = true;
            Note("ses: uygulama ses karıştırıcıda susturulmuş; TV'ye ses gitmez");
        }
        mixerMuted_ = anyMuted;
    }

    /// Başka bir yazılım düzeyi sürekli aynı değere geri alıyorsa kısma tutmuyor demektir:
    /// düzeltme döngüsü TV'yi susturup durur. 5 sn içinde sekiz aynı değerden sonra true döner
    /// (çağıran yerel kısmayı bırakır; ses iki yerde de çalar). Kullanıcının kaydırıcıyı
    /// sürüklemesi farklı değerler üretir, sayılmaz.
    bool FightingVolume(float cur) {
        const double now = QpcSeconds();
        if (now - fightWindow_ > 5.0) {
            fightWindow_ = now;
            fightSame_ = 0;
        }
        if (std::fabs(cur - fightLast_) <= 1e-4f) ++fightSame_; else fightSame_ = 1;
        fightLast_ = cur;
        return fightSame_ >= 8;
    }

    void Publish() {
        KeeperStats k;
        k.sessions = sessions_;
        k.treePids = treePids_;
        for (const Tracked& t : tracked_)
            if (t.ducked) ++k.ducked;
        k.mixerMuted = mixerMuted_;
        publish_(k);
    }

    DWORD root_;
    Shared* sh_;
    const std::atomic<bool>* stop_;
    AppAudioTap::LogFn log_;
    std::function<void(const KeeperStats&)> publish_;
    HANDLE firstScan_;
    IMMDeviceEnumerator* en_ = nullptr;
    std::vector<Endpoint> eps_;
    std::vector<Tracked> tracked_;
    int sessions_ = 0;
    int treePids_ = 0;
    bool mixerMuted_ = false;
    bool mutedLogged_ = false;
    bool userChangeLogged_ = false;
    double fightWindow_ = 0.0;
    float fightLast_ = -1.f;
    int fightSame_ = 0;
};

}  // namespace

AppAudioTap::~AppAudioTap() { Stop(); }

DWORD AppAudioTap::TargetPid(HWND hwnd, std::string* why) {
    DWORD pid = 0;
    if (hwnd) GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) {
        if (why) *why = "pencerenin süreci bulunamadı";
        return 0;
    }
    // UWP: pencere ApplicationFrameHost'ta, ses içindeki uygulamanın sürecinde. Çekirdek pencere
    // (Windows.UI.Core.CoreWindow) çerçevenin çocuğu olabilir; bu makinede (derleme 26300) çocuk
    // yok, aynı başlıklı ayrı bir üst düzey pencere olarak duruyor (Ölçüldü). Başlık birden çok
    // sürece düşüyorsa belirsizdir ve çerçevenin kendi süreci kalır.
    if (ImageIs(pid, L"ApplicationFrameHost.exe")) {
        wchar_t title[256] = {};
        GetWindowTextW(hwnd, title, 256);
        CoreFind f {pid, 0, title, false};
        EnumChildWindows(
            hwnd,
            [](HWND child, LPARAM lp) -> BOOL {
                ConsiderCoreWindow(child, reinterpret_cast<CoreFind*>(lp), false);
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&f));
        if (f.found == 0 && title[0] != 0) {
            EnumWindows(
                [](HWND top, LPARAM lp) -> BOOL {
                    ConsiderCoreWindow(top, reinterpret_cast<CoreFind*>(lp), true);
                    return TRUE;
                },
                reinterpret_cast<LPARAM>(&f));
        }
        if (f.found != 0 && !f.ambiguous) pid = f.found;
    }
    DWORD shell = 0;
    if (const HWND sw = GetShellWindow()) GetWindowThreadProcessId(sw, &shell);
    if (shell != 0 && pid == shell) {
        if (why) *why = "pencere Windows kabuğunun (Explorer); süreç ağacı bütün uygulamaları kapsar";
        return 0;
    }
    return pid;
}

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
        restored = UnduckAll(eps, rootPid ? &tree : nullptr, [&](const SessionRef& s) {
            return rootPid != 0 && tree.count(s.pid) == 0;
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

void AppAudioTap::UpdateProblemLocked() {
    snap_.problem = lostCapture_ ? Problem::Unavailable
                    : mixerMuted_ ? Problem::MixerMuted
                                  : Problem::None;
}

void AppAudioTap::Stop() {
    std::lock_guard<std::mutex> lk(lifeMu_);
    stop_.store(true);
    if (worker_.joinable()) worker_.join();
}

void AppAudioTap::SignalInit(int state) {
    {
        std::lock_guard<std::mutex> lk(initMu_);
        initState_ = state;
    }
    initCv_.notify_all();
}

bool AppAudioTap::Start(DWORD rootPid, PcmFn onPcm, LogFn log, std::string* err,
                          bool muteLocal, bool excludeRoot) {
    std::lock_guard<std::mutex> lifeLk(lifeMu_);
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
    exclude_ = excludeRoot;
    onPcm_ = std::move(onPcm);
    log_ = std::move(log);
    stop_.store(false);
    {
        std::lock_guard<std::mutex> lk(mu_);
        // Blok sayacı nesne ömrü boyunca birikir: kaynak değişiminde Start yeniden gelince
        // sıfırlanırsa günlükteki hız farkı eksiye düşüyordu ("üretilen=-3604 blk/s").
        const long long blocks = snap_.blocks;
        snap_ = Snapshot {};
        snap_.blocks = blocks;
        snap_.running = true;
        lostCapture_ = false;
        mixerMuted_ = false;
    }
    {
        std::lock_guard<std::mutex> lk(initMu_);
        initState_ = 0;
    }
    worker_ = std::thread([this] { Loop(); });
    // Açılışın gerçek sonucu beklenir (etkinleştirme en çok 5 sn, ilk oturum taraması en çok 5 sn).
    bool opened = false;
    {
        std::unique_lock<std::mutex> lk(initMu_);
        opened = initCv_.wait_for(lk, std::chrono::seconds(15), [this] { return initState_ != 0; }) &&
                 initState_ == 1;
    }
    if (opened) return true;
    stop_.store(true);
    worker_.join();
    if (err) {
        std::lock_guard<std::mutex> lk(mu_);
        *err = snap_.lastError.empty() ? std::string("yakalama açılışı zaman aşımına uğradı")
                                       : snap_.lastError;
    }
    return false;
}

void AppAudioTap::Loop() {
    auto note = [this](const std::string& s) { if (log_) log_(s); };
    auto fail = [this, &note](const std::string& why) {
        note("ses: " + why);
        {
            std::lock_guard<std::mutex> lk(mu_);
            snap_.running = false;
            snap_.lastError = why;
            lostCapture_ = true;
            UpdateProblemLocked();
        }
        SignalInit(2);
    };
    const HRESULT ci = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(ci)) {
        fail("COM başlatılamadı hr=" + Hex(ci));
        return;
    }

    Shared* sh = new Shared();
    sh->ducking.store(muteLocal_);
    sh->exclude = exclude_;
    IAudioClient* client = nullptr;
    IAudioCaptureClient* cap = nullptr;
    HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const HRESULT oh = OpenCapture(rootPid_, exclude_, ready, &client, &cap);
    if (FAILED(oh)) {
        // Process loopback bu Windows sürümünde açılamadı (desteklenen asgari sürüm ölçülmedi).
        // Sistem karışımına düşülmez: TV'ye bildirimler ve başka uygulamalar giderdi.
        CloseHandle(ready);
        sh->Release();
        fail("uygulama sesi yakalanamadı (process loopback) hr=" + Hex(oh));
        CoUninitialize();
        return;
    }

    IMMDeviceEnumerator* en = nullptr;
    DeviceWatch* devWatch = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&en))) &&
        en) {
        devWatch = new DeviceWatch(sh);
        if (FAILED(en->RegisterEndpointNotificationCallback(devWatch))) {
            devWatch->Release();
            devWatch = nullptr;
        }
    }

    // Oturum tarayıcısı ayrı iş parçacığında koşar; ilk taraması yakalama başlamadan biter,
    // böylece hedef oturumlar kısılmadan akış açılmaz.
    std::atomic<bool> keeperStop { false };
    HANDLE firstScan = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    Keeper keeper(rootPid_, sh, &keeperStop, log_,
                  [this](const KeeperStats& k) {
                      std::lock_guard<std::mutex> lk(mu_);
                      snap_.sessions = k.sessions;
                      snap_.treePids = k.treePids;
                      snap_.mutedSessions = k.ducked;
                      mixerMuted_ = k.mixerMuted;
                      UpdateProblemLocked();
                  },
                  firstScan);
    std::thread keeperTh([&keeper] { keeper.Run(); });
    const auto stopKeeper = [&] {
        keeperStop.store(true);
        sh->Poke();
        keeperTh.join();
    };
    WaitForSingleObject(firstScan, 5000);

    const auto closeCapture = [&] {
        if (client) client->Stop();
        if (cap) cap->Release();
        if (client) client->Release();
        cap = nullptr;
        client = nullptr;
    };
    // Önce yakalama durur, sonra yerel düzey geri gelir: tersi TV'ye 100 dB büyütülmüş
    // rampa gönderirdi (tarayıcı düzeyleri durunca geri kurar).
    const auto teardown = [&] {
        closeCapture();
        CloseHandle(ready);
        stopKeeper();
        CloseHandle(firstScan);
        if (devWatch) {
            en->UnregisterEndpointNotificationCallback(devWatch);
            devWatch->Release();
        }
        if (en) en->Release();
        sh->Release();
    };
    const auto openCapture = [&]() -> HRESULT {
        HRESULT hr = OpenCapture(rootPid_, exclude_, ready, &client, &cap);
        if (SUCCEEDED(hr)) {
            hr = client->Start();
            if (FAILED(hr)) closeCapture();
        }
        return hr;
    };
    // Oturumlar şimdi kısık: akış ancak bundan sonra açılır.
    const HRESULT startHr = client->Start();
    if (FAILED(startHr)) {
        teardown();
        fail("yakalama başlatılamadı hr=" + Hex(startHr));
        CoUninitialize();
        return;
    }
    SignalInit(1);
    note(std::string("ses: uygulama sesi yakalanıyor (process loopback, pid=") +
         std::to_string(rootPid_) + (exclude_ ? " ağacı HARİÇ bütün uygulamalar" : " ağacı") +
         ", 48 kHz float)" +
         (muteLocal_ ? " · bu bilgisayarda kısılacak" : " · yerel susturma kapalı"));

    double tripWindow = 0.0;
    int trips = 0;
    bool tripLogged = false;
    bool driftLogged = false;
    bool discontinuityLogged = false;
    bool captureErrLogged = false;
    int errStreak = 0;
    bool needReopen = false;
    double nextReopen = 0.0;
    int reopenFails = 0;
    size_t fadeInDone = 0;      // başlangıçta ve tutma/eşik/yeniden açma sonrası 3 ms'lik yükselme
    Dither dither;
    std::vector<float> pend;
    pend.reserve(kMaxPend * 2 + 4096);
    // Sleep(2) varsayılan zamanlayıcı çözünürlüğüyle (~15,6 ms) gerçekte 15 ms'de bir uyanır:
    // 5 ms'lik paketler o zaman 3'lü demetler hâlinde yola çıkar ve alıcı onları "geç" sayar.
    // Windows 11 timeBeginPeriod'u süreç penceresi görünmezken garanti etmiyor: tur bekleyişi
    // yüksek çözünürlüklü zamanlayıcıyla yapılır, Sleep yalnız yedek.
    timeBeginPeriod(1);
    const std::unique_ptr<void, decltype(&CloseHandle)> turnTimer(
        CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                               TIMER_ALL_ACCESS),
        &CloseHandle);

    const auto captureFailed = [&](HRESULT h) {
        ++errStreak;
        const bool fatal = h == AUDCLNT_E_DEVICE_INVALIDATED || h == AUDCLNT_E_SERVICE_NOT_RUNNING;
        if (!fatal && errStreak < 5) return;
        if (!captureErrLogged) {
            captureErrLogged = true;
            note("ses: yakalama hatası hr=" + Hex(h) + ", istemci yeniden açılıyor");
        }
        needReopen = true;
        nextReopen = 0.0;
        errStreak = 0;
    };

    while (!stop_.load()) {
        const double now = QpcSeconds();
        // 1) Hata ya da varsayılan aygıt değişimi: istemci yeniden açılır.
        if (sh->reopen.exchange(false) && !needReopen) {
            note("ses: varsayılan çıkış aygıtı değişti, istemci yeniden açılıyor");
            needReopen = true;
            nextReopen = 0.0;
        }
        if (needReopen && now >= nextReopen) {
            closeCapture();
            const HRESULT rh = openCapture();
            if (SUCCEEDED(rh)) {
                needReopen = false;
                reopenFails = 0;
                errStreak = 0;
                pend.clear();
                fadeInDone = 0;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    ++snap_.reopens;
                    lostCapture_ = false;
                    UpdateProblemLocked();
                }
                note("ses: yakalama yeniden açıldı");
            } else {
                ++reopenFails;
                nextReopen = now + 1.0;
                if (reopenFails == 1 || reopenFails % 30 == 0)
                    note("ses: yakalama yeniden açılamadı hr=" + Hex(rh) + " (deneme " +
                         std::to_string(reopenFails) + ")");
                if (reopenFails >= 3) {
                    std::lock_guard<std::mutex> lk(mu_);
                    lostCapture_ = true;
                    UpdateProblemLocked();
                }
            }
        }

        // 2) Yeni örnekleri kuyruğa al (biçim zaten 48 kHz stereo float).
        UINT32 avail = 0;
        HRESULT ch = cap ? cap->GetNextPacketSize(&avail) : E_FAIL;
        if (cap && FAILED(ch)) captureFailed(ch);
        if (cap && SUCCEEDED(ch)) {
            if (avail == 0) errStreak = 0;
            while (avail > 0 && !stop_.load()) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                ch = cap->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
                if (FAILED(ch)) {
                    captureFailed(ch);
                    break;
                }
                errStreak = 0;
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
                const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || !data;
                const bool ducking = sh->ducking.load();
                const bool held = QpcSeconds() < sh->hold.load();
                const float* src = silent ? nullptr : reinterpret_cast<const float*>(data);
                const float gain = ducking ? 1.f / kDuck : 1.f;
                // Paketin baştan kaç çerçevesi güvenilir. Tutma sürerken (düzey değişimi, yeni
                // oturum) yalnız ilk 3 ms ve yalnız makul görünüyorsa rampayla kapanır; kısılmamış
                // ses karışmışsa (1/kDuck onu 100 dB büyütür) örnek eşikte durur.
                size_t valid = frames;
                bool tripped = false;
                if (src && held) {
                    const size_t k = std::min<size_t>(frames, kRamp);
                    float pk = 0.f;
                    for (size_t i = 0; i < k * kChannels; ++i)
                        pk = std::max(pk, std::fabs(src[i] * gain));
                    valid = (pk <= kGuard) ? k : 0;
                } else if (src && ducking) {
                    for (size_t f = 0; f < frames; ++f) {
                        const float pk = std::max(std::fabs(src[f * 2] * gain),
                                                  std::fabs(src[f * 2 + 1] * gain));
                        if (!(pk <= kGuard)) {
                            valid = f;
                            tripped = true;
                            break;
                        }
                    }
                }
                const bool fadeOut = held || tripped;
                pend.resize(base + static_cast<size_t>(frames) * kChannels, 0.f);
                if (src) {
                    for (size_t f = 0; f < valid; ++f) {
                        float w = gain;
                        if (fadeOut)
                            w *= std::min(1.f, static_cast<float>(valid - f) / static_cast<float>(kRamp));
                        const size_t pos = fadeInDone + f;
                        if (pos < kRamp) w *= static_cast<float>(pos + 1) / static_cast<float>(kRamp);
                        pend[base + f * 2] = src[f * 2] * w;
                        pend[base + f * 2 + 1] = src[f * 2 + 1] * w;
                    }
                }
                fadeInDone = fadeOut ? 0 : std::min(kRamp, fadeInDone + frames);
                if (tripped) {
                    // Kısılmamış ses karışmış (yeni oturum, başka uç nokta, rampa):
                    // 100 dB büyütülmüş hâli TV'ye gitmez; tarayıcı hemen uyandırılır.
                    sh->born.store(true);
                    sh->Poke();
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
                    if (trips >= 5 && t - sh->lastChange.load() > 1.0) {
                        sh->ducking.store(false);
                        sh->Hold(t + kHoldSec);
                        sh->Poke();
                        note("ses: yerel kısma tutmadı (kısılamayan ses kaynağı); ses bu "
                             "bilgisayarda da çalacak");
                    }
                }
                cap->ReleaseBuffer(frames);
                ch = cap->GetNextPacketSize(&avail);
                if (FAILED(ch)) {
                    captureFailed(ch);
                    break;
                }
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

        // 3) Her turda bir 5 ms'lik blok gönderilir. Döngü "ne kadar veri birikmişse o kadar"
        // gönderirse paketler demet hâlinde yola çıkar; alıcı geç kalan paketleri gizlemeye
        // başlar ve ses boğuk/çatlak duyulur (ölçüldü: titreşim payı 60 ms tavan, gizlenen
        // paket 113). Tur uzarsa (zamanlayıcı adımı, gecikmiş uyanma) tek blok üretime
        // yetişemez: kuyruk taşar, örnekler atılır, ses saati her taşmada yeniden çapalanır.
        // Bu yüzden birikme kCatchUp'ı aşınca fazlası aynı turda gönderilir (ölçüldü
        // 05.12.2026, turlar 15 ms'ye zorlanarak: tek blokla 63 blk/s ve 30 sn'de 626 yeniden
        // çapalama, bu yolla 200 blk/s, atılan örnek 0).
        for (int sent = 0; pend.size() >= kBlock * kChannels && !stop_.load() &&
                           (sent == 0 || pend.size() > kCatchUp * kChannels);
             ++sent) {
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
        LARGE_INTEGER due {};
        due.QuadPart = -20000;   // 2 ms, göreli, 100 ns birim
        if (turnTimer && SetWaitableTimer(turnTimer.get(), &due, 0, nullptr, nullptr, FALSE))
            WaitForSingleObject(turnTimer.get(), INFINITE);
        else
            Sleep(2);
    }

    timeEndPeriod(1);
    teardown();
    {
        std::lock_guard<std::mutex> lk(mu_);
        snap_.running = false;
        snap_.sessions = 0;
        snap_.mutedSessions = 0;
        lostCapture_ = false;
        mixerMuted_ = false;
        UpdateProblemLocked();
    }
    CoUninitialize();
    note("ses: yakalayıcı kapatıldı");
}

}  // namespace atvm
