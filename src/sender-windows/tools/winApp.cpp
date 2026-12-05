// PaneCast — Windows yayıncısı: arayüz (Mac Dashboard'ın birebir karşılığı).
//
// Yerleşim Mac'in ölçülmüş sabitlerinden kopyalandı (Dashboard.swift `enum Grid`):
// içerik 1180x760, başlık 46 px, pad 16, gap 16, maxContent 1240, sol kolon
// (usable-16)*0,58, satır yükseklikleri 28/30/34, liste satırı 40, kutu 104, yarıçap 9.
// Metinler elle yazılmadı: Strings.swift'den scripts/gen-strings-win.py üretiyor (StringsGen.h),
// yani iki dilli katalog Mac ile aynı anahtar ve aynı değer.
//
// Windows'ta OLMAYAN şey sahte gösterilmez: TV-ekranı modu (sanal ekran) bu sürümde yok —
// düğme solda/pasif. Modem yoklaması (UPnP IGD) ModemLoad ile burada, Mac'teki aynı ritimde
// ve varsayılan açık. Yayın bugün TV'nin bu bilgisayarı seçmesiyle başlıyor; Başlat düğmesi
// o dinleyiciyi kurar/kapatır.
#include "../src/SenderServer.h"   // winsock2 → windows sırası bu başlıkla korunuyor
#include "../src/ControlClient.h"
#include "../src/Capture.h"
#include "../src/Discover.h"
#include "../src/Host.h"
#include "../src/KeyStore.h"
#include "../src/MirrorSession.h"
#include "../src/ModemLoad.h"
#include "../src/Presence.h"
#include "../src/StringsGen.h"
#include "../src/Text.h"
#include "../src/VirtualDisplay.h"
#include "../src/WindowList.h"
#include "../res/appRes.h"          // IDI_PANECAST — res/winApp.rc ile aynı numara

#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <wincodec.h>
#include <iphlpapi.h>
#include <d2d1.h>
#include <dwrite.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

#ifndef PANCAST_VERSION
#define PANCAST_VERSION 0.0.0-dev
#endif
#define PC_STRINGIFY2(x) #x
#define PC_STRINGIFY(x) PC_STRINGIFY2(x)
constexpr const char* kVersion = PC_STRINGIFY(PANCAST_VERSION);

using namespace atvm;

namespace {

// ---------- Mac'in Grid sabitleri ----------
constexpr float kPad = 16.f, kGap = 16.f, kMaxContent = 1240.f;
constexpr float kHeaderH = 46.f, kToolbarH = 28.f, kSectionH = 16.f;
constexpr float kListMinH = 170.f, kBand1H = 30.f, kBand2H = 34.f, kHintH = 34.f;
constexpr float kTileH = 104.f, kChipH = 24.f, kRowWin = 40.f, kRowTv = 44.f;
/// kWinW/kWinH İÇERİK alanıdır (D2D hedefi bu boyutta kuruluyor). Mac'in penceresi
/// 1180×816 ve alt şerit sığırıyordu; bizde içerik 760'ta kesiliyordu (ölçülen görsel
/// fark) → içerik yüksekliği Mac'in içeriğine eşitlendi, kabartı AdjustWindowRect ile.
constexpr int kWinW = 1180, kWinH = 820;
constexpr UINT kRefresh = WM_APP + 1;
/// TV kanalı kapandığında arayüz ipliğinden yayını durdurmak için (okuyucu iş parçacığı
/// StopCast'i doğrudan çağıramaz: kendini join'lemeye çalışır ve kilitlenir).
constexpr UINT kStopCast = WM_APP + 3;
constexpr UINT kPairAskPin = WM_APP + 4;   // TV PIN istedi: diyalog açılsın
constexpr UINT kPairDone = WM_APP + 5;     // eşleştirme yolu bitti: listeyi tazele
/// Pane Cast penceresini ekran yakalamadan çıkarır (TV ekranı modu; Windows 10 2004+). Yalnız yayın boyunca.
constexpr DWORD kWdaExcludeFromCapture = 0x00000011;
constexpr UINT kClosed = WM_APP + 6;       // kapanış iş parçacığı kaynakları bıraktı

// ---------- palet (koyu = referans ekran görüntüsünden) ----------
struct Palette {
    D2D1_COLOR_F page, card, cardAlt, stroke, text, dim, faint, ok, warn, bad, accent, sel, led;
    bool light;
};
int g_theme = 0;                  // 0 sistem, 1 açık, 2 koyu
int g_langChoice = 0;             // 0 sistem, 1 İngilizce, 2 Türkçe
bool g_taskbarHintSeen = false;   // görev çubuğu ipucu bir kez gösterilir (ui.ini)

/// Tema ve dil seçimi oturumlar arası kalır (Mac UserDefaults karşılığı): %LOCALAPPDATA%\PaneCast\ui.ini.
std::wstring PrefsPath() {
    WCHAR buf[MAX_PATH + 1] = {};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (n == 0 || n > MAX_PATH) return {};
    std::wstring p(buf, n);
    p += L"\\PaneCast";
    CreateDirectoryW(p.c_str(), nullptr);
    return p + L"\\ui.ini";
}

bool LangIsEnglish(int choice) {
    return choice == 0 ? GetUserDefaultUILanguage() != 0x041F : choice == 1;
}

void SavePrefs() {
    const std::wstring path = PrefsPath();
    if (path.empty()) return;
    FILE* fp = nullptr;
    if (_wfopen_s(&fp, path.c_str(), L"wb") != 0 || !fp) return;
    fprintf(fp, "theme=%d\nlang=%d\n", g_theme, g_langChoice);
    fclose(fp);
}

void LoadPrefs() {
    const std::wstring path = PrefsPath();
    FILE* fp = nullptr;
    if (path.empty() || _wfopen_s(&fp, path.c_str(), L"rb") != 0 || !fp) return;
    char line[64];
    while (fgets(line, sizeof(line), fp)) {
        int v = 0;
        if (sscanf_s(line, "theme=%d", &v) == 1 && v >= 0 && v <= 2) g_theme = v;
        else if (sscanf_s(line, "lang=%d", &v) == 1 && v >= 0 && v <= 2) g_langChoice = v;
        else if (sscanf_s(line, "taskbarhint=%d", &v) == 1) g_taskbarHintSeen = v != 0;
    }
    fclose(fp);
}

inline bool IsWindowsSystemDark() {
    DWORD value = 1;
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS) {
        return value == 0;
    }
    return false;
}

Palette P() {
    // Ad `C` değildi: windows.h ortamında tek argümanlı çağrı C2064 veriyor (ölçüldü).
    auto Col = [](int r, int g, int b, float a) {
        return D2D1_COLOR_F{r / 255.f, g / 255.f, b / 255.f, a};
    };
    const float O = 1.f;
    int eff = g_theme;
    if (eff == 0) eff = IsWindowsSystemDark() ? 2 : 1;
    if (eff == 1) {   // açık
        return {Col(0xF2, 0xF2, 0xF2, O), Col(0xFF, 0xFF, 0xFF, O), Col(0xE9, 0xE9, 0xE9, O),
                Col(0x00, 0x00, 0x00, 0.12f), Col(0x1A, 0x1A, 0x1A, O), Col(0x55, 0x55, 0x55, O),
                Col(0x8A, 0x8A, 0x8A, O), Col(0x24, 0x8A, 0x3B, O), Col(0xB2, 0x5E, 0x00, O),
                Col(0xC0, 0x2A, 0x22, O), Col(0x0A, 0x64, 0xC8, O), Col(0x0A, 0x84, 0xFF, 0.18f),
                Col(0xB9, 0xB9, 0xB9, O), true};
    }
    return {Col(0x26, 0x26, 0x28, O), Col(0x2E, 0x2E, 0x31, O), Col(0x29, 0x29, 0x2C, O),
            Col(0x44, 0x44, 0x48, O), Col(0xF2, 0xF3, 0xF5, O), Col(0xA8, 0xAD, 0xB6, O),
            Col(0x7E, 0x84, 0x8E, O), Col(0x34, 0xC7, 0x57, O), Col(0xFF, 0x9F, 0x0A, O),
            Col(0xFF, 0x45, 0x3A, O), Col(0x0A, 0x84, 0xFF, O), Col(0x0A, 0x84, 0xFF, 0.22f),
            Col(0x60, 0x66, 0x70, O), false};
}

struct MonitorInfo {
    HMONITOR hmon = nullptr;
    std::wstring name;
    RECT r = {};
    bool isPrimary = false;
};

inline std::vector<MonitorInfo> EnumMonitors() {
    std::vector<MonitorInfo> list;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hMon, HDC, LPRECT, LPARAM lp) -> BOOL {
        auto* out = reinterpret_cast<std::vector<MonitorInfo>*>(lp);
        MONITORINFOEXW mi {};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hMon, &mi)) {
            MonitorInfo info;
            info.hmon = hMon;
            info.name = mi.szDevice;
            info.r = mi.rcMonitor;
            info.isPrimary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
            out->push_back(info);
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&list));
    return list;
}

/// TV ekranı modunun hedef monitörü: seçili olan listede duruyorsa o; tek monitörde otomatik o;
/// çoklu monitörde seçim yoksa (ya da çekilmişse) Pane Cast'in bulunduğu ekran.
HMONITOR ResolveMonitor(HMONITOR sel, HWND anchor) {
    const auto list = EnumMonitors();
    for (const auto& m : list)
        if (m.hmon == sel) return sel;
    if (list.size() == 1) return list[0].hmon;
    return MonitorFromWindow(anchor, MONITOR_DEFAULTTOPRIMARY);
}

// ---------- COM/D2D nesneleri ----------
ID2D1Factory* g_d2d = nullptr;
ID2D1RenderTarget* g_rt = nullptr;
ID2D1HwndRenderTarget* g_hwndRt = nullptr;
IDWriteFactory* g_dw = nullptr;
ID2D1SolidColorBrush* g_brush = nullptr;
IDWriteTextFormat* fTitle = nullptr;    // 17 yarı kalın
IDWriteTextFormat* fSb = nullptr;       // 13 yarı kalın
IDWriteTextFormat* fMed = nullptr;      // 12 orta
IDWriteTextFormat* fBody = nullptr;     // 12
IDWriteTextFormat* fSmall = nullptr;    // 10, tek satır kırpma
IDWriteTextFormat* fTiny = nullptr;     // 9,5 yarı kalın, kırpma
IDWriteTextFormat* fBig = nullptr;      // 21 yarı kalın, eşit aralıklı rakam
IDWriteTextFormat* fUnit = nullptr;     // 11 orta
IDWriteTextFormat* fMono = nullptr;     // 10,5 eşit aralıklı
IDWriteTextFormat* fWrap = nullptr;     // 11, iki satır sarma

// ---------- durum ----------
struct EventRow {
    std::string text;
    int count = 1;
    std::string hhmm;
    int level = 0;   // 0 bilgi, 1 uyarı, 2 hata, 3 iyi
};

struct Spark {
    std::deque<double> v;
    void push(double x) {
        v.push_back(x);
        if (v.size() > 60) v.pop_front();
    }
};

struct Telemetry {
    double fps = 0, mbps = 0, latency = 0, packets = 0, nicDl = 0, nicUl = 0;
    double p95 = 0, capture = 0;
    std::string nicName;
    double nicLinkMbps = 0;
    std::string nicDiag;      // ad bulunamazsa neden: tahmin yerine ölçüm
    long long frames = 0, bytes = 0, pkts = 0;
    uint32_t nacks = 0, dropped = 0, retries = 0, audioPkts = 0;
    double seconds = 0, wireMbps = 0;
};

struct UiState {
    std::vector<TvReply> tvs;
    /// Bu turda yoklamaya yanıt veren adresler (Mac `DiscoveredTV.online`): elle eklenmiş ve
    /// hiç yanıt vermemiş satır "açık" yazmasın.
    std::set<std::string> onlineHosts;
    /// Bu bilgisayarda anahtarı olan adresler (KeyStore'un kopyası): satır boyaması, keşif çipi ve
    /// özet aynı kaynaktan okur (Mac `KeyStore.isPaired`).
    std::set<std::string> pairedHosts;
    std::vector<WinItem> wins;
    std::vector<EventRow> events;
    std::string manualIp;
    std::string search;
    int selWin = -1;
    int selTv = -1;
    /// Satır seçimi liste SIRASINA bağlıysa tıklamadan saniyeler sonra listeye yeni bir
    /// pencere girip sıralama kayınca kullanıcı Chrome'a tıklayıp başka bir uygulamayı
    /// yayınlar (ölçüldü: Başlat cmd.exe'yi yayınladı). Kimlik tutulur, sıra her
    /// tazelemede kimlikten yeniden bulunur.
    HWND selHwnd = nullptr;
    /// Seçili pencerenin süreci, pencere listede görüldükçe yazılır: kapanan pencerenin HWND'si
    /// artık süreç vermez, aynı uygulamanın ikiz penceresi bu kayıtla bulunur (Mac cur.pid).
    DWORD selPid = 0;
    /// Seçili pencerenin son görülen başlığı: listede yokken (gizli) kaynak çipi bunu gösterir.
    std::string selTitle;
    std::string selTvHost;
    int profile = 0;              // 0 1080p60/12, 1 1080p30/8, 2 720p60/6
    bool listening = false;
    bool advertised = false;
    bool casting = false;
    bool en = false;
    bool showEvents = false;
    bool modemProbe = true;      // Mac'te "modemi yokla" açık başlar (ölçülen fark)
    bool tvDisplayMode = false;
    std::string vdispName;          // açık sanal ekranın GDI adı; boş = kapalı
    HMONITOR selMonitor = nullptr;
    std::string castInfo, codec, hint;
    /// Yayın sürerken ses TV'ye gitmiyorsa ipucu satırı nedeni gösterir (uyarı rengiyle).
    bool audioWarn = false;
    /// Yayınlanan pencere kapandı: yayın sürer, TV son kareyi tutar (Mac'te yayın kesilir, burada
    /// kullanıcı kararıyla kesilmez); ipucu satırı bunu söyler, yeni Başlat/Durdur'a dek kalır.
    bool sourceClosed = false;
    /// Yayınlanan pencere duruyor ama listede yok (simge durumunda, başka sanal masaüstünde ya da
    /// gizli): kapandı sayılmaz, seçim korunur; pencere listeye dönünce kendiliğinden kalkar.
    bool sourceHidden = false;
    /// Ana ekranın altındaki kısa uyarı şeridi: reddedilen Başlat gibi tek satırlık
    /// nedenler olaylar sayfasına gömülmesin (ölçülen kullanıcı hatası: "hiçbir hareket
    /// yok" — sebep olaylar sayfasındaydı, ana ekran suskun kalıyordu).
    std::string banner;
    unsigned long long bannerUntil = 0;
    /// Başlat'ın son hatası (Mac fail(): başlık + ayrıntı): ipucu satırında ve özet kartında, bir
    /// sonraki Başlat'a ya da yeni bir eşleşmeye dek kalır. Worker `hint`i her turda yazar, bu yazmaz.
    std::string failTitle, failDetail;
    Telemetry tel;
};

UiState g;
std::mutex g_mu;
ModemLoad g_modem;                 // WAN kartı: UPnP IGD sayıları (varsayılan açık)
HWND g_hwnd = nullptr;
std::atomic<bool> g_quit { false };
std::thread g_worker;
SenderServer* g_srv = nullptr;
MirrorSession g_mirror;
/// TV ekranı modu = kendi sanal monitörümüz (src/sender-windows/driver). Sürücü yoksa seçili monitör
/// yedek olarak yayınlanır. Açma/kapama yayın kuran/bitiren iş parçacıklarından gelir: kilitli.
VirtualDisplay g_vdisp;
std::mutex g_vdispMu;
bool g_vdispPresent = false;   // açılışta bir kez ölçülür
std::atomic<bool> g_vdispFallback { false };   // sürücü var ama sanal ekran açılamadı: seçili monitör yayınlanıyor
std::atomic<int> g_vdispReleasing {0};   // Durdur'un arka planda sürdürdüğü kapatmalar

/// Yeni açılış ya da çıkış, yarım kalmış bir kapatmayı bekler (açıp hemen kapanmasın).
void WaitTvScreenRelease() {
    for (int i = 0; i < 300 && g_vdispReleasing.load() > 0; ++i) Sleep(20);
}
ID3D11Device* g_dev = nullptr;
/// PC → TV ileri yön kontrol kanalı (Başlat): `started` sonrası açık kalır, IDR ve
/// durdurma oradan gelir.
std::shared_ptr<ControlClient> g_fwd;
std::thread g_fwdReader;
std::atomic<bool> g_fwdRun { false };
/// Başlat'ın el sıkışması bu iş parçacığında koşar: arayüz TV'nin yanıtını beklerken donmasın.
std::thread g_castThread;
/// Ayrık ağ işleri (Unut'un TV tarafı silmesi, elle eklenen TV yoklaması): çıkış bunları keser ve
/// bekler, böylece iş parçacığı kapanıştan sonra globallere dokunmaz.
struct NetJob {
    std::thread th;
    std::shared_ptr<ControlClient> cli;
    std::shared_ptr<std::atomic<bool>> done;
};
std::mutex g_netJobMu;
std::vector<NetJob> g_netJobs;
/// Yayın kurulurken (Başlat el sıkışması ya da TV'nin `resume`u) true; g_mu altında.
/// İkinci bir başlatma bu sürede reddedilir, Durdur ise g_castAbort ile kurulumu iptal eder.
bool g_starting = false;
/// Durdur yayını bırakırken true (g_mu altında): g.casting düşmüş ama g_mirror.Stop ve ekran
/// bırakma henüz sıraya girmemiştir. Bu arada gelen TV resume'u yeni oturumu açarsa Durdur'un
/// geri kalanı onu keserdi; resume bunu bekler.
bool g_stopping = false;
bool g_castAbort = false;
/// Kurulmakta/sürmekte olan yayının TV adresi ve kurulum sayacı (g_mu altında): Unut hangi TV'nin
/// kurulumunun bitmesini bekleyeceğini buradan bilir (seçili satır kurulum sürerken değişebilir).
std::string g_castHost;
unsigned g_startGen = 0;
/// Kurulmakta olan ileri yön bağlantısı (g_mu altında): Durdur bekleyen okumayı uyandırır.
std::shared_ptr<ControlClient> g_pendingCli;
/// TV'nin başlattığı yayının oturumu (g_mu altında): Durdur `stopped`'ı buraya yazar.
std::shared_ptr<TvSession> g_tvSession;
/// Kapanış: kaynaklar ayrı iş parçacığında bırakılır, arayüz mesaj döngüsü dönmeye devam eder.
std::thread g_closer;
bool g_closing = false;
bool g_synthetic = false;
/// Donanım kodlayıcı adayı (-1 otomatik). A/B ölçümü: `--codec 0` / `--codec 1`.
int g_codec = -1;
/// `--autocast`: açılıştan ~4 sn sonra ilk pencere + ilk TV satırını seçip Başlat'ı kendi
/// basar. Uzak ölçüm için: SSH Session 0'da oturumun ekranına dokunulamıyor (ölçüldü),
/// böylece tek tıkla uçtan uca sonuç günlüğe düşüyor.
bool g_autocast = false;
/// Yerel susturma varsayılan açık (Mac paritesi); A/B için `--nomutelocal` ile kapanır.
bool g_muteLocal = true;
/// `--autofit GxY`: otomatik denemede hedef pencere tam çerçeve yerine bu boyuta taşınır.
/// Mac ile eşit koşullu A/B için gerekli (aynı kodlama boyutu, aynı kare hızı).
int g_autofitW = 0, g_autofitH = 0;
/// `--autotitle <parça>`: otomatik deneme en büyük pencere yerine başlığında bu geçen
/// pencereyi seçer — ölçümün NE ürettiği seçici davranışa bırakılmamalı.
std::string g_autotitle;
int g_autoStopSecs = 0;
constexpr UINT_PTR kAutoTimer = 0xC0DE;
std::wstring g_shotPath;
/// `--shotlive`: görünüş kaydı öncesinde modem yoklamasına iki tur okutur; kartta
/// uydurma değil gerçek sayı görünsün (ölçüm kanıtı ekran görüntüsü olarak alınabiliyor).
bool g_shotLive = false;
/// `--shotnow <yol> <ms>`: arayüz GERÇEĞEN koşarken, istenen anda pencere görüntüsü
/// alır. Açılır liste/tema/dil gibi durumları ancak böyle yan yana kıyaslayabiliriz;
/// `--shot` yalnız açılışta çizim yaptığı için o durumları hiç gösteremiyordu.
std::wstring g_shotNowPath;
UINT g_shotNowMs = 0;
constexpr UINT_PTR kShotNowTimer = 0x5C07;
/// `--hits`: ilk çizimden sonra tüm tıklanabilir alanların dikdörtgenlerini günlüğe yazar.
/// Dışarıdan gerçek fare olayı gönderen test aracı (winClick) koordinatları buradan okur —
/// ölçüm kullanıcının tıkladığı yoldan geçsin diye.
bool g_dumpHits = false;
size_t g_hitsDumped = 0;   // son döküm imzası (sayı + 2 sn kesiti)
float g_scroll = 0.f, g_contentH = 0.f;
int g_openPopup = 0;
/// Açılır listenin bağlandığı düğme karesi. Sabit konum çiziliyordu: tema/dil sağ üstte,
/// profil solda — liste hep solda açılıyor ve düğmesiyle ilgisi kalmıyordu (kullanıcı
/// itirazı, 02.11.2026: "basıyorsun açılan liste solda açılıyor").
D2D1_RECT_F g_popupAnchor {0, 0, 0, 0};              // 0 yok, 1 profil, 2 tema, 3 dil
int g_focus = 0;                  // 0 yok, 1 arama, 2 elle adres (H_* türü saklanır)
/// PIN diyaloği ve eşleştirme kanalı (Mac: tableDoubleClicked → pairDevice → askPin).
/// Kanal, hello'da `pair_required` alınsa saklanır; kullanıcı kodu yazıp Eşleştir'e
/// basınca aynı bağlantı üzerinden pair_init → pair_confirm koşar.
bool g_pinOpen = false;
std::string g_pinText;
std::mutex g_pairMu;
std::shared_ptr<ControlClient> g_pairCli;
std::string g_pairHost, g_pairName;
/// Host başına "Unut" sayacı (g_pairMu altında): bir eşleşme işi başlarken sayacı okur, anahtarı
/// yazdıktan sonra değişmişse Unut araya girmiştir (30 sn bekleme dolup "iki uçta silindi" denmiştir)
/// ve eşleşme geri alınır. `g_pairGen`: PIN diyaloğu açıkken PairStart'ın okuduğu sayaç.
std::map<std::string, unsigned> g_forgetGen;
unsigned g_pairGen = 0;
std::atomic<bool> g_pairBusy { false };
/// Başlat'ın el sıkışması PIN beklerken diyalog cevabı kanala değil buraya düşer (Mac run():
/// askPin → submitPin → beginStream). Boş cevap vazgeçmedir.
bool g_castPinWait = false, g_castPinAnswered = false;
std::optional<std::string> g_castPin;
std::condition_variable g_castPinCv;
/// Elle eklenen hedefler (Mac `addManualDevice`): yoklama listesi her turda yeniden
/// kurulduğu için ayrı tutulur ve listeye birleştirilir.
std::vector<TvReply> g_manual;
ULONGLONG g_lastTvClick = 0;
int g_lastTvIndex = -1;
std::string g_lastTvHost;
ULONGLONG g_focusTick = 0;

// zincirleme ölçüm için önceki sayaçlar (işçi iş parçacığı yazar)
long long g_prevFrames = 0, g_prevBytes = 0, g_prevPkts = 0;
unsigned long long g_prevIn = 0, g_prevOut = 0;
Spark g_sp[5];

struct Hit {
    D2D1_RECT_F r;
    int kind;
    int index;
    /// KARE ÇİZİLDİĞİ andaki satır kimliği. Liste sırası tıklama ile çizim arasında
    /// kayabiliyor (yeni pencere en üste girer): index tek başına yanlış satırı seçtirirdi
    /// (ölçüldü: Chrome'a tık → cmd.exe yayını). Tıklama bu kimliği kullanır.
    HWND hwnd = nullptr;
    std::string key;
};
/// Çizim sırasında yeniden kurulan isabet listesi: fare olayı GÖNDERİLDİĞİ andaki değil,
/// son çizimdeki listeye göre çözülmeli. Çizim ve tık aynı iş parçacığında olduğu için `g_hits`
/// her zaman son tamamlanmış çizimin listesidir; OnClick yerel kopya üstünde döner. (Eskiden tık
/// bir ÖNCEKİ çizimin listesinde aranıyordu: Durdur'dan sonra kilitli moddan kalan liste mod
/// düğmelerini içermediği için ilk tıklar boşa gidiyordu.)
enum {
    H_NONE, H_MODE_WIN, H_MODE_TV, H_THEME, H_LANG, H_SEARCH, H_IP, H_REFRESH, H_ADD,
    H_WINROW, H_TVROW, H_PROFILE, H_START, H_FIND, H_FORGET, H_EVENTS, H_EBACK, H_ECLEAR,
    H_EOPEN, H_MODEM, H_POPUP_ITEM, H_ARRANGE, H_MONROW,
    H_PIN_FIELD, H_PIN_OK, H_PIN_CANCEL
};
std::vector<Hit> g_hits;

// ---------- yardımcılar ----------
std::wstring W(const std::string& s) { return Wide(s); }
std::wstring W(const char* s) { return Wide(s); }
std::string S(const std::wstring& s) { return Narrow(s); }
std::string S(const char* s) { return std::string(s); }   // T() düz const char* döner

/// Türkçe büyük harf: 'i' → 'İ', 'ı' → 'I'. CharUpper/ towupper bunu yanlış yapar
/// (Mac L10n.caps aynı kuralı koyuyor), bu yüzden elle çözülüyor.
std::wstring Caps(const std::wstring& s, bool en) {
    std::wstring o;
    o.reserve(s.size());
    for (wchar_t ch : s) {
        if (!en && ch == L'i') { o.push_back(0x0130); continue; }      // i → İ
        if (!en && ch == 0x0131) { o.push_back(L'I'); continue; }      // ı → I
        if (!en && ch == 0x011F) { o.push_back(0x011E); continue; }    // ğ → Ğ
        o.push_back(towupper(ch));
    }
    return o;
}

