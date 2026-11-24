// PaneCast — Windows yayıncısı: RTP paketleyici uygulanması (Mac birebir).
#include "Rtp.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <chrono>

namespace atvm {

RtpRetransmitRing::RtpRetransmitRing() : ring_(kCapacity) {}

void RtpRetransmitRing::Store(const uint8_t* data, size_t len, uint16_t seq) {
    std::lock_guard<std::mutex> lk(mu_);
    const size_t idx = seq & kMask;
    ring_[idx].packet.assign(data, data + len);
    ring_[idx].seq = seq;
    ring_[idx].lastRtxNs = 0;
}

bool RtpRetransmitRing::FetchForRetransmit(uint16_t seq, uint64_t nowNs, uint64_t minIntervalNs,
                                          std::vector<uint8_t>& out) {
    std::lock_guard<std::mutex> lk(mu_);
    const size_t idx = seq & kMask;
    if (ring_[idx].packet.empty() || ring_[idx].seq != seq) return false;
    if (ring_[idx].lastRtxNs != 0 && (nowNs - ring_[idx].lastRtxNs < minIntervalNs)) return false;
    ring_[idx].lastRtxNs = nowNs;
    out = ring_[idx].packet;
    return true;
}

SessionEpoch SessionEpoch::Now(double hostSeconds) {
    // Base'ler rastgele (RFC 3550); görüntü ve ses kendi saatini taşır.
    return SessionEpoch(hostSeconds, static_cast<uint32_t>(rand()),
                        static_cast<uint32_t>(rand()));
}

uint32_t SessionEpoch::VideoTimestamp(double hostSeconds) const {
    const double delta = (hostSeconds - hostSeconds_) * kVideoClockRate;
    const int64_t ticks = static_cast<int64_t>(delta >= 0 ? delta + 0.5 : delta - 0.5);
    return videoBase_ + static_cast<uint32_t>(ticks);   // mod 2^32 sarılır
}

int64_t SessionEpoch::AudioIndex(double hostSeconds) const {
    const double delta = (hostSeconds - hostSeconds_) * kAudioClockRate;
    return static_cast<int64_t>(delta >= 0 ? delta + 0.5 : delta - 0.5);
}

uint32_t SessionEpoch::AudioTimestampAtIndex(int64_t index) const {
    return audioBase_ + static_cast<uint32_t>(index);   // mod 2^32 sarılır
}

AudioTimeline::Placement AudioTimeline::place(double hostSeconds, int pendingFrames,
                                              double* driftMs) {
    const int64_t observed = epoch_.AudioIndex(hostSeconds);
    if (!hasIndex_) {
        hasIndex_ = true;
        nextIndex_ = observed;
        if (driftMs) *driftMs = 0.0;
        return Placement::kAnchored;
    }
    const int64_t drift = observed - (nextIndex_ + pendingFrames);
    const double driftSec = static_cast<double>(drift) / SessionEpoch::kAudioClockRate;
    if (driftMs) *driftMs = driftSec * 1000.0;
    if (std::fabs(driftSec) > kReanchorThresholdSeconds) {
        nextIndex_ = observed;
        ++reanchors_;
        return Placement::kReanchored;
    }
    return Placement::kContinuous;
}

uint32_t AudioTimeline::currentTimestamp() const {
    return epoch_.AudioTimestampAtIndex(hasIndex_ ? nextIndex_ : 0);
}

void AudioTimeline::advance(int frames) {
    if (hasIndex_) nextIndex_ += frames;
}

RtpAudioSender::RtpAudioSender(SOCKET socket, const sockaddr_in& dst, uint32_t ssrc,
                               const SessionEpoch& epoch)
    : sock_(socket), dst_(dst), ssrc_(ssrc), epoch_(epoch),
      sequence_(static_cast<uint16_t>(rand() & 0xFFFF)), timeline_(epoch) {}

void RtpAudioSender::Packet(const uint8_t* payload, size_t len, uint32_t timestamp) {
    std::vector<uint8_t> buf(12 + len);
    uint8_t* p = buf.data();
    p[0] = 0x80;
    p[1] = kAudioPayloadType | 0x80;         // marker: L16 için anlamsız ama zararsız (Mac de basıyor)
    p[2] = static_cast<uint8_t>(sequence_ >> 8);
    p[3] = static_cast<uint8_t>(sequence_);
    p[4] = static_cast<uint8_t>(timestamp >> 24);
    p[5] = static_cast<uint8_t>(timestamp >> 16);
    p[6] = static_cast<uint8_t>(timestamp >> 8);
    p[7] = static_cast<uint8_t>(timestamp);
    p[8] = static_cast<uint8_t>(ssrc_ >> 24);
    p[9] = static_cast<uint8_t>(ssrc_ >> 16);
    p[10] = static_cast<uint8_t>(ssrc_ >> 8);
    p[11] = static_cast<uint8_t>(ssrc_);
    memcpy(p + 12, payload, len);
    ++sequence_;
    ++packetsSent_;
    bytesSent_ += buf.size();
    sendto(sock_, reinterpret_cast<const char*>(buf.data()), static_cast<int>(buf.size()), 0,
           reinterpret_cast<const sockaddr*>(&dst_), sizeof(dst_));
}

void RtpAudioSender::SendPcm(const int16_t* pcm, size_t frames, double hostSeconds) {
    if (!pcm || frames == 0) return;
    double driftMs = 0.0;
    const auto place = timeline_.place(hostSeconds, static_cast<int>(carry_.size() / 2),
                                       &driftMs);
    if (place == AudioTimeline::Placement::kReanchored) {
        // Sayaç ile host zamanı 20 ms'den fazla ayrıştı: bekleyen atılır, sayaç host'a çapalanır.
        carry_.clear();
        if (onLog_) {
            char b[128];
            snprintf(b, sizeof(b), "ses saati yeniden çapalandı: sapma %+.1f ms (toplam %d)",
                     driftMs, timeline_.reanchors());
            onLog_(b);
        }
    }
    carry_.insert(carry_.end(), pcm, pcm + frames * 2);
    size_t off = 0;
    while (carry_.size() - off >= static_cast<size_t>(kSamplesPerPacket) * 2) {
        uint8_t net[kSamplesPerPacket * 2 * sizeof(int16_t)];
        for (int i = 0; i < kSamplesPerPacket * 2; ++i) {
            const uint16_t v = static_cast<uint16_t>(carry_[off + i]);
            net[i * 2] = static_cast<uint8_t>(v >> 8);          // L16 = ağ sırası (RFC 3551)
            net[i * 2 + 1] = static_cast<uint16_t>(v & 0xFF);
        }
        // Damga örnek sayaçından: her paket tam 240 örnek ilerler, host saatinden
        // yeniden hesaplanmaz (hesaplanırsa akış gerçek zamanın iki katı hızlanır).
        Packet(net, sizeof(net), timeline_.currentTimestamp());
        timeline_.advance(kSamplesPerPacket);
        off += static_cast<size_t>(kSamplesPerPacket) * 2;
    }
    carry_.erase(carry_.begin(), carry_.begin() + static_cast<long>(off));
}

RtpVideoSender::RtpVideoSender(SOCKET socket, const sockaddr_in& dst, uint32_t ssrc,
                               uint8_t payloadType, const SessionEpoch& epoch)
    : sock_(socket), dst_(dst), ssrc_(ssrc), payloadType_(payloadType),
      epoch_(epoch), sequence_(static_cast<uint16_t>(rand() & 0xFFFF)) {
    rtcpReader_ = std::thread([this] { RtcpLoop(); });
}

RtpVideoSender::~RtpVideoSender() {
    rtcpRun_.store(false);
    if (rtcpReader_.joinable()) {
        rtcpReader_.join();
    }
}

void RtpVideoSender::RtcpLoop() {
    uint8_t buf[2048];
    while (rtcpRun_.load()) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock_, &rfds);
        timeval tv{ 0, 50000 };   // 50 ms yoklama
        const int sel = select(0, &rfds, nullptr, nullptr, &tv);
        if (sel <= 0) continue;
        sockaddr_in from = {};
        int fromLen = sizeof(from);
        const int n = recvfrom(sock_, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                               reinterpret_cast<sockaddr*>(&from), &fromLen);
        if (n < 12) continue;

