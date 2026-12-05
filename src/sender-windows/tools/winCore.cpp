// PaneCast — Windows yayıncısı: çekirdek teşhis aracı (görev #7).
//
// Arayüz gelene kadar her katman tek başına ölçülebilsin:
//   id             kalıcı kimliği basar; eski düz dosyalar taşındıysa taşıma notunu da yazar
//   keys           DPAPI deposundaki eşleşmeleri listeler (adres + ad + parmak izi)
//   presence [sn]  UDP 7611'e `find` YAYINLAR, alıcı yanıtlarını basar (paired/slot dahil)
//   probe <ip> [sn] aynı gövdeyi tek adrese gönderir — yayın yolunu tek adres yolundan ayırır
//   presence-grace <tur> <k>  her k. turda yoklamayı ulaşılamaz bir adrese yönlendirir (kaçan
//                  yanıt benzetimi) ve PresenceBook'un TV'yi kaç tur taşıdığını basar
//   list-windows   yayınlanabilir pencereler (hwnd, başlık, süreç adı) — kullanıcı seçimi
//   reg [sn]       `_atvm-sender._tcp` kaydını yayımlar, süre boyunca elde tutar (TV listesi)
//   regtest        örnek kurmanın varyantlarını dolaşır, her birinde GetLastError basar
//   serve [sn]     TCP 7610 dinleyici + mDNS kayıt birlikte: TV seçerse hello→proof→ready→
//                  resume zincirini ölçer; --window N verilirse aynı resume yayını başlatır
//                  (WGC + donanım H.264 + RTP zinciri Mac MirrorEngine akışıyla aynı)
//
// Etiketler ASCII, değerler UTF-8: konsol kod sayfası burada UTF-8'e çekiliyor.
#include "../src/SenderServer.h"   // önce gelir: winsock2 → windows sırası burada korunur
#include "../src/AppAudioTap.h"
#include "../src/Capture.h"
#include "../src/Discover.h"
#include "../src/Host.h"
#include "../src/H264Encoder.h"
#include "../src/KeyStore.h"
#include "../src/MirrorSession.h"
#include "../src/ModemLoad.h"
#include "../src/Net.h"
#include "../src/Pairing.h"
#include "../src/Presence.h"
#include "../src/Text.h"
#include "../src/VirtualDisplay.h"
#include "../src/WindowList.h"

#include <mmsystem.h>
#include <windows.h>
#include <dwmapi.h>
#include <d3d11.h>
#include <winrt/base.h>
#include <winrt/Windows.Graphics.Capture.h>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dwmapi.lib")

#include <chrono>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

using namespace atvm;