/// Metin dili: Paint tek iş parçacığında snapshot'tan doldurur, çizim yardıcıları buradan okur.
bool g_themeEnCache = false;
bool g_themeEn() { return g_themeEnCache; }

std::string Tstr(TextKey k) {
    std::lock_guard<std::mutex> lk(g_mu);
    return T(k, g.en);
}

std::wstring TT(TextKey k) { return W(T(k, g_themeEn())); }

/// Sayı biçimi dile bağlı (Mac L10n.number): Türkçe ondalık virgül, İngilizce nokta.
/// Ölçülen kusur: Türkçe arayüzde "0.0 Mbps" çiziliyordu.
std::string Num(double v, int digits = 1) {
    char b[48];
    snprintf(b, sizeof(b), "%.*f", digits, v);
    std::string s(b);
    if (!g_themeEn()) {
        for (char& ch : s)
            if (ch == '.') ch = ',';
    }
    return s;
}

/// Yüzde: Türkçe "%27,6", İngilizce "27.6%" (Mac'in ölçü birimi düzeni).
std::string Pct(double v) {
    return g_themeEn() ? Num(v) + "%" : ("%" + Num(v));
}

/// Mac'in numaralı yer tutucuları (%1$@ …) aynı sırada doldurulur — ham anahtarı
/// bastım ve arayüzde "%1$@ …" görünmüştü (ölçüldü).
std::string Fmt(TextKey k, bool en, std::initializer_list<std::string> args) {
    std::string s = T(k, en);
    int i = 1;
    for (const auto& a : args) {
        const std::string tok = "%" + std::to_string(i++) + "$@";
        size_t p = 0;
        while ((p = s.find(tok, p)) != std::string::npos) {
            s.replace(p, tok.size(), a);
            p += a.size();
        }
    }
    return s;
}

/// ControlClient/Pairing'in ham hata kodları (`pin_mismatch`, `locked (tekrar N sn)` …) kullanıcıya
/// gitmeden önce iki dilli metne çevrilir; tanınmayan metin olduğu gibi kalır.
std::string PairErrorText(const std::string& e, bool en) {
    if (e == "pin_mismatch" || e == "pin_expired") return S(T(TextKey::pinRejected, en));
    if (e == "PIN 6 rakam değil") return S(T(TextKey::pinBadFormat, en));
    if (e.rfind("locked (tekrar ", 0) == 0)
        return Fmt(TextKey::pinLocked, en, {std::to_string(atoi(e.c_str() + 15))});
    return e;
}

void Log(const std::string& line) {
    char path[MAX_PATH] = {};
    const DWORD n = GetTempPathA(MAX_PATH, path);
    const std::string p = n ? (std::string(path) + "PaneCast-ui.log") : std::string("PaneCast-ui.log");
    const HANDLE f = CreateFileA(p.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                                 OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD wrote = 0;
    WriteFile(f, line.c_str(), static_cast<DWORD>(line.size()), &wrote, nullptr);
    CloseHandle(f);
}

[[noreturn]] void Fail(const std::string& where, HRESULT hr) {
    char line[256];
    snprintf(line, sizeof(line), "%s hr=0x%08X\n", where.c_str(), static_cast<unsigned>(hr));
    Log(line);
    DWORD sid = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sid);
    if (sid != 0)
        MessageBoxW(nullptr, (L"Pane Cast başlatılamadı:\n" + W(line)).c_str(), L"Pane Cast",
                    MB_OK | MB_ICONERROR);
    ExitProcess(1);
}

SYSTEMTIME Now() {
    SYSTEMTIME st {};
    GetLocalTime(&st);
    return st;
}

void StartCast();
void StopCast();

void AddEvent(const std::string& s, int level = 0) {
    char hh[8];
    const SYSTEMTIME t = Now();
    snprintf(hh, sizeof(hh), "%02u:%02u", t.wHour, t.wMinute);
    const std::string hhmm(hh);
    bool fresh = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g.events.empty() && g.events.back().text == s) {
            ++g.events.back().count;              // Mac'in ×N gruplaması
        } else {
            g.events.push_back({s, 1, hhmm, level});
            if (g.events.size() > 400) g.events.erase(g.events.begin(), g.events.begin() + 100);
            fresh = true;
        }
    }
    // Dosyaya yalnız YENİ satır yazılır: tekrar eden olay 60 Hz'de akıyorsa log şişip
    // arayüzü kilitliyordu (ölçüldü: "yakalama yok" satırları binlerce kez yazılmıştı).
    if (fresh) Log(s + "\n");
    if (g_hwnd) PostMessageW(g_hwnd, kRefresh, 0, 0);
}

/// Kısa uyarı: ana ekran şeridinde görünür, olaylar sayfasına da düşer.
void Toast(const std::string& text) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g.banner = text;
        g.bannerUntil = GetTickCount64() + 12000;
    }
    AddEvent(text, 2);
}

/// Başlat/Unut hatası (Mac fail()): ana ekranda görünür kalır ve olaylara düşer. g_mu TUTULURKEN
/// çağrılmaz.
void ShowFailure(const std::string& title, const std::string& detail) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g.failTitle = title;
        g.failDetail = detail;
    }
    AddEvent(title + ": " + detail, 2);
}

void ClearFailure() {
    std::lock_guard<std::mutex> lk(g_mu);
    g.failTitle.clear();
    g.failDetail.clear();
}

unsigned ForgetGen(const std::string& host) {
    std::lock_guard<std::mutex> lk(g_pairMu);
    const auto it = g_forgetGen.find(host);
    return it == g_forgetGen.end() ? 0 : it->second;
}

void BumpForgetGen(const std::string& host) {
    std::lock_guard<std::mutex> lk(g_pairMu);
    ++g_forgetGen[host];
}

/// Eşleşmiş adreslerin arayüz kopyası (`g.pairedHosts`): boyama dosya/DPAPI okumaz. İşçi her turda
/// ve anahtarı değiştiren her yol sonrasında tazeler; iki tazeleme sıra karışmasın diye okuma ile
/// atama birlikte bu kilitte yapılır. g_mu TUTULURKEN çağrılmaz.
void RefreshPairedHosts() {
    static std::mutex once;
    std::lock_guard<std::mutex> lk(once);
    const std::vector<std::string> hosts = KeyStore::PairedHosts();
    std::lock_guard<std::mutex> lk2(g_mu);
    g.pairedHosts = std::set<std::string>(hosts.begin(), hosts.end());
}

/// Yeni eşleşmenin anahtarını ve TV adını yazar; anahtar yazılamadıysa false.
bool StoreKeyAndName(const std::string& host, const Bytes& key, const std::string& name) {
    const bool ok = KeyStore::StoreKey(host, key);
    if (ok) {
        KeyStore::StoreName(name, host);
        ClearFailure();   // bayat anahtar/PIN hatasının sebebi giderildi
    }
    RefreshPairedHosts();
    return ok;
}

/// Yerel eşleşmeyi siler; silinen anahtarı `keyOut`a koyar (yoksa boş). Okuma ile silme KeyStore'un
/// kilidi altında birlikte yapılır, dönen anahtar silinen son anahtardır. Silinemediyse hatayı
/// gösterir ve false döner: çağıran TV'ye `unpair` göndermez ve "silindi" demez.
bool TakeKeyAndForget(const std::string& host, Bytes& keyOut) {
    const bool removed = KeyStore::Remove(host, &keyOut);
    RefreshPairedHosts();
    if (!removed) {
        bool en = false;
        { std::lock_guard<std::mutex> lk(g_mu); en = g.en; }
        ShowFailure(S(T(TextKey::statusPairFailed, en)), "yerel eşleşme kaydı silinemedi: " + host);
    }
    return removed;
}

/// Eşleşme anahtarı bu bilgisayarda yok ama TV tanıyor: Mac `authenticate` hatası, PairStart ve
/// Başlat aynı metni verir.
const char* NoKeyReason() {
    return "TV eşleşmiş ama bu bilgisayarda anahtarı yok — TV'de BACK ile eşleşmeyi silip yeniden "
           "eşleştirin";
}

/// Yeni eşleşmenin anahtarı yazılamadı: TV tek taraflı eşleşmiş kalmasın diye aynı (doğrulanmış)
/// kanaldan `unpair` gönderilir (Mac submitPin).
/// TV'nin yanıtı alındıysa true.
bool UndoPairingOnTv(ControlClient& cli) {
    return cli.sendLine("{\"t\":\"unpair\"}") && cli.readLine(3000);
}

/// Doğrulanmış kanaldan gelen yeni anahtarı nesil kontrolü olmadan yazar; yazılamazsa eşleşmeyi TV'de
/// geri alır ve `why`ye nedeni yazar. Başlat yolu bunu kullanır: Unut o yolda soketi keser ve
/// anahtarı kendisi siler, kesik sokette `unpair` göndermek TV'de tek taraflı eşleşme bırakırdı.
bool StoreKeyOrUndo(ControlClient& cli, const std::string& host, const Bytes& key,
                    const std::string& name, std::string& why) {
    if (StoreKeyAndName(host, key, name)) return true;
    UndoPairingOnTv(cli);
    why = "anahtar DPAPI deposuna yazılamadı; eşleşme geri alındı";
    return false;
}

/// PairSubmit yolu: anahtarı yazar. İki durumda eşleşmeyi iki uçtan geri alır ve
/// `why`ye nedeni yazar: anahtar yazılamadı, ya da Unut `gen`den sonra araya girdi (30 sn bekleme
/// dolmuş, "iki uçta silindi" denmişti; anahtar şimdi geri gelmesin).
bool StoreKeyUnlessForgotten(ControlClient& cli, const std::string& host, const Bytes& key,
                             const std::string& name, unsigned gen, std::string& why) {
    if (!StoreKeyOrUndo(cli, host, key, name, why)) return false;
    if (ForgetGen(host) != gen) {
        if (!UndoPairingOnTv(cli)) {
            // TV geri almayı onaylamadı: yerel anahtarı silmek TV'yi tek taraflı eşleşmiş bırakırdı.
            why = "Unut ile iptal edildi ama TV eşleşmeyi geri almadı; yerel anahtar korundu";
            bool en = false;
            { std::lock_guard<std::mutex> lk(g_mu); en = g.en; }
            ShowFailure(S(T(TextKey::statusPairFailed, en)), why);
            return false;
        }
        Bytes unused;
        TakeKeyAndForget(host, unused);
        why = "Unut ile iptal edildi; eşleşme geri alındı";
        return false;
    }
    return true;
}

// ---------- çizim ----------
void SetBrush(const D2D1_COLOR_F& c) {
    if (!g_brush) g_rt->CreateSolidColorBrush(c, &g_brush);
    if (g_brush) g_brush->SetColor(c);
}

void FillRR(const D2D1_RECT_F& r, float rad) {
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, rad, rad);
    g_rt->FillRoundedRectangle(&rr, g_brush);
}

void StrokeRR(const D2D1_RECT_F& r, float rad, float w = 1.f) {
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, rad, rad);
    g_rt->DrawRoundedRectangle(&rr, g_brush, w);
}

void Line(const std::wstring& s, D2D1_RECT_F r, IDWriteTextFormat* fmt, const D2D1_COLOR_F& c,
          DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING) {
    if (s.empty() || !fmt) return;
    if (fmt == fMed || fmt == fBody) r.top += 2;
    SetBrush(c);
    fmt->SetTextAlignment(align);
    g_rt->DrawText(s.c_str(), static_cast<UINT32>(s.size()), fmt, &r, g_brush,
                   D2D1_DRAW_TEXT_OPTIONS_CLIP, DWRITE_MEASURING_MODE_NATURAL);
    fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
}

void Line(const wchar_t* s, D2D1_RECT_F r, IDWriteTextFormat* fmt, const D2D1_COLOR_F& c,
          DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING) {
    Line(std::wstring(s), r, fmt, c, align);
}

D2D1_RECT_F Off(D2D1_RECT_F r, float dy) {
    return {r.left, r.top + dy, r.right, r.bottom + dy};
}

void Panel(D2D1_RECT_F r, bool alt = false) {
    SetBrush(alt ? P().cardAlt : P().card);
    FillRR(r, 9.f);
    SetBrush(P().stroke);
    StrokeRR(r, 9.f);
}

void Led(D2D1_RECT_F r, const D2D1_COLOR_F& c) {
    SetBrush(c);
    const D2D1_POINT_2F ctr {(r.left + r.right) / 2.f, (r.top + r.bottom) / 2.f};
    g_rt->FillEllipse({ctr.x, ctr.y, 4.f, 4.f}, g_brush);
}

float MeasureW(const std::wstring& s, IDWriteTextFormat* fmt) {
    IDWriteTextLayout* l = nullptr;
    if (FAILED(g_dw->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), fmt, 4000.f, 400.f,
                                      &l)) || !l)
        return 0.f;
    DWRITE_TEXT_METRICS m {};
    l->GetMetrics(&m);
    const float w = m.widthIncludingTrailingWhitespace;
    l->Release();
    return w;
}

void Button(D2D1_RECT_F r, const std::wstring& label, int kind, const D2D1_COLOR_F& fill,
            bool enabled = true, int index = 0) {
    D2D1_COLOR_F fc = fill;
    if (!enabled) fc = D2D1_COLOR_F {fill.r * 0.55f + 0.2f, fill.g * 0.55f + 0.2f,
                                     fill.b * 0.55f + 0.2f, 1.f};
    SetBrush(fc);
    FillRR(r, 8.f);
    SetBrush(P().stroke);
    StrokeRR(r, 8.f);
    D2D1_RECT_F t = r;
    t.top += (r.bottom - r.top - 18.f) / 2.f;
    t.left += 8;
    t.right -= 8;
    Line(label, t, fSb, enabled ? (P().light ? P().text : D2D1_COLOR_F {1, 1, 1, 1}) : P().faint,
         DWRITE_TEXT_ALIGNMENT_CENTER);
    if (enabled) g_hits.push_back({r, kind, index});
}

/// Etiket + değer + LED: Mac'in durum çipi (etiket yerelin büyük harfiyle basılır).
void Chip(D2D1_RECT_F r, const std::wstring& key, const std::wstring& value,
          const D2D1_COLOR_F& led) {
    const std::wstring k = Caps(key, g_themeEn());
    Panel(r);
    D2D1_RECT_F kr {r.left + 10, r.top + 5, r.left + 10 + MeasureW(k, fTiny) + 6, r.bottom - 4};
    Line(k, kr, fTiny, P().dim);
    D2D1_RECT_F v {kr.right + 2, r.top + 3, r.right - 24, r.bottom - 3};
    Line(value, v, fMed, P().text);
    Led({r.right - 18, r.top + 8, r.right - 10, r.top + 16}, led);
}

/// Ölçü kutusu: başlık, büyük değer + birim, ayrıntı satırı, sparkline.
void Tile(D2D1_RECT_F r, const std::wstring& title, const std::wstring& value,
          const std::wstring& unit, const std::wstring& detail, const Spark& sp,
          const D2D1_COLOR_F& line) {
    Panel(r);
    Line(Caps(title, g_themeEn()), {r.left + 10, r.top + 8, r.right - 10, r.top + 21}, fTiny,
         P().dim);
    const float vw = MeasureW(value, fBig);
    Line(value, {r.left + 10, r.top + 24, r.left + 10 + vw + 2, r.top + 50}, fBig, P().text);
    if (!unit.empty())
        Line(unit, {r.left + 12 + vw, r.top + 33, r.right - 10, r.top + 47}, fUnit, P().dim);
    Line(detail, {r.left + 10, r.top + 54, r.right - 10, r.top + 67}, fSmall, P().faint);
    const D2D1_RECT_F gr {r.left + 10, r.top + 70, r.right - 10, r.bottom - 8};
    if (gr.bottom - gr.top > 10.f) {
        SetBrush(P().stroke);
        g_rt->DrawLine({gr.left, (gr.top + gr.bottom) / 2.f}, {gr.right, (gr.top + gr.bottom) / 2.f},
                       g_brush, 1.f);
        bool flat = true;
        for (double x : sp.v)
            if (x > 1e-9) flat = false;
        if (sp.v.size() > 1 && !flat) {
            // Hep sıfır seri: Mac boş durumda yalnız soluk taban çizgisi gösteriyor;
            // biz kutu renginde düz bir çizgi basıyorduk (ölçülen görsel fark).
            double lo = sp.v.front(), hi = lo;
            for (double x : sp.v) { lo = std::min(lo, x); hi = std::max(hi, x); }
            const double span = hi - lo < 1e-6 ? 1.0 : hi - lo;
            const size_t n = sp.v.size();
            SetBrush(line);
            for (size_t i = 1; i < n; ++i) {
                const float x0 = gr.left + (gr.right - gr.left) * (i - 1) / (float)(n - 1);
                const float x1 = gr.left + (gr.right - gr.left) * i / (float)(n - 1);
                const float y0 = gr.bottom - (gr.bottom - gr.top) * ((float)sp.v[i - 1] - lo) / span;
                const float y1 = gr.bottom - (gr.bottom - gr.top) * ((float)sp.v[i] - lo) / span;
                g_rt->DrawLine({x0, y0}, {x1, y1}, g_brush, 1.7f);
            }
        }
    }
}

/// Alan (arama / elle adres / PIN): çerçeve + yer tutucu + imleç. Odaktaysa çift
/// çizgiyle işaretlenir; Mac'te alan seçiliyken tek mavi çerçeve görünüyor — yoksa
/// PIN yazarken nereye yazıldığı belli değildi (ölçülen arayüz kusuru).
void Field(D2D1_RECT_F r, const std::wstring& text, const std::wstring& placeholder, int kind,
           const wchar_t* glyph = nullptr) {
    float inset = 0.f;
    if (glyph) {
        const float gw = MeasureW(glyph, fBody);
        Line(glyph, {r.left + 8, r.top + 4, r.left + 10 + gw, r.bottom}, fBody, P().faint);
        inset = gw + 6.f;
    }
    if (g_focus == kind) {
        SetBrush(P().led);
        StrokeRR({r.left - 2, r.top - 2, r.right + 2, r.bottom + 2}, 8.f);
    }
    SetBrush(P().light ? D2D1_COLOR_F {1, 1, 1, 1} : D2D1_COLOR_F {0, 0, 0, 0.22f});
    FillRR(r, 6.f);
    SetBrush(P().stroke);
    StrokeRR(r, 6.f);
    D2D1_RECT_F t {r.left + 8 + inset, r.top + 5, r.right - 8, r.bottom - 3};
    if (text.empty()) Line(placeholder, t, fBody, P().faint);
    else {
        std::wstring shown = text;
        Line(shown, t, fBody, P().text);
        if (g_focus == kind) {
            const float cw = MeasureW(shown, fBody);
            SetBrush(P().text);
            g_rt->FillRectangle({std::min(t.left + cw + 1, t.right - 1), r.top + 6,
                                 std::min(t.left + cw + 3, t.right), r.bottom - 6},
                                g_brush);
        }
    }
    g_hits.push_back({r, kind, 0});
}

/// Mac'in açılır düğme metni katalogda zaten önekiyle duruyor ("Tema · Sistem"),
/// ikinci bir önek eklenmez (ölçüldü: "Tema · Tema · Sistem" çizilmişti).
std::wstring ThemeLabel() {
    return g_theme == 0 ? TT(TextKey::uiThemeSystem)
           : g_theme == 1 ? TT(TextKey::uiThemeLight) : TT(TextKey::uiThemeDark);
}

std::wstring LangLabel() {
    return g.en ? TT(TextKey::uiLangEnglish) : TT(TextKey::uiLangTurkish);
}

// ---------- hesaplama ----------
const char* kProfileNames[] = {"1080p60 (12 Mbps)", "1080p30 (8 Mbps)", "720p60 (6 Mbps)"};
const int kProfileFps[] = {60, 30, 60};
const int kProfileW[] = {1920, 1920, 1280};
const int kProfileH[] = {1080, 1080, 720};
const long long kProfileBps[] = {12000000, 8000000, 6000000};

struct Layout {
    float inset, usable, leftW, rightW, listH;
    D2D1_RECT_F body;
};

Layout ComputeLayout(float wd, float hd) {
    Layout L {};
    L.inset = std::max(kPad, (wd - kMaxContent) / 2.f);
    L.usable = std::max(360.f, wd - 2 * L.inset);
    L.leftW = std::max(300.f, static_cast<float>(std::lround((L.usable - kGap) * 0.58f)));
    L.rightW = std::max(230.f, L.usable - kGap - L.leftW);
    const float fixed = 76.f + 142.f + kGap;            // Mac Grid.fixedH
    L.listH = std::max(kListMinH, hd - kHeaderH - fixed - 260.f);
    L.body = {0, kHeaderH, wd, hd};
    return L;
}

float ContentHeight(const Layout& L, float hd) {
    return kHeaderH + 16.f + kToolbarH + 10.f + kSectionH + 6.f + L.listH + 12.f + kBand1H + 8.f +
           kBand2H + 12.f + kHintH + 14.f + kChipH + 12.f + kTileH + 16.f + 74.f + 12.f + 40.f +
           24.f;
}

// ---------- boyama ----------
void PaintHeader(float wd, const UiState& snap) {
    Line(L"Pane Cast", {kPad, 10, kPad + 130, 36}, fTitle, P().text);
    const float tw = MeasureW(L"Pane Cast", fTitle);
    const std::wstring mWin = TT(TextKey::uiModeWindow), mTv = TT(TextKey::uiModeTvScreen);
    const float segW = 32.f + MeasureW(mWin, fBody) + MeasureW(mTv, fBody);
    const D2D1_RECT_F seg {kPad + tw + 22, 10, kPad + tw + 22 + segW, 36};
    Panel(seg, true);
    const float split = seg.left + 16.f + MeasureW(mWin, fBody);
    {
        const bool tvMode = snap.tvDisplayMode;
        const bool locked = snap.casting;   // Mac: yayın sürerken mod değişmez
        D2D1_RECT_F a {seg.left + 2, seg.top + 2, split - 2, seg.bottom - 2};
        D2D1_RECT_F b {split + 2, seg.top + 2, seg.right - 2, seg.bottom - 2};
        SetBrush(P().stroke);
        if (!tvMode) FillRR(a, 6.f);
        else FillRR(b, 6.f);
        Line(TT(TextKey::uiModeWindow), {a.left + 8, a.top + 3, a.right - 4, a.bottom}, fBody,
             !tvMode ? (locked ? P().dim : P().text) : P().faint);
        Line(TT(TextKey::uiModeTvScreen), {b.left + 8, b.top + 3, b.right - 4, b.bottom}, fBody,
             tvMode ? (locked ? P().dim : P().text) : P().faint);
        if (!locked) {
            g_hits.push_back({a, H_MODE_WIN, 0});
            g_hits.push_back({b, H_MODE_TV, 0});
        }
    }
    // sağ yığın: tema, dil, durum rozeti
    const D2D1_RECT_F pill {wd - kPad - 180, 12, wd - kPad, 36};
    {
        const bool running = snap.casting;
        SetBrush(running ? P().ok : P().bad);
        FillRR(pill, 12.f);
        const std::wstring s = running ? TT(TextKey::statusOnAir) : TT(TextKey::uiStatusReady);
        Line(s, {pill.left + 8, pill.top + 4, pill.right - 8, pill.bottom}, fSb,
             D2D1_COLOR_F {1, 1, 1, 1}, DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    const D2D1_RECT_F lang {pill.left - 158, 10, pill.left - 8, 36};
    const D2D1_RECT_F theme {lang.left - 158, 10, lang.left - 8, 36};
    // Mac'te bunlar NSPopUpButton: ⌄ işareti menü olduklarını söylüyor (ölçülen fark:
    // Windows sürümünde düz düğme gibi görünüyor, liste nereye bağlanıyor belli değildi).
    Button(theme, ThemeLabel() + L"  ▾", H_THEME, P().cardAlt);
    Button(lang, LangLabel() + L"  ▾", H_LANG, P().cardAlt);
}

/// `\\.\DISPLAYn` → "Ekran n" / "Display n": GDI adı kullanıcıya ham gösterilmez.
std::wstring ScreenLabel(const std::wstring& gdi, bool en) {
    const size_t p = gdi.rfind(L"DISPLAY");
    if (p == std::wstring::npos) return gdi;
    return std::wstring(en ? L"Display " : L"Ekran ") + gdi.substr(p + 7);
}

/// Sanal TV ekranı sürücüsünün bağdaştırıcı adı ("Pane Cast TV Display"): ekranı başka süreç
/// (ya da önceki oturum) açtıysa da haritada TV ekranı olarak tanınır.
bool IsPaneCastAdapter(const std::wstring& gdi) {
    DISPLAY_DEVICEW dd {};
    dd.cb = sizeof(dd);
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); ++i)
        if (gdi == dd.DeviceName) return wcsstr(dd.DeviceString, L"Pane Cast") != nullptr;
    return false;
}

struct MapScreen {
    std::wstring label;
    RECT r = {};
    bool tv = false;        // sanal TV ekranı (ya da sürücüsüz kipte seçili monitör)
    bool pending = false;   // yayın dışında "belirecek" yer tutucu
    int monIndex = -1;      // tıklanabilir monitör sırası (yalnız sürücüsüz kip)
};

