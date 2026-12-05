#include "Discover.h"

#include "Host.h"
#include "Net.h"
#include "Text.h"

#include <ws2tcpip.h>

#include <algorithm>
#include <mutex>

#pragma comment(lib, "dnsapi.lib")

namespace atvm {
namespace {
constexpr DWORD kRegisterWaitMs = 5000;
constexpr DWORD kDeregisterWaitMs = 2000;
constexpr size_t kMaxBrowsed = 16;
constexpr wchar_t kTvService[] = L"_atvm._tcp.local";

// Geri çağrı bağlamları yığında ve iki sahipli (çağıran + DNS geri çağrısı): son bırakan siler.
// İptal, geri çağrıyı ERROR_CANCELLED ile çağırıyor (ölçüldü 05.12.2026: Cancel dönmeden, aynı
// iş parçacığında); yine de bağlamın ömrü bir bekleme süresine bağlanmaz. Geç ya da hiç gelmeyen
// geri çağrı serbest kalmış belleğe yazamaz; en kötü durumda küçük bir bağlam sızar.
struct BrowseCtx {
    std::atomic<int> refs {2};
    std::atomic<bool> finished {false};
    std::mutex mu;
    std::vector<std::wstring> instances;
};

struct ResolveCtx {
    std::atomic<int> refs {2};
    std::atomic<bool> finished {false};
    std::wstring name;   // istek sürdükçe QueryName bu belleği gösterir
    HANDLE done = nullptr;
    std::mutex mu;
    std::string host;
};

void Release(BrowseCtx* c) {
    if (c->refs.fetch_sub(1) == 1) delete c;
}

void Release(ResolveCtx* c) {
    if (c->refs.fetch_sub(1) != 1) return;
    if (c->done != nullptr) CloseHandle(c->done);
    delete c;
}

VOID WINAPI OnBrowse(DWORD status, PVOID ctx, PDNS_RECORD rec) {
    auto* c = static_cast<BrowseCtx*>(ctx);
    for (PDNS_RECORD r = rec; r != nullptr; r = r->pNext) {
        const auto* w = reinterpret_cast<const DNS_RECORDW*>(r);
        if (w->wType != DNS_TYPE_PTR || w->Data.PTR.pNameHost == nullptr) continue;
        std::lock_guard<std::mutex> lk(c->mu);
        if (std::find(c->instances.begin(), c->instances.end(), w->Data.PTR.pNameHost) ==
            c->instances.end())
            c->instances.emplace_back(w->Data.PTR.pNameHost);
    }
    if (rec != nullptr) DnsRecordListFree(rec, DnsFreeRecordList);
    // Tarama yalnız iptalle biter: son geri çağrı ERROR_CANCELLED taşır (ölçüldü).
    if (status == ERROR_CANCELLED && !c->finished.exchange(true)) Release(c);
}

VOID WINAPI OnResolve(DWORD status, PVOID ctx, PDNS_SERVICE_INSTANCE inst) {
    auto* c = static_cast<ResolveCtx*>(ctx);
    if (inst != nullptr) {
        if (status == ERROR_SUCCESS && inst->ip4Address != nullptr) {
            in_addr a {};
            a.S_un.S_addr = *inst->ip4Address;
            char buf[INET_ADDRSTRLEN] = {};
            if (inet_ntop(AF_INET, &a, buf, sizeof(buf)) != nullptr) {
                std::lock_guard<std::mutex> lk(c->mu);
                c->host = buf;
            }
        }
        DnsServiceFreeInstance(inst);
    }
    // Çözme tek geri çağrıyla biter (başarı, hata ya da iptal).
    if (c->finished.exchange(true)) return;
    SetEvent(c->done);
    Release(c);
}
}  // namespace

std::vector<BrowsedTv> BrowseTvs(double seconds, const std::atomic<bool>& quit) {
    std::vector<BrowsedTv> found;
    auto* bc = new BrowseCtx();
    DNS_SERVICE_BROWSE_REQUEST br = {};
    br.Version = DNS_QUERY_REQUEST_VERSION1;
    br.QueryName = kTvService;
    br.pBrowseCallback = OnBrowse;
    br.pQueryContext = bc;
    DNS_SERVICE_CANCEL bcancel = {};
    if (DnsServiceBrowse(&br, &bcancel) != DNS_REQUEST_PENDING) {
        if (!bc->finished.exchange(true)) Release(bc);   // istek açılmadı: geri çağrının payı
        Release(bc);
        return found;
    }
    for (int i = 0, n = static_cast<int>(seconds * 10); i < n && !quit.load(); ++i) Sleep(100);
    DnsServiceBrowseCancel(&bcancel);
    std::vector<std::wstring> names;
    {
        std::lock_guard<std::mutex> lk(bc->mu);
        names = bc->instances;
    }
    Release(bc);
    if (quit.load()) return found;
    if (names.size() > kMaxBrowsed) names.resize(kMaxBrowsed);

    std::vector<ResolveCtx*> rc;
    std::vector<DNS_SERVICE_CANCEL> rcancel(names.size());
    for (size_t i = 0; i < names.size(); ++i) {
        auto* c = new ResolveCtx();
        c->name = names[i];
        c->done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        DNS_SERVICE_RESOLVE_REQUEST rr = {};
        rr.Version = DNS_QUERY_REQUEST_VERSION1;
        rr.QueryName = const_cast<PWSTR>(c->name.c_str());
        rr.pResolveCompletionCallback = OnResolve;
        rr.pQueryContext = c;
        if (c->done == nullptr || DnsServiceResolve(&rr, &rcancel[i]) != DNS_REQUEST_PENDING) {
            if (!c->finished.exchange(true)) Release(c);   // istek açılmadı: geri çağrının payı
        }
        rc.push_back(c);
    }
    // Hepsi birlikte en çok 2 sn beklenir; kapanış beklemeyi 100 ms içinde keser.
    const ULONGLONG until = GetTickCount64() + 2000;
    for (ResolveCtx* c : rc) {
        while (!c->finished.load() && !quit.load() && GetTickCount64() < until)
            WaitForSingleObject(c->done, 100);
    }
    // Bitmeyenler topluca iptal edilir; beklenmez (bağlam geri çağrıyla yaşar).
    for (size_t i = 0; i < rc.size(); ++i)
        if (!rc[i]->finished.load()) DnsServiceResolveCancel(&rcancel[i]);
    for (size_t i = 0; i < rc.size(); ++i) {
        std::string host;
        {
            std::lock_guard<std::mutex> lk(rc[i]->mu);
            host = rc[i]->host;
        }
        Release(rc[i]);
        if (host.empty() || quit.load()) continue;
        std::string label;
        for (wchar_t ch : names[i]) {
            if (ch == L'.') break;
            label.push_back(ch < 0x80 ? static_cast<char>(ch) : '?');
        }
        const bool dup = std::any_of(found.begin(), found.end(),
                                     [&](const BrowsedTv& f) { return f.host == host; });
        if (!dup) found.push_back({label, host});
    }
    return found;
}

VOID WINAPI SenderRegistrar::OnRegister(DWORD status, PVOID ctx, PDNS_SERVICE_INSTANCE) {
    auto* self = static_cast<SenderRegistrar*>(ctx);
    if (self == nullptr) return;
    InterlockedExchange(&self->status_, static_cast<LONG>(status));
    if (self->done_ != nullptr) SetEvent(self->done_);
}

SenderRegistrar::~SenderRegistrar() {
    Stop();
    if (done_ != nullptr) { CloseHandle(done_); done_ = nullptr; }
}

bool SenderRegistrar::Publish(const std::string& instanceName, uint16_t port) {
    if (active_) return true;
    error_.clear();

    lan_ = PrimaryLanAddress();
    IP4_ADDRESS ip4 = 0;
    if (!lan_.empty()) {
        in_addr a = {};
        if (InetPtonA(AF_INET, lan_.c_str(), &a) == 1) ip4 = a.S_un.S_addr;   // ağ bayt sırası
    }

    const std::string full = instanceName + "._atvm-sender._tcp.local";
    // pHostName SDK'da `_In_` (zorunlu), `_In_opt_` değil: NULL verilince örnek sessizce
    // NULL dönüyor ve GetLastError 0 kalıyor (ölçüldü 31.10.2026, winCore regtest varyant A/B).
    const std::wstring wFull = Wide(full);
    const std::wstring wHost = Wide(HostName() + ".local");
    // wPort host bayt sırasında bekleniyor: htons ile verilince SRV 47645 yayımladı
    // (= 0xBA1D, 7610'un ters çevrilmişi) ve dns-sd -L yanlış portu gösterdi (ölçüldü).
    instance_ = DnsServiceConstructInstance(wFull.c_str(), wHost.c_str(),
                                            ip4 != 0 ? &ip4 : nullptr, nullptr,
                                            port, 0, 0, 0, nullptr, nullptr);
    if (instance_ == nullptr) { error_ = "DnsServiceConstructInstance örnek üretmedi"; return false; }
    if (done_ == nullptr) done_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (done_ == nullptr) { error_ = "tamamlanma olayı açılamadı"; return false; }

    req_.Version = DNS_QUERY_REQUEST_VERSION1;
    req_.InterfaceIndex = 0;                       // 0 = bütün arayüzler
    req_.pServiceInstance = instance_;
    req_.pRegisterCompletionCallback = &SenderRegistrar::OnRegister;
    req_.pQueryContext = this;
    req_.hCredentials = nullptr;
    req_.unicastEnabled = FALSE;                   // yalnız mDNS; tek-eşleme bölge kaydı yok
    ResetEvent(done_);
    InterlockedExchange(&status_, static_cast<LONG>(DNS_REQUEST_PENDING));

    const DWORD rc = DnsServiceRegister(&req_, &cancel_);
    if (rc == DNS_REQUEST_PENDING) WaitForSingleObject(done_, kRegisterWaitMs);
    else if (rc != ERROR_SUCCESS) InterlockedExchange(&status_, static_cast<LONG>(rc));

    const LONG st = status_;
    if (st != ERROR_SUCCESS) {
        error_ = "kayıt tamamlanmadı (durum " + std::to_string(st) + ")";
        Stop();
        return false;
    }
    active_ = true;
    return true;
}

void SenderRegistrar::Stop() {
    if (active_) {
        active_ = false;
        ResetEvent(done_);
        InterlockedExchange(&status_, static_cast<LONG>(DNS_REQUEST_PENDING));
        const DWORD rc = DnsServiceDeRegister(&req_, &cancel_);
        if (rc == DNS_REQUEST_PENDING) WaitForSingleObject(done_, kDeregisterWaitMs);
    } else if (status_ == static_cast<LONG>(DNS_REQUEST_PENDING)) {
        // Kayıt beklemede takıldı: isteği iptal etmeden örneği serbest bırakmak, DNS
        // istemcisinin elindeki göstericiyi düşürürdü.
        DnsServiceRegisterCancel(&cancel_);
    }
    // Örnek, geri çağrı dönene kadar yaşamalı: DeRegister beklenmeden serbest bırakılmaz.
    if (instance_ != nullptr) { DnsServiceFreeInstance(instance_); instance_ = nullptr; }
}

}  // namespace atvm
