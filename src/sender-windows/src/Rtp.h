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
#include <string>
#include <vector>

namespace atvm {

/// Oturumun ortak saat kökü (Mac SessionEpoch karşılığı, yalnız görüntü):
/// damga = base + (t - kök) × 90 kHz, mod 2^32.
class SessionEpoch {
public:
    static constexpr double kVideoClockRate = 90000.0;

    /// hostSeconds: QPC tabanlı saniye (station mili).
    static SessionEpoch Now(double hostSeconds);

    SessionEpoch() : hostSeconds_(0.0), videoBase_(0) {}
    SessionEpoch(double hostSeconds, uint32_t videoBase)
        : hostSeconds_(hostSeconds), videoBase_(videoBase) {}

    uint32_t videoBase() const { return videoBase_; }
    uint32_t VideoTimestamp(double hostSeconds) const;

private:
    double hostSeconds_;
    uint32_t videoBase_;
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

    /// Bir erişim birimini (Annex-B) paketler ve yollar; bayt sayısı döner (0 = boş/yanlış).
    size_t SendAnnexB(const uint8_t* au, size_t len, double hostSeconds);

    uint32_t packetsSent() const { return packetsSent_; }
    size_t bytesSent() const { return bytesSent_; }

private:
    void Packet(const uint8_t* payload, size_t len, uint32_t timestamp, bool marker);
    void SendFragments(const uint8_t* nalu, size_t len, uint32_t timestamp, bool marker);

    SOCKET sock_;
    sockaddr_in dst_;
    uint32_t ssrc_;
    uint8_t payloadType_;
    SessionEpoch epoch_;
    uint16_t sequence_;
    uint32_t packetsSent_ = 0;
    size_t bytesSent_ = 0;
};

}  // namespace atvm
