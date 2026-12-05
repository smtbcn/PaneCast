// PaneCast — Windows yayıncısı: RFC 6184 RTP paketleyici + UDP gönderici.
// Mac'in Transport.swift'teki RtpPacketizer'iyla birebir davranış:
// tek NAL sığıyorsa olduğu gibi, sığmıyorsa FU-A (type 28) parçalarına ayrılır;
// erişim biriminin son paketi marker=1. 90 kHz zaman damgası oturum kökünden türetilir.
// Gönderim katmanı (pacer, NACK, yeniden gönderim bütçesi) Mac'in MediaUdpSender/VideoPacer'ı
// ile aynı kurallarla çalışır (docs/protocol.md §4.2–4.4).
#pragma once

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace atvm {

/// Son 2048 paketi seq'e göre tutar; alıcıdan RTCP NACK gelince orijinal baytlar aynen yeniden yollanır (RFC 4585).
class RtpRetransmitRing {
public:
    static constexpr size_t kCapacity = 2048;
    static constexpr size_t kMask = kCapacity - 1;

    RtpRetransmitRing();
    void Store(const uint8_t* data, size_t len, uint16_t seq);
    bool FetchForRetransmit(uint16_t seq, uint64_t nowNs, uint64_t minIntervalNs,
                            std::vector<uint8_t>& out);

private:
    std::mutex mu_;
    struct Entry {
        std::vector<uint8_t> packet;
        uint16_t seq = 0;
        uint64_t lastRtxNs = 0;
    };
    std::vector<Entry> ring_;
};

/// Bayt/sn token-bucket (Mac RtpRetransmit.swift TokenBucket). Saat dışarıdan verilir.
class TokenBucket {
public:
    TokenBucket(double rate, double capacity, double now)
        : rate_(rate), capacity_(capacity), tokens_(capacity), last_(now) {}

    double rate() const { return rate_; }
    double capacity() const { return capacity_; }
    /// Hız/kapasite değişimi: o ana dek biriken jeton eski hızla hesaplanır.
    void Reconfigure(double rate, double capacity, double now);
    /// Yeterli jeton varsa düşer ve true döner.
    bool TryTake(size_t bytes, double now);
    /// `bytes` için gereken jetona kadar beklenecek süre (sn); 0: şimdi gönderilebilir.
    double WaitTime(size_t bytes, double now);

private:
    void Refill(double now);
    double rate_;
    double capacity_;
    double tokens_;
    double last_;
};

/// Medyayı bağlı UDP soketinden TV'ye gönderen katman (Mac MediaUdpSender + VideoPacer):
/// - Video: SendVideo → pacer iş parçacığı → halkaya kayıt → soket. Yayma hızı 2,5 × referans,
///   patlama ≤ 16 KB; referans = hedef bit hızı ile ölçülen giriş hızının büyüğü (250 ms örnek,
///   EWMA). Kuyruk ≈150 ms'yi aşarsa en eski kareler bütün olarak atılır, onVideoDrop en çok
///   300 ms'de bir çağrılır (sahibi IDR istemeli).
/// - NACK: RTCP okuyucu halkadaki paketi aynen yollar; pacer'a girmez. Bütçe referans hızın
///   %25'i (0,2 sn patlama payı), aynı seq 4 ms'den sık yinelenmez.
/// - Ses: SendAudio pacer'a girmez (video patlamasının arkasında beklemez).
/// - Sınama: ATVM_DROP_VIDEO_PCT=<yüzde> (kesirli olabilir) ilk iletimdeki video paketlerinin
///   o kadarını yollamaz (paket halkada kalır, NACK ile kurtarılır). Değişken yoksa kapalıdır.
class MediaUdpSender {
public:
    struct Counters {
        uint32_t nackRx = 0;        // alınan RTCP NACK paketi
        uint32_t rtxTx = 0;         // yeniden gönderilen paket
        uint32_t rtxSkip = 0;       // halkada yok / 4 ms kuralı / bütçe doldu
        uint32_t injDrop = 0;       // teşhis için bilerek düşürülen
        uint32_t paceDrop = 0;      // pacer kuyruğu taşınca atılan
        uint32_t sendErrors = 0;
        uint64_t wireBytes = 0;     // sokete verilen RTP baytı (video + ses + yeniden gönderim)
        /// Karenin son paketinin pacer kuyruğunda beklediği süre (son 600 kare).
        double paceWaitP50Ms = 0;
        double paceWaitP95Ms = 0;
    };
    using DropFn = std::function<void(int packets, int aus)>;

    MediaUdpSender(SOCKET connectedSocket, uint32_t videoSsrc, long long videoBitrate,
                   DropFn onVideoDrop);
    ~MediaUdpSender();
    MediaUdpSender(const MediaUdpSender&) = delete;
    MediaUdpSender& operator=(const MediaUdpSender&) = delete;

    /// Bir video erişim biriminin paketleri (sıralı); çağıranı bekletmez.
    void SendVideo(std::vector<std::vector<uint8_t>> packets);
    void SendAudio(const uint8_t* data, size_t len);
    Counters counters() const;
    double dropPercent() const { return dropPercent_; }
    /// Pacer'ın yüksek çözünürlüklü zamanlayıcısı açılamadıysa hata kodu (0 = açık).
    unsigned long pacerTimerError() const { return pacerTimerError_; }

private:
    struct Pending {
        std::vector<uint8_t> packet;
        uint64_t au;
        double enqueued;
        bool last;
    };
    static constexpr size_t kWaitSamples = 600;

    void PaceLoop();
    void RtcpLoop();
    void AdaptRate(size_t addedBytes, double now);
    void DropOldest(size_t limit, int* packets, int* aus);
    void PacerDropped(int packets, int aus);
    void TransmitVideo(const std::vector<uint8_t>& packet);
    void RawSend(const uint8_t* data, size_t len);
    void HandleFeedback(const uint8_t* data, int len);
    double ReferenceRate() const;

    SOCKET sock_;
    uint32_t videoSsrc_;
    double targetRate_;
    double dropPercent_ = 0;
    std::mt19937 dropRng_;
    DropFn onVideoDrop_;
    RtpRetransmitRing ring_;

    // Pacer durumu (mu_ altında).
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Pending> pending_;
    size_t pendingBytes_ = 0;
    uint64_t nextAu_ = 0;
    TokenBucket bucket_;
    double measuredRate_ = 0;
    double sampleStart_;
    size_t sampleBytes_ = 0;
    std::vector<double> waitMs_;
    size_t waitNext_ = 0;
    bool stopped_ = false;

    // Yeniden gönderim bütçesi ve taşma raporu (rtxMu_ altında).
    std::mutex rtxMu_;
    TokenBucket rtxBucket_;
    double lastDropReport_ = 0;

    // Pacer zamanlayıcısı yapıcıda açılır: sahibi açılamadığını iş parçacığı başlamadan görür.
    HANDLE pacerTimer_ = nullptr;
    unsigned long pacerTimerError_ = 0;

    std::atomic<uint32_t> nackRx_{0};
    std::atomic<uint32_t> rtxTx_{0};
    std::atomic<uint32_t> rtxSkip_{0};
    std::atomic<uint32_t> injDrop_{0};
    std::atomic<uint32_t> paceDrop_{0};
    std::atomic<uint32_t> sendErrors_{0};
    std::atomic<uint64_t> wireBytes_{0};

    std::atomic<bool> rtcpRun_{true};
    std::thread pacer_;
    std::thread rtcpReader_;
};

/// Oturumun ortak saat kökü (Mac SyncClock.swift SessionEpoch'un birebir karşılığı):
/// görüntü damgası = videoBase + (t - kök) × 90 kHz, ses damgası = audioBase + (t - kök) × 48 kHz,
/// ikisi de mod 2^32. A/V eşlemesi bu ortak kökten yapılır (ADR-007).
class SessionEpoch {
public:
    static constexpr double kVideoClockRate = 90000.0;
    static constexpr double kAudioClockRate = 48000.0;

    /// hostSeconds: QPC tabanlı saniye (station mili).
    static SessionEpoch Now(double hostSeconds);

    SessionEpoch() : hostSeconds_(0.0), videoBase_(0), audioBase_(0) {}
    SessionEpoch(double hostSeconds, uint32_t videoBase, uint32_t audioBase)
        : hostSeconds_(hostSeconds), videoBase_(videoBase), audioBase_(audioBase) {}

    uint32_t videoBase() const { return videoBase_; }
    uint32_t audioBase() const { return audioBase_; }
    uint32_t VideoTimestamp(double hostSeconds) const;

    /// Bir anın kökten beri örnek indeksi (48 kHz).
    int64_t AudioIndex(double hostSeconds) const;
    /// Örnek indeksinden damga (mod 2^32).
    uint32_t AudioTimestampAtIndex(int64_t index) const;

private:
    double hostSeconds_;
    uint32_t videoBase_;
    uint32_t audioBase_;
};

/// Ses RTP zaman damgasının saf matematiği — Mac'in SyncClock.AudioTimeline'ının birebir
/// karşılığı: örnek sayacı SÜREKLİDİR, her paket 240 örnek ilerler. Sayaçtan türeyen an ile
/// cihazın bildirdiği host zamanı 20 ms'den fazla ayrışırsa host zamanına yeniden çapalanır
/// ve bekleyenler atılır. Damgayı her pakette host saatinden hesaplamak akışı gerçek zamanın
/// iki katı hızlandırıp alıcıyı sürekli hizalanmaya zorluyordu (ölçülen: "13804 ms önde").
class AudioTimeline {
public:
    static constexpr double kReanchorThresholdSeconds = 0.020;
    enum class Placement { kAnchored, kContinuous, kReanchored };

    explicit AudioTimeline(const SessionEpoch& epoch) : epoch_(epoch) {}

    /// `hostSeconds` gelen parçanın ilk örneğinin host zamanı, `pendingFrames` önceki
    /// parçadan paketlenmeyi bekleyen örnek sayısı. kReanchored dönerse bekleyen atılmalı.
    Placement place(double hostSeconds, int pendingFrames, double* driftMs);

    uint32_t currentTimestamp() const;
    void advance(int frames);
    int reanchors() const { return reanchors_; }

private:
    SessionEpoch epoch_;
    bool hasIndex_ = false;
    int64_t nextIndex_ = 0;
    int reanchors_ = 0;
};

/// L16 ses akışı (RFC 3551, PT=97, 48 kHz stereo, 5 ms paketler).
/// Neden hâlâ L16: AAC geçişi Mac tarafında iki ölçülen engelle durdu (kodalayıcı
/// gecikmesi ve TV'nin AAC eşitlemesi); yerel ağda 1,5 Mbps bedeli kabul edilmiş durumda.
class RtpAudioSender {
public:
    static constexpr uint8_t kAudioPayloadType = 97;
    static constexpr int kSamplesPerPacket = 240;    // 5 ms @48 kHz (Mac ile aynı)

    RtpAudioSender(MediaUdpSender& out, uint32_t ssrc, const SessionEpoch& epoch);

    /// interleaved S16 stereo, 48 kHz; `frames` örnek. hostSeconds = bloğun ilk örneğinin
    /// yakalanma anı (çapalama için; her paketin damgası örnek sayaçından türemeli).
    void SendPcm(const int16_t* pcm, size_t frames, double hostSeconds);

    /// Yeniden çapalama gibi kullanıcıya söylenecek şeyler (Mac'te `onLog`).
    void SetLog(std::function<void(const std::string&)> fn) { onLog_ = std::move(fn); }

    uint32_t packetsSent() const { return packetsSent_; }
    size_t bytesSent() const { return bytesSent_; }
    int reanchors() const { return timeline_.reanchors(); }

private:
    void Packet(const uint8_t* payload, size_t len, uint32_t timestamp);

    MediaUdpSender& out_;
    uint32_t ssrc_;
    SessionEpoch epoch_;
    uint16_t sequence_;
    uint32_t packetsSent_ = 0;
    size_t bytesSent_ = 0;
    std::vector<int16_t> carry_;
    AudioTimeline timeline_;
    std::function<void(const std::string&)> onLog_;
};

/// Annex-B erişim birimini RTP paketlerine böler ve MediaUdpSender'ın pacer'ına verir.
class RtpVideoSender {
public:
    static constexpr int kHeaderSize = 12;
    static constexpr int kMaxPayload = 1150;   // 1500 MTU altı güvenli sınır
    static constexpr uint8_t kVideoPayloadType = 96;   // dinamik PT (docs/protocol.md §4)

    RtpVideoSender(MediaUdpSender& out, uint32_t ssrc, uint8_t payloadType,
                   const SessionEpoch& epoch);

    /// Bir erişim birimini (Annex-B) paketleyip sıraya koyar; bu birimin bayt sayısı döner (0 = boş/yanlış).
    size_t SendAnnexB(const uint8_t* au, size_t len, double hostSeconds);

    uint32_t packetsSent() const { return packetsSent_; }
    size_t bytesSent() const { return bytesSent_; }

private:
    using Packets = std::vector<std::vector<uint8_t>>;
    void Packet(Packets& out, const uint8_t* fuHeader, const uint8_t* payload, size_t len,
                uint32_t timestamp, bool marker);
    void SendFragments(Packets& out, const uint8_t* nalu, size_t len, uint32_t timestamp,
                       bool marker);

    MediaUdpSender& out_;
    uint32_t ssrc_;
    uint8_t payloadType_;
    SessionEpoch epoch_;
    uint16_t sequence_;
    uint32_t packetsSent_ = 0;
    size_t bytesSent_ = 0;
};

}  // namespace atvm
