// PaneCast — Windows yayıncısı: modem (UPnP IGD) WAN yükü yoklaması.
//
// Mac tarafındaki ModemLoad + UpnpIgd davranışının karşılığı, kendi ince uygulamamızla
// (ADR-001: üçüncü taraf UPnP SDK/başka fork yok). Yalnız salt-okunur Get* eylemleri
// kullanılır — modemin ayarına dokunulmaz. Yanıt vermeyen modeme ısrar etmemek için
// keşif denemeleri geri çekilmeli (Mac'te ölçülen politika: 2 sn aralık, 5 sn'den
// katlayarak 60 sn tavan); aksi halde saniyede bir SSDP yayını komşulara gürültü demek.
//
// Geçiş adresi yalnız bellekte durur: günlüğe ve depoya yazılmaz.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

namespace atvm {

class ModemLoad {
public:
    enum class State { Off, Searching, Unreachable, Ready };

    struct Snapshot {
        State state = State::Off;
        bool hasRates = false;
        bool hasCapacity = false;
        double wanDownMbps = 0, wanUpMbps = 0;
        double capDownMbps = 0, capUpMbps = 0;
        std::string accessType = "-";
        int rounds = 0;
        int discoveryAttempts = 0;
        /// Son keşif turunda gelen SSDP karesi ve LOCATION başlığı sayısı:
        /// "modem yanıt vermiyor" ile "yanıt geldi ama IGD değil" ayrımı için.
        int ssdpDatagrams = 0, ssdpLocations = 0;
    };

    ModemLoad() = default;
    ~ModemLoad();
    ModemLoad(const ModemLoad&) = delete;
    ModemLoad& operator=(const ModemLoad&) = delete;

    /// Yoklama açılır/kapanır. Kapanışta sayılar temizlenir (uydurma değer gösterilmez).
    void SetEnabled(bool on);
    Snapshot snapshot() const;

private:
    void Loop();
    /// Bir tur: keşif gerekiyorsa keşif, sonra sayaç ve kapasite okuma. Başarıda true.
    bool PollOnce();

    std::atomic<bool> enabled_ { false };
    std::atomic<bool> quit_ { false };
    std::thread worker_;
    mutable std::mutex mu_;
    State state_ = State::Off;
    std::string controlUrl_, serviceType_, accessType_ = "-";
    bool haveCapacity_ = false, haveRates_ = false;
    double capDown_ = 0, capUp_ = 0, wanDown_ = 0, wanUp_ = 0;
    unsigned long long lastSent_ = 0, lastRecv_ = 0;
    bool haveLast_ = false;
    long long lastAtMs_ = 0;
    int rounds_ = 0, attempts_ = 0, missStreak_ = 0, ssdpDatagrams_ = 0, ssdpLocations_ = 0;
    long long retryAtMs_ = 0, lastRoundAtMs_ = -1;
};

}  // namespace atvm
