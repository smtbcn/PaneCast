// PaneCast — Windows yayıncısı: yayın orkestrasyonu uygulaması.
#include "MirrorSession.h"

#include <d3d11.h>

#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <memory>
#include <random>
#include <thread>

#include <dwmapi.h>

#include "Net.h"

namespace atvm {

namespace {

// Yayın boyutu pencereden türetilir (kullanıcıya çözünürlük sorulmaz): kutuya oranı
// bozmadan sığan en büyük boyut (Mac VideoGeometry.encodeSize birebir profili).
// Pencere yoksa (sentetik kaynak) kutu boyutu kaynak sayılır.
EncodeProfile ProfileForWindow(HWND hwnd, const MirrorSettings& s) {
    int pw = s.boxWidth;
    int ph = s.boxHeight;
    if (hwnd) {
        RECT r = {};
        HRESULT h = DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r));
        if (FAILED(h) || (r.right - r.left) < 1 || (r.bottom - r.top) < 1) {
            GetWindowRect(hwnd, &r);
        }
        pw = r.right - r.left;
        ph = r.bottom - r.top;
    }
    const Size sz = VideoGeometry::EncodeSize(pw, ph, s.boxWidth, s.boxHeight);
    EncodeProfile p;
    p.width = sz.width;
    p.height = sz.height;
    p.fps = s.fps;
    p.bitrate = s.bitrate;
    return p;
}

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

// WGC `SystemRelativeTime` ile aynı ölçek: QPC, 100 ns birimine çevrilmiş.
int64_t NowQpc100ns() {
    static const int64_t f = [] {
        LARGE_INTEGER q { 0 };
        QueryPerformanceFrequency(&q);
        return static_cast<int64_t>(q.QuadPart);
    }();
    const int64_t c = NowQpc().QuadPart;
    return (c / f) * 10000000LL + (c % f) * 10000000LL / f;
}

}  // namespace

MirrorSession::~MirrorSession() {
    Stop();
}

void MirrorSession::OpenSocket(std::string* err) {
    EnsureWinsock();
    sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock_ == INVALID_SOCKET) {
        if (err) *err = "UDP soket açılamadı";
        return;
    }
    // Çekirdek gönderim tamponu 64 KB: pacer paketleri hız kovasıyla yaydığı için tampon
    // normalde boş kalır. Ağ arayüzü geride kalırsa engelleyen send() çağıran iş parçacığını
    // bekletir ve birikim pacer kuyruğunda kalır (taşma kuralı orada uygulanır). Ses aynı
    // soketten gittiği için derin tampon sesi videonun arkasında bekletirdi.
    int buf = 64 * 1024;
    setsockopt(sock_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<char*>(&buf), sizeof(buf));
    sockaddr_in dst = {};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(settings_.mediaPort);
    if (InetPtonA(AF_INET, settings_.mediaHost.c_str(), &dst.sin_addr) != 1) {
        CloseSocket();
        if (err) *err = "medya hedefi çözülemedi: " + settings_.mediaHost;
        return;
    }
    // connect ile arayüz sabitlenir; kalan paket NO sutunlu olarak yazılır.
    if (connect(sock_, reinterpret_cast<sockaddr*>(&dst), sizeof(dst)) != 0) {
        CloseSocket();
        if (err) *err = "UDP bağlanamadı";
    }
}

void MirrorSession::CloseSocket() {
    if (sock_ != INVALID_SOCKET) {
        closesocket(sock_);
        sock_ = INVALID_SOCKET;
    }
}

void MirrorSession::OnEncodedAccessUnit(const uint8_t* au, size_t len, int frameIndex, bool key) {
    (void)key;
    if (!mediaOpen_.load() || !sender_) return;
    // Damga pace döngüsünde kodlamadan önce yazıldı (yakalama anı, ızgaraya oturtulmuş).
    const double stamp =
        frameStamp_[static_cast<unsigned>(frameIndex) % kFrameRing].load(std::memory_order_relaxed);
    const size_t sent = sender_->SendAnnexB(au, len, stamp > 0 ? stamp : HostSeconds());
    if (sent > 0) {
        rtpPackets_ = sender_->packetsSent();
        rtpBytes_ = sender_->bytesSent();
    }
}

