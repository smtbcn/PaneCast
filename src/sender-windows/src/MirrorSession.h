// PaneCast — Windows yayıncısı: yayın orkestrasyonu (Mac MirrorEngine MVP karşılığı).
//
// TV `resume` gönderdi → winCore bu sınıfı başlatır: pencere yakalama (WGC, ADR-003),
// D3D11 NV12 donanım H.264 (ADR-005), RTP/UDP + TCP kontrol (ADR-002). Ses izlemede
// MVP kapsamındadır (audio_payload_type=-1; TV bunu SessionParams.from ile bilir).
//
// Hızlandırıcı döngü 60 Hz'de Latest() çeker; yeni seqEncoded yoksa atlar (TV alıcıda
// droppedNotKey davranışıyla uyumlu: soğuk çözücü ilk anahtar kareyi bekler).
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winsock2.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "AppAudioTap.h"
#include "Capture.h"
#include "H264Encoder.h"
#include "Rtp.h"

namespace atvm {

struct MirrorSettings {
    HWND hwnd = nullptr;
    HMONITOR hmon = nullptr;
    std::string mediaHost;
    uint16_t mediaPort = 7602;
    int fps = 60;
    long long bitrate = 12000000;
    int boxWidth = 1920;
    int boxHeight = 1080;
    /// true → pencere/WGC yerine hazır kareler (teşhis; Mac `--source synthetic`).
    bool synthetic = false;
    /// Donanım kodlayıcı adayının sıra numarası (-1: aygıtla açılan ilk). A/B ölçümü için.
    int codecCandidate = -1;
    /// Pencere yayınında hedef pencerenin sürecinin (ve çocuklarının) sesi yakalanır — ADR-007.
    /// Süreç AppAudioTap::TargetPid ile seçilir; Explorer penceresinde ses kapalı kalır.
    bool audio = false;
    /// Ekran (monitör) yayınında ses kaynağı: bizim süreç ağacımız dışındaki bütün uygulamalar
    /// (process loopback EXCLUDE). Mac TV ekranı modunda o ekrandaki uygulamaların sesini taşır;
    /// Windows'ta ses uç noktası ekran bazlı olmadığından karşılığı budur. `audio` ile birlikte.
    bool audioAllButSelf = false;
    /// Ses yalnız TV'den gelir (Mac `muteLocally` karşılığı). Windows'ta oturum susturması
    /// yakalamayı da susturur (ölçüldü 05.12.2026: TV'ye -240 dBFS); bu yüzden oturum
    /// kısılır ve yakalama aynı oranda büyütülür (AppAudioTap kDuck). Süreç öldürülürse kısık
    /// düzey Windows'un uygulama ayarında kalır: winApp'in bir sonraki açılışı, yayın taraması
    /// ya da `winCore unmute` geri açar.
    bool muteLocalAudio = true;
    std::function<void(const std::string&)> onLog;
};

class MirrorSession {
public:
    MirrorSession() = default;
    ~MirrorSession();
    MirrorSession(const MirrorSession&) = delete;
    MirrorSession& operator=(const MirrorSession&) = delete;

    /// Yayınlama hattını kurar ve hızlandırıcı iş parçacığını koşar. Medya, OpenMedia()
    /// çağrılana dek ağa çıkmaz (Mac gibi TV `started` demeden paket gönderilmez).
    /// Yayın zaten sürüyorsa false döner.
    bool Start(ID3D11Device* dev, const MirrorSettings& settings, std::string* err);
    /// TV `started` dedi: görüntü ve ses gönderilmeye başlar, ilk kare anahtar karedir.
    void OpenMedia();
    /// TV'nin idr_request'i: sonraki kare anahtar kare.
    void RequestKeyframe();
    /// Yayın sırasında hedefi kesintisiz değiştirir (pencere veya monitör). Başarısızsa
    /// eski hedef yayında kalır.
    bool SwitchTarget(HWND hwnd, HMONITOR hmon = nullptr);
    /// kaynak bırakma sırası (ADR kuralları): yakalama → kodlayıcı → soket.
    void Stop();

    bool running() const { return running_; }
    /// Pacer kendi kendine durduysa (kaynak pencere kapandı ya da istisna) arayüz de yayını
    /// sonlandırıp TV'ye bildirmeli: bu ayrım yoksa UI "yayında" görünmeye devam eder.
    /// Bu durumda running() da false olur.
    bool selfStopped() const { return selfStopped_.load(); }
    uint32_t videoRtpBase() const { return epoch_.videoBase(); }
    /// `start.ssrc`: alıcı bu değerle RTP akışını kilitler (0 = alıcı test moduna düşer).
    uint32_t videoSsrc() const { return ssrc_; }