namespace {

struct ProbeCtx {
    HANDLE ev;
    LONG status;
};

VOID WINAPI ProbeCallback(DWORD status, PVOID ctx, PDNS_SERVICE_INSTANCE) {
    auto* c = static_cast<ProbeCtx*>(ctx);
    InterlockedExchange(&c->status, static_cast<LONG>(status));
    SetEvent(c->ev);
}

/// Örnek kurma varyantlarını dolaşır: hangisinin NULL döndüğünü ve GetLastError değerini
/// yan yana basar. Böylece "başarısız" tek bir sayıya değil, ölçülen bir karşılaştırmaya dayanır.
int RegisterProbe(const std::string& instance) {
    EnsureWinsock();
    const std::string lan = PrimaryLanAddress();
    IP4_ADDRESS ip4 = 0;
    if (!lan.empty()) {
        in_addr a = {};
        if (InetPtonA(AF_INET, lan.c_str(), &a) == 1) ip4 = a.S_un.S_addr;
    }
    printf("LAN=%s\n", lan.empty() ? "?" : lan.c_str());

    const std::wstring host = Wide(HostName() + ".local");
    const std::wstring svc = Wide(instance + "._atvm-sender._tcp.local");
    const std::wstring svcNoLocal = Wide(instance + "._atvm-sender._tcp");
    const std::wstring control = Wide("probe._http._tcp.local");

    struct Variant {
        const char* label;
        PCWSTR service;
        PCWSTR hostName;
        bool withIp;
    };
    const Variant variants[] = {
        {"A ad=local host=NULL ip=var",  svc.c_str(),       nullptr,      true},
        {"B ad=local host=var ip=var",   svc.c_str(),       host.c_str(), true},
        {"C ad=local host=var ip=NULL",  svc.c_str(),       host.c_str(), false},
        {"D ad=yalin host=var ip=var",   svcNoLocal.c_str(), host.c_str(), true},
        {"E denetim _http host=var",     control.c_str(),   host.c_str(), true},
    };

    PDNS_SERVICE_INSTANCE good = nullptr;
    std::string goodLabel;
    for (const auto& v : variants) {
        SetLastError(ERROR_SUCCESS);
        PDNS_SERVICE_INSTANCE ins = DnsServiceConstructInstance(
            v.service, v.hostName, v.withIp && ip4 != 0 ? &ip4 : nullptr, nullptr,
            htons(7610), 0, 0, 0, nullptr, nullptr);
        printf("VAR %s -> ins=%s err=%lu\n", v.label, ins ? "VAR" : "NULL", GetLastError());
        if (ins != nullptr && good == nullptr) { good = ins; goodLabel = v.label; }
        else if (ins != nullptr) DnsServiceFreeInstance(ins);
    }
    if (good == nullptr) { printf("SONUC=ornek_kurulamiyor\n"); return 1; }
    printf("SECILEN=%s\n", goodLabel.c_str());

    const HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ProbeCtx ctx = {done, static_cast<LONG>(DNS_REQUEST_PENDING)};
    DNS_SERVICE_REGISTER_REQUEST req = {};
    DNS_SERVICE_CANCEL cancel = {};
    req.Version = DNS_QUERY_REQUEST_VERSION1;
    req.InterfaceIndex = 0;
    req.pServiceInstance = good;
    req.pRegisterCompletionCallback = &ProbeCallback;
    req.pQueryContext = &ctx;
    req.hCredentials = nullptr;
    req.unicastEnabled = FALSE;
    const DWORD rc = DnsServiceRegister(&req, &cancel);
    printf("REG rc=%lu", rc);
    if (rc == DNS_REQUEST_PENDING) {
        WaitForSingleObject(done, 5000);
        printf(" beklenen_durum=%ld\n", ctx.status);
    } else {
        printf(" senkron\n");
        InterlockedExchange(&ctx.status, static_cast<LONG>(rc));
    }
    if (ctx.status == ERROR_SUCCESS) {
        printf("HOLDING=8s\n");
        Sleep(8000);
        ResetEvent(done);
        const DWORD dr = DnsServiceDeRegister(&req, &cancel);
        if (dr == DNS_REQUEST_PENDING) WaitForSingleObject(done, 2000);
        printf("DEREGISTER=%lu durum=%ld\n", dr, ctx.status);
    } else {
        DnsServiceRegisterCancel(&cancel);
    }
    DnsServiceFreeInstance(good);
    CloseHandle(done);
    return ctx.status == ERROR_SUCCESS ? 0 : 1;
}

int PrintTvs(const std::vector<TvReply>& tvs) {
    printf("TV_COUNT=%zu\n", tvs.size());
    for (const auto& t : tvs) {
        printf("TV name=%s ip=%s cport=%d mport=%d paired=%d slots=%lld key_here=%d\n",
               t.name.c_str(), t.host.c_str(), t.controlPort, t.mediaPort,
               t.paired ? 1 : 0, t.freeSlots, KeyStore::IsPaired(t.host) ? 1 : 0);
    }
    return tvs.empty() ? 1 : 0;
}

/// Yayınlanabilir pencereler: filtre WindowList.h'de (arayüzle aynı kopya — iki kopya
/// zamanla sapardı).
/// Kendi kendine yakalama deneyi: süreç görünür bir pencere açar, WGC ile onu yakalar ve
/// kare akışının NEDEN gelmediğini adıyla bildirir. Session 0'da (SSH) pencere listesi boş
/// olduğu için başka türlü ölçülemiyordu.
LRESULT CALLBACK CapSelfProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_TIMER) {
        InvalidateRect(h, nullptr, TRUE);
        return 0;
    }
    if (m == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT r;
        GetClientRect(h, &r);
        static int phase = 0;
        HBRUSH b = CreateSolidBrush(RGB((phase * 7) % 256, 90, 200 - (phase * 5) % 180));
        ++phase;
        FillRect(dc, &r, b);
        DeleteObject(b);
        EndPaint(h, &ps);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int CaptureSelfTest(double secs, bool otherWindow) {
    // SDK'da GraphicsCaptureAccessKind yalnız Borderless/Programmatic sunuyor ve GetStatus
    // yok (ölçüldü) — "izin reddedildi" hipotezi elendi. Bu deney kendi penceresini kurup
    // yakalıyor: sıfır kare ise sorun bizim WGC kurulumumuzda, kare varsa hedef pencerede.
    try {
        printf("SESSION_SUPPORTED=%d\n",
               winrt::Windows::Graphics::Capture::GraphicsCaptureSession::IsSupported() ? 1 : 0);
    } catch (winrt::hresult_error const& e) {
        printf("SESSION_SUPPORTED=0 hr=0x%08X\n", static_cast<unsigned>(e.code().value));
    }
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &CapSelfProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = L"PaneCastCapSelf";
    RegisterClassExW(&wc);
    HWND h = CreateWindowW(wc.lpszClassName, L"Pane Cast yakalama denemesi", WS_OVERLAPPEDWINDOW,
                           80, 80, 640, 400, nullptr, nullptr, wc.hInstance, nullptr);
    if (!h) { printf("WINDOW=0 err=%lu\n", GetLastError()); return 1; }
    ShowWindow(h, SW_SHOWNORMAL);
    SetTimer(h, 1, 16, nullptr);
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }

    ID3D11Device* dev = OpenVideoDevice([](const std::string& s) { printf("LOG %s\n", s.c_str()); });
    if (!dev) { printf("DEVICE=0\n"); return 1; }

    // `capother`: kendi penceremiz değil, oturumdaki EN BÜYÜK yabancı pencere. Ayrım için:
    // kendi penceremiz kare veriyor (ölçüldü 119/119), kullanıcı seçimi Chrome vermiyordu.
    HWND target = h;
    std::string targetName = "kendi-pencere";
    if (otherWindow) {
        long long best = -1;
        for (const WinItem& wi : ShareableWindows()) {
            RECT r {};
            GetWindowRect(wi.hwnd, &r);
            const long long area = 1LL * (r.right - r.left) * (r.bottom - r.top);
            if (area > best) { best = area; target = wi.hwnd; targetName = wi.title; }
        }
        if (target == h) { printf("OTHER=0 liste boş\n"); dev->Release(); return 1; }
    }
    printf("TARGET=%s hwnd=%llu\n", targetName.c_str(),
           static_cast<unsigned long long>(reinterpret_cast<ULONG_PTR>(target)));

    ScreenCapture cap;
    std::string err;
    const bool ok = cap.Start(target, dev, &err);
    printf("CAP_START=%d %s\n", ok ? 1 : 0, err.empty() ? "" : err.c_str());
    if (!ok) { dev->Release(); return 1; }

    const auto t0 = std::chrono::steady_clock::now();
    uint64_t lastSeq = 0;
    int got = 0, fails = 0;
    std::string firstFail;
    while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < secs) {
        CapturedFrame cf;
        std::string e;
        if (cap.Latest(&cf, &e) && cf.seq != lastSeq) {
            lastSeq = cf.seq;
            ++got;
        } else if (!e.empty()) {
            ++fails;
            if (firstFail.empty()) firstFail = e;
        }
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        Sleep(8);
    }
    printf("ARRIVED=%llu GOT=%d FAILS=%d\n", (unsigned long long)cap.framesArrived(), got, fails);
    printf("FIRST_FAIL=%s\n", firstFail.empty() ? "-" : firstFail.c_str());
    printf("CAP_ERR=%s\n", cap.lastError().empty() ? "-" : cap.lastError().c_str());
    cap.Stop();
    KillTimer(h, 1);
    DestroyWindow(h);
    dev->Release();
    return got > 0 ? 0 : 1;
}