/// Mac ScreenLayout.describe eşdeğeri: soldan sağa liste + TV ekranının konumu.
void DescribeScreens(const std::vector<MapScreen>& all, bool en, std::wstring& list,
                     std::wstring& place) {
    std::vector<const MapScreen*> real;
    const MapScreen* tv = nullptr;
    for (const auto& s : all) {
        if (s.pending) continue;
        real.push_back(&s);
        if (s.tv) tv = &s;
    }
    std::sort(real.begin(), real.end(),
              [](const MapScreen* a, const MapScreen* b) { return a->r.left < b->r.left; });
    std::wstring items;
    for (const MapScreen* s : real) {
        if (!items.empty()) items += L" · ";
        items += s->label + L" " + std::to_wstring(s->r.right - s->r.left) + L"x" +
                 std::to_wstring(s->r.bottom - s->r.top) + L" @" + std::to_wstring(s->r.left) +
                 L"," + std::to_wstring(s->r.top);
        if (s->tv) items += L" · TV";
    }
    list = W(Fmt(TextKey::tvMapList, en, {S(items)}));
    if (!tv) {
        place = TT(TextKey::tvMapOff);
        return;
    }
    LONG maxR = LONG_MIN, minL = LONG_MAX, maxB = LONG_MIN, minT = LONG_MAX;
    for (const MapScreen* s : real) {
        if (s == tv) continue;
        maxR = std::max(maxR, s->r.right);
        minL = std::min(minL, s->r.left);
        maxB = std::max(maxB, s->r.bottom);
        minT = std::min(minT, s->r.top);
    }
    const std::string nm = S(tv->label + TT(TextKey::tvPanelMapTvSuffix));
    TextKey k = TextKey::tvMapOnBetween;
    if (real.size() > 1) {
        if (tv->r.left >= maxR - 1) k = TextKey::tvMapOnRight;
        else if (tv->r.right <= minL + 1) k = TextKey::tvMapOnLeft;
        else if (tv->r.bottom <= minT + 1) k = TextKey::tvMapOnTop;
        else if (tv->r.top >= maxB - 1) k = TextKey::tvMapOnBottom;
    }
    place = W(k == TextKey::tvMapOnBetween
                  ? Fmt(k, en, {nm, std::to_string(tv->r.left), std::to_string(tv->r.top)})
                  : Fmt(k, en, {nm}));
}

ID2D1StrokeStyle* g_dashStyle = nullptr;

void PaintTvScreenPanel(const Layout& L, float dy, const UiState& snap) {
    const D2D1_RECT_F box {L.inset, 0, L.inset + L.leftW, L.listH};
    D2D1_RECT_F b = Off(box, dy);
    Panel(b, true);

    const bool en = g_themeEn();
    const float pad = 14.f;
    const float h = b.bottom - b.top;
    const D2D1_RECT_F titleR {b.left + pad, b.top + pad, b.right - pad, b.top + pad + 18.f};
    Line(TT(TextKey::tvPanelTitle), titleR, fSb, P().text);

    // Mac TVScreenPanel.layout: küçük panelde önce ekran dökümü, sonra açıklama gider; harita kalır.
    float y = titleR.bottom + 8.f;
    const bool showBody = h >= 230.f;
    if (showBody) {
        const D2D1_RECT_F bodyR {b.left + pad, y, b.right - pad, y + 58.f};
        if (g_vdispPresent) Line(TT(TextKey::tvPanelBody), bodyR, fWrap, P().dim);
        else Line(TT(TextKey::tvScreenNoDriver), bodyR, fWrap, P().warn);
        y += 62.f;
    }
    const float descH = 66.f;
    const bool showDesc = h - (y - b.top) - descH >= 90.f;
    const D2D1_RECT_F mapR {b.left + pad, y, b.right - pad,
                            showDesc ? b.bottom - pad - descH - 8.f : b.bottom - pad};

    // ---- ekranlar: gerçek monitörler + (sürücü varken) sanal TV ekranı
    const auto monitors = EnumMonitors();
    const HMONITOR chosen = ResolveMonitor(snap.selMonitor, g_hwnd);
    const std::wstring vname = snap.vdispName.empty() ? std::wstring() : W(snap.vdispName);
    std::vector<MapScreen> screens;
    bool vFound = false;
    for (size_t i = 0; i < monitors.size(); ++i) {
        MapScreen s;
        s.label = ScreenLabel(monitors[i].name, en);
        s.r = monitors[i].r;
        s.monIndex = static_cast<int>(i);
        if (g_vdispPresent)
            s.tv = (!vname.empty() && monitors[i].name == vname) || IsPaneCastAdapter(monitors[i].name);
        else s.tv = monitors[i].hmon == chosen;
        vFound = vFound || (g_vdispPresent && s.tv);
        screens.push_back(std::move(s));
    }
    if (g_vdispPresent && !vFound) {
        LONG minY = 0, maxX = 0;
        if (!monitors.empty()) {
            minY = monitors[0].r.top;
            maxX = monitors[0].r.right;
            for (const auto& m : monitors) {
                minY = std::min(minY, m.r.top);
                maxX = std::max(maxX, m.r.right);
            }
        }
        MapScreen s;
        s.label = W(Fmt(TextKey::tvMapPending, en, {"1920", "1080"}));
        s.r = {maxX, minY, maxX + 1920, minY + 1080};
        s.tv = true;
        s.pending = true;
        screens.push_back(std::move(s));
    }

    if (mapR.bottom > mapR.top + 20.f) {
        SetBrush(P().light ? D2D1_COLOR_F{0, 0, 0, 0.04f} : D2D1_COLOR_F{0, 0, 0, 0.22f});
        FillRR(mapR, 6.f);
        SetBrush(P().stroke);
        StrokeRR(mapR, 6.f);

        if (screens.empty()) {
            Line(TT(TextKey::tvPanelNoScreens), {mapR.left + 10, mapR.top + 10, mapR.right - 10, mapR.bottom - 10}, fSmall, P().faint);
        } else {
            LONG minX = screens[0].r.left, maxX = screens[0].r.right;
            LONG minY = screens[0].r.top, maxY = screens[0].r.bottom;
            for (const auto& m : screens) {
                minX = std::min(minX, m.r.left);
                maxX = std::max(maxX, m.r.right);
                minY = std::min(minY, m.r.top);
                maxY = std::max(maxY, m.r.bottom);
            }
            const float spanW = std::max(1.f, static_cast<float>(maxX - minX));
            const float spanH = std::max(1.f, static_cast<float>(maxY - minY));
            const float mapW = (mapR.right - mapR.left) - 20.f;
            const float mapH = (mapR.bottom - mapR.top) - 20.f;
            const float scale = std::min(mapW / spanW, mapH / spanH);
            const float ox = mapR.left + 10.f + (mapW - spanW * scale) / 2.f;
            const float oy = mapR.top + 10.f + (mapH - spanH * scale) / 2.f;

            if (!g_dashStyle && g_d2d)
                g_d2d->CreateStrokeStyle(D2D1::StrokeStyleProperties(
                                             D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
                                             D2D1_CAP_STYLE_FLAT, D2D1_LINE_JOIN_MITER, 10.f,
                                             D2D1_DASH_STYLE_DASH, 0.f),
                                         nullptr, 0, &g_dashStyle);
            for (const auto& m : screens) {
                const float mx = ox + (m.r.left - minX) * scale;
                const float my = oy + (m.r.top - minY) * scale;
                const float mw = std::max(20.f, (m.r.right - m.r.left) * scale);
                const float mh = std::max(15.f, (m.r.bottom - m.r.top) * scale);
                const D2D1_RECT_F mr {mx, my, mx + mw, my + mh};
                const D2D1_COLOR_F acc = P().accent;
                if (m.pending) {
                    SetBrush(D2D1_COLOR_F{acc.r, acc.g, acc.b, 0.08f});
                    FillRR(mr, 4.f);
                    SetBrush(D2D1_COLOR_F{acc.r, acc.g, acc.b, 0.75f});
                    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(mr, 4.f, 4.f);
                    g_rt->DrawRoundedRectangle(&rr, g_brush, 1.5f, g_dashStyle);
                    Line(m.label, {mr.left + 4, mr.top + (mr.bottom - mr.top) / 2 - 15, mr.right - 4, mr.bottom - 2},
                         fWrap, acc, DWRITE_TEXT_ALIGNMENT_CENTER);
                    continue;
                }
                SetBrush(m.tv ? D2D1_COLOR_F{acc.r, acc.g, acc.b, 0.25f} : (P().light ? D2D1_COLOR_F{1, 1, 1, 0.7f} : D2D1_COLOR_F{1, 1, 1, 0.10f}));
                FillRR(mr, 4.f);
                SetBrush(m.tv ? acc : P().stroke);
                StrokeRR(mr, 4.f, m.tv ? 2.f : 1.f);
                if (!g_vdispPresent && !snap.casting && m.monIndex >= 0)
                    g_hits.push_back({mr, H_MONROW, m.monIndex});

                const int wPix = m.r.right - m.r.left;
                const int hPix = m.r.bottom - m.r.top;
                const std::wstring name = m.tv ? W(Fmt(TextKey::tvPanelMapTvName, en, {S(m.label)})) : m.label;
                const std::wstring dim = std::to_wstring(wPix) + L"x" + std::to_wstring(hPix);
                const float cy = (mr.top + mr.bottom) / 2.f;
                const D2D1_COLOR_F tc = m.tv ? acc : P().text;
                Line(name, {mr.left + 2, cy - 14.f, mr.right - 2, cy}, fTiny, tc, DWRITE_TEXT_ALIGNMENT_CENTER);
                Line(dim, {mr.left + 2, cy + 1.f, mr.right - 2, cy + 15.f}, fSmall, P().dim, DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }
    }

    if (showDesc) {
        std::wstring list, place;
        DescribeScreens(screens, en, list, place);
        const float dtop = b.bottom - pad - descH;
        Line(list, {b.left + pad, dtop, b.right - pad, dtop + 30.f}, fWrap, P().dim);
        if (g_vdispPresent)   // sürücüsüz kipte "TV ekranı konumu" anlamsız: seçili monitör var, ek ekran yok
            Line(place, {b.left + pad, dtop + 32.f, b.right - pad, b.bottom - pad}, fWrap, P().text);
    }
}

// Pencere ikonları (Mac'teki uygulama ikonu karşılığı): HICON → WIC → D2D bitmap, pencere
// kimliğine göre önbellekte. nullptr değeri "ikon bulunamadı" demektir, tekrar sorulmaz.
std::map<HWND, ID2D1Bitmap*> g_iconCache;
IWICImagingFactory* g_wic = nullptr;

HICON FindWindowIcon(HWND h, const std::string& exe, bool& owned) {
    owned = false;
    for (const WPARAM kind : {ICON_BIG, ICON_SMALL2, ICON_SMALL}) {
        DWORD_PTR r = 0;
        if (SendMessageTimeoutW(h, WM_GETICON, kind, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 30, &r) && r)
            return reinterpret_cast<HICON>(r);
    }
    if (const HICON c = reinterpret_cast<HICON>(GetClassLongPtrW(h, GCLP_HICON))) return c;
    if (const HICON c = reinterpret_cast<HICON>(GetClassLongPtrW(h, GCLP_HICONSM))) return c;
    if (exe.empty()) return nullptr;
    SHFILEINFOW fi = {};
    if (!SHGetFileInfoW(W(exe).c_str(), 0, &fi, sizeof(fi), SHGFI_ICON | SHGFI_LARGEICON) ||
        !fi.hIcon)
        return nullptr;
    owned = true;
    return fi.hIcon;
}

ID2D1Bitmap* WindowIconBitmap(HWND h, const std::string& exe) {
    const auto it = g_iconCache.find(h);
    if (it != g_iconCache.end()) return it->second;
    ID2D1Bitmap* out = nullptr;
    if (!g_wic)
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                         IID_PPV_ARGS(&g_wic));
    bool owned = false;
    const HICON ico = g_wic ? FindWindowIcon(h, exe, owned) : nullptr;
    if (ico) {
        IWICBitmap* wb = nullptr;
        if (SUCCEEDED(g_wic->CreateBitmapFromHICON(ico, &wb)) && wb) {
            // D2D, HICON'un 32bppBGRA biçimini kabul etmiyor (0x88982F80): önceden çarpılmış
            // alfaya çevrilir.
            IWICFormatConverter* conv = nullptr;
            if (SUCCEEDED(g_wic->CreateFormatConverter(&conv)) && conv) {
                if (SUCCEEDED(conv->Initialize(wb, GUID_WICPixelFormat32bppPBGRA,
                                               WICBitmapDitherTypeNone, nullptr, 0.0,
                                               WICBitmapPaletteTypeCustom)))
                    g_rt->CreateBitmapFromWicBitmap(conv, &out);
                conv->Release();
            }
            wb->Release();
        }
        if (owned) DestroyIcon(ico);
    }
    g_iconCache[h] = out;
    return out;
}

void PaintWindowList(const Layout& L, float dy, const UiState& snap) {
    const D2D1_RECT_F box {L.inset, 0, L.inset + L.leftW, L.listH};
    D2D1_RECT_F b = Off(box, dy);
    Panel(b, true);
    float y = b.top + 4;
    std::string filt = snap.search;
    for (char& c : filt) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    int shown = 0;
    for (auto it = g_iconCache.begin(); it != g_iconCache.end();) {
        const bool alive = std::any_of(snap.wins.begin(), snap.wins.end(),
                                       [&](const WinItem& w) { return w.hwnd == it->first; });
        if (alive) { ++it; continue; }
        if (it->second) it->second->Release();
        it = g_iconCache.erase(it);
    }
    for (size_t i = 0; i < snap.wins.size(); ++i) {
        std::wstring title = W(snap.wins[i].title);
        std::string lt = S(title);
        for (char& c : lt) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        if (!filt.empty() && lt.find(filt) == std::string::npos) continue;
        if (y + kRowWin > b.bottom - 2) break;
        const D2D1_RECT_F row {b.left + 4, y, b.right - 4, y + kRowWin - 4};
        if (static_cast<int>(i) == snap.selWin) {
            SetBrush(P().sel);
            FillRR(row, 6.f);
        }
        const D2D1_RECT_F iconBox {row.left + 6, row.top + 8, row.left + 30, row.top + 32};
        if (ID2D1Bitmap* icon = WindowIconBitmap(snap.wins[i].hwnd, snap.wins[i].process)) {
            g_rt->DrawBitmap(icon, iconBox, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        } else {
            SetBrush(P().light ? D2D1_COLOR_F {0, 0, 0, 0.08f} : D2D1_COLOR_F {1, 1, 1, 0.08f});
            FillRR(iconBox, 5.f);
        }
        Line(title, {row.left + 38, row.top + 4, row.right - 8, row.top + 21}, fMed, P().text);
        RECT wr {};
        if (GetWindowRect(snap.wins[i].hwnd, &wr)) {
            std::wstring dim;
            if (IsIconic(snap.wins[i].hwnd)) {
                dim = TT(TextKey::statusWindowNotVisible);
            } else {
                dim = std::to_wstring(wr.right - wr.left) + L"x" +
                      std::to_wstring(wr.bottom - wr.top);
            }
            Line(dim, {row.left + 38, row.top + 21, row.right - 8, row.bottom}, fSmall,
                 static_cast<int>(i) == snap.selWin ? P().accent : P().faint);
        }
        g_hits.push_back({row, H_WINROW, static_cast<int>(i), snap.wins[i].hwnd, {}});
        y += kRowWin;
        ++shown;
    }
    if (shown == 0) {
        if (!snap.wins.empty() && !filt.empty()) {
            Line(TT(TextKey::hintNoSearchHits), {b.left + 12, b.top + 12, b.right - 12, b.top + 32}, fBody, P().faint);
        } else {
            Line(TT(TextKey::hintNoWindow), {b.left + 12, b.top + 12, b.right - 12, b.top + 32}, fBody, P().faint);
        }
    }
}

void PaintTvList(const Layout& L, float dy, const UiState& snap) {
    const float x0 = L.inset + L.leftW + kGap;
    D2D1_RECT_F b = Off({x0, 0, x0 + L.rightW, L.listH}, dy);
    Panel(b, true);
    float y = b.top + 4;
    if (snap.tvs.empty()) {
        Line(TT(TextKey::hintNoTv), {b.left + 12, b.top + 12, b.right - 12, b.top + 32}, fBody,
             P().faint);
        return;
    }
    for (size_t i = 0; i < snap.tvs.size() && y + kRowTv < b.bottom - 2; ++i, y += kRowTv) {
        const D2D1_RECT_F row {b.left + 4, y, b.right - 4, y + kRowTv - 4};
        if (static_cast<int>(i) == snap.selTv) {
            SetBrush(P().sel);
            FillRR(row, 6.f);
        }
        // ✓ yalnız bu bilgisayardaki anahtara bakar (Mac DeviceCell.fill); TV'nin "eşleşmiş"
        // demesi ayrı bir durumdur (cellTvThinksPaired) ve anahtar yoksa turuncu çizilir.
        const bool paired = snap.pairedHosts.count(snap.tvs[i].host) != 0;
        const bool tvThinksPaired = !paired && snap.tvs[i].paired;
        const bool online = snap.onlineHosts.count(snap.tvs[i].host) != 0;
        // Aynı adlı başka bir adres canlıysa bu satır eski adrestir (Mac liveTwin).
        bool liveTwin = false;
        for (const TvReply& o : snap.tvs)
            if (o.host != snap.tvs[i].host && o.name == snap.tvs[i].name &&
                snap.onlineHosts.count(o.host) != 0)
                liveTwin = true;
        std::wstring primary = (paired ? L"✓ " : L"○ ") + W(snap.tvs[i].name);
        Line(primary, {row.left + 10, row.top + 4, row.right - 8, row.top + 21}, fMed, P().text);
        std::wstring second;
        if (snap.casting && snap.selTv == static_cast<int>(i)) {
            second = W(Fmt(TextKey::cellOnAir, g_themeEn(), {snap.tvs[i].host}));
        } else if (snap.tvs[i].host.empty()) {
            second = TT(TextKey::cellAddressUnresolved);
        } else if (paired) {
            // Kaynak etiketi Mac'te tv.source.label; Windows'ta TV'ler hep UDP yoklamasından gelir.
            const std::string state = online ? Fmt(TextKey::cellOnline, g_themeEn(), {"yoklama"})
                                      : liveTwin ? S(T(TextKey::cellStaleAddress, g_themeEn()))
                                                 : S(T(TextKey::cellAppClosed, g_themeEn()));
            second = W(Fmt(TextKey::cellPairedLine, g_themeEn(), {snap.tvs[i].host, std::to_string(snap.tvs[i].controlPort), state}));
        } else if (tvThinksPaired) {
            second = W(Fmt(TextKey::cellTvThinksPaired, g_themeEn(), {snap.tvs[i].host, std::to_string(snap.tvs[i].controlPort)}));
        } else {
            // Kaynak etiketi yalnız TV yoklamaya yanıt verirken yazılır (Mac DeviceCell.fill).
            std::string state = online ? Fmt(TextKey::cellOnlinePairHint, g_themeEn(), {"yoklama"})
                                       : S(T(TextKey::cellOffline, g_themeEn()));
            second = W(Fmt(TextKey::cellUnpairedLine, g_themeEn(), {snap.tvs[i].host, std::to_string(snap.tvs[i].controlPort), state}));
        }
        const D2D1_COLOR_F tone = paired ? (online ? P().ok : liveTwin ? P().warn : P().dim)
                                  : tvThinksPaired ? P().warn
                                  : online ? P().bad : P().dim;
        Line(second, {row.left + 10, row.top + 22, row.right - 8, row.bottom}, fSmall, tone);
        g_hits.push_back({row, H_TVROW, static_cast<int>(i), nullptr, snap.tvs[i].host});
    }
}

void PaintBody(const Layout& L, float wd, float hd, const UiState& snap, bool starting) {
    const float dy = -g_scroll + kHeaderH + 16.f;
    g_hits.reserve(64);

    // ---- araç satırı: arama + yenile | elle adres + ekle
    {
        if (!snap.tvDisplayMode) {
            const D2D1_RECT_F search {L.inset, dy, L.inset + L.leftW - 96, dy + kToolbarH};
            Field(search, W(snap.search), TT(TextKey::uiSearchPlaceholder), H_SEARCH, L"⌕");
            Button({search.right + 8, dy, L.inset + L.leftW, dy + kToolbarH}, TT(TextKey::uiBtnRefresh),
                   H_REFRESH, P().cardAlt);
        } else {
            Button({L.inset, dy, L.inset + 170.f, dy + kToolbarH}, TT(TextKey::uiBtnArrange),
                   H_ARRANGE, P().cardAlt);
        }
        const float x0 = L.inset + L.leftW + kGap;
        const D2D1_RECT_F ip {x0, dy, x0 + L.rightW - 100, dy + kToolbarH};
        Field(ip, W(snap.manualIp), TT(TextKey::uiManualIp), H_IP);
        Button({ip.right + 8, dy, x0 + L.rightW, dy + kToolbarH}, TT(TextKey::uiBtnAdd), H_ADD,
               P().cardAlt);
    }
    // ---- bölüm etiketleri
    {
        const float sy = dy + kToolbarH + 10.f;
        Line(!snap.tvDisplayMode ? TT(TextKey::uiSectionWindows) : TT(TextKey::tvPanelTitle),
             {L.inset, sy, L.inset + L.leftW, sy + kSectionH}, fTiny, P().dim);
        std::wstring tvs = TT(TextKey::uiSectionTv);
        Line(tvs, {L.inset + L.leftW + kGap, sy, wd - kPad, sy + kSectionH}, fTiny, P().dim);
    }
    if (!snap.tvDisplayMode) {
        PaintWindowList(L, dy + kToolbarH + 10.f + kSectionH + 6.f, snap);
    } else {
        PaintTvScreenPanel(L, dy + kToolbarH + 10.f + kSectionH + 6.f, snap);
    }
    PaintTvList(L, dy + kToolbarH + 10.f + kSectionH + 6.f, snap);

    // ---- bant satırları
    const float bandY = dy + kToolbarH + 10.f + kSectionH + 6.f + L.listH + 12.f;
    {
        const D2D1_RECT_F prof {L.inset, bandY, L.inset + std::min(220.f, L.leftW),
                                bandY + kBand1H};
        Button(prof, W(std::string(kProfileNames[snap.profile]) + "  ▾"), H_PROFILE,
               P().cardAlt);
        const float x0 = L.inset + L.leftW + kGap;
        Button({x0, bandY, x0 + L.rightW, bandY + kBand1H}, TT(TextKey::uiBtnFindTv), H_FIND,
               P().cardAlt);
        // Kurulum sürerken düğme Durdur'dur: basış kurulumu iptal eder (ToggleCast).
        const bool stopNext = snap.casting || starting;
        const std::wstring go = stopNext ? TT(TextKey::uiBtnStop) : TT(TextKey::uiBtnStart);
        Button({L.inset, bandY + kBand1H + 8.f, L.inset + L.leftW, bandY + kBand1H + 8.f + kBand2H},
               go, H_START, stopNext ? P().bad : P().ok);
        Button({x0, bandY + kBand1H + 8.f, x0 + L.rightW, bandY + kBand1H + 8.f + kBand2H},
               TT(TextKey::uiBtnForget), H_FORGET, P().cardAlt);
    }
    // ---- ipucu satırı
    {
        const float hy = bandY + kBand1H + 8.f + kBand2H + 12.f;
        std::wstring hintShown;
        const bool failed = !snap.failTitle.empty() && !snap.casting;
        if (failed) hintShown = W(snap.failDetail);
        else if (!snap.hint.empty()) hintShown = W(snap.hint);
        else if (snap.tvs.empty()) hintShown = TT(TextKey::hintNoTv);
        else if (snap.selWin < 0 && !snap.tvDisplayMode) hintShown = TT(TextKey::hintPickWindow);
        else hintShown = TT(TextKey::uiStatusReady);
        Line(hintShown, {L.inset, hy, wd - kPad, hy + kHintH}, fBody,
             failed ? P().bad : (snap.casting && snap.audioWarn) ? P().warn : P().dim);

        const float cy = hy + kHintH + 14.f;
        const std::wstring k1 = TT(TextKey::chipSource), k2 = TT(TextKey::chipTarget),
                             k3 = TT(TextKey::chipChannel), k4 = TT(TextKey::chipDiscovery);
        std::wstring v1 = snap.tvDisplayMode ? TT(TextKey::uiModeTvScreen)
                              : (snap.selWin >= 0 && snap.selWin < static_cast<int>(snap.wins.size())
                                     ? W(snap.wins[snap.selWin].title)
                                 : (snap.casting && snap.sourceHidden && !snap.selTitle.empty())
                                     ? W(snap.selTitle)
                                     : TT(TextKey::chipSourceNoWindow));
        std::wstring v2 = snap.selTv >= 0 && snap.selTv < static_cast<int>(snap.tvs.size())
                              ? W(Fmt(TextKey::chipTargetLine, g_themeEn(), {snap.tvs[snap.selTv].name, snap.tvs[snap.selTv].host}))
                              : TT(TextKey::chipTargetNoAddress);
        std::wstring v3 = W(Fmt(TextKey::chipChannelLine, g_themeEn(),
                                {kProfileNames[snap.profile],
                                 S(T(snap.casting ? TextKey::chipChannelOnAir : TextKey::chipChannelIdle, snap.en))}));
        // Eşleşmiş sayısı satırdaki ✓ ile aynı kaynaktan (Mac `found.filter { isPaired }`): TV'nin
        // "eşleşmiş" demesi ayrı bir durumdur ve sayıya girmez.
        int pairedCount = 0;
        for (const auto& tv : snap.tvs) { if (snap.pairedHosts.count(tv.host) != 0) ++pairedCount; }
        std::wstring v4 = W(Fmt(TextKey::chipDiscoveryCount, g_themeEn(),
                                {std::to_string(snap.tvs.size()), std::to_string(pairedCount)}));

        float cx = L.inset;
        auto chipW = [&](const std::wstring& k, const std::wstring& v) {
            return 10.f + MeasureW(Caps(k, g_themeEn()), fTiny) + 6 + MeasureW(v, fMed) + 30;
        };
        const float cw[4] = {chipW(k1, v1), chipW(k2, v2), chipW(k3, v3), chipW(k4, v4)};
        Chip({cx, cy, cx + std::min(420.f, std::max(90.f, cw[0])), cy + kChipH}, k1, v1,
             (snap.selWin >= 0 || snap.tvDisplayMode) ? P().ok : P().warn);
        cx += cw[0] + 8;
        // Hedef noktası satırla aynı çevrimiçi kaynağa bağlı (onlineHosts): kapalı TV yeşil kalmaz.
        const bool targetUp = snap.selTv >= 0 && snap.selTv < static_cast<int>(snap.tvs.size()) &&
                              (snap.casting || snap.onlineHosts.count(snap.tvs[snap.selTv].host) != 0);
        Chip({cx, cy, cx + std::min(420.f, std::max(90.f, cw[1])), cy + kChipH}, k2, v2,
             targetUp ? P().ok : P().warn);
        cx += cw[1] + 8;
        Chip({cx, cy, cx + std::min(420.f, std::max(90.f, cw[2])), cy + kChipH}, k3, v3,
             snap.casting ? P().ok : P().led);
        cx += cw[2] + 8;
        Chip({cx, cy, cx + std::min(420.f, std::max(90.f, cw[3])), cy + kChipH}, k4, v4,
             snap.tvs.empty() ? P().led : P().ok);

        // ---- ölçü kutuları
        const float ty = cy + kChipH + 12.f;
        const int cols = L.usable < 620 ? 2 : L.usable < 820 ? 3 : 5;
        const float tw = (L.usable - kGap * (cols - 1)) / cols;
        const Telemetry& t = snap.tel;
        const bool live = snap.casting;
        auto tile = [&](int i, const std::wstring& title, const std::wstring& val,
                        const std::wstring& unit, const std::wstring& det,
                        const D2D1_COLOR_F& col) {
            Tile({L.inset + i * (tw + kGap), ty, L.inset + i * (tw + kGap) + tw, ty + kTileH},
                 title, live ? val : L"—", live ? unit : L"",
                 live ? det : TT(TextKey::tileNoMeasurements), g_sp[i], col);
        };
        char b[64];
        snprintf(b, sizeof(b), "%.0f", t.fps);
        std::wstring fDet = live ? W(Fmt(TextKey::tileFpsDetail, g_themeEn(), {std::to_string(std::max(1, (int)(t.frames / std::max(1.0, t.fps))))})) : TT(TextKey::tileFpsHint);
        tile(0, TT(TextKey::tileFps), W(b), L"fps", fDet, P().accent);

        // Sayı biçimi dile bağlı (Num): Türkçede ondalık virgül.
        tile(1, TT(TextKey::tileBitrate), W(Num(t.mbps)), L"Mbps", live ? TT(TextKey::tileBitrateDetail) : TT(TextKey::tileBitrateHint), P().ok);

        snprintf(b, sizeof(b), "%.1f", t.latency);
        char p95s[32], caps[32]; snprintf(p95s, sizeof(p95s), "%.1f", t.p95); snprintf(caps, sizeof(caps), "%.1f", t.capture);
        std::wstring lDet = live ? W(Fmt(TextKey::tileLatencyDetail, g_themeEn(), {p95s, caps})) : TT(TextKey::tileLatencyHint);
        tile(2, TT(TextKey::tileLatency), W(b), L"ms", lDet, P().warn);

        snprintf(b, sizeof(b), "%llu", static_cast<unsigned long long>(t.pkts));
        std::wstring pDet = live ? W(Fmt(TextKey::tilePacketsDetail, g_themeEn(), {std::to_string(t.audioPkts), std::to_string(static_cast<long long>(t.seconds))})) : TT(TextKey::tilePacketsHint);
        tile(3, TT(TextKey::tilePackets), W(b), L"RTP", pDet, P().accent);

        const uint32_t trouble = t.nacks + t.dropped;
        std::wstring hDet = live ? W(Fmt(TextKey::tileHealthDetail, g_themeEn(), {std::to_string(t.nacks), std::to_string(t.retries), std::to_string(t.dropped)})) : TT(TextKey::tileHealthHint);
        tile(4, TT(TextKey::tileHealth),
             trouble == 0 ? TT(TextKey::tileHealthOk) : W(Fmt(TextKey::tileHealthIssues, g_themeEn(), {std::to_string(trouble)})),
             L"", hDet, trouble == 0 ? P().ok : P().warn);

        // ---- ağ şeridi
        const float ny = ty + kTileH + 16.f;
        const float nw = (L.usable - 2 * kGap) / 3.f;
        auto netCard = [&](int i, const std::wstring& title, const std::wstring& val,
                            const std::wstring& unit, const std::wstring& sub,
                            const std::wstring& pct = L"—") {
            const D2D1_RECT_F r {L.inset + i * (nw + kGap), ny,
                                 L.inset + i * (nw + kGap) + nw, ny + 74.f};
            Panel(r, true);
            Line(Caps(title, g_themeEn()), {r.left + 10, r.top + 8, r.right - 60, r.top + 21}, fTiny,
                 P().dim);
            Line(val, {r.left + 10, r.top + 28, r.left + 10 + MeasureW(val, fBig) + 2, r.top + 54},
                 fBig, P().text);
            if (!unit.empty())
                Line(unit, {r.left + 12 + MeasureW(val, fBig), r.top + 37, r.right - 60, r.top + 51},
                     fUnit, P().dim);
            Line(sub, {r.left + 10, r.top + 55, r.right - 10, r.bottom - 4}, fSmall, P().faint);
            if (i == 2) {
                const D2D1_RECT_F chk {r.right - 110, r.top - 16, r.right, r.top - 2};
                SetBrush(P().card);
                FillRR(chk, 5.f);
                const D2D1_RECT_F box {chk.left + 6, chk.top + 6, chk.left + 18, chk.bottom - 6};
                SetBrush(P().stroke);
                g_rt->DrawRectangle(&box, g_brush, 1.f);
                if (snap.modemProbe) {
                    SetBrush(P().ok);
                    g_rt->DrawLine({box.left + 3, box.top + 6}, {box.left + 7, box.bottom - 2},
                                   g_brush, 2.f);
                    g_rt->DrawLine({box.left + 7, box.bottom - 2}, {box.right - 2, box.top + 2},
                                   g_brush, 2.f);
                }
                Line(TT(TextKey::netModemToggle), {box.right + 6, chk.top + 1, chk.right - 6,
                                                   chk.bottom}, fSmall, P().dim);
                g_hits.push_back({chk, H_MODEM, 0});
            }
            Line(pct, {r.right - 52, r.top + 37, r.right - 10, r.top + 51}, fUnit, P().faint);
        };
        // Kart adı ve bağlantı hızı VARSAYILAN ROTA arayüzünden (NicCounters) gelir; hız
        // uydurulmaz, okunamazsa "okunamadı" yazısı çıkar. netCastWifi anahtarı yalnız Wi-Fi
        // arayüzünde doğru olurdu (kablolu bağlantıda yanlış etiket): düz bağlantı hızı yazılır.
        netCard(0, TT(TextKey::netCellCast),
                live ? W(Num(t.wireMbps)) : L"—", live ? L"Mbps" : L"",
                t.nicLinkMbps > 0
                    ? W((g_themeEn() ? "link speed " : "bağlantı hızı ") +
                        Num(t.nicLinkMbps, 0) + " Mbps")
                    : TT(TextKey::netCastWifiUnknown));
        netCard(1, TT(TextKey::netCellMac), W(Num(t.nicDl + t.nicUl)), L"Mbps",
                t.nicName.empty()
                    ? W("↓" + Num(t.nicDl) + " ↑" + Num(t.nicUl))
                    : W(Fmt(TextKey::netMacTraffic, g_themeEn(),
                            {Num(t.nicDl), Num(t.nicUl), t.nicName})));
        // Modem kartı: UPnP IGD yoklamasının gerçek okuması. Yanıt yoksa sayı uydurulmaz,
        // durum yazısı gösterilir (Mac'in NetStrip davranışı).
        const ModemLoad::Snapshot m = g_modem.snapshot();
        const double wanTotal = m.hasRates ? m.wanDownMbps + m.wanUpMbps : 0.0;
        const double capTotal = m.hasCapacity ? m.capDownMbps + m.capUpMbps : 0.0;
        const bool inconsistent = m.hasRates && m.hasCapacity && wanTotal > capTotal * 1.25;
        std::wstring wanVal = L"—", wanUnit = L"", wanSub = TT(TextKey::netWanProbeOff), wanPct = L"—";
        if (m.state == ModemLoad::State::Searching) {
            wanSub = TT(TextKey::netWanSearching);
        } else if (m.state == ModemLoad::State::Unreachable) {
            wanSub = TT(TextKey::netWanNoAnswer);
        } else if (m.state == ModemLoad::State::Ready) {
            const std::string n1 = Num(m.capDownMbps), n2 = Num(m.capUpMbps), n3 = Num(wanTotal);
            wanVal = W(n3);
            wanUnit = L"Mbps";
            wanSub = W(Fmt(inconsistent ? TextKey::netWanInconsistent : TextKey::netWanCapacity,
                           g_themeEn(), {n1, n2, m.accessType}));
            if (!inconsistent && capTotal > 0) {
                // Mac ondalıklı yüzde gösteriyor ("%27,6"); biz tam sayıya yuvarlıyorduk.
                wanPct = W(Pct(wanTotal / capTotal * 100.0));
            }
        }
        netCard(2, TT(TextKey::netCellWan), wanVal, wanUnit, wanSub, wanPct);

        // ---- özet + olaylar düğmesi
        const float sy2 = ny + 74.f + 12.f;
        const D2D1_RECT_F sum {L.inset, sy2, wd - kPad - 232, sy2 + 40.f};
        Panel(sum, true);
        const bool sumFailed = !snap.failTitle.empty() && !live;
        const uint32_t sumTrouble = t.nacks + t.dropped;
        Led({sum.left + 10, sum.top + 14, sum.left + 26, sum.bottom - 14},
            live ? (sumTrouble == 0 ? P().ok : P().warn) : sumFailed ? P().bad : P().led);
        std::wstring summary;
        if (sumFailed) {
            summary = W(snap.failTitle + ": " + snap.failDetail);
        } else if (live) {
            char sFps[32]; snprintf(sFps, sizeof(sFps), "%.0f", t.fps);
            summary = W(Fmt(TextKey::sumStreamRunning, g_themeEn(),
                            {std::to_string(static_cast<long long>(t.seconds)), std::to_string(t.pkts),
                             std::to_string(sumTrouble), sFps}));
        } else if (snap.tvs.empty()) {
            summary = TT(TextKey::sumStartNoTv);
        } else if (snap.selWin < 0 && !snap.tvDisplayMode) {
            summary = TT(TextKey::sumStartNoWindow);
        } else if (snap.selTv >= 0 && snap.pairedHosts.count(snap.selTvHost) == 0) {
            summary = TT(TextKey::sumPermissionWaiting);
        } else {
            summary = TT(TextKey::summaryReady);
        }
        Line(summary, {sum.left + 32, sum.top + 10, sum.right - 10, sum.bottom - 6}, fSb, P().text);
        std::wstring ebtn = W(Fmt(TextKey::eventsCount, g_themeEn(), {std::to_string(snap.events.size()), std::to_string(snap.events.size())}));
        Button({sum.right + 8, sy2, wd - kPad, sy2 + 40.f}, ebtn, H_EVENTS, P().cardAlt);

        if (!snap.banner.empty() && GetTickCount64() < snap.bannerUntil) {
            const float by = sy2 + 40.f + 8.f;
            const D2D1_RECT_F bar {L.inset, by, wd - kPad, by + 34.f};
            Panel(bar, true);
            SetBrush(P().warn);
            const D2D1_RECT_F dot {bar.left + 12, bar.top + 14, bar.left + 22, bar.bottom - 14};
            FillRR(dot, 5.f);
            Line(W(snap.banner), {bar.left + 32, bar.top + 8, bar.right - 10, bar.bottom - 4},
                 fSb, P().warn);
        }
        g_contentH = sy2 + 40.f + 24.f + g_scroll;
    }
}

void PaintEvents(float wd, float hd, const UiState& snap) {
    const float top = kHeaderH + 12.f;
    Line(TT(TextKey::eventsTitle), {12, top, wd - 400, top + 22}, fSb, P().text);
    Button({wd - 12 - 84, top - 2, wd - 12 - 100 + 84, top + 24}, TT(TextKey::eventsOpenLog),
           H_EOPEN, P().cardAlt);
    Button({wd - 12 - 196, top - 2, wd - 12 - 112, top + 24}, TT(TextKey::eventsClear), H_ECLEAR,
           P().cardAlt);
    Button({wd - 12 - 292, top - 2, wd - 12 - 208, top + 24}, TT(TextKey::eventsBack), H_EBACK,
           P().cardAlt);
    const D2D1_RECT_F status {12, top + 34, wd - 24, top + 64};
    Panel(status, true);
    Led({status.left + 8, status.top + 7, status.left + 20, status.bottom - 7},
        snap.casting ? P().ok : P().led);
    std::string measured;
    if (snap.casting) {
        char fstr[32], bstr[32], pstr[32], lossStr[32];
        snprintf(fstr, sizeof(fstr), "%.1f", snap.tel.fps);
        snprintf(bstr, sizeof(bstr), "%.1f", snap.tel.mbps);
        snprintf(pstr, sizeof(pstr), "%llu", static_cast<unsigned long long>(snap.tel.pkts));
        snprintf(lossStr, sizeof(lossStr), "%u", snap.tel.nacks + snap.tel.dropped);
        measured = Fmt(TextKey::eventsMeasured, g_themeEn(), {fstr, bstr, pstr, lossStr});
    } else {
        measured = S(T(TextKey::tileNoMeasurements, g_themeEn()));
    }

    std::string stText = S(T(snap.casting ? TextKey::chipChannelOnAir : TextKey::uiStatusReady, g_themeEn()));
    std::string channel = kProfileNames[snap.profile];
    std::string statusLine = Fmt(TextKey::eventsStatusLine, g_themeEn(), {stText, channel, measured});
    Line(W(statusLine), {status.left + 28, status.top + 6, status.right - 10, status.bottom - 4},
         fSb, P().text);

    std::string summary = snap.hint.empty() ? S(T(TextKey::uiStatusReady, g_themeEn())) : snap.hint;
    std::string countsLine = Fmt(TextKey::eventsCounts, g_themeEn(),
                                 {summary, std::to_string(snap.events.size()), std::to_string(snap.events.size()), "v" + std::string(kVersion)});
    Line(W(countsLine), {12, top + 72, wd - 24, top + 88}, fBody, P().dim);

    const D2D1_RECT_F list {12, top + 96, wd - 12, hd - 16};
    Panel(list, true);
    float y = list.top + 6;
    const size_t first = snap.events.size() > 24 ? snap.events.size() - 24 : 0;
    for (size_t i = first; i < snap.events.size() && y + 22 < list.bottom - 4; ++i, y += 22) {
        const EventRow& e = snap.events[i];
        const D2D1_COLOR_F c = e.level == 2 ? P().bad : e.level == 1 ? P().warn
                                                  : e.level == 3 ? P().ok : P().dim;
        Led({list.left + 8, y + 6, list.left + 16, y + 14}, c);
        Line(W(e.hhmm), {list.left + 20, y, list.left + 58, y + 18}, fMono, P().faint);
        std::wstring lineTxt = e.count > 1 ? W(Fmt(TextKey::eventRowRepeat, g_themeEn(), {e.text, std::to_string(e.count)})) : W(e.text);
        Line(lineTxt, {list.left + 62, y, list.right - 10, y + 18}, fBody, P().text);
    }
    (void)Fmt(TextKey::eventsRawLogTip, g_themeEn(), {"PaneCast-ui.log"});
}

void PaintPopup(const UiState& snap, float winW) {
    if (!g_openPopup) return;
    const int n = 3;
    const float w = std::max(240.f, g_popupAnchor.right - g_popupAnchor.left), h = 26.f * n + 8.f;
    // Çapa: açan düğmenin altına, sağa/ sola taşmadan.
    float left = g_popupAnchor.left;
    if (left + w > winW - 8) left = std::max(8.f, winW - 8 - w);
    const D2D1_RECT_F box {left, g_popupAnchor.bottom + 4, left + w,
                           g_popupAnchor.bottom + 4 + h};
    Panel(box);
    for (int i = 0; i < n; ++i) {
        const D2D1_RECT_F it {box.left + 4, box.top + 4 + 26.f * i, box.right - 4,
                              box.top + 4 + 26.f * (i + 1)};
        std::wstring label;
        if (g_openPopup == 1) label = W(kProfileNames[i]);
        else if (g_openPopup == 2)
            label = i == 0 ? TT(TextKey::uiThemeSystem)
                           : i == 1 ? TT(TextKey::uiThemeLight) : TT(TextKey::uiThemeDark);
        else label = i == 0 ? TT(TextKey::uiLangSystem)
                            : i == 1 ? TT(TextKey::uiLangEnglish) : TT(TextKey::uiLangTurkish);
        Line(label, {it.left + 8, it.top + 4, it.right - 8, it.bottom}, fBody, P().text);
        g_hits.push_back({it, H_POPUP_ITEM, g_openPopup * 10 + i});
    }
}

/// Mac'teki NSAlert'un (başlık + bilgi + tek alan + iki düğme) D2D karşılığı.
/// Uzun bilgi metni tek satıra sığmıyor: boşluktan iki satıra bölünür.
void PaintPinDialog(float wd, float hd) {
    if (!g_pinOpen) return;
    const float w = 392.f, h = 186.f;
    const D2D1_RECT_F box {(wd - w) / 2.f, (hd - h) / 2.f, (wd + w) / 2.f, (hd + h) / 2.f};
    SetBrush(D2D1_COLOR_F {0.f, 0.f, 0.f, 0.45f});
    g_rt->FillRectangle({0, 0, wd, hd}, g_brush);
    Panel(box);
    Line(TT(TextKey::dlgPinTitle), {box.left + 16, box.top + 10, box.right - 16, box.top + 32},
         fMed, P().accent);
    const std::wstring info = TT(TextKey::dlgPinInfo);
    size_t cut = info.size() / 2;
    while (cut < info.size() && info[cut] != L' ') ++cut;
    if (cut < info.size()) {
        Line(info.substr(0, cut), {box.left + 16, box.top + 34, box.right - 16, box.top + 54},
             fSmall, P().dim);
        Line(info.substr(cut + 1), {box.left + 16, box.top + 52, box.right - 16, box.top + 72},
             fSmall, P().dim);
    } else {
        Line(info, {box.left + 16, box.top + 34, box.right - 16, box.top + 72}, fSmall, P().dim);
    }
    const std::wstring digits = W(g_pinText);
    Field({box.left + 16, box.top + 84, box.left + 176, box.top + 112}, digits, L"123456",
          H_PIN_FIELD);
    const D2D1_RECT_F ok {box.right - 200, box.bottom - 40, box.right - 104, box.bottom - 14};
    const D2D1_RECT_F no {box.right - 98, box.bottom - 40, box.right - 16, box.bottom - 14};
    SetBrush(P().accent);
    FillRR(ok, 6.f);
    const float tyOk = ok.top + (ok.bottom - ok.top - 18.f) / 2.f;
    Line(TT(TextKey::dlgPair), {ok.left + 8, tyOk, ok.right - 8, ok.bottom}, fBody,
         P().light ? D2D1_COLOR_F {0.f, 0.f, 0.f, 1.f} : D2D1_COLOR_F {1.f, 1.f, 1.f, 1.f},
         DWRITE_TEXT_ALIGNMENT_CENTER);
    g_hits.push_back({ok, H_PIN_OK, 0});
    SetBrush(P().stroke);
    StrokeRR(no, 6.f);
    Line(TT(TextKey::dlgCancel), {no.left + 8, tyOk, no.right - 8, no.bottom}, fBody,
         P().text, DWRITE_TEXT_ALIGNMENT_CENTER);
    g_hits.push_back({no, H_PIN_CANCEL, 0});
}

/// Canlı pencere görüntüsü: PrintWindow(PW_RENDERFULLCONTENT) D2D/swap-chain içeriğini
/// de yakalar (ölçülerek doğrlandı: bayraksız PrintWindow siyah veriyordu).
void GrabShot(const wchar_t* path) {
    if (!g_hwnd || !path || !*path) return;
    RECT rc {};
    GetWindowRect(g_hwnd, &rc);
    const int w = rc.right - rc.left, h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return;
    HDC screen = GetDC(nullptr);
    HDC dc = CreateCompatibleDC(screen);
    BITMAPINFO bi {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;                 // üstten alta sıralı
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bmp) {
        HGDIOBJ old = SelectObject(dc, bmp);
        PrintWindow(g_hwnd, dc, 2 /*PW_RENDERFULLCONTENT*/);
        BITMAPFILEHEADER fh = {};
        fh.bfType = 0x4D42;
        fh.bfOffBits = static_cast<DWORD>(sizeof(fh) + sizeof(bi.bmiHeader));
        fh.bfSize = fh.bfOffBits + static_cast<DWORD>(w) * h * 4u;
        const HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                     FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD wrote = 0;
            WriteFile(f, &fh, sizeof(fh), &wrote, nullptr);
            WriteFile(f, &bi.bmiHeader, sizeof(bi.bmiHeader), &wrote, nullptr);
            WriteFile(f, bits, static_cast<DWORD>(w) * h * 4u, &wrote, nullptr);
            CloseHandle(f);
            Log(std::string("çekim yazıldı: ") + std::to_string(w) + "x" + std::to_string(h) +
                "\n");
        }
        SelectObject(dc, old);
        DeleteObject(bmp);
    }
    DeleteDC(dc);
    ReleaseDC(nullptr, screen);
}

void Paint(float wd, float hd) {
    if (wd < 320 || hd < 260) return;
    UiState snap;
    bool starting = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        snap = g;
        starting = g_starting;
    }
    g_themeEnCache = snap.en;

    g_rt->BeginDraw();
    g_rt->Clear(P().page);
    g_hits.clear();
    const Layout L = ComputeLayout(wd, hd);
    PaintHeader(wd, snap);
    if (snap.showEvents) PaintEvents(wd, hd, snap);
    else PaintBody(L, wd, hd, snap, starting);
    PaintPopup(snap, wd);
    PaintPinDialog(wd, hd);
    g_rt->EndDraw();
    // Liste/TV satırları işçi iş parçacığı doldukça artıyor: tek seferlik döküm ilk
    // çizimde boş liste veriyordu. İmza değişince (en az 2 sn arayla) yeniden basılıyor.
    const size_t hitSig = g_hits.size() * 1000 + static_cast<size_t>(GetTickCount64() / 2000);
    if (g_dumpHits && !g_hits.empty() && hitSig != g_hitsDumped) {
        g_hitsDumped = hitSig;
        Log("isabet sayisi=" + std::to_string(g_hits.size()) + "\n");
        for (const Hit& h : g_hits) {
            std::string extra;
            if (h.kind == H_WINROW) {
                std::lock_guard<std::mutex> lk(g_mu);
                if (h.index < static_cast<int>(g.wins.size())) extra = " ad=" + g.wins[h.index].title;
            }
            char head[96];
            snprintf(head, sizeof(head), "ISABET tur=%d nokta=%d merkez=%d,%d", h.kind, h.index,
                     static_cast<int>((h.r.left + h.r.right) / 2),
                     static_cast<int>((h.r.top + h.r.bottom) / 2));
            Log(std::string(head) + extra + "\n");
        }
    }
}

