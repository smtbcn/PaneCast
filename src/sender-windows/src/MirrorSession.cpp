// PaneCast — Windows yayıncısı: yayın orkestrasyonu uygulaması.
#include "MirrorSession.h"

#include <d3d11.h>

#include <algorithm>
#include <chrono>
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
    // Çekirdekte bekleyen gönderim 64 KB ile sınırlı (Mac maxInflightBytes): pacer zaten
    // yayıyor; derin tampon bağlantı yavaşladığında gecikmeyi saniyelere çıkarır, ses de
    // video kuyruğunun arkasında beklerdi. Dolunca send() bekler, pacer kuyruğu taşma kuralına düşer.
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
    if (media->dropPermille() > 0 && settings_.onLog) {
        settings_.onLog("SINAMA: PANECAST_DROP_PERMILLE=" + std::to_string(media->dropPermille()) +
                        " — ilk iletimdeki video paketleri düşürülüyor");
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
    if (settings_.audio && settings_.hwnd != nullptr) {
        std::string why;
        audioPid_ = AppAudioTap::TargetPid(settings_.hwnd, &why);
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
        settings_.onLog, err, settings_.muteLocalAudio);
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
    int idleTicks = 0;
    int errStreak = 0;
    int capMiss = 0;       // art arda kare alınamayan tik sayısı (log seyreltme için)
    bool closedSeen = false;                          // kaynak kapandı bayrağı ilk ne zaman görüldü
    std::chrono::steady_clock::time_point closedAt;
    CapturedFrame last;      // son bilinen kare: WGC/SCK yalnız DEĞİŞİMDE kare verir,
                             // sabit pencerede kare gelmez → kodlayıcıya eski kareyi
                             // tekrar beslemek zorunlu (ölçüldü: sabit cmd penceresinde
                             // arrived=1, sonra hiç; TV anahtar kare alamıyordu).
    std::string loopErr;
    auto nextTick = std::chrono::steady_clock::now();
    while (running_.load()) {
        // Kaynak pencere kapandı: boşuna denemeyi bırak (Mac de kapalı kaynakta yayını
        // sonlandırıyor; burada sonsuz döngü arayüzü de kilitleyip testi engelliyordu).
        // Kısa bir süre tanınır: arayüz, kapanan pencerenin yerine aynı uygulamanın başka
        // penceresine geçebilir (SwitchTarget bayrağı sıfırlar); geçemezse yayın biter.
        if (capture_.sourceClosed()) {
            const auto now = std::chrono::steady_clock::now();
            if (!closedSeen) {
                closedSeen = true;
                closedAt = now;
            } else if (now - closedAt > std::chrono::seconds(3)) {
                if (settings_.onLog) settings_.onLog("yakalama kaynağı kapandı — yayın durduruluyor");
                selfStopped_.store(true);
                break;
            }
        } else {
            closedSeen = false;
        }
        CapturedFrame cf;
        if (capture_.Latest(&cf, &loopErr)) {
            if (cf.seq != lastSeq) {
                lastSeq = cf.seq;
                last = std::move(cf);
            }
        } else if (!loopErr.empty() && running_.load() && settings_.onLog && ++capMiss % 60 == 1) {
            settings_.onLog("yakalama yok: " + loopErr +
                            (capMiss > 1 ? " (tekrar " + std::to_string(capMiss) + ")" : ""));
            loopErr.clear();
        }
        if (keyframeWanted_.exchange(false)) encoder_.ForceKeyframe();
        if (last.bgra) {
            if (!encoder_.Encode(last.bgra, last.width, last.height, frameIndex, &loopErr)) {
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
        std::this_thread::sleep_until(nextTick);
        if (std::chrono::steady_clock::now() - nextTick > tick) {
            // yavaş kalındıysa en son noktaya sıçra (geri birikme olmasın)
            nextTick = std::chrono::steady_clock::now();
        }
    }
}

void MirrorSession::RequestKeyframe() {
    encoder_.ForceKeyframe();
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

double MirrorSession::encodeP50Ms() const { return encoder_.encodeP50Ms(); }
double MirrorSession::encodeP95Ms() const { return encoder_.encodeP95Ms(); }
int MirrorSession::encodedFrames() const { return encoder_.produced(); }
uint32_t MirrorSession::rtpPacketsSent() const { return rtpPackets_; }
size_t MirrorSession::rtpBytesSent() const { return rtpBytes_; }

MediaUdpSender::Counters MirrorSession::transportCounters() const {
    std::lock_guard<std::mutex> mk(mediaMu_);
    return media_ ? media_->counters() : MediaUdpSender::Counters {};
}

}  // namespace atvm
