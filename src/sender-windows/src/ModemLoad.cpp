// PaneCast — Windows yayıncısı: modem (UPnP IGD) yoklamasının uygulama tarafı.
#include "ModemLoad.h"

#include "Net.h"

#include <iphlpapi.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <vector>

#pragma comment(lib, "iphlpapi.lib")

namespace atvm {
namespace {

constexpr int kConnectTimeoutMs = 1500;
constexpr int kIoTimeoutMs = 2500;
constexpr size_t kMaxBody = 256u * 1024u;
constexpr char kIgdSearchTarget[] =
    "urn:schemas-upnp-org:device:InternetGatewayDevice:1";
constexpr char kWanService[] = "urn:schemas-upnp-org:service:WANCommonInterfaceConfig:1";

long long NowMs() { return static_cast<long long>(GetTickCount64()); }

std::string Trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    const size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::string Lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

struct Url {
    std::string host;
    int port = 80;
    std::string path = "/";
};

bool ParseUrl(const std::string& u, Url* out) {
    if (u.compare(0, 7, "http://") != 0) return false;
    const size_t p = 7;
    const size_t slash = u.find('/', p);
    const std::string authority = slash == std::string::npos ? u.substr(p) : u.substr(p, slash - p);
    out->path = slash == std::string::npos ? "/" : u.substr(slash);
    const size_t colon = authority.find(':');
    out->host = colon == std::string::npos ? authority : authority.substr(0, colon);
    out->port = colon == std::string::npos ? 80 : atoi(authority.c_str() + colon + 1);
    return !out->host.empty() && out->port > 0 && out->port < 65536;
}

/// Tanım adresi göreli olabilir ("http://192.0.2.1:1900/wan/scpd.xml" tabanına göre).
std::string Resolve(const std::string& base, const std::string& ref) {
    if (ref.compare(0, 7, "http://") == 0) return ref;
    Url b {};
    if (!ParseUrl(base, &b)) return "";
    std::string path = ref.empty() ? "/" : ref;
    if (path[0] != '/') {
        const size_t cut = b.path.rfind('/');
        path = (cut == std::string::npos ? "/" : b.path.substr(0, cut + 1)) + path;
    }
    char buf[256];
    snprintf(buf, sizeof(buf), "http://%s:%d%s", b.host.c_str(), b.port, path.c_str());
    return buf;
}

bool WaitWritable(SOCKET s, int timeoutMs) {
    fd_set w;
    FD_ZERO(&w);
    FD_SET(s, &w);
    timeval tv { timeoutMs / 1000, (timeoutMs % 1000) * 1000 };
    return select(0, nullptr, &w, nullptr, &tv) == 1;
}

/// Tek seferlik HTTP/1.1 (CONNECTION: close). Content-Length varsa onu, yoksa akış
/// kapanana kadar okur — IGD sunucularının ikisi de görülüyor.
bool Http(const Url& u, const std::string& request, std::string* body) {
    EnsureWinsock();
    const SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;

    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<u_short>(u.port));
    if (InetPtonA(AF_INET, u.host.c_str(), &a.sin_addr) != 1) {
        addrinfo hints = {};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* res = nullptr;
        if (getaddrinfo(u.host.c_str(), nullptr, &hints, &res) != 0 || !res) {
            closesocket(s);
            return false;
        }
        a.sin_addr = reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr;
        freeaddrinfo(res);
    }

    u_long block = 1;
    ioctlsocket(s, FIONBIO, &block);
    const int r = ::connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    if (r != 0 && WSAGetLastError() != WSAEWOULDBLOCK) {
        closesocket(s);
        return false;
    }
    if (r != 0 && !WaitWritable(s, kConnectTimeoutMs)) {
        closesocket(s);
        return false;
    }
    // Bilgisız kipte kalıyoruz: her send/recv öncesi select ile hazır bekleniyor.
    const std::string req = request;
    size_t sent = 0;
    while (sent < req.size()) {
        if (!WaitWritable(s, kIoTimeoutMs)) {
            closesocket(s);
            return false;
        }
        const int n = send(s, req.data() + sent, static_cast<int>(req.size() - sent), 0);
        if (n <= 0) {
            closesocket(s);
            return false;
        }
        sent += static_cast<size_t>(n);
    }

