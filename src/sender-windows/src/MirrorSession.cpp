// PaneCast — Windows yayıncısı: yayın orkestrasyonu uygulaması.
#include "MirrorSession.h"

#include <d3d11.h>

#include <algorithm>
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
    (void)frameIndex;
    (void)key;
    if (!mediaOpen_.load() || !sender_) return;
    const size_t sent = sender_->SendAnnexB(au, len, HostSeconds());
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
    // 60 Hz döngü: yakalamadan en son kareyi çek, kodla, RTP yollar.
    // frameIndex monotordin PTS iskeleti (90 kHz damgası RtpVideoSender bunu türetir).
    const auto tick = std::chrono::microseconds(1000000 / (settings_.fps > 0 ? settings_.fps : 60));
    int frameIndex = 0;
    uint64_t lastSeq = 0;
    int64_t freshTime = 0;   // henüz kodlayıcıya verilmemiş yeni karenin WGC zamanı
    {
        std::lock_guard<std::mutex> lk(capLatMu_);
        capLatCount_ = capLatHead_ = 0;
    }
    int idleTicks = 0;
    int errStreak = 0;
    int capMiss = 0;       // art arda kare alınamayan tik sayısı (log seyreltme için)
    bool closedLogged = false;
    // Kaynak boyutu: ilk karede taban alınır; değişip ~250 ms oturunca kodlayıcı yeni boyutla açılır.
    int srcW = 0, srcH = 0, pendW = 0, pendH = 0;
    std::chrono::steady_clock::time_point pendSince;
    CapturedFrame last;      // son bilinen kare: WGC/SCK yalnız DEĞİŞİMDE kare verir,
                             // sabit pencerede kare gelmez → kodlayıcıya eski kareyi
                             // tekrar beslemek zorunlu (ölçüldü: sabit cmd penceresinde
                             // arrived=1, sonra hiç; TV anahtar kare alamıyordu).
    std::string loopErr;
    // Tik beklemesi yüksek çözünürlüklü zamanlayıcıyla: sleep_until Sleep'e iner ve süreç
    // penceresi örtülüyken Windows 11 timeBeginPeriod isteğini uygulamaz (~15,6 ms adım).
    const std::unique_ptr<void, decltype(&CloseHandle)> tickTimer(
        CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                               TIMER_ALL_ACCESS),
        &CloseHandle);
    auto nextTick = std::chrono::steady_clock::now();
    // Teşhis (PANECAST_PACE_DIAG=1): saniyelik tik/yakalama/kodlama sayaçları; ürün yolunda kapalı.
    char diagEnv[4] = {};
    const bool diag = GetEnvironmentVariableA("PANECAST_PACE_DIAG", diagEnv, sizeof(diagEnv)) > 0;
    struct {
        int ticks = 0, fresh = 0, ok = 0, fail = 0, resets = 0;
        double lostMs = 0, encMaxMs = 0, gapMaxMs = 0;
    } d;
    uint64_t diagArrived = capture_.framesArrived();
    int diagProduced = encoder_.produced();
    auto diagAt = nextTick;
    auto prevIter = nextTick;
    const auto ms = [](std::chrono::steady_clock::duration x) {
        return std::chrono::duration<double, std::milli>(x).count();
    };
    while (running_.load()) {
        if (diag) {
            const auto it = std::chrono::steady_clock::now();
            d.gapMaxMs = std::max(d.gapMaxMs, ms(it - prevIter));
            prevIter = it;
            ++d.ticks;
            if (it - diagAt >= std::chrono::seconds(1) && settings_.onLog) {
                const uint64_t arrived = capture_.framesArrived();
                const int produced = encoder_.produced();
                char b[320];
                snprintf(b, sizeof(b),
                         "TEŞHİS-HAT tik=%d wgc=%llu yeni=%d kod=%d red=%d üretim=%d sıfırla=%d "
                         "kayıp=%.1fms encMax=%.1fms tikMax=%.1fms kodP50=%.2f kodP95=%.2f "
                         "yakP50=%.2f yakP95=%.2f",
                         d.ticks, static_cast<unsigned long long>(arrived - diagArrived), d.fresh,
                         d.ok, d.fail, produced - diagProduced, d.resets, d.lostMs, d.encMaxMs,
                         d.gapMaxMs, encoder_.encodeP50Ms(), encoder_.encodeP95Ms(),
                         CapturePercentile(50), CapturePercentile(95));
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
                ++d.fresh;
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
        if (last.bgra) {
            if (freshTime != 0) {   // yalnız yeni kare; tekrar beslenen eski kare ölçülmez
                NoteCaptureLatency(freshTime);
                freshTime = 0;
            }
            const auto encAt = std::chrono::steady_clock::now();
            const bool encoded = encoder_.Encode(last.bgra, last.width, last.height, frameIndex, &loopErr);
            d.encMaxMs = std::max(d.encMaxMs, ms(std::chrono::steady_clock::now() - encAt));
            ++(encoded ? d.ok : d.fail);
            if (!encoded) {
                // Hata log'u tik başına değil, ~1 sn'de bir: kısırdöngüde log ve arayüz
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
                ++frameIndex;
                errStreak = 0;
            }
        }
        // WGC hiç kare vermezse bu tek satır ayrımı verir: "arrived=0" → havuz geri
        // çağrısı hiç tetiklenmedi (oturum/izin), "arrived=N" → kare geliyor ama Latest
        // alamıyor. Session 0'da Start zaten 0x80070424 veriyor (ölçüldü), bu yüzden
        // ayrım gerçek oturumda gerekiyor.
        if (lastSeq == 0 && ++idleTicks == 90 && settings_.onLog) {
            settings_.onLog("yakalama kare üretmedi: arrived=" +
                            std::to_string(capture_.framesArrived()) + " err=" +
                            (capture_.lastError().empty() ? "-" : capture_.lastError()) +
                            " " + capture_.diagnostics());
        }
        nextTick += tick;
        const auto remain = nextTick - std::chrono::steady_clock::now();
        if (remain > remain.zero()) {
            LARGE_INTEGER due {};   // göreli, 100 ns birim
            due.QuadPart = -std::chrono::duration_cast<std::chrono::duration<LONGLONG, std::ratio<1, 10000000>>>(remain).count();
            if (tickTimer && SetWaitableTimer(tickTimer.get(), &due, 0, nullptr, nullptr, FALSE))
                WaitForSingleObject(tickTimer.get(), INFINITE);
            else
                std::this_thread::sleep_until(nextTick);
        }
        if (std::chrono::steady_clock::now() - nextTick > tick) {
            // yavaş kalındıysa en son noktaya sıçra (geri birikme olmasın)
            const auto now = std::chrono::steady_clock::now();
            ++d.resets;
            d.lostMs += ms(now - nextTick);
            nextTick = now;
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
