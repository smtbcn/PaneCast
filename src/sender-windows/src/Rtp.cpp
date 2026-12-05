// PaneCast — Windows yayıncısı: RTP paketleyici ve UDP gönderim katmanı (Mac birebir).
#include "Rtp.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace atvm {

namespace {

constexpr double kPaceFactor = 2.5;              // yayma hızı = 2,5 × referans
constexpr double kBurstBytes = 16 * 1024;
constexpr double kMaxQueueSeconds = 0.15;        // bu kadar bekleyen video aşılırsa en eski kareler atılır
constexpr size_t kMinQueueLimit = 64 * 1024;
constexpr double kMinWaitSeconds = 0.0003;
constexpr uint64_t kMinRtxIntervalNs = 4000000;  // aynı seq'in art arda yeniden gönderimi arası
constexpr double kRtxShare = 0.25;               // yeniden gönderim bütçesi: referans hızın payı

double Now() {
    static const double period = [] {
        LARGE_INTEGER f {};
        QueryPerformanceFrequency(&f);
        return 1.0 / static_cast<double>(f.QuadPart);
    }();
    LARGE_INTEGER c {};
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * period;
}

uint64_t NowNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

uint32_t RandomU32() {
    std::random_device rd;
    return rd();
}

/// Pacer'ın milisaniye altı beklemesi. Yüksek çözünürlüklü zamanlayıcı sistem saat adımını
/// değiştirmez (timeBeginPeriod yok); WGC zaten 1903+ istediği için bayrak her hedefte var.
/// Zamanlayıcı açılamadıysa sleep_for'a düşer (geç uyanır, 16 KB patlama sınırı hızı keser).
void WaitSeconds(HANDLE timer, double seconds) {
    LARGE_INTEGER due {};
    due.QuadPart = -static_cast<LONGLONG>(seconds * 1e7);   // göreli, 100 ns birim
    if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
        WaitForSingleObject(timer, INFINITE);
    } else {
        std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
    }
}

}  // namespace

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

void TokenBucket::Refill(double now) {
    if (now > last_) {
        tokens_ = std::min(capacity_, tokens_ + (now - last_) * rate_);
        last_ = now;
    }
}

void TokenBucket::Reconfigure(double rate, double capacity, double now) {
    Refill(now);
    rate_ = rate;
    capacity_ = capacity;
    tokens_ = std::min(tokens_, capacity);
}

bool TokenBucket::TryTake(size_t bytes, double now) {
    Refill(now);
    if (tokens_ < static_cast<double>(bytes)) return false;
    tokens_ -= static_cast<double>(bytes);
    return true;
}

double TokenBucket::WaitTime(size_t bytes, double now) {
    Refill(now);
    const double need = static_cast<double>(bytes);
    return tokens_ >= need ? 0.0 : (need - tokens_) / rate_;
}

MediaUdpSender::MediaUdpSender(SOCKET connectedSocket, uint32_t videoSsrc, long long videoBitrate,
                               DropFn onVideoDrop)
    : sock_(connectedSocket),
      videoSsrc_(videoSsrc),
      targetRate_(static_cast<double>(std::max(videoBitrate, 1000000LL)) / 8.0),
      dropRng_(RandomU32()),
      onVideoDrop_(std::move(onVideoDrop)),
      bucket_(targetRate_ * kPaceFactor, kBurstBytes, Now()),
      sampleStart_(Now()),
      rtxBucket_(targetRate_ * kRtxShare, targetRate_ * kRtxShare * 0.2, Now()) {
    char v[16] = {};
    const DWORD n = GetEnvironmentVariableA("ATVM_DROP_VIDEO_PCT", v, sizeof(v));
    if (n > 0 && n < sizeof(v)) dropPercent_ = std::clamp(strtod(v, nullptr), 0.0, 100.0);
    pacerTimer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                         TIMER_ALL_ACCESS);
    if (!pacerTimer_) pacerTimerError_ = GetLastError();
    waitMs_.reserve(kWaitSamples);
    pacer_ = std::thread([this] { PaceLoop(); });
    rtcpReader_ = std::thread([this] { RtcpLoop(); });
}

MediaUdpSender::~MediaUdpSender() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stopped_ = true;
        pending_.clear();
        pendingBytes_ = 0;
    }
    cv_.notify_all();
    rtcpRun_.store(false);
    if (pacer_.joinable()) pacer_.join();
    if (rtcpReader_.joinable()) rtcpReader_.join();
    if (pacerTimer_) CloseHandle(pacerTimer_);
}