// ---------- arka plan işi: yoklama + ölçüm ----------
void NicCounters(unsigned long long& in, unsigned long long& out, std::string* name,
                 double* linkMbps, std::string* diag) {
    in = out = 0;
    if (name) name->clear();
    if (linkMbps) *linkMbps = 0.0;
    if (diag) diag->clear();

    // VARSAYILAN ROTA arayüzü seçilir, "en çok trafiği olan" değil: ölçüldü, trafik
    // sayacı sanal bir arayüzü (IfIndex 30) gösteriyordu ve o arayüz GetAdaptersAddresses
    // listesinde yok → kart adı ve bağlantı hızı boş, yüzde paydası yanlış.
    NET_LUID egress {};
    bool haveEgress = false;
    MIB_IPFORWARD_TABLE2* ft = nullptr;
    if (GetIpForwardTable2(AF_INET, &ft) == NO_ERROR && ft) {
        for (ULONG i = 0; i < ft->NumEntries; ++i) {
            const MIB_IPFORWARD_ROW2& r = ft->Table[i];
            if (r.DestinationPrefix.PrefixLength != 0) continue;
            egress = r.InterfaceLuid;
            haveEgress = true;
            break;
        }
        FreeMibTable(ft);
    }

    MIB_IF_TABLE2* tbl = nullptr;
    if (GetIfTable2(&tbl) != NO_ERROR || !tbl) return;
    unsigned long long bestIn = 0, bestOut = 0;
    unsigned long bestIndex = 0;
    bool haveIndex = false;
    for (ULONG i = 0; i < tbl->NumEntries; ++i) {
        const MIB_IF_ROW2& r = tbl->Table[i];
        const bool egressRow = haveEgress && r.InterfaceLuid.Value == egress.Value;
        if (!egressRow) {
            // Rota bulunamazsa eski sezgi yedek kalır: Ethernet/Wi-Fi ve trafiği olan.
            if (haveEgress) continue;
            if (r.Type != IF_TYPE_ETHERNET_CSMACD && r.Type != IF_TYPE_IEEE80211) continue;
            if (r.InOctets + r.OutOctets == 0) continue;
            if (r.InOctets + r.OutOctets <= bestIn + bestOut) continue;
        }
        bestIn = r.InOctets;
        bestOut = r.OutOctets;
        bestIndex = r.InterfaceIndex;
        haveIndex = true;
        if (egressRow) break;                    // rota arayüzü kesindir, aramayı bitir
    }
    in = bestIn;
    out = bestOut;
    FreeMibTable(tbl);
    if (!haveIndex) {
        if (diag) *diag = "rota/arayüz bulunamadı";
        return;
    }

    // Ad ve bağlantı hızı GetAdaptersAddresses'tan gelir (IfIndex ile eşleşir):
    // Mac kart kartında "↓0,2 ↑0,0 · en0" ve "Wi-Fi 300 Mbps" paydası gösteriliyor.
    unsigned long size = 0;
    const ULONG want = GetAdaptersAddresses(AF_UNSPEC,
                                            GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST,
                                            nullptr, nullptr, &size);
    if (want != ERROR_SUCCESS && want != ERROR_BUFFER_OVERFLOW) {
        if (diag) *diag = "boy kodu=" + std::to_string(want);
        return;
    }
    if (size == 0) size = 16384;
    std::vector<char> buf(size);
    const ULONG got = GetAdaptersAddresses(AF_UNSPEC,
                                           GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST,
                                           nullptr,
                                           reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()),
                                           &size);
    if (got != ERROR_SUCCESS) {
        if (diag) *diag = "kod=" + std::to_string(got);
        return;
    }
    int n = 0;
    for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()); a; a = a->Next) {
        ++n;
        if (a->IfIndex != bestIndex) continue;
        if (name) name->assign(Narrow(a->FriendlyName));
        if (linkMbps) {
            const unsigned long long rx = a->ReceiveLinkSpeed, tx = a->TransmitLinkSpeed;
            *linkMbps = static_cast<double>(std::max(rx, tx)) / 1e6;
        }
        return;
    }
    if (diag) *diag = "aday=" + std::to_string(n) + " idx=" + std::to_string(bestIndex) +
                      " eşleşme=yok";
}