    std::string raw;
    const long long deadline = NowMs() + kIoTimeoutMs;
    while (raw.size() < kMaxBody) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(s, &rd);
        const long long left = deadline - NowMs();
        if (left <= 0) break;
        timeval tv { static_cast<long>(left / 1000), static_cast<long>(left % 1000) * 1000 };
        const int ready = select(0, &rd, nullptr, nullptr, &tv);
        if (ready <= 0) break;
        char buf[4096];
        const int n = recv(s, buf, sizeof(buf), 0);
        if (n <= 0) break;                       // kapandı ya da hata: elimizdeki yeter
        raw.append(buf, static_cast<size_t>(n));
        const size_t headEnd = raw.find("\r\n\r\n");
        if (headEnd != std::string::npos) {
            const std::string head = Lower(raw.substr(0, headEnd));
            const size_t cl = head.find("content-length:");
            if (cl != std::string::npos) {
                const long long want = atoll(head.c_str() + cl + 15);
                if (raw.size() >= headEnd + 4 + static_cast<size_t>(want)) break;
            }
        }
    }
    closesocket(s);

    const size_t headEnd = raw.find("\r\n\r\n");
    if (headEnd == std::string::npos || raw.compare(0, 12, "HTTP/1.1 200") != 0 &&
        raw.compare(0, 12, "HTTP/1.0 200") != 0)
        return false;
    *body = raw.substr(headEnd + 4);
    return !body->empty();
}

/// <ad>...</ad> arası (nitelikli açılış etiketi de kabul edilir).
bool FindTag(const std::string& xml, const std::string& tag, std::string* out) {
    const std::string open = "<" + tag;
    size_t p = 0;
    while ((p = xml.find(open, p)) != std::string::npos) {
        const char after = xml[p + open.size()];
        if (after != '>' && after != ' ' && after != '\t' && after != '/' && after != '\r') {
            p += open.size();
            continue;
        }
        const size_t gt = xml.find('>', p);
        if (gt == std::string::npos) return false;
        if (xml[gt - 1] == '/') return false;               // boş eleman
        const size_t start = gt + 1;
        const size_t end = xml.find("</" + tag + ">", start);
        if (end == std::string::npos) return false;
        *out = Trim(xml.substr(start, end - start));
        return true;
    }
    return false;
}

/// Varsayılan geçidin IPv4 adresi (modem). Yönlendirme tablosundan okunur, uydurulmaz.
std::string DefaultGatewayIpv4() {
    MIB_IPFORWARD_TABLE2* tbl = nullptr;
    if (GetIpForwardTable2(AF_INET, &tbl) != NO_ERROR || !tbl) return "";
    std::string gw;
    for (ULONG i = 0; i < tbl->NumEntries && gw.empty(); ++i) {
        const MIB_IPFORWARD_ROW2& r = tbl->Table[i];
        if (r.DestinationPrefix.PrefixLength != 0) continue;         // yalnız varsayılan yol
        if (r.NextHop.Ipv4.sin_addr.s_addr == 0) continue;
        char buf[INET_ADDRSTRLEN] = {};
        if (inet_ntop(AF_INET, &r.NextHop.Ipv4.sin_addr, buf, sizeof(buf))) gw = buf;
    }
    FreeMibTable(tbl);
    return gw;
}

