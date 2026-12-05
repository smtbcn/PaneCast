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

struct BrowseCtx {
    std::mutex mu;
    std::vector<std::wstring> instances;
};

struct ResolveCtx {
    HANDLE done = nullptr;
    std::string host;
};

VOID WINAPI OnBrowse(DWORD, PVOID ctx, PDNS_RECORD rec) {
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
}

VOID WINAPI OnResolve(DWORD status, PVOID ctx, PDNS_SERVICE_INSTANCE inst) {
    auto* c = static_cast<ResolveCtx*>(ctx);
    if (inst != nullptr) {
        if (status == ERROR_SUCCESS && inst->ip4Address != nullptr) {
            in_addr a {};
            a.S_un.S_addr = *inst->ip4Address;
            char buf[INET_ADDRSTRLEN] = {};
            if (inet_ntop(AF_INET, &a, buf, sizeof(buf)) != nullptr) c->host = buf;
        }
        DnsServiceFreeInstance(inst);
    }
    SetEvent(c->done);
}
}  // namespace

std::vector<BrowsedTv> BrowseTvs(double seconds, const std::atomic<bool>& quit) {
    std::vector<BrowsedTv> found;
    BrowseCtx bc;
    DNS_SERVICE_BROWSE_REQUEST br = {};
    br.Version = DNS_QUERY_REQUEST_VERSION1;
    br.QueryName = kTvService;
    br.pBrowseCallback = OnBrowse;
    br.pQueryContext = &bc;
    DNS_SERVICE_CANCEL bcancel = {};
    if (DnsServiceBrowse(&br, &bcancel) != DNS_REQUEST_PENDING) return found;
    for (int i = 0, n = static_cast<int>(seconds * 10); i < n && !quit.load(); ++i) Sleep(100);
    DnsServiceBrowseCancel(&bcancel);
    // İptalden sonra gecikmiş bir geri çağrı bc'ye yazmasın: kısa bekleme, sonra kopya alınır.
    Sleep(200);
    std::vector<std::wstring> names;
    { std::lock_guard<std::mutex> lk(bc.mu); names = bc.instances; }
    if (names.size() > kMaxBrowsed) names.resize(kMaxBrowsed);

    std::vector<ResolveCtx> rc(names.size());
    std::vector<DNS_SERVICE_CANCEL> rcancel(names.size());
    std::vector<bool> pending(names.size(), false);
    for (size_t i = 0; i < names.size(); ++i) {
        rc[i].done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        DNS_SERVICE_RESOLVE_REQUEST rr = {};
        rr.Version = DNS_QUERY_REQUEST_VERSION1;
        rr.QueryName = const_cast<PWSTR>(names[i].c_str());
        rr.pResolveCompletionCallback = OnResolve;
        rr.pQueryContext = &rc[i];
        pending[i] = DnsServiceResolve(&rr, &rcancel[i]) == DNS_REQUEST_PENDING;
    }
    const ULONGLONG until = GetTickCount64() + 2000;
    for (size_t i = 0; i < names.size(); ++i) {
        if (!pending[i]) continue;
        while (!quit.load() && GetTickCount64() < until &&
               WaitForSingleObject(rc[i].done, 100) == WAIT_TIMEOUT) {}
        if (WaitForSingleObject(rc[i].done, 0) != WAIT_OBJECT_0) {
            DnsServiceResolveCancel(&rcancel[i]);
            WaitForSingleObject(rc[i].done, 500);
        }
    }
    for (size_t i = 0; i < names.size(); ++i) {
        if (rc[i].done != nullptr) CloseHandle(rc[i].done);
        if (rc[i].host.empty()) continue;
        std::string label;
        for (wchar_t ch : names[i]) {
            if (ch == L'.') break;
            label.push_back(ch < 0x80 ? static_cast<char>(ch) : '?');
        }
        const bool dup = std::any_of(found.begin(), found.end(),
                                     [&](const BrowsedTv& f) { return f.host == rc[i].host; });
        if (!dup) found.push_back({label, rc[i].host});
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