bool MirrorSession::Start(ID3D11Device* dev, const MirrorSettings& settings, std::string* err) {
    std::lock_guard<std::mutex> lk(lifeMu_);
    if (running_.load() || pace_.joinable()) {
        if (err) *err = "yayın zaten sürüyor";
        return false;
    }
    settings_ = settings;
    dev_ = dev;
    profile_ = ProfileForWindow(settings_.hwnd, settings_);
    epoch_ = SessionEpoch::Now(HostSeconds());
    error_.clear();
    selfStopped_.store(false);
    mediaOpen_.store(false);
    audioPackets_.store(0);

    OpenSocket(err);
    if (sock_ == INVALID_SOCKET) return false;   // OpenSocket hata açıklamasını yazdı
    std::random_device rd;
    const uint32_t r = rd();
    ssrc_ = r == 0 ? 1u : r;   // 0 yasak: alıcı ssrc=0'ı "test modu" sayıp ilk pakete kilitlenir
    keyframeWanted_.store(false);
    auto media = std::make_unique<MediaUdpSender>(
        sock_, ssrc_, profile_.bitrate, [this](int packets, int aus) {
            // Kodlayıcının çıkış iş parçacığındayız: IDR'yi bir sonraki tikte yakalama
            // döngüsü ister (kodlayıcıya kendi geri çağrısının içinden dokunulmaz).
            keyframeWanted_.store(true);
            if (settings_.onLog) {
                settings_.onLog("pacer kuyruğu taştı: " + std::to_string(aus) + " kare / " +
                                std::to_string(packets) + " paket atıldı → IDR istendi");
            }
        });
    if (media->dropPercent() > 0 && settings_.onLog) {
        char b[96];
        snprintf(b, sizeof(b), "SINAMA: ATVM_DROP_VIDEO_PCT=%g — ilk iletimdeki video paketleri düşürülüyor",
                 media->dropPercent());
        settings_.onLog(b);
    }
    if (media->pacerTimerError() != 0 && settings_.onLog) {
        settings_.onLog("pacer: yüksek çözünürlüklü zamanlayıcı açılamadı (hata " +
                        std::to_string(media->pacerTimerError()) + ") — sleep_for ile bekleniyor");
    }
    sender_ = std::make_unique<RtpVideoSender>(*media, ssrc_, RtpVideoSender::kVideoPayloadType,
                                               epoch_);
    {
        std::lock_guard<std::mutex> mk(mediaMu_);
        media_ = std::move(media);
    }

    // Kodlayıcının kendi tanısı (ProcessOutput hr'sı vb.) arayüz günlüğüne düşsün:
    // GUI'de `produced=0` ama `evHave=1` görüldü — hata kodu olmadan neden olduğu bulunamıyordu.
    encoder_.SetLog(settings_.onLog);
    std::string stepErr;
    auto onOut = [this](const uint8_t* au, size_t len, int idx, bool key) {
        OnEncodedAccessUnit(au, len, idx, key);
    };
    bool ok = encoder_.Open(dev, profile_, std::move(onOut), &stepErr, settings_.codecCandidate);
    if (!ok) {
        stepErr = "kodlayıcı açılmadı: " + stepErr;
    } else {
        ok = settings_.synthetic
                 ? capture_.StartSynthetic(profile_.width, profile_.height, dev, &stepErr)
                 : (settings_.hwnd != nullptr ? capture_.Start(settings_.hwnd, dev, &stepErr)
                                              : capture_.StartMonitor(settings_.hmon, dev, &stepErr));
        if (!ok) stepErr = "yakalama açılmadı: " + stepErr;
        else if (settings_.onLog && !capture_.cadenceNote().empty())
            settings_.onLog(capture_.cadenceNote());
    }
    if (!ok) {
        error_ = stepErr;
        if (settings_.onLog) settings_.onLog(stepErr);
        StopLocked();
        if (err) *err = stepErr;
        return false;
    }

    // Ses: yalnız yayındaki pencerenin süreç ağacının oturumları yakalanır (ADR-007).
    // Açılamazsa hata sessiz geçilmez: günlüğe yazılır, arayüz audioProblem() ile uyarır.
    audioPid_ = 0;
    audioProblem_.store(static_cast<int>(AppAudioTap::Problem::None));
    const bool allButSelf = settings_.audioAllButSelf && settings_.hwnd == nullptr;
    if (settings_.audio && (settings_.hwnd != nullptr || allButSelf)) {
        std::string why;
        audioPid_ = allButSelf ? GetCurrentProcessId() : AppAudioTap::TargetPid(settings_.hwnd, &why);
        if (audioPid_ == 0) {
            audioProblem_.store(static_cast<int>(AppAudioTap::Problem::Shell));
            if (settings_.onLog) settings_.onLog("ses kapalı: " + why);
        } else {
            uint32_t as = rd();
            if (as == ssrc_ || as == 0) as = rd() ^ 0x5EED0001u;
            audioSsrc_ = as;
            audioSender_ = std::make_unique<RtpAudioSender>(*media_, audioSsrc_, epoch_);
            audioSender_->SetLog(settings_.onLog);
            std::string aerr;
            if (!StartAudio(audioPid_, &aerr)) {
                if (settings_.onLog) settings_.onLog("ses yakalama açılamadı: " + aerr);
                audioProblem_.store(static_cast<int>(AppAudioTap::Problem::Unavailable));
                audioSender_.reset();
                audioSsrc_ = 0;
            }
        }
    }

    running_.store(true);
    pace_ = std::thread([this] { PaceLoop(); });
    if (settings_.onLog) {
        settings_.onLog("yayın hattı hazır: " + settings_.mediaHost + ":" +
                        std::to_string(settings_.mediaPort) + " @" +
                        std::to_string(profile_.width) + "x" + std::to_string(profile_.height));
    }
    return true;
}