        // RFC 4585 Generic NACK ayrıştır (PT=205, FMT=1)
        int off = 0;
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        const uint64_t nowNs = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());

        while (off + 4 <= n) {
            const uint8_t ver = buf[off] >> 6;
            const uint8_t fmt = buf[off] & 0x1F;
            const uint8_t pt = buf[off + 1];
            const int lengthWords = (static_cast<int>(buf[off + 2]) << 8) | buf[off + 3];
            const int totalBytes = (lengthWords + 1) * 4;
            if (ver != 2 || totalBytes < 4 || off + totalBytes > n) break;

            if (pt == 205 && fmt == 1 && totalBytes >= 12) { // Generic NACK
                const uint32_t mediaSsrc = (static_cast<uint32_t>(buf[off + 8]) << 24) |
                                           (static_cast<uint32_t>(buf[off + 9]) << 16) |
                                           (static_cast<uint32_t>(buf[off + 10]) << 8) |
                                           static_cast<uint32_t>(buf[off + 11]);
                if (mediaSsrc == ssrc_) {
                    int fciOff = off + 12;
                    while (fciOff + 4 <= off + totalBytes) {
                        const uint16_t pid = (static_cast<uint16_t>(buf[fciOff]) << 8) | buf[fciOff + 1];
                        const uint16_t blp = (static_cast<uint16_t>(buf[fciOff + 2]) << 8) | buf[fciOff + 3];
                        fciOff += 4;
                        ++nacksReceived_;

                        auto tryResend = [this, nowNs](uint16_t seq) {
                            std::vector<uint8_t> rtx;
                            if (ring_.FetchForRetransmit(seq, nowNs, 10000000ULL, rtx)) { // 10ms min aralık
                                sendto(sock_, reinterpret_cast<const char*>(rtx.data()),
                                       static_cast<int>(rtx.size()), 0,
                                       reinterpret_cast<const sockaddr*>(&dst_), sizeof(dst_));
                                ++packetsRetransmitted_;
                            }
                        };

                        tryResend(pid);
                        for (uint16_t k = 0; k < 16; ++k) {
                            if (blp & (1 << k)) {
                                tryResend(static_cast<uint16_t>(pid + k + 1));
                            }
                        }
                    }
                }
            }
            off += totalBytes;
        }
    }
}