/// İşçi iş parçacığının gövdesi. Dışındaki sarmalayıcı istisnayı adıyla yazar:
/// yakalanmayan istisna terminate → abort → 0xc0000409 ile süreci düşürüyordu.
void WorkerBody();

void Worker() {
    try {
        WorkerBody();
    } catch (const std::exception& e) {
        Log(std::string("i̇şçi istisnası: ") + e.what() + "\n");
        AddEvent(std::string("arka plan işi durdu: ") + e.what(), 2);
    } catch (...) {
        Log("işçi istisnası: bilinmeyen\n");
        AddEvent("arka plan işi durdu (bilinmeyen istisna)", 2);
    }
}

void WorkerBody() {
    const std::string host = HostName();
    const std::string id = KeyStore::DeviceId();
    auto last = std::chrono::steady_clock::now();
    PresenceBook book;
    // Elle eklenenlerin doğrudan yoklaması da yayın yoklaması gibi 3 tur tolerans alır: tek kaçan
    // UDP yanıtı satırı "kapalı"ya çevirip titretmesin.
    PresenceBook manualBook;
    while (!g_quit.load()) {
        // Elle eklenen adresler yayın yoklamasıyla AYNI anda sorulur: tur süresi eklenen TV sayısıyla
        // uzamaz (art arda sorulurken her biri 0,4 sn ekliyordu).
        std::vector<std::string> manualHosts;
        { std::lock_guard<std::mutex> lk(g_mu); for (const TvReply& m : g_manual) manualHosts.push_back(m.host); }
        std::vector<std::future<std::vector<TvReply>>> manualProbes;
        for (const std::string& mh : manualHosts)
            manualProbes.push_back(std::async(std::launch::async, [host, id, mh]() {
                return QueryPresence(host, id, 0.4, mh);
            }));
        std::vector<TvReply> tvs = book.Update(QueryPresence(host, id, 1.0),
                                               [](const std::string& n) { Log(n + "\n"); });
        std::vector<TvReply> directReplies;
        for (size_t i = 0; i < manualProbes.size(); ++i) {
            auto r = manualProbes[i].get();
            if (r.empty()) continue;
            r[0].host = manualHosts[i];
            directReplies.push_back(std::move(r[0]));
        }
        const std::vector<TvReply> manualSeen =
            manualBook.Update(directReplies, [](const std::string& n) { Log(n + "\n"); });
        std::vector<WinItem> wins = ShareableWindows();
        std::string hint;
        Telemetry t {};
        double dt = 1.0;
        {
            const auto now = std::chrono::steady_clock::now();
            dt = std::chrono::duration<double>(now - last).count();
            last = now;
            if (dt <= 0) dt = 1.0;
            const long long frames = g_mirror.encodedFrames();
            const size_t bytes = g_mirror.rtpBytesSent();
            const uint32_t pkts = g_mirror.rtpPacketsSent();
            t.frames = frames;
            t.bytes = static_cast<long long>(bytes);
            t.pkts = pkts;
            t.fps = std::max(0.0, (frames - g_prevFrames) / dt);
            t.mbps = std::max(0.0, (bytes - g_prevBytes) * 8.0 / dt / 1e6);
            t.latency = g_mirror.encodeP50Ms();
            t.p95 = g_mirror.encodeP95Ms();
            t.capture = g_mirror.captureP50Ms();
            const MediaUdpSender::Counters net = g_mirror.transportCounters();
            t.nacks = net.nackRx;
            t.retries = net.rtxTx;
            t.dropped = net.injDrop + net.paceDrop;
            t.audioPkts = g_mirror.audioPacketsSent();
            // Yayın başlangıcı ve tele giden bayt farkı (Mac App.swift: wireBytes farkı); sayaçlar
            // yayın yokken sıfırlanır, bu yüzden ilk örnek ölçü vermez.
            static bool wasRunning = false;
            static std::chrono::steady_clock::time_point castT0;
            static uint64_t prevWire = 0;
            const bool running = g_mirror.running();
            if (running) {
                if (!wasRunning) castT0 = last;
                t.seconds = std::chrono::duration<double>(last - castT0).count();
                if (wasRunning && net.wireBytes >= prevWire)
                    t.wireMbps = (net.wireBytes - prevWire) * 8.0 / dt / 1e6;
                prevWire = net.wireBytes;
            }
            wasRunning = running;
            g_prevFrames = frames;
            g_prevBytes = static_cast<long long>(bytes);
            g_prevPkts = pkts;
            unsigned long long in = 0, out = 0;
            NicCounters(in, out, &t.nicName, &t.nicLinkMbps, &t.nicDiag);
            // İlk turda önceki sayaç sıfır: fark toplam bayttır (ölçüldü: 144963 Mbps). O örnek atlanır.
            static bool nicPrimed = false;
            if (nicPrimed) {
                t.nicDl = std::max(0.0, (in - g_prevIn) * 8.0 / dt / 1e6);
                t.nicUl = std::max(0.0, (out - g_prevOut) * 8.0 / dt / 1e6);
            }
            nicPrimed = in != 0 || out != 0;
            g_prevIn = in;
            g_prevOut = out;
            // Kart kimliği değiştiğinde tek satır: arayüz adı ve bağlantı paydası
            // yanlışsa ağ şeridindeki yüzde de yanlış olur (teşhis).
            static std::string seenNic;
            const std::string sig = t.nicName + "|" + std::to_string(
                static_cast<long long>(t.nicLinkMbps));
            if (sig != seenNic) {
                seenNic = sig;
                Log("kart: ad=" + (t.nicName.empty() ? "(boş)" : t.nicName) +
                    " bağlantıMbps=" + Num(t.nicLinkMbps, 0) +
                    (t.nicDiag.empty() ? "" : " " + t.nicDiag) + "\n");
            }
            g_sp[0].push(t.fps);
            g_sp[1].push(t.mbps);
            g_sp[2].push(t.latency);
            g_sp[3].push(static_cast<double>(pkts));
            static uint32_t prevTrouble = 0;
            const uint32_t trouble = t.nacks + t.dropped;
            g_sp[4].push(trouble >= prevTrouble ? trouble - prevTrouble : 0);
            prevTrouble = trouble;
        }
        // Pacer kendi kendine durduysa (kodlayıcı/yakalama hatası; kapanan kaynak pencere
        // BUNA GİRMEZ, son kare yayında kalır) arayüz de yayını sonlandırsın (TV'ye "stopped"
        // gider, rozet "Yayında"da takılı kalmaz).
        {
            bool casting = false;
            { std::lock_guard<std::mutex> lk(g_mu); casting = g.casting; }
            if (casting && g_mirror.selfStopped() && g_hwnd)
                PostMessageW(g_hwnd, kStopCast, 0, 0);
        }
        // Ses teşhisi: ÜRETİM hızı (blok/s) ile GÖNDERİM hızı (paket/s) ayrımı. Alıcı
        // "geç paket gizlendi" diyorsa bunun ağ kaybından mı yoksa kaynaktan az
        // üretimden mi geldiği ancak böyle bilinir (varsayım yerine ölçüm).
        if (g_mirror.running()) {
            static long long prevBlocks = 0;
            static uint32_t prevAudioPkts = 0;
            static double since = 0.0;
            since += dt;
            const auto as = g_mirror.audioStats();
            const uint32_t ap = g_mirror.audioPacketsSent();
            if (since >= 5.0) {
                char b[200];
                snprintf(b, sizeof(b),
                         "SES üretilen=%.0f blk/s paketlenen=%.0f pkt/s oturum=%d tepe=%.2f "
                         "sürekliks=%lld düşen=%lld koruma=%lld sorun=%d\n",
                         static_cast<double>(as.blocks - prevBlocks) / since,
                         static_cast<double>(ap - prevAudioPkts) / since, as.sessions, as.peak,
                         as.discontinuities, as.droppedFrames, as.guardDrops,
                         static_cast<int>(g_mirror.audioProblem()));
                Log(b);
                const MediaUdpSender::Counters net = g_mirror.transportCounters();
                snprintf(b, sizeof(b),
                         "TAŞIMA nackRx=%u rtxTx=%u rtxSkip=%u injDrop=%u paceDrop=%u "
                         "gönderimHata=%u pacerBekleme p50=%.2f p95=%.2f ms\n",
                         net.nackRx, net.rtxTx, net.rtxSkip, net.injDrop, net.paceDrop,
                         net.sendErrors, net.paceWaitP50Ms, net.paceWaitP95Ms);
                Log(b);
                prevBlocks = as.blocks;
                prevAudioPkts = ap;
                since = 0.0;
            }
        }
        // Elle eklenen hedefler yoklama listesine birleştirilir: aksi hâlde bir sonraki
        // turda (1 sn) uçuyorlardı (ölçüldü: "Ekle" sonrası satır kayboluyordu).
        std::set<std::string> online;
        for (const TvReply& r : tvs) online.insert(r.host);
        std::vector<TvReply> manual;
        { std::lock_guard<std::mutex> lk(g_mu); manual = g_manual; }
        for (TvReply& m : manual) {
            bool dup = false;
            for (const TvReply& r : tvs)
                if (r.host == m.host) dup = true;
            if (dup) continue;
            // Yayın yolu elle eklenen adrese ulaşmayabilir: tek adrese yoklama yanıt verirse açık.
            if (g_quit.load()) break;
            const TvReply* direct = nullptr;
            for (const TvReply& r : manualSeen)
                if (r.host == m.host) direct = &r;
            TvReply fresh;
            if (!direct && std::find(manualHosts.begin(), manualHosts.end(), m.host) ==
                               manualHosts.end()) {
                // Bu turun başında listede yoktu (yoklama sürerken eklendi): ilk yoklamasını şimdi yap.
                auto r = QueryPresence(host, id, 0.4, m.host);
                if (!r.empty()) {
                    fresh = r[0];
                    fresh.host = m.host;
                    direct = &fresh;
                }
            }
            if (direct) {
                if (!direct->name.empty()) m.name = direct->name;
                m.controlPort = direct->controlPort;
                m.mediaPort = direct->mediaPort;
                m.paired = direct->paired;
                online.insert(m.host);
            } else {
                m.paired = false;   // TV yanıt vermiyor: eski "eşleşmiş" bilgisi bayat kalmasın
            }
            tvs.push_back(m);
        }
        if (g_autoStopSecs > 0 && g_mirror.running()) {
            static auto castStart = std::chrono::steady_clock::now();
            static bool timerSet = false;
            if (!timerSet) {
                castStart = std::chrono::steady_clock::now();
                timerSet = true;
            }
            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now() - castStart).count();
            if (elapsed >= g_autoStopSecs) {
                Log("AUTOSTOP: " + std::to_string(elapsed) + "s doldu, yayin sonlandiriliyor.\n");
                if (g_hwnd) PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
            }
        }
        // Kaynak penceresi kaybolunca yapılacak işler kilit DIŞINDA koşar: AddEvent ve StopCast
        // kendi içinde g_mu alır, kilit altında çağrılırsa "resource deadlock would occur" ile
        // süreç düşer (StopCast'teki ölçülmüş not).
        RefreshPairedHosts();
        HWND twinSwitch = nullptr;
        std::string lostEvent;
        int lostLevel = 0;
        const AppAudioTap::Problem audioProb =
            g_mirror.running() ? g_mirror.audioProblem() : AppAudioTap::Problem::None;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g.tvs = std::move(tvs);
            g.onlineHosts = std::move(online);
            g.wins = std::move(wins);
            // Satır seçimi liste SIRASINA bağlıysa, listeye yeni bir pencere girip sıra
            // kayınca kullanıcı Chrome'a tıklayıp başka bir uygulamayı yayınlar (ölçüldü).
            // Kimlik tutulur, sıra her tazelemede kimlikten yeniden bulunur.
            // Boş listegeçici bir yoklama boşluğu olabilir: orada kimliği SİLME, yalnız
            // sıra bulunamaz; yoksa "Başlat reddedildi: hedef TV yok" görünüyor (ölçüldü).
            if (!g.wins.empty()) {
                g.selWin = -1;
                for (size_t i = 0; i < g.wins.size(); ++i)
                    if (g.selHwnd && g.wins[i].hwnd == g.selHwnd) {
                        g.selWin = static_cast<int>(i);
                        break;
                    }
                if (g.selWin >= 0) {
                    g.selPid = g.wins[g.selWin].pid;
                    g.selTitle = g.wins[g.selWin].title;
                    g.sourceHidden = false;          // pencere geri geldi
                } else if (!g.casting && !g_starting) {
                    g.selWin = 0;
                    g.selHwnd = g.wins[0].hwnd;
                    g.selPid = g.wins[0].pid;
                } else if (!g.tvDisplayMode && !g.sourceClosed) {
                    // Faz #32: Ölü kaynak takibi (Mac followLostWindow karşılığı). Pencere hâlâ
                    // duruyorsa (simge durumu, başka sanal masaüstü, gizli) kapanmış sayılmaz:
                    // aynı HWND geri gelince yakalama oradan sürer.
                    HWND lostHwnd = g.selHwnd;
                    DWORD alivePid = 0;
                    if (lostHwnd && IsWindow(lostHwnd)) GetWindowThreadProcessId(lostHwnd, &alivePid);
                    if (alivePid != 0 && (g.selPid == 0 || alivePid == g.selPid)) {
                        if (!g.sourceHidden) {
                            g.sourceHidden = true;
                            lostEvent = S(T(TextKey::statusWindowNotVisible, g.en));
                            lostLevel = 1;
                        }
                    } else {
                        // Kapandı: HWND artık süreç vermez, kayıtlı süreçle aynı uygulamanın en
                        // büyük penceresi aranır (Mac: shown.filter(pid).max(alan)).
                        int twinIdx = -1;
                        long long bestArea = -1;
                        for (size_t i = 0; g.selPid != 0 && i < g.wins.size(); ++i) {
                            if (g.wins[i].pid != g.selPid) continue;
                            RECT r {};
                            GetWindowRect(g.wins[i].hwnd, &r);
                            const long long a = 1LL * (r.right - r.left) * (r.bottom - r.top);
                            if (a > bestArea) { bestArea = a; twinIdx = static_cast<int>(i); }
                        }
                        g.sourceHidden = false;
                        if (twinIdx >= 0) {
                            lostEvent = "izlenen pencere kapandı → aynı uygulamanın penceresine geçildi: " + g.wins[twinIdx].title;
                            lostLevel = 3;
                            g.selWin = twinIdx;
                            g.selHwnd = g.wins[twinIdx].hwnd;
                            twinSwitch = g.selHwnd;
                        } else {
                            g.selHwnd = nullptr;
                            g.sourceClosed = true;
                            lostEvent = S(T(TextKey::statusSourceClosedHold, g.en));
                            lostLevel = 2;
                        }
                    }
                }
            } else {
                g.selWin = -1;
            }
            if (!g.tvs.empty()) {
                if (!g.selTvHost.empty()) {
                    g.selTv = -1;
                    for (size_t i = 0; i < g.tvs.size(); ++i)
                        if (g.tvs[i].host == g.selTvHost) {
                            g.selTv = static_cast<int>(i);
                            break;
                        }
                    if (g.selTv < 0) g.selTvHost.clear();   // TV listeden tamamen düştü
                } else if (g.selTv >= static_cast<int>(g.tvs.size())) {
                    g.selTv = -1;      // adresi bilinmeyen satır: sıra kayınca sınırla
                }
                // Mac gibi hedef boşsa ilk TV seçilir (yayın sürerken seçim değişmez).
                if (g.selTv < 0 && !g.casting) {
                    g.selTv = 0;
                    g.selTvHost = g.tvs[0].host;
                }
            } else {
                g.selTv = -1;
            }
            g.tel = t;
            if (g.casting) {
                char b[128];
                snprintf(b, sizeof(b), "%.0f fps · %.1f Mbps · p50 %.1f ms", t.fps, t.mbps,
                         t.latency);
                g.hint = std::string(b) + (g.codec.empty() ? "" : " · " + g.codec);
                g.audioWarn = audioProb != AppAudioTap::Problem::None || g.sourceClosed ||
                              g.sourceHidden;
                if (g.sourceClosed) g.hint = S(T(TextKey::statusSourceClosedHold, g.en));
                else if (g.sourceHidden) g.hint = S(T(TextKey::statusWindowNotVisible, g.en));
                else if (g.audioWarn)
                    g.hint = S(T(audioProb == AppAudioTap::Problem::Shell ? TextKey::audioShell
                                 : audioProb == AppAudioTap::Problem::MixerMuted
                                     ? TextKey::audioMixerMuted
                                     : TextKey::audioUnavailable,
                                 g.en));
            } else {
                g.audioWarn = false;
                g.sourceClosed = false;
                g.sourceHidden = false;
                g.hint = S(T(g.selWin >= 0 ? TextKey::hintPickWindow : TextKey::hintPickWindow,
                             g.en));
            }
        }
        // İkize geçilemezse eski (kapanmış) kaynak yayında kalır: son kare tutulur, kapandı denir.
        if (twinSwitch && !g_mirror.SwitchTarget(twinSwitch)) {
            std::lock_guard<std::mutex> lk(g_mu);
            if (g.selHwnd == twinSwitch) {
                g.selHwnd = nullptr;
                g.selWin = -1;
                g.sourceClosed = true;
            }
            lostEvent = S(T(TextKey::statusSourceClosedHold, g.en));
            lostLevel = 2;
        }
        if (!lostEvent.empty()) AddEvent(lostEvent, lostLevel);
        if (g_hwnd) PostMessageW(g_hwnd, kRefresh, 0, 0);
        for (int i = 0; i < 10 && !g_quit.load(); ++i) Sleep(100);
    }
}

// ---------- eylemler ----------
void StartListener();
void StopListener();
void PairStart(int tvIndex);

/// Arayüzdeki kaynak modu, seçim ve profil → yayın ayarı (Başlat ve TV'nin `resume`u ortak).
MirrorSettings CastSettings(bool tvMode, HWND target, HMONITOR monitor, int profile) {
    MirrorSettings m;
    m.hwnd = tvMode ? nullptr : target;
    m.hmon = tvMode ? ResolveMonitor(monitor, g_hwnd) : nullptr;
    m.synthetic = g_synthetic;
    m.codecCandidate = g_codec;
    // ADR-007: pencere yayınında yalnız bu pencerenin sürecinin (ve çocuklarının) sesi; ekran
    // yayınında bizim süreç dışındaki bütün uygulamaların sesi (Mac: o ekrandaki uygulamalar).
    m.audio = m.hwnd != nullptr || m.hmon != nullptr;
    m.audioAllButSelf = m.hwnd == nullptr;
    m.muteLocalAudio = g_muteLocal;
    m.fps = kProfileFps[profile];
    m.bitrate = kProfileBps[profile];
    m.boxWidth = kProfileW[profile];
    m.boxHeight = kProfileH[profile];
    // Kodlayıcı olay dökümü (`[CB_EVENT]`, kare başına satır) yalnız dosya günlüğüne gider:
    // Olaylar listesini saniyede yüzlerce satırla dolduruyordu.
    m.onLog = [](const std::string& x) {
        if (x.rfind("[CB_EVENT]", 0) == 0) Log(x + "\n");
        else AddEvent(x);
    };
    return m;
}

void ForwardReader();

bool CastAborted() {
    if (g_quit.load()) return true;
    std::lock_guard<std::mutex> lk(g_mu);
    return g_castAbort;
}

/// Başlat'ın PIN beklemesinin sonucu: cevap geldi, kullanıcı Vazgeç dedi, Durdur/Unut/kapanış
/// kurulumu iptal etti ya da TV'nin PIN süresi (`pin_ttl_ms`) doldu.
enum class PinWait { Answered, Cancelled, Aborted, Expired };

/// Başlat'ın el sıkışması TV PIN isteyince diyaloğu açar ve cevabı bekler. İptal edilmişse diyalog
/// hiç açılmaz. TV, `pair_required`dan `ttlMs` sonra bağlantıyı kapatır: bekleme de o zaman biter,
/// yoksa kapalı soketle diyalog ve `g_starting` sonsuza dek açık kalırdı.
PinWait AwaitCastPin(const TvReply& tv, long long ttlMs, std::string& pinOut) {
    if (CastAborted()) return PinWait::Aborted;
    {
        std::lock_guard<std::mutex> lk(g_pairMu);
        g_pairHost = tv.host;
        g_pairName = tv.name;
        g_castPin.reset();
        g_castPinAnswered = false;
        g_castPinWait = true;
    }
    if (g_hwnd) PostMessageW(g_hwnd, kPairAskPin, 0, 0);
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(ttlMs);
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(g_pairMu);
            if (g_castPinCv.wait_for(lk, std::chrono::milliseconds(200),
                                     [] { return g_castPinAnswered; })) {
                g_castPinWait = false;
                if (!g_castPin) return PinWait::Cancelled;
                pinOut = *g_castPin;
                return PinWait::Answered;
            }
        }
        const bool aborted = CastAborted();
        if (aborted || GetTickCount64() >= deadline) {
            {
                std::lock_guard<std::mutex> lk(g_pairMu);
                g_castPinWait = false;
            }
            if (g_hwnd) PostMessageW(g_hwnd, kPairDone, 0, 0);
            return aborted ? PinWait::Aborted : PinWait::Expired;
        }
    }
}

/// Windows 11 ikinci ekranda da görev çubuğu çizer; sanal TV ekranında bu TV'ye yansır. Sistem
/// ayarı değiştirilmez: yalnız ilk TV ekranı yayınında bir kez bilgi verilir (ui.ini'de hatırlanır).
/// Değer yoksa Windows varsayılanı açık sayılır.
void ShowTaskbarHintOnce(bool en) {
    if (g_taskbarHintSeen) return;
    DWORD v = 1, size = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced",
                     L"MMTaskbarEnabled", RRF_RT_REG_DWORD, nullptr, &v, &size) != ERROR_SUCCESS)
        v = 1;
    if (v != 1) return;
    g_taskbarHintSeen = true;
    SavePrefs();
    Toast(S(T(TextKey::evtTaskbarHint, en)));
}

/// Başlat'ın ağ tarafı (arka plan): hat → hello → kanıt (ya da PIN ile eşleşme) → `start` →
/// `started`. Anahtar boşsa ya da eskimişse TV PIN ister; eşleşme aynı bağlantıda yapılıp
/// yayına geçilir (Mac run()). Medya, TV `started` diyene dek ağa çıkmaz; arada gelen
/// idr_request vb. satırlar beklemeyi bozmaz.
/// TV ekranı yayını (pencere yok, monitör var) sanal monitöre yönlendirilir: monitör açılır ve
/// yakalama onun HMONITOR'una bağlanır. Boş dönüş = tamam ya da gerek yok.
std::string AttachTvScreen(MirrorSettings& m) {
    g_vdispFallback = false;
    if (m.hwnd || !m.hmon || m.synthetic || !g_vdispPresent) return {};
    const bool en = [] { std::lock_guard<std::mutex> lk(g_mu); return g.en; }();
    std::string failure;
    std::string onEvent, vname;
    WaitTvScreenRelease();
    {
        std::lock_guard<std::mutex> lk(g_vdispMu);
        if (!g_vdisp.TurnOn()) {
            const unsigned long e = g_vdisp.LastError();
            const bool cloned = g_vdisp.Cloned();
            g_vdisp.TurnOff(0);
            // Sürücü kurulu ama sanal ekran masaüstüne katılamadı: yayın iptal edilmez, seçili
            // gerçek monitör (m.hmon, CastSettings'te çözüldü) yayınlanır ve neden uyarı olarak yazılır.
            failure = cloned ? S(T(TextKey::evtVdispCloned, en))
                             : Fmt(TextKey::evtVdispFailed, en, {std::to_string(e)});
            g_vdispFallback = true;
        } else {
            m.hmon = g_vdisp.Monitor();
            MONITORINFO mi {sizeof(mi)};
            GetMonitorInfoW(m.hmon, &mi);
            vname = S(g_vdisp.GdiName());
            onEvent = Fmt(TextKey::evtVdispOn, en,
                          {vname, std::to_string(mi.rcMonitor.right - mi.rcMonitor.left),
                           std::to_string(mi.rcMonitor.bottom - mi.rcMonitor.top),
                           std::to_string(mi.rcMonitor.left), std::to_string(mi.rcMonitor.top)});
        }
    }
    if (!failure.empty()) {
        AddEvent(failure, 1);
        AddEvent(S(T(TextKey::evtVdispFallback, en)), 1);
        return {};
    }
    { std::lock_guard<std::mutex> lk(g_mu); g.vdispName = vname; }
    AddEvent(onEvent, 1);
    ShowTaskbarHintOnce(en);
    return {};
}

