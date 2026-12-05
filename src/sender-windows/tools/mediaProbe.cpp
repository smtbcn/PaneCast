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
    for (int i = 1; i < argc; ++i) {
        if (_stricmp(argv[i], "--fps") == 0 && i + 1 < argc) fps = atoi(argv[++i]);
        else if (_stricmp(argv[i], "--width") == 0 && i + 1 < argc) width = atoi(argv[++i]);
        else if (_stricmp(argv[i], "--height") == 0 && i + 1 < argc) height = atoi(argv[++i]);
        else if (_stricmp(argv[i], "--bitrate") == 0 && i + 1 < argc) bitrate = atoll(argv[++i]);
        else if (_stricmp(argv[i], "--idr-every") == 0 && i + 1 < argc) idrEvery = atoi(argv[++i]);
        else if (_stricmp(argv[i], "--codec") == 0 && i + 1 < argc) codec = atoi(argv[++i]);
        else if (_stricmp(argv[i], "--host") == 0 && i + 1 < argc) host = argv[++i];
        else if (_stricmp(argv[i], "--port") == 0 && i + 1 < argc) port = atoi(argv[++i]);
        else if (argv[i][0] != '-') frames = atoi(argv[i]);
    }
    if (fps < 1) fps = 60;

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