MediaUdpSender::Counters MediaUdpSender::counters() const {
    Counters c;
    c.nackRx = nackRx_.load();
    c.rtxTx = rtxTx_.load();
    c.rtxSkip = rtxSkip_.load();
    c.injDrop = injDrop_.load();
    c.paceDrop = paceDrop_.load();
    c.sendErrors = sendErrors_.load();
    c.wireBytes = wireBytes_.load();
    std::vector<double> w;
    {
        std::lock_guard<std::mutex> lk(mu_);
        w = waitMs_;
    }
    if (!w.empty()) {
        std::sort(w.begin(), w.end());
        c.paceWaitP50Ms = w[w.size() / 2];
        c.paceWaitP95Ms = w[std::min(w.size() - 1, static_cast<size_t>(w.size() * 0.95))];
    }
    return c;
}

double MediaUdpSender::ReferenceRate() const {
    std::lock_guard<std::mutex> lk(mu_);
    return std::max(targetRate_, measuredRate_);
}

void MediaUdpSender::AdaptRate(size_t addedBytes, double now) {
    // Kodlayıcı hedefi aşarsa (yüksek entropili içerik) pacer darboğaz olup kare atmasın diye
    // 250 ms'lik örneklerle ölçülen giriş hızına uyar.
    sampleBytes_ += addedBytes;
    const double dt = now - sampleStart_;
    if (dt < 0.25) return;
    const double sample = static_cast<double>(sampleBytes_) / dt;
    measuredRate_ = measuredRate_ == 0 ? sample : measuredRate_ * 0.6 + sample * 0.4;
    sampleStart_ = now;
    sampleBytes_ = 0;
    const double want = std::max(targetRate_, measuredRate_) * kPaceFactor;
    if (std::fabs(want - bucket_.rate()) > bucket_.rate() * 0.1) {
        bucket_.Reconfigure(want, bucket_.capacity(), now);
    }
}

void MediaUdpSender::DropOldest(size_t limit, int* packets, int* aus) {
    // En yeni kare her zaman kalır; atma kare sınırında yapılır. Öndeki kare pacer'da kısmen
    // yollanmış olabilir: kalanı atılır, alıcıdaki yarım kare IDR isteğiyle toparlanır.
    while (pendingBytes_ > limit && !pending_.empty() && pending_.front().au != pending_.back().au) {
        const uint64_t au = pending_.front().au;
        while (!pending_.empty() && pending_.front().au == au) {
            pendingBytes_ -= pending_.front().packet.size();
            pending_.pop_front();
            ++*packets;
        }
        ++*aus;
    }
}

void MediaUdpSender::SendVideo(std::vector<std::vector<uint8_t>> packets) {
    if (packets.empty()) return;
    int droppedPackets = 0;
    int droppedAus = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stopped_) return;
        const double now = Now();
        const uint64_t au = nextAu_++;
        size_t added = 0;
        for (size_t i = 0; i < packets.size(); ++i) {
            added += packets[i].size();
            pending_.push_back({std::move(packets[i]), au, now, i + 1 == packets.size()});
        }
        pendingBytes_ += added;
        AdaptRate(added, now);
        const size_t limit = std::max(kMinQueueLimit,
                                      static_cast<size_t>(bucket_.rate() * kMaxQueueSeconds));
        DropOldest(limit, &droppedPackets, &droppedAus);
    }
    cv_.notify_one();
    if (droppedPackets > 0) PacerDropped(droppedPackets, droppedAus);
}

void MediaUdpSender::PacerDropped(int packets, int aus) {
    paceDrop_ += static_cast<uint32_t>(packets);
    bool report = false;
    {
        std::lock_guard<std::mutex> lk(rtxMu_);
        const double now = Now();
        if (now - lastDropReport_ >= 0.3) {
            lastDropReport_ = now;
            report = true;
        }
    }
    if (report && onVideoDrop_) onVideoDrop_(packets, aus);
}

void MediaUdpSender::SendAudio(const uint8_t* data, size_t len) { RawSend(data, len); }