/// Yakalama durduktan SONRA çağrılır. Monitörün masaüstünden düşmesi beklenmez (0 ms): arayüz
/// ipliği WM_DISPLAYCHANGE yayını sürerken bekletilmesin.
void ReleaseTvScreen() {
    bool wasOn = false;
    {
        std::lock_guard<std::mutex> lk(g_vdispMu);
        wasOn = g_vdisp.On();
        if (wasOn) g_vdisp.TurnOff(0);
    }
    if (!wasOn) return;
    bool en = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g.vdispName.clear();
        en = g.en;
    }
    AddEvent(S(T(TextKey::evtVdispOff, en)), 1);
    if (g_hwnd) PostMessageW(g_hwnd, kRefresh, 0, 0);
}

/// Durdur arayüz iş parçacığında çalışır: sürücü monitörü düşürürken Windows tüm üst
/// pencerelere WM_DISPLAYCHANGE yollar ve bunu bekler; bırakma arayüz ipliğinde olursa
/// iplik kendi mesajını bekleyip kilitlenir (Durdur'dan sonra tıklar işlenmiyordu).
void ReleaseTvScreenAsync() {
    g_vdispReleasing.fetch_add(1);
    std::thread([] {
        ReleaseTvScreen();
        g_vdispReleasing.fetch_sub(1);
    }).detach();
}

void CastHandshake(MirrorSettings m, TvReply tv, std::string winTitle, bool en) {
    std::shared_ptr<ControlClient> cli;
    // Başarısız/iptal yolunda bırakma g_starting düşmeden yapılır: aksi hâlde arada başlayan
    // yeni bir yayını (ör. TV'nin resume'u) bu iş parçacığının g_mirror.Stop'u keserdi.
    // `quiet`: kullanıcı PIN diyaloğunda Vazgeç dedi; yayın hiç açılmadı, olay/bildirim yazılmaz
    // (Mac run(): askPin nil → yalnız engine.stop + düğme tazeleme). Hata Mac fail() gibi ana ekranda
    // görünür kalır: başlık `title` (Mac: ControlError → statusStartFailed, CaptureError →
    // statusCaptureProblem), ayrıntı `failure`.
    auto finish = [&](const std::string& failure, bool quiet = false,
                      TextKey title = TextKey::statusStartFailed) {
        std::unique_lock<std::mutex> lk(g_mu);
        g_pendingCli.reset();
        const bool aborted = g_castAbort || g_quit.load();
        const bool ok = failure.empty() && !aborted;
        if (ok) {
            g.casting = true;
            g.sourceClosed = false;
            g.sourceHidden = false;
            SetWindowDisplayAffinity(g_hwnd, (g.tvDisplayMode && (!g_vdispPresent || g_vdispFallback.load())) ? kWdaExcludeFromCapture : WDA_NONE);
            g.castInfo = std::to_string(m.boxWidth) + "x" + std::to_string(m.boxHeight) + " · " +
                         std::to_string(m.fps) + " fps · " + g_mirror.codecName();
            g.codec = g_mirror.codecName();
            g_fwd = cli;
            g_fwdRun.store(true);
            g_fwdReader = std::thread(ForwardReader);
            g_starting = false;
            g.failTitle.clear();
            g.failDetail.clear();
            lk.unlock();
            Toast(Fmt(TextKey::evtStarted, en, {winTitle, tv.host,
                                                std::to_string(g_mirror.profile().width),
                                                std::to_string(g_mirror.profile().height),
                                                std::to_string(m.fps)}) +
                  " · " + g_mirror.codecName());
        } else {
            lk.unlock();
            if (failure.empty() && cli) cli->sendLine("{\"t\":\"stop\"}");   // TV açmıştı: kapatsın
            if (cli) cli->close();
            g_mirror.Stop();
            ReleaseTvScreen();
            lk.lock();
            g_starting = false;
            lk.unlock();
            if (aborted) AddEvent(S(T(TextKey::evtStopped, en)), 1);
            else if (!quiet) ShowFailure(S(T(title, en)), failure);
        }
        if (g_hwnd) PostMessageW(g_hwnd, kRefresh, 0, 0);
    };
    cli = std::make_shared<ControlClient>();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_pendingCli = cli;
    }
    if (!cli->connect(tv.host, static_cast<uint16_t>(tv.controlPort))) {
        finish(Fmt(TextKey::castConnectFailed, en, {tv.host, std::to_string(tv.controlPort)}));
        return;
    }
    bool abortNow = false;
    {   // bağlanırken gelen Durdur: interrupt bağlantıdan önce etkisizdi, burada yakalanır
        std::lock_guard<std::mutex> lk(g_mu);
        abortNow = g_castAbort;
    }
    if (abortNow) {
        finish("iptal");
        return;
    }
    FlatJson reply;
    std::string e2;
    const auto greet = cli->hello(HostName(), KeyStore::DeviceId(), &reply, &e2);
    if (greet == ControlClient::Greet::NeedPin) {
        if (g_pairBusy.exchange(true)) {
            finish(S(T(TextKey::statusPairFailed, en)));
            return;
        }
        // TV `pair_required` ile birlikte süreyi bildirir (docs/protocol.md §3); yoksa 180 sn.
        const long long ttlMs = std::max(5000LL, std::min(600000LL, reply.num("pin_ttl_ms", 180000)));
        std::string pin;
        const PinWait waited = AwaitCastPin(tv, ttlMs, pin);
        std::optional<Bytes> fresh;
        if (waited == PinWait::Answered) fresh = cli->pairWithPin(pin, &e2);
        e2 = PairErrorText(e2, en);
        g_pairBusy.store(false);
        if (waited == PinWait::Cancelled) {
            finish("iptal", true);   // Vazgeç: yayın hiç açılmadı, olay yazılmaz
            return;
        }
        if (waited == PinWait::Aborted) {
            finish("iptal");
            return;
        }
        if (waited == PinWait::Expired) {
            finish(S(T(TextKey::statusPairFailed, en)) + " — " + S(T(TextKey::pinExpired, en)));
            return;
        }
        if (!fresh) {
            if (CastAborted()) {   // Durdur/Unut/kapanış soketi kesti: eşleşme hatası değil
                finish("iptal");
                return;
            }
            finish(S(T(TextKey::statusPairFailed, en)) + " — " + e2);
            return;
        }
        // TV kaydı `pair_confirm`de yazdı: Durdur ile iptal edilmiş olsa da anahtar saklanır. Unut bu
        // yolda soketi keser ve anahtarı kendisi siler, bu yüzden nesil kontrolü yok.
        std::string why;
        if (!StoreKeyOrUndo(*cli, tv.host, *fresh, tv.name, why)) {
            const std::string msg = S(T(TextKey::statusPairFailed, en)) + " — " + why;
            if (CastAborted()) AddEvent(msg, 1);   // finish iptalde yalnız "durduruldu" yazar
            finish(msg);
            return;
        }
        AddEvent(Fmt(TextKey::evtPairDone, en, {tv.name, tv.host}));
        if (g_hwnd) PostMessageW(g_hwnd, kPairDone, 0, 0);
    } else if (greet != ControlClient::Greet::Challenged) {
        finish(Fmt(TextKey::castHelloRejected, en, {e2}));
        return;
    } else {
        // Anahtar el sıkışmanın bu noktasında okunur (Mac: kimlik doğrulama anında): hemen önce biten
        // bir eşleşme yeni anahtarı yazmış olabilir.
        Bytes key;
        if (!KeyStore::KeyFor(tv.host, key)) {
            // Mac authenticate ile aynı sebep (PairStart da bunu söyler).
            finish(S(T(TextKey::statusPairFailed, en)) + " — " + NoKeyReason());
            return;
        }
        if (!cli->authenticate(key, reply, &e2)) {
            finish(Fmt(TextKey::castProofFailed, en, {e2}));
            return;
        }
    }
    // Yakalama, yerel ses susturma ve kodlayıcı kimlik doğrulama/PIN eşleşmesi BİTTİKTEN sonra
    // açılır (Mac run(): connectAndHello → askPin → submitPin → beginStream); PIN beklerken
    // ekran yakalanmaz, yerel ses kısılmaz.
    if (CastAborted()) {   // Start() yakalamayı ve kodlayıcıyı açar: iptalde hiç başlatılmaz
        finish("iptal");
        return;
    }
    std::string err = AttachTvScreen(m);
    if (!err.empty()) {
        finish(err, false, TextKey::statusCaptureProblem);
        return;
    }
    if (!g_mirror.Start(g_dev, m, &err)) {
        finish("yayın hattı açılamadı (" + winTitle + "): " + err, false, TextKey::statusCaptureProblem);
        return;
    }
    if (CastAborted()) {
        finish("iptal");
        return;
    }
    JsonObject o;
    o.set("t", std::string("start"));
    o.set("width", static_cast<long long>(g_mirror.profile().width));
    o.set("height", static_cast<long long>(g_mirror.profile().height));
    o.set("fps", static_cast<long long>(m.fps));
    o.set("bitrate", m.bitrate);
    o.set("ssrc", static_cast<long long>(g_mirror.videoSsrc()));
    o.set("media_port", static_cast<long long>(tv.mediaPort));
    o.set("payload_type", static_cast<long long>(RtpVideoSender::kVideoPayloadType));
    o.set("audio_ssrc", static_cast<long long>(g_mirror.audioSsrc()));
    o.set("audio_payload_type",
          g_mirror.audioEnabled() ? static_cast<long long>(RtpAudioSender::kAudioPayloadType) : -1LL);
    o.set("audio_sample_rate", static_cast<long long>(AppAudioTap::kRate));
    o.set("audio_channels", static_cast<long long>(AppAudioTap::kChannels));
    o.set("sync", 1LL);
    o.set("video_rtp_base", static_cast<long long>(g_mirror.videoRtpBase()));
    o.set("audio_rtp_base", static_cast<long long>(g_mirror.audioRtpBase()));
    if (!cli->sendLine(o.dump())) {
        finish(S(T(TextKey::castStartNotSent, en)));
        return;
    }
    // Yanıt `started`, `cap_error` ya da `denied`dir; arada gelen başka satır (ölçüldü:
    // `started`'dan önce idr_request) beklemeyi bitirmez.
    const ULONGLONG deadline = GetTickCount64() + 8000;
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        const auto ack = now < deadline ? cli->readLine(static_cast<int>(deadline - now))
                                        : std::optional<FlatJson>();
        if (!ack) {
            finish(S(T(TextKey::castTvNoAnswer, en)));
            return;
        }
        const std::string t = ack->str("t");
        if (t == "started") break;
        if (t == "cap_error" || t == "denied") {
            const std::string why = ack->str("reason");
            finish(Fmt(TextKey::castTvNotOpened, en, {t + (why.empty() ? "" : " (" + why + ")")}));
            return;
        }
        Log("start yanıtı beklenirken: " + t + "\n");
    }
    g_mirror.OpenMedia();
    finish("");
}

/// İleri yön kanalı yayın boyunca açık kalır: idr_request ve TV'den gelen durdurma burada okunur.
void ForwardReader() {
    while (g_fwdRun.load()) {
        const auto r = g_fwd->readLine(1000);
        if (!r) {
            // Sessizlik kopma değildir: TV yalnız idr_request/durdurma yollar.
            // (Ölçüldü: zaman aşımı soketi kapatınca alıcı "istemci koptu" ile
            // oturumu 1 sn'de sonlandırıyordu.)
            if (g_fwd->connected()) continue;
            break;
        }
        const std::string t = r->str("t");
        if (t == "idr_request") g_mirror.RequestKeyframe();
        else if (t == "stopped") { AddEvent(S(T(TextKey::evtStoppedByTv, false)), 1); break; }
    }
    // Döngü kendi çıktıysa (TV koptu ya da `stopped`) hattı arayüz ipliği kapatsın;
    // kullanıcı Durdur'a bastıysa StopCast zaten işi yapıyor.
    if (g_fwdRun.exchange(false) && g_hwnd) PostMessageW(g_hwnd, kStopCast, 0, 0);
}

void StartCast() {
    HWND target = nullptr;
    std::string winTitle;
    int profile = 0;
    TvReply tv {};
    bool haveTv = false;
    bool tvMode = false;
    HMONITOR monitor = nullptr;
    bool en = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_quit.load() || g_starting || g.casting || g_stopping) return;
        if (g.selWin < 0 && !g.wins.empty()) {
            g.selWin = 0;
            g.selHwnd = g.wins[0].hwnd;
            g.selPid = g.wins[0].pid;
        }
        if (g.selWin >= 0 && g.selWin < static_cast<int>(g.wins.size())) {
            target = g.wins[g.selWin].hwnd;
            winTitle = g.wins[g.selWin].title;
        }
        profile = g.profile;
        if (g.selTv < 0 && !g.tvs.empty()) {
            g.selTv = 0;
            g.selTvHost = g.tvs[0].host;
        }
        if (g.selTv >= 0 && g.selTv < static_cast<int>(g.tvs.size())) {
            tv = g.tvs[g.selTv];
            haveTv = true;
        }
        tvMode = g.tvDisplayMode;
        monitor = g.selMonitor;
        en = g.en;
    }
    if (!target && !g_synthetic && !tvMode) {
        Toast(S(T(TextKey::evtStartRefusedNoWindow, en)));
        return;
    }
    if (!haveTv) {
        // TV seçilmedi: ileri yön yayın kurulamaz; dinleyici açık kalır, TV seçerse o başlatır.
        StartListener();
        Toast(S(T(TextKey::evtStartRefusedNoTv, en)));
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_starting || g.casting || g_stopping) return;
        g_starting = true;
        g_castAbort = false;
        g_castHost = tv.host;
        ++g_startGen;
        g.failTitle.clear();
        g.failDetail.clear();
    }
    if (!g_dev) g_dev = OpenVideoDevice([](const std::string& m) { AddEvent(m, 1); });
    if (!g_dev) {
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_starting = false;
        }
        Toast("D3D11 aygıtı açılamadı");
        return;
    }
    MirrorSettings m = CastSettings(tvMode, target, monitor, profile);
    if (tvMode) winTitle = S(T(TextKey::uiModeTvScreen, en));
    m.mediaHost = tv.host;
    m.mediaPort = static_cast<uint16_t>(tv.mediaPort);
    if (g_castThread.joinable()) g_castThread.join();   // önceki el sıkışma çoktan bitti
    g_castThread = std::thread(CastHandshake, std::move(m), tv, winTitle, en);
}

/// Yayını bitirir ve TV'ye bildirir: ileri yönde `stop`, TV başlattıysa onun bağlantısından
/// `stopped` gider (Mac stopStreaming). Kurulum sürüyorsa yalnız iptal edilir; bırakmayı
/// kuran iş parçacığı yapar, arayüz beklemez.
void StopCast() {
    std::shared_ptr<TvSession> tvSession;
    bool en = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        en = g.en;
        if (g_starting) {
            g_castAbort = true;
            if (g_pendingCli) g_pendingCli->interrupt();
            return;
        }
        if (!g.casting) return;
        g.casting = false;
        g_stopping = true;
        g.sourceClosed = false;
        g.sourceHidden = false;
        SetWindowDisplayAffinity(g_hwnd, WDA_NONE);
        tvSession = std::move(g_tvSession);
    }
    g_fwdRun.store(false);
    if (g_fwd) {
        g_fwd->sendLine("{\"t\":\"stop\"}");
        g_fwd->interrupt();
    }
    if (g_fwdReader.joinable()) g_fwdReader.join();
    g_fwd.reset();
    g_mirror.Stop();
    ReleaseTvScreenAsync();   // g_vdispReleasing burada artar: sonraki açılış kapanmayı bekler
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_stopping = false;
    }
    if (tvSession) tvSession->NotifyStopped("sender_stop");
    // AddEvent kendi kilidini alır: kilit ALTINDA çağrılırsa std::system_error
    // "resource deadlock would occur" fırlayıp süreci düşürüyordu (ölçüldü 0.2.14 —
    // Durdur'a basınca çökme).
    AddEvent(S(T(TextKey::evtStopped, en)), 1);
}

/// TV bu bilgisayarı seçti (`resume`): Mac startForTV gibi, yayın sürüyorsa istek yok sayılır.
void OnTvResume(const std::shared_ptr<TvSession>& s) {
    HWND target = nullptr;
    std::string targetTitle;
    bool en = false;
    bool tvMode = false;
    HMONITOR monitor = nullptr;
    int profile = 0;
    bool busy = false;
    // Durdur bırakmayı bitirirken gelen istek bunu bekler (en çok ~5 sn): hemen başlasaydı
    // g_mirror.Start "yayın zaten sürüyor" ile düşer ya da Durdur'un Stop'u yeni oturumu keserdi.
    for (int i = 0; i < 250 && !g_quit.load(); ++i) {
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (!g_stopping) break;
        }
        Sleep(20);
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        en = g.en;
        busy = g_quit.load() || g_starting || g.casting || g_stopping;
        if (!busy) {
            tvMode = g.tvDisplayMode;
            monitor = g.selMonitor;
            if (!tvMode && g.selWin < 0 && !g.wins.empty()) {
                int best = 0;
                long long bestArea = -1;
                for (size_t i = 0; i < g.wins.size(); ++i) {
                    RECT r {};
                    GetWindowRect(g.wins[i].hwnd, &r);
                    const long long a = 1LL * (r.right - r.left) * (r.bottom - r.top);
                    if (a > bestArea) { bestArea = a; best = static_cast<int>(i); }
                }
                g.selWin = best;
                g.selHwnd = g.wins[best].hwnd;
            }
            if (g.selWin >= 0 && g.selWin < static_cast<int>(g.wins.size())) {
                target = g.wins[g.selWin].hwnd;
                g.selPid = g.wins[g.selWin].pid;
                targetTitle = g.wins[g.selWin].title;
            }
            profile = g.profile;
            g_starting = true;
            g.failTitle.clear();
            g.failDetail.clear();
            g_castAbort = false;
            g_castHost = s->host();
            ++g_startGen;
        }
    }
    if (busy) {
        AddEvent("yayın zaten sürüyor; TV'nin yeni isteği yok sayıldı: " + s->host(), 1);
        return;
    }
    auto refuse = [&](const std::string& reason) {
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_starting = false;
        }
        s->Reject(reason);
        if (g_hwnd) PostMessageW(g_hwnd, kRefresh, 0, 0);
    };
    if (!target && !g_synthetic && !tvMode) {
        Toast(S(T(TextKey::evtStartRefusedNoWindow, en)));
        refuse("cap_error: pencere seçilmedi");
        return;
    }
    if (!g_dev) g_dev = OpenVideoDevice([](const std::string& m) { AddEvent(m, 1); });
    if (!g_dev) {
        refuse("cap_error: D3D11 aygıtı yok");
        return;
    }
    MirrorSettings m = CastSettings(tvMode, target, monitor, profile);
    if (tvMode) targetTitle = S(T(TextKey::uiModeTvScreen, en));
    m.mediaHost = s->mediaHost();
    m.mediaPort = s->mediaPort();
    std::string err = AttachTvScreen(m);
    if (!err.empty()) {
        AddEvent(err, 2);
        refuse("cap_error: " + err);
        return;
    }
    if (!g_mirror.Start(g_dev, m, &err)) {
        ReleaseTvScreen();
        AddEvent("yayın hattı açılamadı: " + err, 2);
        refuse("cap_error: " + err);
        return;
    }
    StartInfo si;
    si.width = g_mirror.profile().width;
    si.height = g_mirror.profile().height;
    si.fps = m.fps;
    si.bitrate = m.bitrate;
    si.ssrc = g_mirror.videoSsrc();
    si.mediaPort = s->mediaPort();
    si.payloadType = RtpVideoSender::kVideoPayloadType;
    si.sync = true;
    si.videoRtpBase = g_mirror.videoRtpBase();
    si.audioSsrc = static_cast<long long>(g_mirror.audioSsrc());
    si.audioPayloadType = g_mirror.audioEnabled() ? RtpAudioSender::kAudioPayloadType : -1;
    si.audioSampleRate = AppAudioTap::kRate;
    si.audioChannels = AppAudioTap::kChannels;
    si.audioRtpBase = g_mirror.audioRtpBase();
    const bool ok = s->AnnounceStart(si);
    if (ok) g_mirror.OpenMedia();
    std::unique_lock<std::mutex> lk(g_mu);
    const bool aborted = g_castAbort;
    if (ok && !aborted) {
        g.casting = true;
        g.sourceClosed = false;
        g.sourceHidden = false;
        SetWindowDisplayAffinity(g_hwnd, (g.tvDisplayMode && (!g_vdispPresent || g_vdispFallback.load())) ? kWdaExcludeFromCapture : WDA_NONE);
        g.castInfo = std::to_string(si.width) + "x" + std::to_string(si.height) + " · " +
                     std::to_string(m.fps) + " fps · " + g_mirror.codecName();
        g.codec = g_mirror.codecName();
        g_tvSession = s;
        g_starting = false;
        lk.unlock();
        AddEvent(Fmt(TextKey::evtStarted, en,
                     {targetTitle, s->host(), std::to_string(si.width),
                      std::to_string(si.height), std::to_string(m.fps)}) +
                     " · " + g_mirror.codecName(),
                 3);
    } else {
        lk.unlock();
        g_mirror.Stop();
        ReleaseTvScreen();
        if (ok) s->NotifyStopped("sender_stop");
        lk.lock();
        g_starting = false;
        lk.unlock();
        AddEvent(aborted ? S(T(TextKey::evtStopped, en)) : "TV yayını açmadı: " + s->host(), 2);
    }
    if (g_hwnd) PostMessageW(g_hwnd, kRefresh, 0, 0);
}

void StartListener() {
    if (!g_srv) {
        g_srv = new SenderServer();
        g_srv->onLog = [](const std::string& s) { AddEvent(s); };
        g_srv->onResume = OnTvResume;
        g_srv->onIdrRequest = [](const std::string&) { g_mirror.RequestKeyframe(); };
        // TV kendi yayınını kesti ya da bağlantısı koptu: bildirim gereksiz, yalnız bırakılır.
        g_srv->onTvStop = [](const std::string& h) {
            bool mine = false;
            {
                std::lock_guard<std::mutex> lk(g_mu);
                mine = g_tvSession && g_tvSession->host() == h;
                if (mine) g_tvSession.reset();
            }
            if (!mine) return;
            AddEvent(S(T(TextKey::evtStoppedByTv, g.en)), 1);
            if (g_hwnd) PostMessageW(g_hwnd, kStopCast, 0, 0);
        };
    }
    const bool ok = g_srv->Start(7610, true);
    std::lock_guard<std::mutex> lk(g_mu);
    g.listening = g_srv->listening();
    g.advertised = g_srv->advertised();
    if (!ok) g.hint = g_srv->lastError();
}

void StopListener() {
    if (g_srv) g_srv->Stop();
    std::lock_guard<std::mutex> lk(g_mu);
    g.listening = false;
    g.advertised = false;
}