bool MirrorSession::StartAudio(DWORD pid, std::string* err) {
    const bool ok = audio_.Start(
        pid,
        [this](const int16_t* pcm, size_t frames, double hostSeconds) {
            if (!mediaOpen_.load() || !audioSender_) return;
            audioSender_->SendPcm(pcm, frames, hostSeconds);
            audioPackets_.store(audioSender_->packetsSent());
        },
        settings_.onLog, err, settings_.muteLocalAudio,
        settings_.audioAllButSelf && settings_.hwnd == nullptr);
    audioOn_.store(ok);
    return ok;
}

void MirrorSession::OpenMedia() {
    mediaOpen_.store(true);
    RequestKeyframe();
}

void MirrorSession::PaceLoop() {
    // Döngü gövdesi sarmalanır: C++/WinRT hataları İSTİSNA atar ve iş parçacığında
    // yakalanmayan istisna terminate → abort → 0xc0000409 ile süreci düşürüyor
    // (ölçüldü 0.2.14: durdur→başlat döngülerinde çökme). Şimdi adıyla günlüğe yazılır
    // ve yayın kapanır; süreç ayakta kalır.
    // Kendiliğinden biten döngü (istisna ya da kapanan kaynak) selfStopped bırakır; iş
    // parçacığı yine de Stop'ta join edilir.
    try {
        PaceBody();
    } catch (const std::exception& e) {
        selfStopped_.store(true);
        if (settings_.onLog) settings_.onLog(std::string("yayın iş parçacığı istisnası: ") + e.what());
    } catch (...) {
        selfStopped_.store(true);
        if (settings_.onLog) settings_.onLog("yayın iş parçacığı istisnası: bilinmeyen");
    }
    if (selfStopped_.load()) running_.store(false);
}