/// SSDP M-SEARCH: yanıt veren IGD'lerin LOCATION başlıkları (en fazla 4, tekrar eden elenir).
///
/// İki hedefe birden yayınlanır: çok-yönlü grup (Mac'in yaptığı) ve varsayılan geçide
/// TEK-yönlü gönderim. Ölçüldü: bu PC'nin ağ profili Public; çok-yönlü gönderinin yanıtı
/// aynı akış başlığı olmadığı için durumlu güvenlik duvarından geçmedi ve keşif hiç yanıt
/// almadan döndü (2 deneme, 0 kare). Geçide doğrudan gönderilen M-SEARCH'ın yanıtı aynı
/// 5'li olduğu için geliyor — duvar kuralı değiştirmeden (kullanıcı onayı gerektirirdi).
std::vector<std::string> SsdpSearch(int* datagrams) {
    std::vector<std::string> locations;
    EnsureWinsock();
    const SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return locations;

    const std::string lan = PrimaryLanAddress();
    if (!lan.empty()) {
        in_addr iface {};
        if (InetPtonA(AF_INET, lan.c_str(), &iface) == 1)
            setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF,
                       reinterpret_cast<const char*>(&iface), sizeof(iface));
    }
    unsigned char ttl = 2;
    setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL,
               reinterpret_cast<const char*>(&ttl), sizeof(ttl));

    char req[512];
    const int n = snprintf(req, sizeof(req),
                           "M-SEARCH * HTTP/1.1\r\n"
                           "HOST: 239.255.255.250:1900\r\n"
                           "MAN: \"ssdp:discover\"\r\n"
                           "MX: 2\r\n"
                           "ST: %s\r\n"
                           "USER-AGENT: PaneCast\r\n\r\n",
                           kIgdSearchTarget);
    std::vector<sockaddr_in> targets;
    sockaddr_in g = {};
    g.sin_family = AF_INET;
    g.sin_port = htons(1900);
    g.sin_addr.s_addr = htonl(0xEF0000FA);              // 239.255.255.250
    targets.push_back(g);
    const std::string gw = DefaultGatewayIpv4();
    if (!gw.empty()) {
        sockaddr_in u = {};
        u.sin_family = AF_INET;
        u.sin_port = htons(1900);
        if (InetPtonA(AF_INET, gw.c_str(), &u.sin_addr) == 1) targets.push_back(u);
    }
    int sent = 0;
    for (const auto& t : targets)
        if (sendto(s, req, n, 0, reinterpret_cast<const sockaddr*>(&t), sizeof(t)) > 0) ++sent;
    if (sent == 0) {
        closesocket(s);
        return locations;
    }

    const long long deadline = NowMs() + 3000;
    while (locations.size() < 4 && NowMs() < deadline) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(s, &rd);
        const long long left = deadline - NowMs();
        timeval tv { static_cast<long>(left / 1000), static_cast<long>(left % 1000) * 1000 };
        if (select(0, &rd, nullptr, nullptr, &tv) <= 0) break;
        char buf[2048];
        const int got = recv(s, buf, sizeof(buf) - 1, 0);
        if (got <= 0) continue;
        if (datagrams) ++*datagrams;
        buf[got] = 0;
        const std::string text(buf, static_cast<size_t>(got));
        const std::string low = Lower(text);
        size_t p = 0;
        while ((p = low.find("location:", p)) != std::string::npos) {
            size_t e = text.find("\r\n", p);
            if (e == std::string::npos) e = text.size();
            std::string loc = Trim(text.substr(p + 9, e - p - 9));
            p = e;
            if (loc.empty()) continue;
            if (std::find(locations.begin(), locations.end(), loc) == locations.end())
                locations.push_back(loc);
        }
    }
    closesocket(s);
    return locations;
}

/// Tanım XML'inde WANCommonInterfaceConfig servisinin kontrol adresi. TV gibi IGD
/// taklidi yapan cihazlar bu doğrulamada eleniyor (Mac tarafının ölçülen davranışı).
bool GatewayControl(const std::string& location, std::string* control, std::string* service) {
    Url u {};
    if (!ParseUrl(location, &u)) return false;
    const std::string req = "GET " + u.path + " HTTP/1.1\r\nHOST: " + u.host + ":" +
                            std::to_string(u.port) +
                            "\r\nUSER-AGENT: PaneCast\r\nCONNECTION: close\r\n\r\n";
    std::string xml;
    if (!Http(u, req, &xml)) return false;
    const std::string needle = kWanService;
    size_t at = 0;
    while ((at = xml.find(needle, at)) != std::string::npos) {
        const size_t svc = xml.rfind("<service>", at);
        const size_t end = xml.find("</service>", at);
        if (svc == std::string::npos || end == std::string::npos) {
            at += needle.size();
            continue;
        }
        const std::string block = xml.substr(svc, end - svc);
        std::string url;
        if (FindTag(block, "controlURL", &url) && !url.empty()) {
            *control = Resolve(location, url);
            *service = needle;
            return !control->empty();
        }
        at = end;
    }
    return false;
}