void MediaUdpSender::PaceLoop() {
    const HANDLE timer = pacerTimer_;
    std::unique_lock<std::mutex> lk(mu_);
    while (!stopped_) {
        if (pending_.empty()) {
            cv_.wait(lk);
            continue;
        }
        const double now = Now();
        const size_t size = pending_.front().packet.size();
        const double wait = bucket_.WaitTime(size, now);
        if (wait > 0) {
            lk.unlock();
            WaitSeconds(timer, std::max(wait, kMinWaitSeconds));
            lk.lock();
            continue;
        }
        bucket_.TryTake(size, now);
        Pending item = std::move(pending_.front());
        pending_.pop_front();
        pendingBytes_ -= size;
        if (item.last) {
            const double ms = (now - item.enqueued) * 1000.0;
            if (waitMs_.size() < kWaitSamples) waitMs_.push_back(ms);
            else waitMs_[waitNext_] = ms;
            waitNext_ = (waitNext_ + 1) % kWaitSamples;
        }
        lk.unlock();
        TransmitVideo(item.packet);
        lk.lock();
    }
    lk.unlock();
}

void MediaUdpSender::TransmitVideo(const std::vector<uint8_t>& packet) {
    const uint16_t seq = static_cast<uint16_t>((packet[2] << 8) | packet[3]);
    ring_.Store(packet.data(), packet.size(), seq);
    if (dropPercent_ > 0 && std::uniform_real_distribution<double>(0.0, 100.0)(dropRng_) < dropPercent_) {
        ++injDrop_;
        return;
    }
    RawSend(packet.data(), packet.size());
}

void MediaUdpSender::RawSend(const uint8_t* data, size_t len) {
    // Kilit yok: datagram soketinde her send() tek bir paketi bütün olarak yazar; pacer,
    // RTCP okuyucu ve ses iş parçacığının eşzamanlı çağrısı paketleri karıştırmaz.
    wireBytes_ += len;
    if (send(sock_, reinterpret_cast<const char*>(data), static_cast<int>(len), 0) == SOCKET_ERROR) {
        ++sendErrors_;
    }
}

void MediaUdpSender::RtcpLoop() {
    uint8_t buf[2048];
    while (rtcpRun_.load()) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock_, &rfds);
        timeval tv { 0, 50000 };   // 50 ms yoklama: durdurmada join gecikmesi sınırı
        if (select(0, &rfds, nullptr, nullptr, &tv) <= 0) continue;
        const int n = recv(sock_, reinterpret_cast<char*>(buf), sizeof(buf), 0);
        if (n > 0) HandleFeedback(buf, n);
    }
}

void MediaUdpSender::HandleFeedback(const uint8_t* b, int len) {
    // RFC 4585 Generic NACK (RTPFB, PT=205, FMT=1); bileşik gönderide bozuk/kısa kısım atlanır.
    const uint64_t nowNs = NowNs();
    std::vector<uint8_t> rtx;
    auto resend = [&](uint16_t seq) {
        if (!ring_.FetchForRetransmit(seq, nowNs, kMinRtxIntervalNs, rtx)) {
            ++rtxSkip_;
            return;
        }
        const double ref = ReferenceRate();
        bool ok = false;
        {
            std::lock_guard<std::mutex> lk(rtxMu_);
            const double now = Now();
            rtxBucket_.Reconfigure(ref * kRtxShare, ref * kRtxShare * 0.2, now);
            ok = rtxBucket_.TryTake(rtx.size(), now);
        }
        if (!ok) {
            ++rtxSkip_;
            return;
        }
        ++rtxTx_;
        RawSend(rtx.data(), rtx.size());
    };
    int off = 0;
    while (off + 4 <= len) {
        const uint8_t version = b[off] >> 6;
        const uint8_t fmt = b[off] & 0x1F;
        const uint8_t pt = b[off + 1];
        const int size = ((static_cast<int>(b[off + 2]) << 8 | b[off + 3]) + 1) * 4;
        if (version != 2 || size < 4 || off + size > len) break;
        if (pt == 205 && fmt == 1 && size >= 12) {
            ++nackRx_;
            const uint32_t media = (static_cast<uint32_t>(b[off + 8]) << 24) |
                                   (static_cast<uint32_t>(b[off + 9]) << 16) |
                                   (static_cast<uint32_t>(b[off + 10]) << 8) |
                                   static_cast<uint32_t>(b[off + 11]);
            if (media == videoSsrc_) {
                for (int i = off + 12; i + 4 <= off + size; i += 4) {
                    const uint16_t pid = static_cast<uint16_t>((b[i] << 8) | b[i + 1]);
                    const uint16_t blp = static_cast<uint16_t>((b[i + 2] << 8) | b[i + 3]);
                    resend(pid);
                    for (int k = 0; k < 16; ++k) {
                        if (blp & (1u << k)) resend(static_cast<uint16_t>(pid + k + 1));
                    }
                }
            }
        }
        off += size;
    }
}