void MirrorSession::PaceBody() {
    // Kare GELDİĞİ AN kodlanır. Eskiden 60 Hz tik en son kareyi çekiyordu: kaynak da 60 Hz
    // olunca iki saat birbirine kayıyor, aynı kare iki tik üst üste alınıp sonraki hiç
    // alınmıyordu (ölçüldü, 60 kare/sn GDI kaynağı: WGC 60 verirken 52 yeni + 6 tekrar/sn).
    // Kare bütçesi GCRA ile fps'e sınırlanır: 144 Hz kaynak saniyede 60 kareye seyreltilir,
    // ≤fps kaynak bire bir geçer. İçerik durgunsa son kare yinelenir (TV ve IDR isteği için).
    // RTP damgası çıkış anı değil, yakalama anının 1/fps ızgarasına oturtulmuş hâlidir: TV
    // görüntüyü damgaya göre beklettiği için (AvClock) kodlayıcı gecikmesinin 8–17 ms oynaması
    // ekrana titreme olarak yansıyordu; 144 Hz panelin 6,9 ms'lik nicemlemesi de ızgarada
    // emilir. Mac'te damga SCK karesinin PTS'idir (Transport.swift).
    const int fps = settings_.fps > 0 ? settings_.fps : 60;
    const double period = 1.0 / fps;
    const double tau = period / 4;          // bütçe toleransı: kaynak titreşimi bu kadar erken gelebilir
    int frameIndex = 0;
    uint64_t lastSeq = 0;
    int64_t freshTime = 0;   // henüz kodlayıcıya verilmemiş yeni karenin WGC zamanı (100 ns)
    {
        std::lock_guard<std::mutex> lk(capLatMu_);
        capLatCount_ = capLatHead_ = 0;
    }
    for (auto& f : frameStamp_) f.store(0.0, std::memory_order_relaxed);
    int errStreak = 0;
    int capMiss = 0;       // art arda kare alınamayan tur sayısı (log seyreltme için)
    bool closedLogged = false;
    bool idleLogged = false;
    // Kaynak boyutu: ilk karede taban alınır; değişip ~250 ms oturunca kodlayıcı yeni boyutla açılır.
    int srcW = 0, srcH = 0, pendW = 0, pendH = 0;
    std::chrono::steady_clock::time_point pendSince;
    CapturedFrame last;      // son bilinen kare: WGC/SCK yalnız DEĞİŞİMDE kare verir,
                             // sabit pencerede kare gelmez → kodlayıcıya eski kareyi
                             // tekrar beslemek zorunlu (ölçüldü: sabit cmd penceresinde
                             // arrived=1, sonra hiç; TV anahtar kare alamıyordu).
    bool pendingFresh = false;   // `last` henüz kodlanmadı
    double tat = 0;              // GCRA teorik varış anı (HostSeconds)
    double lastEncAt = 0;        // son kodlama anı
    bool lastWasRepeat = false;
    bool havePhase = false;
    double phase = 0;            // damga ızgarasının evresi (yakalama anlarına yavaşça kilitlenir)
    double lastStamp = 0;
    std::string loopErr;
    const HANDLE frameEvt = capture_.frameEvent();   // sentetik kaynakta yok: yalnız zamanlayıcı
    // Bekleme yüksek çözünürlüklü zamanlayıcıyla: sleep_until Sleep'e iner ve süreç
    // penceresi örtülüyken Windows 11 timeBeginPeriod isteğini uygulamaz (~15,6 ms adım).
    const std::unique_ptr<void, decltype(&CloseHandle)> waitTimer(
        CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                               TIMER_ALL_ACCESS),
        &CloseHandle);
    const double startedAt = HostSeconds();
    // Teşhis (PANECAST_PACE_DIAG=1): saniyelik yakalama/kodlama/damga sayaçları; ürün yolunda kapalı.
    char diagEnv[4] = {};
    const bool diag = GetEnvironmentVariableA("PANECAST_PACE_DIAG", diagEnv, sizeof(diagEnv)) > 0;
    struct {
        int wakes = 0, fresh = 0, repeats = 0, fail = 0;
        int cadShort = 0, cadOk = 0, cadLong = 0;   // kodlanan yeni karelerin yakalama aralığı <12 / 12-22 / >22 ms
        int step1 = 0, stepMore = 0;                // ardışık yeni karelerde damga adımı 1 ızgara / daha fazla
        int errN = 0;
        double errSumMs = 0, errMaxMs = 0;          // |damga − yakalama anı|
        double encMaxMs = 0;
    } d;
    int64_t prevFreshTime = 0;
    double prevFreshStamp = 0;
    uint64_t diagWire = 0;
    uint64_t diagArrived = capture_.framesArrived();
    int diagProduced = encoder_.produced();
    auto diagAt = std::chrono::steady_clock::now();
    const auto ms = [](std::chrono::steady_clock::duration x) {
        return std::chrono::duration<double, std::milli>(x).count();
    };
    while (running_.load()) {
        if (diag) {
            ++d.wakes;
            const auto it = std::chrono::steady_clock::now();
            if (it - diagAt >= std::chrono::seconds(1) && settings_.onLog) {
                const uint64_t arrived = capture_.framesArrived();
                const int produced = encoder_.produced();
                const MediaUdpSender::Counters tc = transportCounters();
                const double mbps = static_cast<double>(tc.wireBytes - diagWire) * 8.0 / 1e6 /
                                    std::max(0.001, std::chrono::duration<double>(it - diagAt).count());
                diagWire = tc.wireBytes;
                char b[640];
                snprintf(b, sizeof(b),
                         "TEŞHİS-HAT uyanma=%d wgc=%llu yeni=%d tekrar=%d red=%d üretim=%d "
                         "encMax=%.1fms kodP50=%.2f kodP95=%.2f kodMaks=%.1f yakP50=%.2f yakP95=%.2f "
                         "aralık<12=%d 12-22=%d >22=%d damgaAdım 1=%d 2+=%d "
                         "damgaSapma ort=%.2f maks=%.2f Mbps=%.2f paceDrop=%u nackRx=%u rtxTx=%u "
                         "paceBekle p50=%.2f p95=%.2f",
                         d.wakes, static_cast<unsigned long long>(arrived - diagArrived), d.fresh,
                         d.repeats, d.fail, produced - diagProduced, d.encMaxMs,
                         encoder_.encodeP50Ms(), encoder_.encodeP95Ms(),
                         encoder_.encodeMaxMs(static_cast<size_t>(std::max(1, produced - diagProduced))),
                         CapturePercentile(50),
                         CapturePercentile(95), d.cadShort, d.cadOk, d.cadLong, d.step1,
                         d.stepMore, d.errN ? d.errSumMs / d.errN : 0.0, d.errMaxMs, mbps,
                         tc.paceDrop, tc.nackRx, tc.rtxTx, tc.paceWaitP50Ms, tc.paceWaitP95Ms);
                settings_.onLog(b);
                d = {};
                diagArrived = arrived;
                diagProduced = produced;
                diagAt = it;
            }
        }
        // Kaynak pencere kapandı: yayın sürer, son kare yeniden kodlanır ve TV'de kalır
        // (Mac davranışı, kullanıcı kararı). Yayını durdurmak arayüzün işidir; SwitchTarget
        // yeni kaynağa geçerse bayrak sıfırlanır.
        const bool closed = capture_.sourceClosed();
        if (closed && !closedLogged && settings_.onLog)
            settings_.onLog("yakalama kaynağı kapandı — son kare yayında kalıyor");
        closedLogged = closed;
        CapturedFrame cf;
        if (capture_.Latest(&cf, &loopErr)) {
            if (cf.seq != lastSeq) {
                lastSeq = cf.seq;
                last = std::move(cf);
                freshTime = last.time100ns;
                pendingFresh = true;
            }
        } else if (!closed && !loopErr.empty() && running_.load() && settings_.onLog &&
                   ++capMiss % 60 == 1) {
            settings_.onLog("yakalama yok: " + loopErr +
                            (capMiss > 1 ? " (tekrar " + std::to_string(capMiss) + ")" : ""));
            loopErr.clear();
        }
        if (last.bgra && !settings_.synthetic && (last.width != srcW || last.height != srcH)) {
            const auto now = std::chrono::steady_clock::now();
            if (srcW == 0) {
                srcW = last.width;
                srcH = last.height;
            } else if (last.width != pendW || last.height != pendH) {
                pendW = last.width;
                pendH = last.height;
                pendSince = now;
            } else if (now - pendSince >= std::chrono::milliseconds(250)) {
                // Boyut oturdu: yayın boyutu yeni orandan türetilir. Değiştiyse kodlayıcı
                // yeni boyutla açılır; ilk çıkış SPS/PPS + IDR taşır, alıcı çözücüyü SPS'ten kurar.
                srcW = pendW;
                srcH = pendH;
                pendW = pendH = 0;
                const Size want = VideoGeometry::EncodeSize(srcW, srcH, settings_.boxWidth,
                                                            settings_.boxHeight);
                if (want.width != profile_.width || want.height != profile_.height) {
                    const int oldW = profile_.width, oldH = profile_.height;
                    std::string rerr;
                    bool reopened;
                    {
                        std::lock_guard<std::mutex> ek(encMu_);
                        encoder_.Stop();
                        profile_.width = want.width;
                        profile_.height = want.height;
                        reopened = encoder_.Open(
                            dev_, profile_,
                            [this](const uint8_t* au, size_t len, int idx, bool key) {
                                OnEncodedAccessUnit(au, len, idx, key);
                            },
                            &rerr, settings_.codecCandidate);
                    }
                    if (settings_.onLog) {
                        settings_.onLog("kaynak boyutu " + std::to_string(srcW) + "x" +
                                        std::to_string(srcH) + ": yayın boyutu " +
                                        std::to_string(oldW) + "x" + std::to_string(oldH) + " → " +
                                        std::to_string(want.width) + "x" +
                                        std::to_string(want.height) +
                                        (reopened ? " (kodlayıcı yeniden açıldı)"
                                                  : " — kodlayıcı açılamadı: " + rerr));
                    }
                    if (!reopened) {
                        error_ = "kodlayıcı yeniden açılamadı: " + rerr;
                        selfStopped_.store(true);
                        break;
                    }
                    keyframeWanted_.store(true);
                    diagProduced = encoder_.produced();
                }
            }
        }
        if (keyframeWanted_.exchange(false)) encoder_.ForceKeyframe();

        double now = HostSeconds();
        // Durgun içerikte ilk yineleme 1,5 kare sonra: titreyen 60 Hz kaynağın geç gelen
        // karesinden önce gereksiz bir yineleme araya girmesin. Sonrakiler kare aralığında.
        const double repeatDue = lastEncAt + (lastWasRepeat ? period : 1.5 * period);
        const bool budget = now >= tat - tau;
        const bool repeat = !pendingFresh && last.bgra && now >= repeatDue;
        if (last.bgra && budget && (pendingFresh || repeat)) {
            const bool fresh = pendingFresh;
            const double ref = fresh && freshTime > 0 ? static_cast<double>(freshTime) / 1e7 : now;
            if (!havePhase) {
                phase = ref;
                havePhase = true;
            }
            double stamp = phase + std::round((ref - phase) / period) * period;
            if (lastStamp > 0 && stamp < lastStamp + period / 2) stamp = lastStamp + period;
            if (fresh) {
                // Evre yakalama anlarının ortalamasına kayar: yuvarlama payı iki yana eşit kalır.
                phase += 0.05 * std::max(-period / 2, std::min(period / 2, ref - stamp));
            }
            frameStamp_[static_cast<unsigned>(frameIndex) % kFrameRing].store(
                stamp, std::memory_order_relaxed);
            tat = std::max(now, tat) + period;
            if (fresh && freshTime != 0) NoteCaptureLatency(freshTime);
            const auto encAt = std::chrono::steady_clock::now();
            const bool encoded = encoder_.Encode(last.bgra, last.width, last.height, frameIndex, &loopErr);
            d.encMaxMs = std::max(d.encMaxMs, ms(std::chrono::steady_clock::now() - encAt));
            if (!encoded) {
                ++d.fail;
                // Hata log'u kare başına değil, ~1 sn'de bir: kısırdöngüde log ve arayüz
                // şişiyordu (ölçüldü: yüzlerce "çerçeve yüzeyi yok" satırı).
                if (running_.load() && settings_.onLog && ++errStreak % 60 == 1)
                    settings_.onLog("kare kodlanamadı: " + loopErr +
                                    (errStreak > 1 ? " (tekrar " + std::to_string(errStreak) + ")"
                                                  : "") +
                                    " | fed=" + std::to_string(encoder_.fedCount()) +
                                    " produced=" + std::to_string(encoder_.produced()) +
                                    " evNeed=" + std::to_string(encoder_.eventsNeed()) +
                                    " evHave=" + std::to_string(encoder_.eventsHave()));
            } else {
                if (diag) {
                    if (fresh) {
                        ++d.fresh;
                        const double e = std::abs(stamp - ref) * 1000.0;
                        ++d.errN;
                        d.errSumMs += e;
                        d.errMaxMs = std::max(d.errMaxMs, e);
                        if (prevFreshTime != 0) {
                            const double g = static_cast<double>(freshTime - prevFreshTime) / 10000.0;
                            ++(g < 12.0 ? d.cadShort : g <= 22.0 ? d.cadOk : d.cadLong);
                            ++(std::abs(stamp - prevFreshStamp - period) < period / 4 ? d.step1
                                                                                      : d.stepMore);
                        }
                        prevFreshTime = freshTime;
                        prevFreshStamp = stamp;
                    } else {
                        ++d.repeats;
                    }
                }
                ++frameIndex;
                errStreak = 0;
                lastStamp = stamp;
                lastEncAt = now;
                lastWasRepeat = !fresh;
                if (fresh) {
                    pendingFresh = false;
                    freshTime = 0;
                }
            }
        }
        // WGC hiç kare vermezse bu tek satır ayrımı verir: "arrived=0" → havuz geri
        // çağrısı hiç tetiklenmedi (oturum/izin), "arrived=N" → kare geliyor ama Latest
        // alamıyor. Session 0'da Start zaten 0x80070424 veriyor (ölçüldü), bu yüzden
        // ayrım gerçek oturumda gerekiyor.
        if (lastSeq == 0 && !idleLogged && HostSeconds() - startedAt >= 1.5 && settings_.onLog) {
            idleLogged = true;
            settings_.onLog("yakalama kare üretmedi: arrived=" +
                            std::to_string(capture_.framesArrived()) + " err=" +
                            (capture_.lastError().empty() ? "-" : capture_.lastError()) +
                            " " + capture_.diagnostics());
        }
        // Bir sonraki iş anı: bekleyen yeni kare için bütçe, yoksa yineleme zamanı. Yeni kare
        // olayı beklemeyi erken bitirir; tavan 2 kare (kapanma ve teşhis satırı gecikmesin).
        now = HostSeconds();
        double wake = now + 2 * period;
        if (pendingFresh && last.bgra) wake = std::min(wake, tat - tau);
        else if (last.bgra) wake = std::min(wake, std::max(tat - tau, lastEncAt + (lastWasRepeat ? period : 1.5 * period)));
        if (settings_.synthetic) wake = std::min(wake, tat - tau);
        const double remain = wake - now;
        if (remain > 0) {
            LARGE_INTEGER due {};   // göreli, 100 ns birim
            due.QuadPart = -std::max<LONGLONG>(1, static_cast<LONGLONG>(remain * 1e7));
            if (waitTimer && SetWaitableTimer(waitTimer.get(), &due, 0, nullptr, nullptr, FALSE)) {
                const HANDLE hs[2] = { waitTimer.get(), frameEvt };
                WaitForMultipleObjects(frameEvt ? 2 : 1, hs, FALSE, INFINITE);
            } else {
                std::this_thread::sleep_for(std::chrono::duration<double>(remain));
            }
        }
    }
}