/// SOAP Get* eylemi; istenen etiketler yanıtta aranır. Etiket bulunamayan alan atlanır.
bool SoapRead(const std::string& control, const std::string& service, const std::string& action,
              const std::vector<std::string>& fields, std::vector<std::string>* values) {
    Url u {};
    if (!ParseUrl(control, &u)) return false;
    const std::string body =
        "<?xml version=\"1.0\"?>\r\n"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body>"
        "<u:" + action + " xmlns:u=\"" + service + "\"></u:" + action + ">"
        "</s:Body></s:Envelope>";
    char head[1024];
    snprintf(head, sizeof(head),
             "POST %s HTTP/1.1\r\n"
             "HOST: %s:%d\r\n"
             "CONTENT-TYPE: text/xml; charset=\"utf-8\"\r\n"
             "SOAPACTION: \"%s#%s\"\r\n"
             "CONTENT-LENGTH: %zu\r\n"
             "CONNECTION: close\r\n\r\n",
             u.path.c_str(), u.host.c_str(), u.port, service.c_str(), action.c_str(),
             body.size());
    std::string xml;
    if (!Http(u, std::string(head) + body, &xml)) return false;
    values->clear();
    for (const auto& f : fields) {
        std::string v;
        values->push_back(FindTag(xml, f, &v) ? v : std::string());
    }
    return true;
}

}  // namespace

ModemLoad::~ModemLoad() {
    quit_.store(true);
    if (worker_.joinable()) worker_.join();
}

void ModemLoad::SetEnabled(bool on) {
    if (on == enabled_.load()) return;
    enabled_.store(on);
    if (!on) {
        quit_.store(true);
        if (worker_.joinable()) worker_.join();
        std::lock_guard<std::mutex> lk(mu_);
        state_ = State::Off;
        controlUrl_.clear();
        serviceType_.clear();
        accessType_ = "-";
        haveCapacity_ = haveRates_ = haveLast_ = false;
        rounds_ = 0;
        lastRoundAtMs_ = -1;
        retryAtMs_ = 0;
        missStreak_ = 0;
        return;
    }
    quit_.store(false);
    {
        std::lock_guard<std::mutex> lk(mu_);
        state_ = State::Searching;
        controlUrl_.clear();
        serviceType_.clear();
        haveCapacity_ = haveRates_ = haveLast_ = false;
        rounds_ = 0;
        attempts_ = 0;
        missStreak_ = 0;
        retryAtMs_ = 0;
        lastRoundAtMs_ = -1;
    }
    worker_ = std::thread([this] { Loop(); });
}

ModemLoad::Snapshot ModemLoad::snapshot() const {
    std::lock_guard<std::mutex> lk(mu_);
    Snapshot s;
    s.state = state_;
    s.hasRates = haveRates_;
    s.hasCapacity = haveCapacity_;
    s.wanDownMbps = wanDown_;
    s.wanUpMbps = wanUp_;
    s.capDownMbps = capDown_;
    s.capUpMbps = capUp_;
    s.accessType = accessType_;
    s.rounds = rounds_;
    s.discoveryAttempts = attempts_;
    s.ssdpDatagrams = ssdpDatagrams_;
    s.ssdpLocations = ssdpLocations_;
    return s;
}