/// Ağ işini izlenen iş parçacığında koşturur; biten işler bir sonraki çağrıda toplanır.
/// `cli` verilirse çıkışta kesilebilir (bekleyen okuma uyanır). Çıkış başladıysa iş açılmaz.
template <class F>
void StartNetJob(std::shared_ptr<ControlClient> cli, F fn) {
    std::lock_guard<std::mutex> lk(g_netJobMu);
    if (g_quit.load()) return;
    for (size_t i = 0; i < g_netJobs.size();) {
        if (g_netJobs[i].done->load()) {
            g_netJobs[i].th.join();
            g_netJobs.erase(g_netJobs.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
    NetJob job;
    job.cli = std::move(cli);
    job.done = std::make_shared<std::atomic<bool>>(false);
    job.th = std::thread([fn = std::move(fn), done = job.done]() mutable {
        fn();
        done->store(true);
    });
    g_netJobs.push_back(std::move(job));
}

/// Çıkışta ağ işlerini keser ve bekler (g_quit önceden kurulmuştur).
void StopNetJobs() {
    std::vector<NetJob> jobs;
    {
        std::lock_guard<std::mutex> lk(g_netJobMu);
        jobs = std::move(g_netJobs);
        g_netJobs.clear();
    }
    for (NetJob& j : jobs)
        if (j.cli) j.cli->interrupt();
    for (NetJob& j : jobs) j.th.join();
}

/// Kapanışın bırakma işi (kapanış iş parçacığında, ya da pencere başka yoldan yok edildiyse
/// mesaj döngüsünden sonra): işçi durur, kurulum iptal edilir, yayın TV'ye bildirilerek biter.
void ReleaseForExit() {
    g_quit.store(true);
    if (g_worker.joinable()) g_worker.join();
    StopCast();                      // kurulum sürüyorsa iptal eder
    if (g_castThread.joinable()) g_castThread.join();
    StopNetJobs();
    StopListener();                  // TV'nin resume'u sürüyorsa o da burada biter
    StopCast();                      // iptalden önce yayına geçmiş olan oturum
    WaitTvScreenRelease();
}

/// Başlat/Durdur düğmesi: kurulum sürerken basış da durdurma (iptal) sayılır. Çift tıkın
/// ikinci basışı (ya da tuş tekrarı) az önce başlatılanı iptal etmesin diye yutulur.
void ToggleCast() {
    static ULONGLONG last = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - last < GetDoubleClickTime()) return;
    last = now;
    bool busy = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        busy = g.casting || g_starting;
    }
    if (busy) StopCast(); else StartCast();
}

void ForgetPairing() {
    std::string host;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g.selTv >= 0 && g.selTv < static_cast<int>(g.tvs.size())) host = g.tvs[g.selTv].host;
    }
    if (host.empty()) {
        AddEvent(S(T(TextKey::hintForgetNoTarget, g.en)), 1);
        return;
    }
    BumpForgetGen(host);   // sürmekte olan eşleşmeler anahtarı yazarken bunu görür ve geri alır
    // Kurulum ya da PIN eşleşmesi sürüyorsa anahtar şimdi okunmaz: bu işler biterken yeni anahtarı
    // yazar. Ağ işi onların bitmesini bekler, anahtarı ondan sonra alır; böylece okunan ve silinen,
    // yazılan son anahtardır ve Unut'tan sonra biten bir eşleşme anahtarı geri getirmez.
    bool wasCasting = false, waitStart = false, waitPair = false;
    unsigned startGen = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if ((g.casting || g_starting) && g_castHost == host) {
            wasCasting = true;
            waitStart = g_starting;
            startGen = g_startGen;
        }
        // Elle eklenen satırın "eşleşmiş" bilgisi TV'den gelmişti; unutulduktan sonra bayat kalmasın.
        for (TvReply& m : g_manual)
            if (m.host == host) m.paired = false;
    }
    {
        std::lock_guard<std::mutex> lk(g_pairMu);
        waitPair = g_pairBusy.load() && g_pairHost == host;
    }
    if (wasCasting) {
        StopCast();
        AddEvent(Fmt(TextKey::evtForgetStoppedCast, g.en, {host}), 1);
    }
    Bytes key;
    bool haveKey = false;
    if (!waitStart && !waitPair) {
        if (!TakeKeyAndForget(host, key)) return;   // hata gösterildi; TV'ye unpair gitmez
        haveKey = !key.empty();
    }
    // `unpair` yalnız doğrulanmış oturumda kabul edilir (§3.3): TV, kaydı hangi anahtarın
    // kanıtladığına bakarak siler. Ağ işi arayüzü bekletmesin diye kendi iş parçacığında koşar;
    // çıkış işi keser ve bekler (StopNetJobs).
    bool en = false;
    { std::lock_guard<std::mutex> lk(g_mu); en = g.en; }
    auto cli = std::make_shared<ControlClient>();
    StartNetJob(cli, [host, key = std::move(key), haveKey, waitStart, waitPair, startGen, en, cli]() mutable {
        if (waitStart || waitPair) {
            // Çıkışta hiçbiri beklenmez: castThread kapanışta zaten join edilmiştir, TV'nin resume
            // kurulumu (8 sn AnnounceStart) ve kesilen PIN eşleşmesi (`g_pairBusy` bırakılmaz)
            // çıkışı tutmasın.
            auto pending = [&] {
                if (waitStart && !g_quit.load()) {
                    std::lock_guard<std::mutex> lk(g_mu);
                    if (g_starting && g_startGen == startGen) return true;
                }
                if (waitPair && !g_quit.load()) {
                    std::lock_guard<std::mutex> lk(g_pairMu);
                    if (g_pairBusy.load() && g_pairHost == host) return true;
                }
                return false;
            };
            const ULONGLONG until = GetTickCount64() + 30000;
            while (pending() && GetTickCount64() < until) Sleep(50);
            const bool removed = TakeKeyAndForget(host, key);
            haveKey = !key.empty();
            if (g_hwnd) PostMessageW(g_hwnd, kRefresh, 0, 0);
            if (!removed) return;   // hata gösterildi; TV'ye unpair gitmez, "silindi" denmez
        }
        if (g_quit.load()) return;   // yerel kayıt silindi; TV tarafı için çıkışta ağa dokunulmaz
        std::string err;
        bool tvForgot = false;
        if (!cli->connect(host, 7601)) {
            err = "bağlanılamadı";
        } else if (!g_quit.load()) {
            FlatJson reply;
            const auto greet = cli->hello(HostName(), KeyStore::DeviceId(), &reply, &err);
            if (greet == ControlClient::Greet::NeedPin) {
                tvForgot = true;               // TV bu bilgisayarı zaten tanımıyor
            } else if (greet == ControlClient::Greet::Challenged) {
                if (!haveKey) {
                    err = "bu bilgisayarda anahtar yok";
                } else if (!g_quit.load() && cli->authenticate(key, reply, &err) &&
                           cli->sendLine("{\"t\":\"unpair\"}")) {
                    const auto r = cli->readLine(5000);
                    tvForgot = r && r->str("t") == "stopped";
                    if (!tvForgot) err = "TV unpair'i onaylamadı";
                }
            }
        }
        cli->close();
        if (g_quit.load()) return;
        if (!tvForgot && err.empty()) err = "unpair gönderilemedi";
        if (tvForgot) {
            AddEvent(Fmt(TextKey::evtForgetBothEnds, en, {host}), 1);
        } else {
            AddEvent(Fmt(TextKey::evtForgetUnreachable, en, {err}), 1);
            AddEvent(Fmt(TextKey::evtForgetLocalOnly, en, {host}), 1);
        }
        if (g_hwnd) PostMessageW(g_hwnd, kRefresh, 0, 0);
    });
}

// ---------- eşleştirme (Mac: çift tık → pairDevice → askPin → submitPin) ----------

/// Aşama 2: kullanıcının yazdığı PIN ile pair_init → 20 tur → pair_confirm.
/// Ağ işi arayüz iş parçacığını kilitlemesin diye kendi iş parçacığında koşar.
void PairSubmit(std::string pin) {
    std::shared_ptr<ControlClient> cli;
    std::string host, name;
    unsigned gen = 0;
    bool en = false;
    {
        std::lock_guard<std::mutex> lk(g_pairMu);
        if (g_castPinWait) {
            g_castPin = pin;
            g_castPinAnswered = true;
            g_castPinCv.notify_all();
            return;
        }
        cli = std::move(g_pairCli);
        host = g_pairHost;
        name = g_pairName;
        gen = g_pairGen;
    }
    { std::lock_guard<std::mutex> lk(g_mu); en = g.en; }
    if (!cli) {
        g_pairBusy.store(false);
        Toast(S(T(TextKey::statusPairFailed, en)));
        return;
    }
    // İzlenen ağ işi: çıkış soketi keser ve bekler, iş parçacığı kapanıştan sonra globallere dokunmaz.
    StartNetJob(cli, [cli, host, name, pin, en, gen]() {
        std::string err;
        const auto key = cli->pairWithPin(pin, &err);
        if (!key) err = PairErrorText(err, en);
        // TV kaydı pair_confirm'de yazıldı: çıkış sırasında bile anahtar saklanır (yalnız arayüze
        // dokunulmaz). Kanal kapanmadan yazılır: TV kanalı kapanınca yeni bağlantıya (Başlat) hemen
        // `challenge` döner; anahtar o anda depoda olmalı. Yazılamazsa ya da Unut araya girdiyse
        // TV'ye `unpair` gider.
        const bool stored = key && StoreKeyUnlessForgotten(*cli, host, *key, name, gen, err);
        cli->close();
        if (g_quit.load()) return;
        g_pairBusy.store(false);
        if (stored) {
            AddEvent(Fmt(TextKey::evtPairDone, en, {name, host}));
            Toast(S(T(TextKey::statusPaired, en)));
        } else {
            AddEvent(S(T(TextKey::statusPairFailed, en)) + ": " + err, 2);
            Toast(S(T(TextKey::statusPairFailed, en)) + " — " + err);
        }
        if (g_hwnd) PostMessageW(g_hwnd, kPairDone, 0, 0);
    });
}

/// Aşama 1: kontrol kanalını aç ve selamla. Zaten eşleşmişse PIN sorulmaz;
/// TV `pair_required` derse kanal açık tutulup PIN diyaloğu gösterilir.
void PairStart(int tvIndex) {
    if (g_pairBusy.exchange(true)) return;
    TvReply tv;
    bool en = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        en = g.en;
        if (tvIndex < 0 || tvIndex >= static_cast<int>(g.tvs.size())) {
            g_pairBusy.store(false);
            return;
        }
        tv = g.tvs[tvIndex];
    }
    if (tv.host.empty()) {
        g_pairBusy.store(false);
        AddEvent(Fmt(TextKey::evtPairRefusedNoAddress, en,
                     {tv.name, S(T(TextKey::wordYes, en))}), 1);
        Toast(S(T(TextKey::statusTvAddressUnknown, en)));
        std::lock_guard<std::mutex> lk(g_mu);
        g.hint = S(T(TextKey::hintTvNoAddress, en));
        return;
    }
    const std::string host = tv.host, name = tv.name;
    const uint16_t port = static_cast<uint16_t>(tv.controlPort);
    const unsigned gen = ForgetGen(host);
    {   // Unut bu eşleşmeyi daha PIN diyaloğu açılmadan da tanısın (g_pairBusy + g_pairHost)
        std::lock_guard<std::mutex> lk(g_pairMu);
        g_pairHost = host;
        g_pairName = name;
        g_pairGen = gen;
    }
    auto cli = std::make_shared<ControlClient>();
    StartNetJob(cli, [cli, host, name, port, en]() {
        std::string err;
        if (!cli->connect(host, port)) {
            if (g_quit.load()) return;
            g_pairBusy.store(false);
            Toast(S(T(TextKey::statusPairFailed, en)) + " — " + host);
            if (g_hwnd) PostMessageW(g_hwnd, kPairDone, 0, 0);
            return;
        }
        if (g_quit.load()) { cli->close(); return; }
        FlatJson reply;
        const auto greet = cli->hello(HostName(), KeyStore::DeviceId(), &reply, &err);
        if (g_quit.load()) { cli->close(); return; }
        if (greet == ControlClient::Greet::Challenged) {
            // TV bu bilgisayarı tanıyor: yerel anahtar da varsa zaten eşleşmiştir. Anahtar yoksa
            // PIN sorulamaz (TV PIN istemiyor); Mac gibi TV tarafındaki kaydın silinmesi söylenir.
            cli->close();
            g_pairBusy.store(false);
            Bytes key;
            if (KeyStore::KeyFor(host, key)) {
                KeyStore::StoreName(name, host);
                AddEvent(Fmt(TextKey::evtPairedAlready, en, {name}));
                Toast(S(T(TextKey::statusAlreadyPaired, en)));
            } else {
                const std::string why = NoKeyReason();
                AddEvent(S(T(TextKey::statusPairFailed, en)) + ": " + why, 2);
                Toast(S(T(TextKey::statusPairFailed, en)) + " — " + why);
            }
            if (g_hwnd) PostMessageW(g_hwnd, kPairDone, 0, 0);
            return;
        }
        if (greet == ControlClient::Greet::NeedPin) {
            {
                std::lock_guard<std::mutex> lk(g_pairMu);
                g_pairCli = cli;
                g_pairHost = host;
                g_pairName = name;
            }
            if (g_hwnd) PostMessageW(g_hwnd, kPairAskPin, 0, 0);   // diyalogda bekler
            return;
        }
        cli->close();
        g_pairBusy.store(false);
        Toast(S(T(TextKey::statusPairFailed, en)) + (err.empty() ? std::string() : (" — " + err)));
        if (g_hwnd) PostMessageW(g_hwnd, kPairDone, 0, 0);
    });
}

void PairCancel() {
    std::lock_guard<std::mutex> lk(g_pairMu);
    if (g_castPinWait) {
        g_castPinAnswered = true;
        g_castPinCv.notify_all();
        return;
    }
    if (g_pairCli) {
        g_pairCli->close();
        g_pairCli.reset();
    }
    g_pairBusy.store(false);
}

/// Elle girilen adresi hedef yap (Mac'in karşılığı): satır yoksa ekler, alanı boşaltır,
/// satırı seçer. Yayın/port varsayılanları da Mac ile aynı (7601/7602).
void AddManualDevice() {
    std::string host;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        host = g.manualIp;
    }
    while (!host.empty() && (host.back() == ' ' || host.front() == ' ')) {
        if (host.back() == ' ') host.pop_back();
        else host.erase(host.begin());
    }
    if (host.empty()) return;
    in_addr probe {};
    if (inet_pton(AF_INET, host.c_str(), &probe) != 1) {
        Toast("geçersiz adres: " + host);
        return;
    }
    TvReply tv;
    tv.name = KeyStore::Names()[host].empty() ? S(T(TextKey::statusUnknownTv, g.en))
                                              : KeyStore::Names()[host];
    tv.host = host;
    tv.controlPort = 7601;
    tv.mediaPort = 7602;
    tv.paired = KeyStore::IsPaired(host);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        bool known = false;
        for (const TvReply& m : g_manual)
            if (m.host == host) known = true;
        if (!known) g_manual.push_back(tv);
        for (const TvReply& m : g_manual)
            if (m.host == host) tv.name = m.name;
        g.manualIp.clear();
        g.selTvHost = host;
        g.selTv = -1;                      // sıra bir sonraki tazelemede kimlikten bulunur
    }
    AddEvent("elle TV eklendi: " + host);
    // Gerçekten yanıt veriyor mu: arayüzü kilitlememek için arka planda sorulur. Yanıt varsa
    // satır gerçek ad/portlarla güncellenir; yoksa satır "kapalı" kalır (eşleştirme yine
    // denenebilir) ve kullanıcıya TV'nin yanıt vermediği söylenir.
    StartNetJob(nullptr, [host]() {
        bool en = false;
        { std::lock_guard<std::mutex> lk(g_mu); en = g.en; }
        // 2 sn tek çağrı çıkışı bekletiyordu: 0,4 sn'lik turlarla sorulur, her turdan sonra çıkışa bakılır.
        const std::string self = HostName(), id = KeyStore::DeviceId();
        std::vector<TvReply> replies;
        for (int round = 0; round < 5 && replies.empty() && !g_quit.load(); ++round)
            replies = QueryPresence(self, id, 0.4, host);
        if (g_quit.load()) return;
        if (!replies.empty()) {
            TvReply r = replies[0];
            r.host = host;
            std::lock_guard<std::mutex> lk(g_mu);
            for (TvReply& m : g_manual)
                if (m.host == host) m = r;
        } else {
            AddEvent(S(T(TextKey::hintTvLooksOff, en)), 1);
            Toast(S(T(TextKey::statusTvOffline, en)));
        }
    });
    if (g_hwnd) PostMessageW(g_hwnd, kRefresh, 0, 0);
}

/// TV Bul (Mac findButton): `_atvm._tcp` mDNS taraması; bulunanlar elle eklenenlerle aynı listeye
/// girer ve her tur UDP yoklamasıyla gerçek ad/portlarını alır. Olay satırı bulunan sayısını yazar.
void FindTvs() {
    static std::atomic<bool> busy { false };
    if (busy.exchange(true)) return;
    bool en = false;
    { std::lock_guard<std::mutex> lk(g_mu); en = g.en; }
    AddEvent(S(T(TextKey::uiBtnFindTv, en)) + "…");
    StartNetJob(nullptr, [en]() {
        const std::vector<BrowsedTv> found = BrowseTvs(2.5, g_quit);
        if (!g_quit.load()) {
            {
                std::lock_guard<std::mutex> lk(g_mu);
                for (const BrowsedTv& b : found) {
                    bool known = false;
                    for (const TvReply& t : g.tvs) known = known || t.host == b.host;
                    for (const TvReply& t : g_manual) known = known || t.host == b.host;
                    if (known) continue;
                    TvReply tv;
                    tv.name = b.name;
                    tv.host = b.host;
                    tv.paired = KeyStore::IsPaired(b.host);
                    g_manual.push_back(tv);
                }
            }
            AddEvent(Fmt(TextKey::evtFindTvDone, en, {std::to_string(found.size())}));
            if (g_hwnd) PostMessageW(g_hwnd, kRefresh, 0, 0);
        }
        busy.store(false);
    });
}

void OnClick(LPARAM lp) {
    const float x = static_cast<float>(GET_X_LPARAM(lp));
    const float y = static_cast<float>(GET_Y_LPARAM(lp));
    const D2D1_POINT_2F p {x, y};
    bool casting = false;
    bool starting = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        casting = g.casting;
        starting = g_starting;
    }
    // Menü gövdeyi örter ama gövdenin isabetleri listede daha önce durur: menü satırı varsa o kazanır.
    // Yerel kopya: eylem sırasında yeniden çizim g_hits'i yeniden kurabilir.
    const std::vector<Hit> hits = g_hits;
    bool menuItemUnder = false;
    if (g_openPopup)
        for (const Hit& h : hits)
            if (h.kind == H_POPUP_ITEM && p.x >= h.r.left && p.x <= h.r.right && p.y >= h.r.top &&
                p.y <= h.r.bottom)
                menuItemUnder = true;
    for (const Hit& h : hits) {
        if (p.x < h.r.left || p.x > h.r.right || p.y < h.r.top || p.y > h.r.bottom) continue;
        if (menuItemUnder && h.kind != H_POPUP_ITEM) continue;
        switch (h.kind) {
            case H_MODE_WIN: {
                if (casting || starting) break;   // Mac: yayın sürerken mod değişmez
                std::lock_guard<std::mutex> lk(g_mu);
                g.tvDisplayMode = false;
                break;
            }
            case H_MODE_TV: {
                if (casting || starting) break;
                std::lock_guard<std::mutex> lk(g_mu);
                g.tvDisplayMode = true;
                break;
            }
            case H_MONROW: {
                if (casting || starting) break;
                const auto mons = EnumMonitors();
                if (h.index < 0 || h.index >= static_cast<int>(mons.size())) break;
                std::lock_guard<std::mutex> lk(g_mu);
                g.selMonitor = mons[h.index].hmon;
                break;
            }
            case H_ARRANGE: {
                ShellExecuteW(nullptr, L"open", L"ms-settings:display", nullptr, nullptr, SW_SHOWNORMAL);
                break;
            }
            case H_SEARCH: g_focus = H_SEARCH; break;
            case H_IP: g_focus = H_IP; break;
            case H_ADD: AddManualDevice(); break;
            case H_REFRESH: {
                AddEvent(S(T(TextKey::uiBtnRefresh, g.en)), 0);
                std::lock_guard<std::mutex> lk(g_mu);
                g.wins = ShareableWindows();
                break;
            }
            case H_WINROW: {
                // Kurulum yakalanan pencereyle sürüyor: seçim değişirse arayüz ve kayıp-pencere
                // takibi yayınlanmayan pencereyi gösterir.
                if (starting) break;
                HWND prev = nullptr;
                bool wasCasting = false;
                {
                    std::lock_guard<std::mutex> lk(g_mu);
                    prev = g.selHwnd;
                    wasCasting = g.casting;
                    // Yayın sürerken yayınlanan satıra tıklamak seçimi kaldırmaz: seçimsiz kalan
                    // yayın bir sonraki turda kaynağı kaybolmuş sayılırdı.
                    if (h.hwnd && g.selHwnd == h.hwnd) {
                        if (!g.casting) { g.selHwnd = nullptr; g.selWin = -1; }
                    } else if (h.hwnd) {
                        g.selHwnd = h.hwnd;
                        g.selWin = h.index;
                        g.selPid = 0;
                        GetWindowThreadProcessId(h.hwnd, &g.selPid);
                    }
                }
                if (wasCasting && h.hwnd && h.hwnd != prev) {
                    if (g_mirror.SwitchTarget(h.hwnd)) {
                        {
                            std::lock_guard<std::mutex> lk(g_mu);
                            g.sourceClosed = false;
                            g.sourceHidden = false;
                        }
                        AddEvent(Fmt(TextKey::chipSource, g.en, {}) + ": " + std::to_string(reinterpret_cast<uintptr_t>(h.hwnd)), 3);
                    }
                }
                break;
            }
            case H_TVROW: {
                // Çift tık (450 ms, aynı adres) eşleştirme penceresini açar; tek tık
                // yalnız seçer. Mac'te de çift tık yayını değil eşleştirmenin yoludur,
                // ve yayın sürüyorsa eşleştirme kabul edilmez.
                // Çift tık ayrımı adrese değil satıra bağlandı: eşleşmesi silinmiş
                // TV'nin adresi boş olabiliyor ve çift tık tam da o durumda gerekiyor.
                const ULONGLONG now = GetTickCount64();
                const bool dbl = g_lastTvIndex == h.index && now - g_lastTvClick < 450;
                g_lastTvClick = now;
                g_lastTvIndex = h.index;
                g_lastTvHost = h.key;
                if (dbl) {
                    if (casting || starting)
                        AddEvent(S(T(casting ? TextKey::evtPairRefusedCasting : TextKey::evtPairRefusedStarting, g.en)), 1);
                    else {
                        // Tanı: çift tık gerçekten eşleştirme denedi mi? Deneme ağda
                        // takılırsa arayüzde hiçbir iz kalmıyordu (ölçüldü).
                        AddEvent(S(T(TextKey::dlgPinTitle, g.en)) + " · deneme " + h.key, 0);
                        PairStart(h.index);
                    }
                    break;
                }
                std::lock_guard<std::mutex> lk(g_mu);
                if (h.key.empty()) {
                    // Adresi bilinmeyen satır DA seçilebilir olmalı: kimlik-patlak
                    // düzeltmesi bunu da engelliyordu ve "hedef TV yok"la dönüyordu
                    // (ölçüldü: eşleşme silindikten sonra satır seçilemez hale gelmişti).
                    g.selTv = h.index;
                    g.selTvHost.clear();
                } else if (g.selTvHost == h.key) {
                    g.selTvHost.clear();
                    g.selTv = -1;
                } else {
                    g.selTvHost = h.key;
                    g.selTv = h.index;
                }
                break;
            }
            case H_PROFILE:
            case H_THEME:
            case H_LANG: {
                const int want = h.kind == H_PROFILE ? 1 : h.kind == H_THEME ? 2 : 3;
                if (g_openPopup == want) g_openPopup = 0;
                else {
                    g_openPopup = want;
                    g_popupAnchor = h.r;
                }
                break;
            }
            case H_POPUP_ITEM: {
                const int which = h.index / 10, item = h.index % 10;
                if (which == 1) {
                    {
                        std::lock_guard<std::mutex> lk(g_mu);
                        g.profile = item;
                    }
                    AddEvent(Fmt(TextKey::evtChannelProfile, g.en, {kProfileNames[item]}));
                } else if (which == 2) {
                    g_theme = item;
                    SavePrefs();
                    AddEvent(Fmt(TextKey::evtThemeSet, g.en, {item == 0 ? "System" : item == 1 ? "Light" : "Dark"}));
                } else if (which == 3) {
                    {
                        std::lock_guard<std::mutex> lk(g_mu);
                        g_langChoice = item;
                        g.en = LangIsEnglish(item);
                    }
                    AddEvent(Fmt(TextKey::evtLanguageSet, g.en, {g.en ? "English" : "Türkçe"}));
                    SavePrefs();
                }
                g_openPopup = 0;
                break;
            }
            case H_START: ToggleCast(); break;
            case H_FIND: FindTvs(); break;
            case H_FORGET: ForgetPairing(); break;
            case H_EVENTS: {
                std::lock_guard<std::mutex> lk(g_mu);
                g.showEvents = !g.showEvents;
                break;
            }
            case H_EBACK: {
                std::lock_guard<std::mutex> lk(g_mu);
                g.showEvents = false;
                break;
            }
            case H_ECLEAR: {
                std::lock_guard<std::mutex> lk(g_mu);
                g.events.clear();
                break;
            }
            case H_EOPEN: {
                char path[MAX_PATH] = {};
                GetTempPathA(MAX_PATH, path);
                ShellExecuteA(nullptr, "open", (std::string(path) + "PaneCast-ui.log").c_str(),
                              nullptr, nullptr, SW_SHOWNORMAL);
                break;
            }
            case H_MODEM: {
                bool on = false;
                {
                    std::lock_guard<std::mutex> lk(g_mu);
                    g.modemProbe = on = !g.modemProbe;
                }
                g_modem.SetEnabled(on);
                break;
            }
            default: break;
        }
        g_focus = (h.kind == H_SEARCH || h.kind == H_IP) ? h.kind : 0;
        if (g_openPopup && h.kind != H_POPUP_ITEM && h.kind != H_PROFILE && h.kind != H_THEME &&
            h.kind != H_LANG)
            g_openPopup = 0;
        InvalidateRect(g_hwnd, nullptr, FALSE);
        return;
    }
    g_openPopup = 0;
    g_focus = 0;
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

void OnChar(WPARAM wp) {
    if (g_pinOpen) {
        // Alan odaktaysa yazılır; Enter eşleştirir, Esc vazgeçer (Mac NSAlert'ın düğmeleri).
        if (wp >= '0' && wp <= '9') {
            if (g_pinText.size() < 6) {
                g_pinText.push_back(static_cast<char>(wp));
                g_focus = H_PIN_FIELD;
            }
        } else if (wp == VK_BACK) {
            if (!g_pinText.empty()) g_pinText.pop_back();
        } else if (wp == VK_RETURN) {
            // Kısalı kendi başına reddetmiyoruz (Mac de TV'nin yanıtına bakıyor):
            // yanlış uzunluktaki kod oradan dönen sebeple düşer, uydurma metin gösterilmez.
            const std::string pin = g_pinText;
            g_pinOpen = false;
            g_focus = 0;
            g_pinText.clear();
            PairSubmit(pin);
        } else if (wp == 27) {
            g_pinOpen = false;
            g_focus = 0;
            g_pinText.clear();
            PairCancel();
        }
        return;
    }
    if (!g_focus) return;
    if (wp == VK_RETURN) {
        // AddManualDevice kendi kilidini alır: g_mu tutulurken çağrılırsa "resource deadlock
        // would occur" ile süreç düşüyordu (ölçüldü).
        bool add = false;
        if (g_focus == H_IP) {
            std::lock_guard<std::mutex> lk(g_mu);
            add = !g.manualIp.empty();
        }
        if (add) AddManualDevice();   // Mac: Enter = Ekle
        return;
    }
    std::lock_guard<std::mutex> lk(g_mu);
    std::string* dst = g_focus == H_SEARCH ? &g.search : &g.manualIp;
    if (wp == VK_BACK) {
        if (!dst->empty()) dst->pop_back();
        return;
    }
    if (wp >= 32 && wp < 127 && dst->size() < 64) dst->push_back(static_cast<char>(wp));
}

HRESULT CreateHwndTarget(HWND h, UINT32 w, UINT32 hh) {
    ID2D1HwndRenderTarget* rt = nullptr;
    HRESULT hr = g_d2d->CreateHwndRenderTarget(
        D2D1::RenderTargetProperties(), D2D1::HwndRenderTargetProperties(h, D2D1::SizeU(w, hh)),
        &rt);
    if (SUCCEEDED(hr) && rt) { g_rt = rt; g_hwndRt = rt; return hr; }
    const D2D1_RENDER_TARGET_PROPERTIES soft = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.f, 96.f);
    rt = nullptr;
    hr = g_d2d->CreateHwndRenderTarget(soft, D2D1::HwndRenderTargetProperties(h, D2D1::SizeU(w, hh)),
                                       &rt);
    if (SUCCEEDED(hr) && rt) { g_rt = rt; g_hwndRt = rt; }
    return hr;
}