void MirrorSession::RequestKeyframe() {
    // Sonraki tikte pace iş parçacığı ister: kodlayıcı orada yeniden açılabildiği için
    // başka iş parçacığından ona dokunulmaz.
    keyframeWanted_.store(true);
}

bool MirrorSession::SwitchTarget(HWND hwnd, HMONITOR hmon) {
    std::lock_guard<std::mutex> lk(lifeMu_);
    if (!running_.load()) return false;
    if (!capture_.SwitchTarget(hwnd, hmon)) {
        if (settings_.onLog) settings_.onLog("yeni hedef yakalanamadı; önceki kaynak yayında kalıyor");
        return false;
    }
    settings_.hwnd = hwnd;
    settings_.hmon = hmon;
    RequestKeyframe();
    if (hwnd && audioSender_) {
        std::string why;
        const DWORD apid = AppAudioTap::TargetPid(hwnd, &why);
        if (apid != audioPid_) {
            audio_.Stop();
            audioPid_ = apid;
            if (apid == 0) {
                audioOn_.store(false);
                audioProblem_.store(static_cast<int>(AppAudioTap::Problem::Shell));
                if (settings_.onLog) settings_.onLog("ses kapalı: " + why);
            } else {
                std::string aerr;
                const bool ok = StartAudio(apid, &aerr);
                audioProblem_.store(static_cast<int>(ok ? AppAudioTap::Problem::None
                                                       : AppAudioTap::Problem::Unavailable));
                if (!ok && settings_.onLog) settings_.onLog("ses yakalama açılamadı: " + aerr);
            }
        }
    }
    return true;
}