/// Modem (UPnP IGD) yoklamasının tek tur ölçümü: arayüz olmadan da "modem yanıtlıyor mu,
/// hangi kapasiteyi bildiriyor" sorusunun cevabı. Salt-okunur Get* eylemleri.
int ModemProbe(double secs) {
    ModemLoad m;
    m.SetEnabled(true);
    const auto stop = std::chrono::steady_clock::now() + std::chrono::milliseconds(
                          static_cast<int>(secs * 1000));
    ModemLoad::Snapshot s;
    while (std::chrono::steady_clock::now() < stop) {
        s = m.snapshot();
        if (s.rounds >= 2) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    const char* st = s.state == ModemLoad::State::Ready ? "ready"
                 : s.state == ModemLoad::State::Searching ? "searching"
                 : s.state == ModemLoad::State::Unreachable ? "unreachable" : "off";
    printf("MODEM state=%s turlar=%d keşif=%d ssdp-kare=%d konum=%d", st, s.rounds,
           s.discoveryAttempts, s.ssdpDatagrams, s.ssdpLocations);
    if (s.hasCapacity)
        printf(" kapasite=↓%.1f↑%.1f tür=%s", s.capDownMbps, s.capUpMbps, s.accessType.c_str());
    if (s.hasRates)
        printf(" wan=↓%.2f↑%.2f", s.wanDownMbps, s.wanUpMbps);
    printf("\n");
    m.SetEnabled(false);
    return s.state == ModemLoad::State::Ready ? 0 : 1;
}

int ListWindows() {
    const std::vector<WinItem> wins = ShareableWindows();
    printf("WIN_COUNT=%zu\n", wins.size());
    for (const auto& w : wins) {
        printf("WINDOW hwnd=%llu title=\"%s\" process=%s\n",
               static_cast<unsigned long long>(reinterpret_cast<ULONG_PTR>(w.hwnd)),
               w.title.c_str(), w.process.c_str());
    }
    return wins.empty() ? 1 : 0;
}

/// RESUME → yayın hattı → AnnounceStart → TCP kontrol zinciri. Yanıt iş parçacığı
/// SenderServer'ın okuyucusudur; MirrorSession kendi hızlandırıcı iş parçacığını açar.
struct LiveState {
    ID3D11Device* dev = nullptr;
    MirrorSession mirror;
    HWND window = nullptr;
    int fps = 60;
    long long bitrate = 12000000;
    bool synthetic = false;
    std::function<void(const std::string&)> log;
};

/// Ortak D3D11 aygıt yardımcısı Capture.cpp'de (OpenVideoDevice): arayüzle aynı aygıt
/// kuralları, iki kopya sapmasın.

int ServeWindows(double secs, HWND hwnd, int fps, long long bitrate, bool synthetic) {
    LiveState st;
    st.window = hwnd;
    st.fps = fps;
    st.bitrate = bitrate;
    st.synthetic = synthetic;
    st.log = [](const std::string& s) { printf("LOG %s\n", s.c_str()); };
    SenderServer srv;
    srv.onLog = st.log;
    srv.onResume = [&srv, &st](const std::shared_ptr<TvSession>& s) {
        printf("RESUME tv=%s(%s) media=%s:%u source=%s\n", s->name().c_str(), s->host().c_str(),
               s->mediaHost().c_str(), s->mediaPort(), st.synthetic ? "synthetic" : "window");
        if (!st.synthetic && st.window == nullptr) {
            printf("yayın penceresi seçilmemiş: --window N kullan\n");
            s->Reject("cap_error: pencere seçilmedi");
            return;
        }
        if (st.dev == nullptr) {
            st.dev = OpenVideoDevice(st.log);
            if (st.dev == nullptr) {
                s->Reject("cap_error: D3D11 aygıtı yok");
                return;
            }
        }
        MirrorSettings m;
        m.hwnd = st.synthetic ? nullptr : st.window;
        m.synthetic = st.synthetic;
        m.mediaHost = s->mediaHost();
        m.mediaPort = s->mediaPort();
        m.fps = st.fps;
        m.bitrate = st.bitrate;
        m.onLog = st.log;
        std::string err;
        if (!st.mirror.Start(st.dev, m, &err)) {
            printf("START_FAILED %s\n", err.c_str());
            s->Reject("cap_error: " + err);
            return;
        }
        StartInfo si;
        si.width = st.mirror.profile().width;
        si.height = st.mirror.profile().height;
        si.fps = st.fps;
        si.bitrate = st.bitrate;
        si.ssrc = st.mirror.videoSsrc();   // 0 verilirse alıcı SSRC filtresini kapatır
        si.mediaPort = s->mediaPort();
        si.payloadType = RtpVideoSender::kVideoPayloadType;
        si.sync = true;
        si.videoRtpBase = st.mirror.videoRtpBase();
        si.audioPayloadType = -1;          // MVP: yalnız görüntü (alıcı bunu bilir)
        const bool ok = s->AnnounceStart(si);
        printf("ANNOUNCE=%d start=%s %dx%d base=%08x ssrc=%08x\n", ok ? 1 : 0,
               si.sync ? "sync" : "plain", si.width, si.height, si.videoRtpBase,
               static_cast<unsigned>(si.ssrc));
        if (ok) st.mirror.OpenMedia();
        else st.mirror.Stop();
    };
    srv.onIdrRequest = [&st](const std::string& h) {
        printf("IDR host=%s\n", h.c_str());
        st.mirror.RequestKeyframe();
    };
    srv.onTvStop = [&st](const std::string& h) {
        printf("TV_STOP host=%s\n", h.c_str());
        st.mirror.Stop();
    };
    const bool ok = srv.Start(7610, true);
    printf("LISTEN=%d PORT=%u ADVERTISED=%d ERROR=%s\n",
           srv.listening() ? 1 : 0, srv.port(), srv.advertised() ? 1 : 0,
           srv.lastError().empty() ? "-" : srv.lastError().c_str());
    if (!ok) return 1;
    printf("HOLDING=%.0fs\n", secs);
    Sleep(static_cast<DWORD>(secs * 1000));
    st.mirror.Stop();
    srv.Stop();
    printf("STOPPED listening=%d encoded=%d pkt=%u enc_p50=%.1fms enc_p95=%.1fms b=%zu\n",
           srv.listening() ? 1 : 0, st.mirror.encodedFrames(),
           (unsigned)st.mirror.rtpPacketsSent(), st.mirror.encodeP50Ms(),
           st.mirror.encodeP95Ms(), st.mirror.rtpBytesSent());
    if (st.dev) { st.dev->Release(); st.dev = nullptr; }
    return 0;
}

HWND ParseHwndArg(const char* arg, const std::function<void(const std::string&)>& log) {
    const unsigned long long v = strtoull(arg, nullptr, 0);
    const HWND h = reinterpret_cast<HWND>(static_cast<ULONG_PTR>(v));
    if (!IsWindow(h)) {
        log("pencere yok: hwnd=" + std::string(arg));
        return nullptr;
    }
    return h;
}

}  // namespace

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    setvbuf(stdout, nullptr, _IONBF, 0);      // uzak kabukta satır beklemesin: kayıt anı görünsün
    if (argc < 2) {
        printf("usage: winCore <id|keys|presence|probe|modem|list-windows|reg|regtest|serve> [args]\n");
        printf("       winCore display <status|on [seconds]|off> | install-display <inf> | uninstall-display\n");
        printf("       winCore serve [seconds] [--window hwnd] [--source window|synthetic] [--fps n] [--bitrate bps]\n");
        return 2;
    }
    const std::string cmd = argv[1];

    if (cmd == "regtest") return RegisterProbe("ATVM-" + HostName());
    // TV ekranı sanal monitörü (src/sender-windows/driver). `display` yönetici istemez;
    // install/uninstall kök aygıtı oluşturup kaldırdığı için yönetici PowerShell ister.
    if (cmd == "display") {
        const std::string sub = argc > 2 ? argv[2] : "status";
        const bool present = VirtualDisplay::DriverPresent();
        printf("SURUCU=%d\n", present ? 1 : 0);
        if (sub == "status") return present ? 0 : 1;
        VirtualDisplay vd;
        if (sub == "off") {
            const bool ok = vd.TurnOff();
            printf("KAPALI=%d hata=%lu\n", ok ? 1 : 0, ok ? 0ul : vd.LastError());
            return ok ? 0 : 1;
        }
        if (sub != "on") { printf("usage: winCore display <status|on [seconds]|off>\n"); return 2; }
        const int hold = argc > 3 ? atoi(argv[3]) : 30;
        const bool ok = vd.TurnOn();
        MONITORINFO mi = {};
        mi.cbSize = sizeof(mi);
        if (vd.Monitor()) GetMonitorInfoW(vd.Monitor(), &mi);
        printf("ACIK=%d ad=%ls klon=%d boyut=%ldx%ld konum=%ld,%ld hata=%lu\n", ok ? 1 : 0, vd.GdiName().c_str(),
               vd.Cloned() ? 1 : 0, mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
               mi.rcMonitor.left, mi.rcMonitor.top, ok ? 0ul : vd.LastError());
        if (!ok) {
            vd.TurnOff();
            return 1;
        }
        printf("BEKLE=%d sn (Ayarlar > Ekran'da gorunmeli)\n", hold);
        Sleep(static_cast<DWORD>(hold) * 1000);
        const bool off = vd.TurnOff();
        printf("KAPALI=%d hata=%lu\n", off ? 1 : 0, off ? 0ul : vd.LastError());
        return off ? 0 : 1;
    }
    if (cmd == "install-display") {
        if (argc < 3) { printf("usage: winCore install-display <PaneCastDisplay.inf>\n"); return 2; }
        wchar_t inf[MAX_PATH] = {};
        MultiByteToWideChar(CP_ACP, 0, argv[2], -1, inf, MAX_PATH);
        bool reboot = false;
        const DWORD e = VirtualDisplay::InstallDevice(inf, &reboot);
        printf("KURULUM=%s hata=%lu yeniden_baslat=%d\n", e == ERROR_SUCCESS ? "tamam" : "basarisiz", e,
               reboot ? 1 : 0);
        if (e == ERROR_ACCESS_DENIED) printf("Yonetici PowerShell'de calistirin.\n");
        return e == ERROR_SUCCESS ? 0 : 1;
    }
    if (cmd == "uninstall-display") {
        int n = 0;
        const DWORD e = VirtualDisplay::RemoveDevice(&n);
        printf("KALDIRILAN=%d hata=%lu\n", n, e);
        return e == ERROR_SUCCESS ? 0 : 1;
    }
    if (cmd == "list-windows") return ListWindows();
    if (cmd == "modem") return ModemProbe(argc > 2 ? atof(argv[2]) : 8.0);
    if (cmd == "audiosessions") {
        std::string e;
        const auto list = AppAudioTap::ProbeSessions(&e);
        printf("OTURUM_SAYISI=%zu%s\n", list.size(), e.empty() ? "" : (" hata=" + e).c_str());
        for (const auto& p : list) {
            char name[MAX_PATH] = "?";
            const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p.pid);
            if (h) {
                DWORD n = sizeof(name) - 1;
                QueryFullProcessImageNameA(h, 0, name, &n);
                CloseHandle(h);
            }
            printf("OTURUM pid=%u sistem=%d susturuldu=%d duzey=%.6g ad=%s\n", p.pid,
                   p.systemSounds ? 1 : 0, p.muted ? 1 : 0, p.volume,
                   strrchr(name, '\\') ? strrchr(name, '\\') + 1 : name);
        }
        return 0;
    }
    if (cmd == "playtone") {
        // Ölçüm kaynağı: bilinen bir WAV'ı bu süreçten çalar. Böylece susturmanın
        // yakalama verisini kesip kesmediği dışarıdan gelen seslere muhtaç olmadan
        // A/B edilabilir (Chrome'un o an çalmaması ölçümü anlamsız kılıyordu).
        const std::string path = argc > 2 ? argv[2] : "";
        const double secs = argc > 3 ? atof(argv[3]) : 20.0;
        std::ifstream in(path, std::ios::binary);
        if (!in) { printf("TON=açılmadı %s\n", path.c_str()); return 2; }
        std::vector<char> data((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        PlaySoundA(data.data(), nullptr,
                   SND_ASYNC | SND_MEMORY | SND_NODEFAULT);
        printf("TON_PID=%u bayt=%zu sn=%.0f\n", GetCurrentProcessId(), data.size(), secs);
        fflush(stdout);
        Sleep(static_cast<DWORD>(secs * 1000));
        PlaySoundA(nullptr, nullptr, 0);
        printf("TON=bitti\n");
        return 0;
    }
    if (cmd == "unmute") {
        // Testte ya da çöken koşumda bırakılmış kısma/susturmayı geri aç.
        std::string e;
        const int n = AppAudioTap::RestoreLocal(argc > 2 ? static_cast<DWORD>(atol(argv[2])) : 0,
                                                &e);
        printf("YEREL SES GERI ACILDI=%d%s\n", n, e.empty() ? "" : (" hata=" + e).c_str());
        return n < 0 ? 1 : 0;
    }
    if (cmd == "audiodump") {
        // Uygulama bazlı tap'in ÇIPLAK PCM'ini WAV'a yazar: TV'ye gerek olmadan örnek
        // düzeyinde süreksizlik (tık) ölçülebilir — Mac'in `audio-tap-test --wav` karşılığı.
        const long pid = argc > 2 ? atol(argv[2]) : 0;
        const double secs = argc > 3 ? atof(argv[3]) : 5.0;
        const std::string out = argc > 4 ? argv[4] : "audio-dump.wav";
        if (pid <= 0) { printf("kullanım: winCore audiodump <pid> <saniye> <yol>\n"); return 2; }
        std::mutex m;
        std::vector<int16_t> pcm;
        std::string logs, err;
        AppAudioTap tap;
        const bool muteIt = argc > 5 && std::string(argv[5]) == "mute";
        if (!tap.Start(static_cast<DWORD>(pid),
                       [&](const int16_t* p, size_t frames, double) {
                           std::lock_guard<std::mutex> lk(m);
                           pcm.insert(pcm.end(), p, p + frames * 2);
                       },
                       [&](const std::string& s) { logs += s + "\n"; }, &err, muteIt)) {
            printf("AUDIODUMP=hata %s\n", err.c_str());
            return 1;
        }
        Sleep(static_cast<DWORD>(secs * 1000));
        const auto stats = tap.snapshot();
        tap.Stop();
        const uint32_t bytes = static_cast<uint32_t>(pcm.size() * 2);
        auto w32 = [](FILE* f, uint32_t v) {
            fputc(v & 0xFF, f); fputc((v >> 8) & 0xFF, f);
            fputc((v >> 16) & 0xFF, f); fputc((v >> 24) & 0xFF, f);
        };
        auto w16 = [](FILE* f, uint16_t v) { fputc(v & 0xFF, f); fputc((v >> 8) & 0xFF, f); };
        FILE* f = nullptr;
        fopen_s(&f, out.c_str(), "wb");
        if (f) {
            fwrite("RIFF", 1, 4, f); w32(f, 36 + bytes); fwrite("WAVEfmt ", 1, 8, f);
            w32(f, 16); w16(f, 1); w16(f, 2); w32(f, 48000); w32(f, 48000 * 4);
            w16(f, 4); w16(f, 16); fwrite("data", 1, 4, f); w32(f, bytes);
            fwrite(pcm.data(), 2, pcm.size(), f);
            fclose(f);
        }
        // Alıcının tık sayacıyla AYNI formül: |x[n]-x[n-1]| > max(2·iç ort., 2000).
        long long jump = 0, peak = 0;
        double inner = 0.0;
        for (size_t i = 2; i < pcm.size(); ++i) {
            const long long d = llabs(static_cast<long long>(pcm[i]) - pcm[i - 2]);
            inner = inner * 0.999 + static_cast<double>(d) * 0.001;
            if (d > std::max<long long>(static_cast<long long>(2 * inner), 2000)) ++jump;
            peak = std::max(peak, llabs(static_cast<long long>(pcm[i])));
        }
        printf("AUDIODUMP=ok çerçeve=%zu tepe=%lld tik=%lld tik/sn=%.2f koruma=%lld "
               "yenidenAçma=%d sorun=%d yol=%s\n",
               pcm.size() / 2, peak, jump, jump / secs, stats.guardDrops, stats.reopens,
               static_cast<int>(stats.problem), out.c_str());
        printf("%s", logs.c_str());
        return 0;
    }
    if (cmd == "capself") return CaptureSelfTest(argc > 2 ? atof(argv[2]) : 2.0, false);
    if (cmd == "capother") return CaptureSelfTest(argc > 2 ? atof(argv[2]) : 2.0, true);

    const std::string note = KeyStore::Prepare();
    if (!note.empty()) printf("MIGRATED=%s\n", note.c_str());

    if (cmd == "id") {
        const std::string id = KeyStore::DeviceId();
        printf("NAME=%s\n", HostName().c_str());
        printf("DEVICE_ID=%s len=%zu\n", id.c_str(), id.size());
        return id.size() == 16 ? 0 : 1;
    }

    if (cmd == "keys") {
        // `keys drop <adres>`: eşleştirme akışını yeniden deneyebilmek için yerel anahtarı
        // siler (A1/A3 testlerinin çıkış noktası; TV kendi ucundaki kaydı korur).
        if (argc > 2 && std::string(argv[2]) == "drop") {
            const std::string host = argc > 3 ? argv[3] : "";
            if (host.empty()) { printf("kullanım: winCore keys drop <adres>\n"); return 2; }
            KeyStore::Remove(host);
            KeyStore::DropName(host);
            printf("SILINDI=%s\n", host.c_str());
            return 0;
        }
        const auto hosts = KeyStore::PairedHosts();
        const auto names = KeyStore::Names();
        printf("COUNT=%zu\n", hosts.size());
        for (const auto& h : hosts) {
            Bytes key;
            const std::string fp = KeyStore::KeyFor(h, key) ? Fingerprint(key) : std::string("?");
            const auto n = names.find(h);
            printf("HOST=%s NAME=%s FINGERPRINT=%s\n", h.c_str(),
                   n == names.end() ? "-" : n->second.c_str(), fp.c_str());
        }
        return 0;
    }

    if (cmd == "presence" || cmd == "probe") {
        const bool unicast = cmd == "probe";
        const std::string target = unicast ? (argc > 2 ? argv[2] : "") : "";
        if (unicast && target.empty()) { printf("usage: winCore probe <ip> [seconds]\n"); return 2; }
        const char* secArg = unicast ? (argc > 3 ? argv[3] : nullptr) : (argc > 2 ? argv[2] : nullptr);
        const double secs = secArg ? atof(secArg) : 1.5;
        const std::string id = KeyStore::DeviceId();
        printf("LOCAL name=%s id=%s\n", HostName().c_str(), id.c_str());
        if (unicast) {
            const std::string src = SourceToward(target);
            printf("TARGET=%s SRC=%s\n", target.c_str(), src.empty() ? "?" : src.c_str());
        }
        return PrintTvs(QueryPresence(HostName(), id, secs, target));
    }

    if (cmd == "presence-grace") {
        const int rounds = argc > 2 ? atoi(argv[2]) : 20;
        const int every = argc > 3 ? atoi(argv[3]) : 5;
        const std::string id = KeyStore::DeviceId();
        PresenceBook book;
        for (int i = 1; i <= rounds; ++i) {
            const bool miss = every > 0 && i % every == 0;
            // 192.0.2.250 (RFC 5737) yanıt vermez: gerçek ağ yolundan "kaçan yanıt" üretir.
            const auto fresh = QueryPresence(HostName(), id, 1.0, miss ? "192.0.2.250" : "");
            const auto list = book.Update(fresh, [](const std::string& n) { printf("NOTE %s\n", n.c_str()); });
            printf("ROUND=%d MISS=%d FRESH=%zu LIST=%zu\n", i, miss ? 1 : 0, fresh.size(), list.size());
        }
        return 0;
    }

    if (cmd == "reg") {
        const double secs = argc > 2 ? atof(argv[2]) : 20.0;
        const std::string instance = "ATVM-" + HostName();
        SenderRegistrar reg;
        const bool ok = reg.Publish(instance, 7610);
        printf("INSTANCE=%s PORT=7610 ADDR=%s OK=%d\n", instance.c_str(),
               reg.address().empty() ? "?" : reg.address().c_str(), ok ? 1 : 0);
        if (!ok) { printf("FAIL=%s\n", reg.lastError().c_str()); return 1; }
        printf("HOLDING=%.0fs\n", secs);
        Sleep(static_cast<DWORD>(secs * 1000));
        reg.Stop();
        printf("STOPPED=1 active=%d\n", reg.active() ? 1 : 0);
        return 0;
    }

    if (cmd == "serve") {
        const double secs = argc > 2 ? atof(argv[2]) : 20.0;
        HWND hwnd = nullptr;
        int fps = 60;
        long long bitrate = 12000000;
        bool synthetic = false;
        for (int i = 2; i < argc; ++i) {
            if (_stricmp(argv[i], "--window") == 0 && i + 1 < argc) {
                hwnd = ParseHwndArg(argv[++i], [](const std::string& s) { printf("LOG %s\n", s.c_str()); });
            } else if (_stricmp(argv[i], "--source") == 0 && i + 1 < argc) {
                const std::string kind = argv[++i];
                synthetic = _stricmp(kind.c_str(), "synthetic") == 0;
                if (!synthetic && _stricmp(kind.c_str(), "window") != 0) {
                    printf("FAIL=bilinmeyen kaynak: %s (window|synthetic)\n", kind.c_str());
                    return 2;
                }
            } else if (_stricmp(argv[i], "--fps") == 0 && i + 1 < argc) {
                fps = atoi(argv[++i]);
            } else if (_stricmp(argv[i], "--bitrate") == 0 && i + 1 < argc) {
                bitrate = atoll(argv[++i]);
            }
        }
        return ServeWindows(secs, hwnd, fps, bitrate, synthetic);
    }

    printf("FAIL=unknown_command %s\n", cmd.c_str());
    return 2;
}