SessionEpoch SessionEpoch::Now(double hostSeconds) {
    // Base'ler rastgele (RFC 3550); görüntü ve ses kendi saatini taşır.
    return SessionEpoch(hostSeconds, RandomU32(), RandomU32());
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

RtpAudioSender::RtpAudioSender(MediaUdpSender& out, uint32_t ssrc, const SessionEpoch& epoch)
    : out_(out), ssrc_(ssrc), epoch_(epoch), sequence_(static_cast<uint16_t>(RandomU32())),
      timeline_(epoch) {}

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
    out_.SendAudio(buf.data(), buf.size());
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

RtpVideoSender::RtpVideoSender(MediaUdpSender& out, uint32_t ssrc, uint8_t payloadType,
                               const SessionEpoch& epoch)
    : out_(out), ssrc_(ssrc), payloadType_(payloadType), epoch_(epoch),
      sequence_(static_cast<uint16_t>(RandomU32())) {}

void RtpVideoSender::Packet(Packets& out, const uint8_t* fuHeader, const uint8_t* payload,
                            size_t len, uint32_t timestamp, bool marker) {
    // Kafa + yük tek datagramda: ikinci sendto ayrı paket olurdu, TV'de yalan söyler.
    const size_t fuLen = fuHeader ? 2 : 0;
    std::vector<uint8_t> buf(kHeaderSize + fuLen + len);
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
    if (fuLen) memcpy(p + kHeaderSize, fuHeader, fuLen);
    if (len) memcpy(p + kHeaderSize + fuLen, payload, len);
    ++sequence_;
    ++packetsSent_;
    bytesSent_ += buf.size();
    out.push_back(std::move(buf));
}

void RtpVideoSender::SendFragments(Packets& out, const uint8_t* nalu, size_t len,
                                   uint32_t timestamp, bool marker) {
    const uint8_t nri = nalu[0] & 0x60;
    const uint8_t nalType = nalu[0] & 0x1F;
    const uint8_t* body = nalu + 1;
    const size_t bodyLen = len - 1;
    const size_t chunk = kMaxPayload - 2;
    size_t offset = 0;
    while (offset < bodyLen) {
        const size_t n = std::min(chunk, bodyLen - offset);
        const bool last = (offset + n == bodyLen);
        const uint8_t fu[2] = {
            static_cast<uint8_t>(28 | nri),
            static_cast<uint8_t>((offset == 0 ? 0x80 : 0x00) | (last ? 0x40 : 0x00) | nalType)};
        Packet(out, fu, body + offset, n, timestamp, marker && last);
        offset += n;
    }
}

size_t RtpVideoSender::SendAnnexB(const uint8_t* au, size_t len, double hostSeconds) {
    // NAL başlarına böl (00 00 01 ya da 00 00 00 01; Annex-B SPS/PPS+idr tek buffer'dadır).
    // NAL, sonrakinin başlangıç kodunun ilk baytında biter: 4 baytlık kodda "başlangıç − 3"
    // sınırı NAL'in sonuna fazladan bir 0x00 ekliyordu (Mac splitAnnexB'de hâlâ öyle).
    struct Start { size_t payload; size_t code; };
    std::vector<Start> starts;
    size_t i = 0;
    while (i + 2 < len) {
        if (au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 1) { starts.push_back({i + 3, i}); i += 3; }
        else if (i + 3 < len && au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 0 && au[i + 3] == 1) {
            starts.push_back({i + 4, i}); i += 4;
        } else {
            ++i;
        }
    }
    if (starts.empty()) return 0;
    const uint32_t ts = epoch_.VideoTimestamp(hostSeconds);
    std::vector<std::pair<const uint8_t*, size_t>> nalus;
    for (size_t k = 0; k < starts.size(); ++k) {
        const size_t begin = starts[k].payload;
        const size_t end = (k + 1 < starts.size()) ? starts[k + 1].code : len;
        if (end > begin) nalus.push_back({au + begin, end - begin});
    }
    const size_t before = bytesSent_;
    Packets packets;
    for (size_t k = 0; k < nalus.size(); ++k) {
        const bool marker = (k == nalus.size() - 1);
        if (nalus[k].second <= static_cast<size_t>(kMaxPayload)) {
            Packet(packets, nullptr, nalus[k].first, nalus[k].second, ts, marker);
        } else {
            SendFragments(packets, nalus[k].first, nalus[k].second, ts, marker);
        }
    }
    out_.SendVideo(std::move(packets));
    return bytesSent_ - before;
}

}  // namespace atvm