AppAudioTap::Problem MirrorSession::audioProblem() const {
    const auto p = static_cast<AppAudioTap::Problem>(audioProblem_.load());
    if (p != AppAudioTap::Problem::None) return p;
    return audioOn_.load() ? audio_.snapshot().problem : AppAudioTap::Problem::None;
}

void MirrorSession::Stop() {
    std::lock_guard<std::mutex> lk(lifeMu_);
    StopLocked();
}

void MirrorSession::StopLocked() {
    // Adım adımı günlük: durdurma sırasında çökme ölçüldü (0xc0000409) ve hangi
    // bırakmanın öldürdüğü ancak son satırdan bulunabiliyordu.
    auto note = [this](const char* step) {
        if (settings_.onLog) settings_.onLog(std::string("durdurma: ") + step);
    };
    note("iş parçacığı");
    running_.store(false);
    mediaOpen_.store(false);
    // Döngü kendiliğinden bitmiş olsa da iş parçacığı join edilir: joinable kalan
    // std::thread bir sonraki Start'ta atanınca terminate ediyordu.
    if (pace_.joinable()) {
        // Kendini-join koruması: pace iş parçacığı durdurmaya kendi içinden ulaşırsa
        // std::thread::join() "resource deadlock would occur" atıyor ve süreç çöküyor
        // (ölçüldü 0.2.14). Site adıyla loglanır, join yerine detach edilir.
        if (pace_.get_id() == std::this_thread::get_id()) {
            if (settings_.onLog) settings_.onLog("kendi kendine join engellendi: pace");
            pace_.detach();
        } else pace_.join();
    }
    note("ses");
    audio_.Stop();        // yakalama iş parçacığı soketi kullanır: soketten önce durur
    note("yakalama");
    capture_.Stop();      // ADR sırası: yakalama önce biter
    note("kodlayıcı");
    encoder_.Stop();      // MFT flush + pompa durur
    note("gönderici");
    sender_.reset();      // RTP günlükleri bırakılır (soket hâlâ açılı)
    audioSender_.reset();
    audioOn_.store(false);
    std::unique_ptr<MediaUdpSender> media;
    {
        std::lock_guard<std::mutex> mk(mediaMu_);
        media = std::move(media_);
    }
    media.reset();        // pacer ve RTCP okuyucu durur (soket hâlâ açık)
    note("soket");
    CloseSocket();        // soket son
    note("bitti");
}