/// `--shot <dosya>`: pencere açmadan panoyu bellekte çizip BMP yazıyor. Session 0'da (SSH)
/// D2D HWND hedefi kurulamıyor — ölçüldü 0x887A0022 — bu yüzden arayüzü kendi kendime
/// görmenin tek yolu; Mac'te PNG'ye çevrilip bakılıyor.
int Shot() {
    Log("Shot basladi, hedef: " + Narrow(g_shotPath) + "\n");
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = kWinW;
    bi.bmiHeader.biHeight = -kWinH;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    const HDC screen = GetDC(nullptr);
    const HDC dc = CreateCompatibleDC(screen);
    const HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp || !bits) Fail("CreateDIBSection", HRESULT_FROM_WIN32(GetLastError()));
    SelectObject(dc, bmp);
    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.f, 96.f);
    ID2D1DCRenderTarget* dcRt = nullptr;
    HRESULT hr = g_d2d->CreateDCRenderTarget(&props, &dcRt);
    if (FAILED(hr) || !dcRt) Fail("CreateDCRenderTarget", hr);
    const RECT rc {0, 0, kWinW, kWinH};
    hr = dcRt->BindDC(dc, &rc);
    if (FAILED(hr)) Fail("BindDC", hr);
    g_rt = dcRt;
    Log("Shot Paint cagiriliyor...\n");
    Paint(static_cast<float>(kWinW), static_cast<float>(kWinH));
    Log("Shot Paint bitti, dosya yaziliyor...\n");
    BITMAPFILEHEADER fh = {};
    fh.bfType = 0x4D42;
    fh.bfOffBits = static_cast<DWORD>(sizeof(fh) + sizeof(bi.bmiHeader));
    fh.bfSize = fh.bfOffBits + static_cast<DWORD>(kWinW) * kWinH * 4u;
    const HANDLE f = CreateFileW(g_shotPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) Fail("CreateFile(shot)", HRESULT_FROM_WIN32(GetLastError()));
    DWORD wrote = 0;
    WriteFile(f, &fh, sizeof(fh), &wrote, nullptr);
    WriteFile(f, &bi.bmiHeader, sizeof(bi.bmiHeader), &wrote, nullptr);
    WriteFile(f, bits, static_cast<DWORD>(kWinW) * kWinH * 4u, &wrote, nullptr);
    CloseHandle(f);
    Log("Shot dosya basariyla yazildi!\n");
    dcRt->Release();
    if (g_brush) g_brush->Release();
    g_brush = nullptr;
    g_rt = nullptr;
    DeleteObject(bmp);
    DeleteDC(dc);
    ReleaseDC(nullptr, screen);
    return 0;
}

LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            const HRESULT hr = CreateHwndTarget(h, kWinW, kWinH);
            if (FAILED(hr) || !g_rt) Fail("CreateHwndRenderTarget", hr);
            return 0;
        }
        case WM_SIZE:
            if (g_hwndRt && wp != SIZE_MINIMIZED)
                g_hwndRt->Resize(D2D1::SizeU(LOWORD(lp), HIWORD(lp)));
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            BeginPaint(h, &ps);
            RECT rc {};
            GetClientRect(h, &rc);
            Paint(static_cast<float>(rc.right), static_cast<float>(rc.bottom));
            EndPaint(h, &ps);
            return 0;
        }
        case WM_MOUSEWHEEL: {
            RECT cr {};
            GetClientRect(h, &cr);
            const float maxScroll = std::max(0.f, g_contentH - static_cast<float>(cr.bottom));
            g_scroll = std::min(maxScroll, std::max(0.f, g_scroll - GET_WHEEL_DELTA_WPARAM(wp) / 2.f));
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        case kPairAskPin: {
            g_pinOpen = true;
            g_pinText.clear();
            g_focus = H_PIN_FIELD;
            {
                std::lock_guard<std::mutex> lk(g_pairMu);
                AddEvent(S(T(TextKey::dlgPinTitle, g.en)) + " — " + g_pairHost, 1);
            }
            { std::lock_guard<std::mutex> lk(g_mu); g.hint = S(T(TextKey::dlgPinInfo, g.en)); }
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        case kPairDone: {
            // Bekleyen el sıkışma kalmadıysa (ör. Başlat PIN beklerken iptal edildi) diyalog kapanır.
            std::lock_guard<std::mutex> lk(g_pairMu);
            if (g_pinOpen && !g_pairCli && !g_castPinWait) {
                g_pinOpen = false;
                g_pinText.clear();
                if (g_focus == H_PIN_FIELD) g_focus = 0;
            }
            InvalidateRect(h, nullptr, FALSE);
            PostMessageW(h, kRefresh, 0, 0);
            return 0;
        }
        case kRefresh:
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        case kStopCast:
            if (!g_closing) StopCast();
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        case WM_LBUTTONDOWN:
            // Basışta hiçbir şey yapmıyoruz: sürükleyip başka yerde bırakma ve çift olay
            // tuzağı bırakma işi WM_LBUTTONUP'a devredildi (kullanıcı "tıklıyorum,
            // hareket yok" şikâyetinin ölçülen kök nedenlerinden biri).
            return 0;
        case WM_LBUTTONUP: {
            const float x = static_cast<float>(GET_X_LPARAM(lp));
            const float y = static_cast<float>(GET_Y_LPARAM(lp));
            const D2D1_POINT_2F p {x, y};
            // Açık liste/popup ya da olaylar sayfası varsa ilk tık onu kapatır (Mac
            // davranışı); kapatan tık eylem üretmez — yoksa liste kapanırken altındaki
            // düğmeye basılmış olur.
            if (g_pinOpen) {
                // Modal: dışarıdaki tıklamalar eylem üretmez (NSAlert'ın davranışı).
                for (const Hit& h : g_hits) {
                    if (h.kind != H_PIN_FIELD && h.kind != H_PIN_OK && h.kind != H_PIN_CANCEL)
                        continue;
                    if (p.x < h.r.left || p.x > h.r.right || p.y < h.r.top || p.y > h.r.bottom)
                        continue;
                    if (h.kind == H_PIN_FIELD) {
                        g_focus = H_PIN_FIELD;
                    } else if (h.kind == H_PIN_CANCEL) {
                        g_pinOpen = false;
                        g_focus = 0;
                        g_pinText.clear();
                        PairCancel();
                    } else {
                        const std::string pin = g_pinText;
                        g_pinOpen = false;
                        g_focus = 0;
                        g_pinText.clear();
                        PairSubmit(pin);
                    }
                    break;
                }
                InvalidateRect(h, nullptr, FALSE);
                return 0;
            }
            // Açık menüde yalnız menü satırı ya da menüyü açan düğme tık alır; dışındaki tık menüyü
            // kapatır ve eylem üretmez. (Eskiden her tık menüyü OnClick'ten ÖNCE kapatıyordu: satırlar
            // hiç seçilemiyordu.)
            bool dismissed = false;
            if (g_openPopup) {
                bool onMenu = false;
                for (const Hit& hit : g_hits) {
                    const bool opener = hit.kind == H_PROFILE || hit.kind == H_THEME || hit.kind == H_LANG;
                    if ((hit.kind == H_POPUP_ITEM || opener) && p.x >= hit.r.left && p.x <= hit.r.right &&
                        p.y >= hit.r.top && p.y <= hit.r.bottom)
                        onMenu = true;
                }
                if (!onMenu) { g_openPopup = 0; dismissed = true; }
            }
            if (!dismissed) {
                for (const Hit& hit : g_hits) {
                    if (p.x < hit.r.left || p.x > hit.r.right || p.y < hit.r.top || p.y > hit.r.bottom)
                        continue;
                    OnClick(MAKELPARAM(static_cast<short>(x), static_cast<short>(y)));
                    break;
                }
            }
            InvalidateRect(h, nullptr, FALSE);
            UpdateWindow(h);   // arka arkaya tık, eylemin sonucunu (isabet listesi) görsün
            return 0;
        }
        case WM_DISPLAYCHANGE:
            InvalidateRect(h, nullptr, FALSE);   // ekran haritası: monitör eklendi/kalktı/taşındı
            return 0;
        case WM_KEYDOWN:
            // PIN diyaloğu açıkken Esc'i WM_CHAR yolu (OnChar) iptal olarak işler.
            if (wp == VK_ESCAPE && !g_pinOpen) {
                std::lock_guard<std::mutex> lk(g_mu);
                if (g.showEvents) g.showEvents = false;
                else if (g_openPopup) g_openPopup = 0;
                else if (g_focus) g_focus = 0;
                InvalidateRect(h, nullptr, FALSE);
                return 0;
            }
            if (wp == VK_SPACE || wp == VK_RETURN) {
                bool inInput = false;
                {
                    std::lock_guard<std::mutex> lk(g_mu);
                    inInput = (g_focus != 0 || g_pinOpen);
                }
                if (!inInput) {
                    ToggleCast();
                    InvalidateRect(h, nullptr, FALSE);
                    return 0;
                }
            }
            break;
        case WM_CHAR:
            OnChar(wp);
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        case WM_SETFOCUS:
            g_focusTick = GetTickCount64();
            return 0;
        case WM_TIMER:
            if (wp == kShotNowTimer) {
                KillTimer(h, kShotNowTimer);
                GrabShot(g_shotNowPath.c_str());
                return 0;
            }
            if (wp == kAutoTimer && g_autocast) {
                KillTimer(h, kAutoTimer);
                // Aşama 1: pencere + TV seç, hedefi monitörün tam çözünürlüğüne taşı.
                // Aşama 2 (1,5 sn sonra): yeniden kurulu boyut oturduktan sonra yayına başla.
                static int autoPhase = 0;
                if (autoPhase == 1) {
                    autoPhase = 0;
                    StartCast();
                    return 0;
                }
                bool ready = false;
                {
                    std::lock_guard<std::mutex> lk(g_mu);
                    if (!g.wins.empty() && !g.tvs.empty()) {
                        int best = 0;
                        long long bestArea = -1;
                        for (size_t i = 0; i < g.wins.size(); ++i) {
                            if (!g_autotitle.empty() &&
                                g.wins[i].title.find(g_autotitle) != std::string::npos) {
                                best = static_cast<int>(i);
                                break;
                            }
                            RECT r {};
                            GetWindowRect(g.wins[i].hwnd, &r);
                            const long long a = 1LL * (r.right - r.left) * (r.bottom - r.top);
                            if (a > bestArea) { bestArea = a; best = static_cast<int>(i); }
                        }
                        g.selWin = best;
                        g.selHwnd = g.wins[best].hwnd;
                        g.selPid = g.wins[best].pid;
                        g.selTv = 0;
                        g.selTvHost = g.tvs[0].host;
                        ready = true;
                    }
                }
                if (!ready) {
                    AddEvent("otomatik deneme: liste henüz boş", 1);
                    SetTimer(h, kAutoTimer, 2000, nullptr);   // bir tur daha dene
                } else {
                    HWND target = nullptr;
                    std::string title;
                    std::string tvName;
                    {
                        std::lock_guard<std::mutex> lk(g_mu);
                        if (g.selWin >= 0 && g.selWin < static_cast<int>(g.wins.size())) {
                            target = g.wins[g.selWin].hwnd;
                            title = g.wins[g.selWin].title;
                        }
                        if (g.selTv >= 0 && g.selTv < static_cast<int>(g.tvs.size())) {
                            tvName = g.tvs[g.selTv].name;
                        }
                    }
                    if (target) {
                        HMONITOR hm = MonitorFromWindow(target, MONITOR_DEFAULTTONEAREST);
                        MONITORINFO mi {};
                        mi.cbSize = sizeof(mi);
                        int fw = g_autofitW, fh = g_autofitH;
                        if ((fw <= 0 || fh <= 0) && hm && GetMonitorInfoW(hm, &mi)) {
                            fw = mi.rcMonitor.right - mi.rcMonitor.left;
                            fh = mi.rcMonitor.bottom - mi.rcMonitor.top;
                        }
                        if (fw > 0 && fh > 0) MoveWindow(target, 0, 0, fw, fh, TRUE);
                        AddEvent("otomatik deneme: " + title + " → " + tvName +
                                 " " + std::to_string(fw) + "x" + std::to_string(fh));
                        autoPhase = 1;
                        SetTimer(h, kAutoTimer, 1500, nullptr);   // boyut otursun
                    }
                }
            }
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_CLOSE:
            // Bırakma ayrı iş parçacığında: arayüz burada join ederse, onu bekleyen iş
            // parçacıklarıyla (pencere metni, olay gönderimi) kilitleniyordu (ölçüldü).
            if (g_closing) return 0;
            g_closing = true;
            g_quit.store(true);
            Log("Pencere kapandı: WM_CLOSE\n");
            ShowWindow(h, SW_HIDE);
            g_closer = std::thread([h] {
                ReleaseForExit();
                PostMessageW(h, kClosed, 0, 0);
            });
            return 0;
        case WM_QUERYENDSESSION:
            return TRUE;
        case WM_ENDSESSION:
            // Oturum kapanıyor: süreç bu mesajdan hemen sonra öldürülebilir. Kısık oturum
            // düzeyleri Windows'un uygulama ayarında kalır; yakalama burada, eşzamanlı durur
            // ve düzeyler geri kurulmadan dönülmez. (Tam bırakma ayrı iş parçacığında olduğu
            // için burada yalnız ses; AppAudioTap::Stop kilit tutan kimseyi beklemez.)
            if (wp) g_mirror.StopAudio();
            return 0;
        case kClosed:
            if (g_closer.joinable()) g_closer.join();
            DestroyWindow(h);
            return 0;
        case WM_DESTROY:
            Log("Pencere yok edildi: WM_DESTROY\n");
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
    SetUnhandledExceptionFilter([](EXCEPTION_POINTERS* ep) -> LONG {
        char buf[128];
        snprintf(buf, sizeof(buf), "SEH ÇÖKME: kod=0x%08X adres=%p\n",
                 static_cast<unsigned>(ep->ExceptionRecord->ExceptionCode),
                 ep->ExceptionRecord->ExceptionAddress);
        Log(buf);
        return EXCEPTION_CONTINUE_SEARCH;
    });
    // Yakalanmamış istisna = süreç düşer (0xc0000409). Terminate edicisi en azından
    // NEYİN düştürdüğünü günlüğe yazar; sonra sessizce çıkmak yerine süreç biter.
    std::set_terminate([] {
        const std::exception_ptr e = std::current_exception();
        std::string why = "yakalanmamış istisna";
        try {
            if (e) std::rethrow_exception(e);
        } catch (const std::exception& ex) {
            why = std::string("yakalanmamış istisna: ") + ex.what();
        } catch (...) {
            why += ": bilinmeyen tür";
        }
        Log(why + "\n");
        _exit(3);
    });
    HDESK hDefDesk = OpenDesktopW(L"Default", 0, FALSE, GENERIC_ALL);
    if (hDefDesk) {
        SetThreadDesktop(hDefDesk);
        CloseDesktop(hDefDesk);
    }
    SetProcessDPIAware();
    LoadPrefs();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g.en = LangIsEnglish(g_langChoice);
    }
    int argc = 0;
    if (LPWSTR* av = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        for (int i = 1; i < argc; ++i) {
            if (_wcsicmp(av[i], L"--synthetic") == 0) g_synthetic = true;
            if (i + 1 < argc && _wcsicmp(av[i], L"--codec") == 0) g_codec = _wtoi(av[++i]);
            if (i + 1 < argc && _wcsicmp(av[i], L"--autotitle") == 0) g_autotitle = S(av[++i]);
            if (i + 1 < argc && _wcsicmp(av[i], L"--autofit") == 0) {
                int w = 0, h = 0;
                if (swscanf_s(av[++i], L"%dx%d", &w, &h) == 2 && w > 0 && h > 0) {
                    g_autofitW = w;
                    g_autofitH = h;
                }
            }
            if (_wcsicmp(av[i], L"--autocast") == 0) g_autocast = true;
            // Yerel susturma varsayılan açık; A/B için `--nomutelocal` ile kapanır.
            if (_wcsicmp(av[i], L"--nomutelocal") == 0) g_muteLocal = false;
            if (_wcsicmp(av[i], L"--mutelocal") == 0) g_muteLocal = true;
            if (i + 1 < argc && _wcsicmp(av[i], L"--autostop") == 0) g_autoStopSecs = _wtoi(av[++i]);
            if (i + 1 < argc && _wcsicmp(av[i], L"--shot") == 0) g_shotPath = av[i + 1];
            if (i + 2 < argc && _wcsicmp(av[i], L"--shotnow") == 0) {
                g_shotNowPath = av[++i];
                g_shotNowMs = static_cast<UINT>(_wtoi(av[++i]));
            }
            if (_wcsicmp(av[i], L"--shotlive") == 0) g_shotLive = true;
            if (i + 1 < argc && _wcsicmp(av[i], L"--profile") == 0) {
                // Mac `--profile` karşılığı: 0 1080p60, 1 1080p30, 2 720p60 (ölçüm koşuları için).
                const int pr = _wtoi(av[++i]);
                std::lock_guard<std::mutex> lk(g_mu);
                if (pr >= 0 && pr <= 2) g.profile = pr;
            }
            if (_wcsicmp(av[i], L"--tvscreen") == 0) {
                std::lock_guard<std::mutex> lk(g_mu);
                g.tvDisplayMode = true;
            }
            if (i + 1 < argc && _wcsicmp(av[i], L"--theme") == 0) {
                std::wstring t = av[++i];
                if (t == L"light") g_theme = 1;
                else if (t == L"dark") g_theme = 2;
                else g_theme = 0;
            }
            if (i + 1 < argc && _wcsicmp(av[i], L"--lang") == 0) {
                std::wstring l = av[++i];
                std::lock_guard<std::mutex> lk(g_mu);
                g.en = (l == L"en");
            }
            if (_wcsicmp(av[i], L"--events") == 0) {
                std::lock_guard<std::mutex> lk(g_mu);
                g.showEvents = true;
            }
            if (_wcsicmp(av[i], L"--pinmodal") == 0) {
                g_pinOpen = true;
                g_pinText = "123456";
                g_focus = H_PIN_FIELD;
            }
            if (_wcsicmp(av[i], L"--hits") == 0) g_dumpHits = true;
        }
        LocalFree(av);
    }
    const bool shotMode = !g_shotPath.empty();
    Log(std::string("MODE=") + (shotMode ? "shot" : "ui") + " argc=" + std::to_string(argc) + "\n");
    SetLastError(0);
    const HANDLE one = CreateMutexW(nullptr, TRUE, L"Local\\PaneCastSenderSingle");
    if (!shotMode && GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxW(nullptr, L"Pane Cast zaten çalışıyor.", L"Pane Cast", MB_OK | MB_ICONINFORMATION);
        return 0;
    }
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(co)) Fail("CoInitializeEx", co);

    const std::string note = KeyStore::Prepare();
    const std::string id = KeyStore::DeviceId();
    RefreshPairedHosts();
    WORD lang = PRIMARYLANGID(GetUserDefaultUILanguage());
    (void)lang;

    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &g_d2d)) || !g_d2d)
        Fail("D2D1CreateFactory", E_FAIL);
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(&g_dw))) || !g_dw)
        Fail("DWriteCreateFactory", E_FAIL);
    auto mk = [&](const wchar_t* face, FLOAT size, DWRITE_FONT_WEIGHT weight, int mode) {
        IDWriteTextFormat* f = nullptr;
        if (FAILED(g_dw->CreateTextFormat(face, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                          DWRITE_FONT_STRETCH_NORMAL, size, L"", &f)))
            return static_cast<IDWriteTextFormat*>(nullptr);
        if (mode == 1) {                       // tek satır, üç nokta
            IDWriteInlineObject* el = nullptr;
            if (SUCCEEDED(g_dw->CreateEllipsisTrimmingSign(f, &el)) && el) {
                const DWRITE_TRIMMING tr {DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                f->SetTrimming(&tr, el);
                el->Release();
            }
        } else if (mode == 2) {                // iki satıra sar
            f->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            f->SetTrimming(nullptr, nullptr);
        }
        return f;
    };
    fTitle = mk(L"Segoe UI", 17.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, 0);
    fSb = mk(L"Segoe UI", 13.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, 1);
    fMed = mk(L"Segoe UI", 12.f, DWRITE_FONT_WEIGHT_MEDIUM, 1);
    fBody = mk(L"Segoe UI", 12.f, DWRITE_FONT_WEIGHT_NORMAL, 0);
    fSmall = mk(L"Segoe UI", 10.f, DWRITE_FONT_WEIGHT_NORMAL, 1);
    fTiny = mk(L"Segoe UI", 9.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, 1);
    fBig = mk(L"Segoe UI", 21.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, 1);
    fUnit = mk(L"Segoe UI", 11.f, DWRITE_FONT_WEIGHT_MEDIUM, 1);
    fMono = mk(L"Consolas", 10.5f, DWRITE_FONT_WEIGHT_NORMAL, 1);
    fWrap = mk(L"Segoe UI", 11.f, DWRITE_FONT_WEIGHT_NORMAL, 2);
    if (shotMode) {
        if (g_shotLive) {
            g.modemProbe = true;
            g_modem.SetEnabled(true);
            for (int i = 0; i < 60; ++i) {
                if (g_modem.snapshot().rounds >= 2) break;
                Sleep(200);
            }
        }
        const int rc = Shot();
        g_modem.SetEnabled(false);
        return rc;
    }

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    // İkon sınıf kaydında olmalı: yoksa başlık ve görev çubuğu jenerik simge gösteriyor
    // (ölçüldü 01.11.2026 — res/de PaneCast.ico derlenip bağlanıyordu ama hiç yüklenmiyordu).
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(IDI_PANECAST));
    wc.hIconSm = LoadIconW(inst, MAKEINTRESOURCEW(IDI_PANECAST));
    Log(std::string("ikon ") + (wc.hIcon ? "yüklendi" : "YÜKLENEMEDİ") + "\n");
    wc.lpszClassName = L"PaneCastSenderWindow";
    RegisterClassExW(&wc);
    // Kabartı payı: kWinW/kWinH İÇERİK alanı, pencere boyu değil (alt şerit kesilmesin).
    RECT frame {0, 0, kWinW, kWinH};
    AdjustWindowRect(&frame, WS_OVERLAPPEDWINDOW, FALSE);
    // Mac penceresinde alt başlık sürüm taşıyor ("Pane Cast – v0.2.11"); Win32'de başlığa yazılır.
    g_hwnd = CreateWindowW(wc.lpszClassName,
                           (std::wstring(L"Pane Cast – v") + W(kVersion)).c_str(),
                           WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                           frame.right - frame.left, frame.bottom - frame.top,
                           nullptr, nullptr, inst, nullptr);
    if (!g_hwnd) Fail("CreateWindowW", HRESULT_FROM_WIN32(GetLastError()));
    {   // Pencere görev çubuğunun altına taşmasın: çalışma alanına (rcWork) sığdır.
        MONITORINFO mi {sizeof(mi)};
        RECT wr {};
        if (GetWindowRect(g_hwnd, &wr) &&
            GetMonitorInfoW(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            const RECT& wa = mi.rcWork;
            const int w = std::min<int>(wr.right - wr.left, wa.right - wa.left);
            const int hgt = std::min<int>(wr.bottom - wr.top, wa.bottom - wa.top);
            const int x = std::max<int>(wa.left, std::min<int>(wr.left, wa.right - w));
            const int y = std::max<int>(wa.top, std::min<int>(wr.top, wa.bottom - hgt));
            SetWindowPos(g_hwnd, nullptr, x, y, w, hgt, SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }

    AddEvent(id.empty() ? "kimlik üretilemedi" : ("yayıncı: " + HostName() + " · v" + kVersion));
    if (!note.empty()) AddEvent("depo taşındı: " + note);
    {
        // Önceki koşum çöktüyse ya da öldürüldüyse kısık kalan uygulama düzeyleri (Windows bunu
        // uygulamanın ayarı olarak saklar) tek açılışta geri kurulur.
        std::string rerr;
        const int freed = AppAudioTap::RestoreLocal(0, &rerr);
        if (freed > 0)
            AddEvent("ses: önceki koşumdan kısık kalan " + std::to_string(freed) +
                         " uygulama sesi geri açıldı", 1);
        else if (freed < 0)
            AddEvent("ses: kısık oturum taraması yapılamadı: " + rerr, 1);
    }

    // Çökmüş bir oturumdan açık kalmış sanal monitör varsa bir kez kapatılır.
    g_vdispPresent = VirtualDisplay::DriverPresent();
    if (g_vdispPresent) g_vdisp.TurnOff(0);
    ShowWindow(g_hwnd, SW_SHOWDEFAULT);
    UpdateWindow(g_hwnd);
    StartListener();                       // Mac açılışta kendini duyurur
    // Modem yoklaması Mac'te varsayılan açık (kullanıcı isteği): burada da öyle.
    g.modemProbe = true;
    g_modem.SetEnabled(true);
    g_worker = std::thread(Worker);
    if (g_autocast) SetTimer(g_hwnd, kAutoTimer, 4000, nullptr);
    if (!g_shotNowPath.empty() && g_shotNowMs > 0) SetTimer(g_hwnd, kShotNowTimer, g_shotNowMs, nullptr);

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    Log("GetMessageW bitti: wParam=" + std::to_string(m.wParam) + "\n");
    if (g_closer.joinable()) g_closer.join();
    ReleaseForExit();
    delete g_srv;
    g_srv = nullptr;
    if (g_dev) { g_dev->Release(); g_dev = nullptr; }
    if (g_brush) g_brush->Release();
    for (auto& e : g_iconCache)
        if (e.second) e.second->Release();
    if (g_wic) g_wic->Release();
    if (g_rt) g_rt->Release();
    if (g_d2d) g_d2d->Release();
    if (g_dw) g_dw->Release();
    CoUninitialize();
    if (one) CloseHandle(one);
    return static_cast<int>(m.wParam);
}
