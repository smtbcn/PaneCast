// PaneCast — Windows yayıncısı: YALNIZ yayındaki pencerenin sürecinin sesi.
//
// ADR-007: ses uygulama bazlıdır, sistem karışımı değildir. Windows'ta bunun yolu process
// loopback'tir (`ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK)`,
// INCLUDE_TARGET_PROCESS_TREE): pencere sahibi ile ses üreten süreç aynı olmayabilir
// (Chrome: pencere ana süreçte, ses render sürecinde), süreç ağacının tamamı yakalanır —
// Mac tarafının "süreç kümesi" davranışının karşılığı. Oturum GUID'iyle açılan LOOPBACK
// bunu yapmaz: uç noktanın bütün karışımını yakalar.
//
// Çıkış: 48 kHz / 2 kanal / 16-bit, interleaved, ağ sıralı değil (dönüşümü RtpAudioSender
// yapar). Motor yakalamayı doğrudan 48 kHz stereo float verir.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <atomic>
#include <condition_variable>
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

    /// Sesin TV'ye gitmeme nedeni (arayüz uyarısı için).
    enum class Problem {
        None,
        Unavailable,   // process loopback açılamadı ya da yeniden açılamıyor
        Shell,         // pencere Windows kabuğunun (Explorer): ağacı bütün uygulamaları kapsar
        MixerMuted,    // uygulama ses karıştırıcıda susturulmuş: kaynak sessiz, yakalama da
    };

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
        float volume = 1.f;
    };
    static std::vector<SessionInfo> ProbeSessions(std::string* err);

    /// Pencerenin sesinin yakalanacağı süreç: pencere sahibi, UWP'de çerçeve ana bilgisayarı
    /// (ApplicationFrameHost) yerine içindeki uygulamanın süreci. Pencere Windows kabuğunun
    /// (Explorer) ise 0 döner: onun süreç ağacı bütün uygulamaları kapsar, ADR-007'ye aykırı
    /// olur. 0'da `why` nedeni taşır.
    static DWORD TargetPid(HWND hwnd, std::string* why);

    /// rootPid ağacı için yakalamayı açar ve açılışın gerçek sonucunu döner (hata `err`'de ve
    /// `snapshot().lastError`'da). `muteLocal`: ses yalnız TV'de (Mac'in `muteLocally`
    /// karşılığı). Windows oturumu susturunca yakalama da susar; bu yüzden oturum düzeyi -100 dB'e
    /// kısılır ve yakalama aynı oranda geri büyütülür (AppAudioTap.cpp kDuck). Yayın bitince düzey
    /// geri gelir. `excludeRoot`: yakalanan küme rootPid ağacının DIŞIDIR (EXCLUDE kipi; ekran
    /// yayınında rootPid = bizim süreç → bütün uygulamalar bizim hariç); kısma da o kümeye, sistem
    /// sesleri oturumu dahil, uygulanır.
    bool Start(DWORD rootPid, PcmFn onPcm, LogFn log, std::string* err, bool muteLocal,
               bool excludeRoot = false);

    /// Çöken/öldürülen bir koşumun kısık bıraktığı oturum düzeylerini geri kurar; eski
    /// sürümlerin hedef ağaçta bıraktığı susturmayı da kaldırır. rootPid 0 → bütün oturumlar.
    static int RestoreLocal(DWORD rootPid, std::string* err);
    /// Yakalama biter ve yerel düzeyler geri kurulmuş olarak döner. Birden çok iş parçacığından
    /// çağrılabilir (kapanış yolu ile yayın durdurma aynı anda gelebilir).
    void Stop();

    struct Snapshot {
        bool running = false;
        int sessions = 0;            // şu anda yakalanan oturum sayısı
        int mutedSessions = 0;       // yayın sırasında bu bilgisayarda kısılan oturum
        int treePids = 0;            // süreç ağacındaki pid sayısı
        long long blocks = 0;        // üretilen 240-örneklik blok sayısı
        long long silentBlocks = 0;  // oturum var ama ses yok (eşik tanısı)
        /// Aygıtın SÜREKSİZLİK bildirdiği paket sayısı. Her biri kuyruğu sıfırlar → medyada
        /// boşluk → TV'de tık. Alıcının dalga-sürekliği sayacının (aJump) kaynağı ayırt eder.
        long long discontinuities = 0;
        /// Kuyruk taşması yüzünden atılan çerçeve sayısı (aynı tık sınıfı).
        long long droppedFrames = 0;
        /// Kısılmamış ses karıştığı için TV'ye sessiz gönderilen yakalama paketi sayısı.
        long long guardDrops = 0;
        /// Yakalama istemcisinin yeniden açılma sayısı (hata ya da varsayılan aygıt değişimi).
        int reopens = 0;
        Problem problem = Problem::None;
        double peak = 0.0;           // son bloğun mutlak tepe değeri 0..1
        std::string lastError;
    };
    Snapshot snapshot() const;

private:
    void Loop();
    void SignalInit(int state);
    void UpdateProblemLocked();

    DWORD rootPid_ = 0;
    bool muteLocal_ = false;
    bool exclude_ = false;
    PcmFn onPcm_;
    LogFn log_;
    std::atomic<bool> stop_ { false };
    std::thread worker_;
    /// Start/Stop aynı anda koşamaz (UI, kapanış ve işçi iş parçacığı çağırabilir).
    std::mutex lifeMu_;
    std::mutex initMu_;
    std::condition_variable initCv_;
    int initState_ = 0;              // 0 bekliyor, 1 açıldı, 2 açılamadı
    mutable std::mutex mu_;
    Snapshot snap_;
    bool lostCapture_ = false;
    bool mixerMuted_ = false;
};

}  // namespace atvm
