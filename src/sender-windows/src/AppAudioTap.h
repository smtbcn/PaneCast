// PaneCast — Windows yayıncısı: YALNIZ yayındaki pencerenin sürecinin sesi.
//
// ADR-007: ses uygulama bazlıdır, sistem karışımı değildir. Windows'ta bunun resmî yolu,
// hedef sürecin WASAPI oturum GUID'iyle açılan oturum-loopback'idir:
// `IAudioClient::Initialize(SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, …, mixFormat, &oturum)`
// (SDK 10.0.26100: bayrak um\AudioSessionTypes.h:133, oturum sayacı um\audiopolicy.h:1159).
//
// Pencere sahibi ile ses üreten süreç aynı olmayabilir (Chrome: pencere ana süreçte,
// ses render sürecinde). Bu yüzden süreç AĞACI izlenir, bulunan her oturum ayrı yakalanır
// ve karıştırılır — Mac tarafının "süreç kümesi" davranışının karşılığı.
//
// Çıkış: 48 kHz / 2 kanal / 16-bit, interleaved, ağ sıralı değil (dönüşümü RtpAudioSender
// yapar). Cihaz karışım formatı 48 kHz değilse doğrusal yeniden örnekleme uygulanır.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace atvm {

class AppAudioTap {
public:
    static constexpr int kRate = 48000;
    static constexpr int kChannels = 2;

    /// interleaved S16 stereo; hostSeconds = bloğun İLK örneğinin yakalanma anı (QPC saniye).
    using PcmFn = std::function<void(const int16_t* pcm, size_t frames, double hostSeconds)>;
    using LogFn = std::function<void(const std::string&)>;

    AppAudioTap() = default;
    ~AppAudioTap();
    AppAudioTap(const AppAudioTap&) = delete;
    AppAudioTap& operator=(const AppAudioTap&) = delete;

    /// Aygıttaki WASAPI oturumları: pid, sistem sesleri mi, bu bilgisayarda susturulmuş mu.
    /// Yakalamanın neden oturum bulamadığı ve susturmanın gerçekten uygulanıp uygulanmadığı
    /// ancak böyle ayrıştırılır (test aracı koşar, arayüz göstermez).
    struct SessionInfo {
        DWORD pid = 0;
        bool systemSounds = false;
        bool muted = false;
    };
    static std::vector<SessionInfo> ProbeSessions(std::string* err);

    /// rootPid ağacı için yakalamayı açar. Cihaz/oturum bulunamazsa false + neden.
    /// `muteLocal`: yakalanan oturumları bu bilgisayarda susturur (Mac'in `muteLocally`
    /// karşılığı). AÇIK geçilir: ölçülen sonuç susturmanın loopback verisini de kestiği
    /// yöndeyse yayın yolu kapalı kalmak zorundadır (aşağıdaki RestoreMute'a bak).
    bool Start(DWORD rootPid, PcmFn onPcm, LogFn log, std::string* err, bool muteLocal);

    /// Bir önceki koşumun bıraktığı susturmayı geri alır (kullanıcının kendi durumuna döner).
    /// Yakalayan süreç çöker/kapatılırsa oturum susturulmuş kalır; bu onu temizler.
    static int RestoreMute(DWORD rootPid, std::string* err);
    void Stop();

    struct Snapshot {
        bool running = false;
        int sessions = 0;            // şu anda yakalanan oturum sayısı
        int mutedSessions = 0;       // yayın sırasında bu bilgisayarda susturulan oturum
        int treePids = 0;            // süreç ağacındaki pid sayısı
        long long blocks = 0;        // üretilen 240-örneklik blok sayısı
        long long silentBlocks = 0;  // oturum var ama ses yok (eşik tanısı)
        /// Aygıtın SÜREKSİZLİK bildirdiği paket sayısı. Her biri kuyruğu sıfırlar → medyada
        /// boşluk → TV'de tık. Alıcının dalga-sürekliği sayacının (aJump) kaynağı ayırt eder.
        long long discontinuities = 0;
        /// Kuyruk taşması yüzünden atılan çerçeve sayısı (aynı tık sınıfı).
        long long droppedFrames = 0;
        double peak = 0.0;           // son bloğun mutlak tepe değeri 0..1
        std::string lastError;
    };
    Snapshot snapshot() const;

private:
    void Loop();

    DWORD rootPid_ = 0;
    bool muteLocal_ = false;
    PcmFn onPcm_;
    LogFn log_;
    std::atomic<bool> stop_ { false };
    std::thread worker_;
    mutable std::mutex mu_;
    Snapshot snap_;
};

}  // namespace atvm