void ModemLoad::Loop() {
    while (!quit_.load()) {
        const long long now = NowMs();
        long long sleepMs = 500;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (lastRoundAtMs_ < 0 || (now >= retryAtMs_ && now - lastRoundAtMs_ >= 2000)) {
                sleepMs = 0;
            }
        }
        if (sleepMs > 0) {
            for (long long left = sleepMs; left > 0 && !quit_.load(); left -= 100)
                Sleep(static_cast<DWORD>(std::min<long long>(left, 100)));
            continue;
        }
        const bool ok = PollOnce();
        std::lock_guard<std::mutex> lk(mu_);
        lastRoundAtMs_ = NowMs();
        if (ok) {
            missStreak_ = 0;
            retryAtMs_ = 0;
        } else {
            ++missStreak_;
            // 5 sn'den başlayıp katlanır, 60 sn'da tavan (Mac'te ölçülen politika).
            long long delay = 5000LL;
            for (int i = 1; i < missStreak_ && delay < 60000LL; ++i) delay *= 2;
            retryAtMs_ = lastRoundAtMs_ + std::min<long long>(delay, 60000LL);
            if (state_ != State::Searching) state_ = State::Unreachable;
        }
    }
}

bool ModemLoad::PollOnce() {
    std::string control, service;
    {
        std::lock_guard<std::mutex> lk(mu_);
        control = controlUrl_;
        service = serviceType_;
    }
    if (control.empty()) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            ++attempts_;
            state_ = State::Searching;
        }
        bool found = false;
        int datagrams = 0;
        const auto locations = SsdpSearch(&datagrams);
        {
            std::lock_guard<std::mutex> lk(mu_);
            ssdpDatagrams_ = datagrams;
            ssdpLocations_ = static_cast<int>(locations.size());
        }
        for (const auto& loc : locations) {
            std::string c, s;
            if (!GatewayControl(loc, &c, &s)) continue;
            std::lock_guard<std::mutex> lk(mu_);
            controlUrl_ = c;
            serviceType_ = s;
            state_ = State::Ready;
            found = true;
            break;
        }
        if (!found) return false;
        std::lock_guard<std::mutex> lk(mu_);
        control = controlUrl_;
        service = serviceType_;
    }

    // Modem iki ayrı eylemle yanıtlıyor: tek "GetTotalBytes" diye bir eylem yok ve
    // öyle denenirse SOAP fault "ulaşılamıyor" gibi görünüyor (Mac'te ölçüldü).
    std::vector<std::string> sentV, recvV;
    if (!SoapRead(control, service, "GetTotalBytesSent", {"NewTotalBytesSent"}, &sentV) ||
        sentV.empty() || sentV[0].empty() ||
        !SoapRead(control, service, "GetTotalBytesReceived", {"NewTotalBytesReceived"}, &recvV) ||
        recvV.empty() || recvV[0].empty()) {
        std::lock_guard<std::mutex> lk(mu_);
        controlUrl_.clear();
        return false;
    }
    const unsigned long long sent = strtoull(sentV[0].c_str(), nullptr, 10);
    const unsigned long long recv = strtoull(recvV[0].c_str(), nullptr, 10);

    std::lock_guard<std::mutex> lk(mu_);
    if (!haveCapacity_) {
        std::vector<std::string> link;
        if (SoapRead(control, service, "GetCommonLinkProperties",
                     {"NewWANAccessType", "NewLayer1DownstreamMaxBitRate",
                      "NewLayer1UpstreamMaxBitRate"}, &link) && link.size() == 3) {
            if (!link[0].empty()) accessType_ = link[0];
            if (!link[1].empty() && !link[2].empty()) {
                capDown_ = strtod(link[1].c_str(), nullptr) / 1e6;
                capUp_ = strtod(link[2].c_str(), nullptr) / 1e6;
                haveCapacity_ = capDown_ > 0 || capUp_ > 0;
            }
        }
    }
    const long long now = NowMs();
    if (haveLast_ && now > lastAtMs_) {
        const double dt = (now - lastAtMs_) / 1000.0;
        wanUp_ = static_cast<double>(sent >= lastSent_ ? sent - lastSent_ : 0) * 8.0 / dt / 1e6;
        wanDown_ = static_cast<double>(recv >= lastRecv_ ? recv - lastRecv_ : 0) * 8.0 / dt / 1e6;
        haveRates_ = true;
    }
    lastSent_ = sent;
    lastRecv_ = recv;
    lastAtMs_ = now;
    haveLast_ = true;
    ++rounds_;
    state_ = State::Ready;
    return true;
}

}  // namespace atvm