double MirrorSession::encodeP50Ms() const {
    std::lock_guard<std::mutex> ek(encMu_);
    return encoder_.encodeP50Ms();
}
double MirrorSession::encodeP95Ms() const {
    std::lock_guard<std::mutex> ek(encMu_);
    return encoder_.encodeP95Ms();
}
void MirrorSession::NoteCaptureLatency(int64_t frameTime100ns) {
    const double ms = static_cast<double>(NowQpc100ns() - frameTime100ns) / 10000.0;
    if (ms < 0 || ms >= 5000) return;   // Mac ile aynı süzgeç
    std::lock_guard<std::mutex> lk(capLatMu_);
    capLat_[capLatHead_] = ms;
    capLatHead_ = (capLatHead_ + 1) % kCapLatWindow;
    if (capLatCount_ < kCapLatWindow) ++capLatCount_;
}
double MirrorSession::CapturePercentile(int pct) const {
    double v[kCapLatWindow];
    int n;
    {
        std::lock_guard<std::mutex> lk(capLatMu_);
        n = capLatCount_;
        std::copy(capLat_, capLat_ + n, v);
    }
    if (n == 0) return 0;
    std::sort(v, v + n);
    return v[std::min(n - 1, n * pct / 100)];
}
double MirrorSession::captureP50Ms() const { return CapturePercentile(50); }
double MirrorSession::captureP95Ms() const { return CapturePercentile(95); }
int MirrorSession::encodedFrames() const {
    std::lock_guard<std::mutex> ek(encMu_);
    return encoder_.produced();
}
uint32_t MirrorSession::rtpPacketsSent() const { return rtpPackets_; }
size_t MirrorSession::rtpBytesSent() const { return rtpBytes_; }

MediaUdpSender::Counters MirrorSession::transportCounters() const {
    std::lock_guard<std::mutex> mk(mediaMu_);
    return media_ ? media_->counters() : MediaUdpSender::Counters {};
}

}  // namespace atvm