    // Ses (L16/PT97, 48 kHz stereo): alıcı `start` mesajındaki alanlarla kilitlenir.
    bool audioEnabled() const { return audioOn_.load(); }
    uint32_t audioSsrc() const { return audioSsrc_; }
    uint32_t audioRtpBase() const { return epoch_.audioBase(); }
    AppAudioTap::Snapshot audioStats() const { return audio_.snapshot(); }
    uint32_t audioPacketsSent() const { return audioPackets_.load(); }
    /// Sesin TV'ye gitmeme nedeni (`audio` istendiği hâlde): açılış sonucu ya da yayın sırasında
    /// yakalayıcının bildirdiği durum.
    AppAudioTap::Problem audioProblem() const;
    /// Yalnız ses yakalayıcısını durdurur ve yerel düzeyleri geri kurar (oturum kapanışı).
    /// Yayın kilidine girmez: kapanış yolu Stop/SwitchTarget'ı bekleyen bir iş parçacığına
    /// takılmasın.
    void StopAudio() { audio_.Stop(); }

    // Telemetri: kodlama gecikmesi ve hattan geçen paketler.
    double encodeP50Ms() const;
    double encodeP95Ms() const;
    /// Yakalama gecikmesi (Mac Dashboard `captureP50` karşılığı): WGC karesinin
    /// SystemRelativeTime'ı → kodlayıcıya verildiği an, ms; son 600 yeni kare. Örnek yoksa 0.
    double captureP50Ms() const;
    double captureP95Ms() const;
    int encodedFrames() const;
    uint32_t rtpPacketsSent() const;
    size_t rtpBytesSent() const;
    /// NACK / yeniden gönderim / pacer sayaçları; yayın yokken sıfır.
    MediaUdpSender::Counters transportCounters() const;

    const EncodeProfile& profile() const { return profile_; }
    /// Gerçekte açılan donanım kodlayıcı (UI durum kartı ve telemetri için).
    std::string codecName() const {
        std::lock_guard<std::mutex> ek(encMu_);
        return encoder_.codecName();
    }
    std::string error() const { return error_; }

private:
    void PaceLoop();
    void PaceBody();   // PaceLoop'un sarmalanmış gövdesi
    void OnEncodedAccessUnit(const uint8_t* au, size_t len, int frameIndex, bool key);
    void OpenSocket(std::string* err);
    void CloseSocket();
    bool StartAudio(DWORD pid, std::string* err);
    void StopLocked();

    /// Start/Stop/SwitchTarget aynı anda koşamaz: UI, TV'nin başlattığı yol ve işçi iş
    /// parçacığı üçü de bu girişleri çağırıyor.
    std::mutex lifeMu_;
    MirrorSettings settings_;
    EncodeProfile profile_;
    SessionEpoch epoch_;
    uint32_t ssrc_ = 0;
    std::atomic<bool> running_{false};
    std::thread pace_;
    std::string error_;
    H264Encoder encoder_;
    /// Kaynak boyutu değişince pace iş parçacığı kodlayıcıyı yeniden açar; UI/telemetri
    /// okuyucuları (codecName, encodeP50Ms...) değişim sırasında bu kilidi bekler.
    mutable std::mutex encMu_;
    ID3D11Device* dev_ = nullptr;   // yeniden açılış için (aygıtın sahibi çağıran)
    ScreenCapture capture_;
    SOCKET sock_ = INVALID_SOCKET;
    /// Telemetri okuyucusu (arayüz iş parçacığı) ile Stop arasında media_ ömrünü korur.
    mutable std::mutex mediaMu_;
    std::unique_ptr<MediaUdpSender> media_;
    std::unique_ptr<RtpVideoSender> sender_;
    std::unique_ptr<RtpAudioSender> audioSender_;
    AppAudioTap audio_;
    uint32_t audioSsrc_ = 0;
    DWORD audioPid_ = 0;
    std::atomic<bool> audioOn_ { false };
    std::atomic<int> audioProblem_ { static_cast<int>(AppAudioTap::Problem::None) };
    std::atomic<bool> selfStopped_ { false };
    std::atomic<bool> mediaOpen_ { false };
    std::atomic<bool> keyframeWanted_ { false };
    std::atomic<uint32_t> audioPackets_ { 0 };
    std::atomic<int> rtpPackets_{0};
    std::atomic<size_t> rtpBytes_{0};
    // Kare no → RTP damgasının anı (HostSeconds; 0 = yazılmadı). Pace döngüsü kodlamadan önce
    // yazar, kodlayıcı çıkış iş parçacığı okur.
    static constexpr int kFrameRing = 256;
    std::atomic<double> frameStamp_[kFrameRing] = {};
    void NoteCaptureLatency(int64_t frameTime100ns);
    double CapturePercentile(int pct) const;
    static constexpr int kCapLatWindow = 600;
    mutable std::mutex capLatMu_;
    double capLat_[kCapLatWindow] = {};
    int capLatCount_ = 0;
    int capLatHead_ = 0;
};

}  // namespace atvm
