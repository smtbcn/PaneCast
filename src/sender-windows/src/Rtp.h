// PaneCast — Windows yayıncısı: RFC 6184 RTP paketleyici + UDP gönderici.
// Mac'in Transport.swift'teki RtpPacketizer'iyla birebir davranış:
// tek NAL sığıyorsa olduğu gibi, sığmıyorsa FU-A (type 28) parçalarına ayrılır;
// erişim biriminin son paketi marker=1. 90 kHz zaman damgası oturum kökünden türetilir.
#pragma once

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include <cstdint>
#include <functional>
#include <mutex>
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

    RtpAudioSender(SOCKET socket, const sockaddr_in& dst, uint32_t ssrc,
                   const SessionEpoch& epoch);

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

    SOCKET sock_;
    sockaddr_in dst_;
    uint32_t ssrc_;
    SessionEpoch epoch_;
    uint16_t sequence_;
    uint32_t packetsSent_ = 0;
    size_t bytesSent_ = 0;
    std::vector<int16_t> carry_;
    AudioTimeline timeline_;
    std::function<void(const std::string&)> onLog_;
};

/// Annex-B erişim birimini RTP paketlerine böler ve UDP'ye yazar.
/// Token-bucket pacer ve NACK halkası sonra eklenecek (Mac'teki VideoPacer/
/// RtpRetransmit karşılığı); MVP'de paket doğrudan sokete yazılır.
class RtpVideoSender {
public:
    static constexpr int kHeaderSize = 12;
    static constexpr int kMaxPayload = 1150;   // 1500 MTU altı güvenli sınır
    static constexpr uint8_t kVideoPayloadType = 96;   // dinamik PT (docs/protocol.md §4)

    RtpVideoSender(SOCKET socket, const sockaddr_in& dst, uint32_t ssrc,
                   uint8_t payloadType, const SessionEpoch& epoch);
    ~RtpVideoSender();

    /// Bir erişim birimini (Annex-B) paketler ve yollar; bayt sayısı döner (0 = boş/yanlış).
    size_t SendAnnexB(const uint8_t* au, size_t len, double hostSeconds);

    uint32_t packetsSent() const { return packetsSent_; }
    size_t bytesSent() const { return bytesSent_; }
    uint32_t nacksReceived() const { return nacksReceived_; }
    uint32_t packetsRetransmitted() const { return packetsRetransmitted_; }

private:
    void Packet(const uint8_t* payload, size_t len, uint32_t timestamp, bool marker);
    void SendFragments(const uint8_t* nalu, size_t len, uint32_t timestamp, bool marker);
    void RtcpLoop();

    SOCKET sock_;
    sockaddr_in dst_;
    uint32_t ssrc_;
    uint8_t payloadType_;
    SessionEpoch epoch_;
    uint16_t sequence_;
    uint32_t packetsSent_ = 0;
    size_t bytesSent_ = 0;
    std::atomic<uint32_t> nacksReceived_{0};
    std::atomic<uint32_t> packetsRetransmitted_{0};
    RtpRetransmitRing ring_;
    std::atomic<bool> rtcpRun_{true};
    std::thread rtcpReader_;
};

}  // namespace atvm