void RtpVideoSender::Packet(const uint8_t* payload, size_t len, uint32_t timestamp,
                            bool marker) {
    // Kafa + yük tek datagramda: ikinci sendto ayrı paket olurdu, TV'de yalan söyler.
    std::vector<uint8_t> buf(kHeaderSize + len);
    uint8_t* p = buf.data();
    p[0] = 0x80;                                        // V=2, P=0, X=0, CC=0
    p[1] = static_cast<uint8_t>(payloadType_ | (marker ? 0x80 : 0x00));
    p[2] = static_cast<uint8_t>(sequence_ >> 8);
    p[3] = static_cast<uint8_t>(sequence_);
    p[4] = static_cast<uint8_t>(timestamp >> 24);
    p[5] = static_cast<uint8_t>(timestamp >> 16);
    p[6] = static_cast<uint8_t>(timestamp >> 8);
    p[7] = static_cast<uint8_t>(timestamp);
    p[8] = static_cast<uint8_t>(ssrc_ >> 24);
    p[9] = static_cast<uint8_t>(ssrc_ >> 16);
    p[10] = static_cast<uint8_t>(ssrc_ >> 8);
    p[11] = static_cast<uint8_t>(ssrc_);
    if (len) memcpy(p + kHeaderSize, payload, len);
    ring_.Store(buf.data(), buf.size(), sequence_);
    ++sequence_;
    ++packetsSent_;
    sendto(sock_, reinterpret_cast<const char*>(buf.data()), static_cast<int>(buf.size()), 0,
           reinterpret_cast<const sockaddr*>(&dst_), sizeof(dst_));
    bytesSent_ += buf.size();
}

void RtpVideoSender::SendFragments(const uint8_t* nalu, size_t len, uint32_t timestamp,
                                   bool marker) {
    const uint8_t first = nalu[0];
    const uint8_t nri = first & 0x60;
    const uint8_t nalType = first & 0x1F;
    const uint8_t indicator = static_cast<uint8_t>(28 | nri);
    const uint8_t* body = nalu + 1;
    const size_t bodyLen = len - 1;
    size_t offset = 0;
    std::vector<uint8_t> chunk(kMaxPayload - 2);
    while (offset < bodyLen) {
        const size_t rem = bodyLen - offset;
        const size_t n = rem < chunk.size() ? rem : chunk.size();
        const bool last = (offset + n == bodyLen);
        const uint8_t header2 = static_cast<uint8_t>(
            (offset == 0 ? 0x80 : 0x00) | (last ? 0x40 : 0x00) | nalType);
        std::vector<uint8_t> buf;
        buf.push_back(indicator);
        buf.push_back(header2);
        buf.insert(buf.end(), body + offset, body + offset + n);
        Packet(buf.data(), buf.size(), timestamp, marker && last);
        offset += n;
    }
}

size_t RtpVideoSender::SendAnnexB(const uint8_t* au, size_t len, double hostSeconds) {
    // NAL başlarına böl (00 00 01 ya da 00 00 00 01; Annex-B SPS/PPS+idr tek buffer'dadır).
    std::vector<size_t> starts;
    size_t i = 0;
    while (i + 2 < len) {
        if (au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 1) { starts.push_back(i + 3); i += 3; }
        else if (i + 3 < len && au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 0 && au[i + 3] == 1) {
            starts.push_back(i + 4); i += 4;
        } else {
            ++i;
        }
    }
    if (starts.empty()) return 0;
    const uint32_t ts = epoch_.VideoTimestamp(hostSeconds);
    std::vector<std::pair<const uint8_t*, size_t>> nalus;
    for (size_t k = 0; k < starts.size(); ++k) {
        const size_t begin = starts[k];
        const size_t end = (k + 1 < starts.size()) ? starts[k + 1] - 3 : len;
        if (end > begin) nalus.push_back({au + begin, end - begin});
    }
    for (size_t k = 0; k < nalus.size(); ++k) {
        const bool marker = (k == nalus.size() - 1);
        if (nalus[k].second <= static_cast<size_t>(kMaxPayload)) {
            Packet(nalus[k].first, nalus[k].second, ts, marker);
        } else {
            SendFragments(nalus[k].first, nalus[k].second, ts, marker);
        }
    }
    return bytesSent_;
}

}  // namespace atvm
