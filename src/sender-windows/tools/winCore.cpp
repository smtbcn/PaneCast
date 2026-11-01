// PaneCast — Windows yayıncısı: çekirdek teşhis aracı (görev #7).
//
// Arayüz gelene kadar her katman tek başına ölçülebilsin:
//   id             kalıcı kimliği basar; eski düz dosyalar taşındıysa taşıma notunu da yazar
//   keys           DPAPI deposundaki eşleşmeleri listeler (adres + ad + parmak izi)
//   presence [sn]  UDP 7611'e `find` YAYINLAR, alıcı yanıtlarını basar (paired/slot dahil)
//   probe <ip> [sn] aynı gövdeyi tek adrese gönderir — yayın yolunu tek adres yolundan ayırır
//   list-windows   yayınlanabilir pencereler (hwnd, başlık, süreç adı) — kullanıcı seçimi
//   reg [sn]       `_atvm-sender._tcp` kaydını yayımlar, süre boyunca elde tutar (TV listesi)
//   regtest        örnek kurmanın varyantlarını dolaşır, her birinde GetLastError basar
//   serve [sn]     TCP 7610 dinleyici + mDNS kayıt birlikte: TV seçerse hello→proof→ready→
//                  resume zincirini ölçer; --window N verilirse aynı resume yayını başlatır
//                  (WGC + donanım H.264 + RTP zinciri Mac MirrorEngine akışıyla aynı)
//
// Etiketler ASCII, değerler UTF-8: konsol kod sayfası burada UTF-8'e çekiliyor.
#include "../src/SenderServer.h"   // önce gelir: winsock2 → windows sırası burada korunur
#include "../src/Capture.h"
#include "../src/Discover.h"
#include "../src/Host.h"
#include "../src/H264Encoder.h"
#include "../src/KeyStore.h"
#include "../src/MirrorSession.h"
#include "../src/Net.h"
#include "../src/Pairing.h"
#include "../src/Presence.h"
#include "../src/Text.h"

#include <windows.h>
#include <dwmapi.h>
#include <d3d11.h>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dwmapi.lib")

#include <cstdio>
#include <cstdlib>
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

/// Yayınlanabilir pencereler: görünür, araç rozetli olmayan, örtülü (UWP gizli)
/// ve başlıksız olanları ele; süreç adı kullanıcı için eklenir.
struct WinItem {
    HWND hwnd;
    std::string title;
    std::string process;
};

BOOL CALLBACK CollectWindow(HWND h, LPARAM lp) {
    auto* out = reinterpret_cast<std::vector<WinItem>*>(lp);
    if (!IsWindowVisible(h)) return TRUE;
    if (GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) return TRUE;
    int cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
        cloaked != 0) return TRUE;
    WCHAR title[256] = {};
    if (GetWindowTextW(h, title, 256) < 1) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    std::string pname;
    HANDLE pr = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (pr) {
        WCHAR buf[MAX_PATH] = {};
        DWORD len = MAX_PATH;
        if (QueryFullProcessImageNameW(pr, 0, buf, &len)) pname = Narrow(buf);
        CloseHandle(pr);
    }
    out->push_back({h, Narrow(title), pname});
    return TRUE;
}

int ListWindows() {
    std::vector<WinItem> wins;
    EnumWindows(&CollectWindow, reinterpret_cast<LPARAM>(&wins));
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

ID3D11Device* OpenD3DCaptureDevice(const std::function<void(const std::string&)>& log) {
    const D3D_FEATURE_LEVEL want[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                       D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    ID3D11Device* dev = nullptr;
    const HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                         D3D11_CREATE_DEVICE_VIDEO_SUPPORT, want, 4,
                                         D3D11_SDK_VERSION, &dev, nullptr, nullptr);
    if (FAILED(hr) || !dev) {
        log("D3D11 aygıtı açılamadı hr=" + [&] {
            char b[32];
            snprintf(b, sizeof(b), "0x%08X", static_cast<unsigned>(hr));
            return std::string(b);
        }());
        return nullptr;
    }
    return dev;
}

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
            st.dev = OpenD3DCaptureDevice(st.log);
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
        if (!ok) st.mirror.Stop();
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
        printf("usage: winCore <id|keys|presence|probe|list-windows|reg|regtest|serve> [args]\n");
        printf("       winCore serve [seconds] [--window hwnd] [--source window|synthetic] [--fps n] [--bitrate bps]\n");
        return 2;
    }
    const std::string cmd = argv[1];

    if (cmd == "regtest") return RegisterProbe("ATVM-" + HostName());
    if (cmd == "list-windows") return ListWindows();

    const std::string note = KeyStore::Prepare();
    if (!note.empty()) printf("MIGRATED=%s\n", note.c_str());

    if (cmd == "id") {
        const std::string id = KeyStore::DeviceId();
        printf("NAME=%s\n", HostName().c_str());
        printf("DEVICE_ID=%s len=%zu\n", id.c_str(), id.size());
        return id.size() == 16 ? 0 : 1;
    }

    if (cmd == "keys") {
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
