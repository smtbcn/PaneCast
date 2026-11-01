// PaneCast — Windows yayıncısı: arayüz penceresi (Mac Dashboard'ın Win32 karşılığı).
//
// Bu sürümde çalışan: TV listesi (UDP 7611 yoklama), pencere listesi ve seçimi, TCP 7610
// dinleyici + `_atvm-sender._tcp` kaydı, canlı olay günlüğü, TR/EN, tek örnek kilidi.
// Çalışmayan (gizlenmiyor): resume olayı TV'ye nedenli reddediliyor — kodlayıcının async
// olay yolu henüz ölçülemedi (görev #14), bu yüzden yayını bağlı göstermek yalan olurdu.
//
// Çizim: kendi ince Direct2D + DirectWrite katmanımız (üçüncü taraf framework yok, ADR-001).
// Renkler Mac'in koyu temasının çözülmüş karşılığı: kart = zemine %7 beyaz, ayıraç = ayraç.
#include "../src/SenderServer.h"   // winsock2 → windows sırası bu başlıkla korunuyor
#include "../src/Discover.h"
#include "../src/Host.h"
#include "../src/KeyStore.h"
#include "../src/MirrorSession.h"
#include "../src/Capture.h"
#include "../src/Presence.h"
#include "../src/Text.h"
#include "../src/WindowList.h"

#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <d2d1.h>
#include <dwrite.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "ole32.lib")

// Sürüm build-win.ps1'in eklediği /DPANCAST_VERSION'dan gelir; tek kaynak kökteki VERSION.
#ifndef PANCAST_VERSION
#define PANCAST_VERSION 0.0.0-dev
#endif
#define PC_STRINGIFY2(x) #x
#define PC_STRINGIFY(x) PC_STRINGIFY2(x)
constexpr const char* kVersion = PC_STRINGIFY(PANCAST_VERSION);

using namespace atvm;

namespace {

constexpr float kMargin = 24.0f;
constexpr int kWinW = 1120;
constexpr int kWinH = 760;
constexpr UINT kRefresh = WM_APP + 1;

ID2D1Factory* g_d2d = nullptr;
ID2D1RenderTarget* g_rt = nullptr;
ID2D1HwndRenderTarget* g_hwndRt = nullptr;   // yalnız yeniden boyutlandırma için
IDWriteFactory* g_dw = nullptr;
ID2D1SolidColorBrush* g_brush = nullptr;
IDWriteTextFormat* fTitle = nullptr;
IDWriteTextFormat* fHead = nullptr;
IDWriteTextFormat* fBody = nullptr;
IDWriteTextFormat* fSmall = nullptr;
IDWriteTextFormat* fRow = nullptr;      // tek satır, taşarsa üç nokta
IDWriteTextFormat* fMono = nullptr;

namespace t {
const D2D1_COLOR_F page { 0x11 / 255.f, 0x13 / 255.f, 0x17 / 255.f, 1.f };
const D2D1_COLOR_F card { 0x1E / 255.f, 0x21 / 255.f, 0x28 / 255.f, 1.f };
const D2D1_COLOR_F stroke { 0x3A / 255.f, 0x3F / 255.f, 0x4A / 255.f, 1.f };
const D2D1_COLOR_F text { 0xF2 / 255.f, 0xF3 / 255.f, 0xF5 / 255.f, 1.f };
const D2D1_COLOR_F dim { 0x9A / 255.f, 0xA1 / 255.f, 0xAC / 255.f, 1.f };
const D2D1_COLOR_F ok { 0x34 / 255.f, 0xC7 / 255.f, 0x57 / 255.f, 1.f };
const D2D1_COLOR_F warn { 0xFF / 255.f, 0x9F / 255.f, 0x0A / 255.f, 1.f };
const D2D1_COLOR_F bad { 0xFF / 255.f, 0x45 / 255.f, 0x3A / 255.f, 1.f };
const D2D1_COLOR_F sel { 0x0A / 255.f, 0x84 / 255.f, 0xFF / 255.f, 0.22f };
}  // namespace t

struct UiState {
    std::vector<TvReply> tvs;
    std::vector<WinItem> wins;
    std::vector<std::string> events;
    int selWin = -1;
    int selTv = -1;
    bool listening = false;
    bool advertised = false;
    bool casting = false;
    std::string castInfo;
    bool en = false;
    std::string lastError;
};

UiState g;
std::mutex g_mu;
HWND g_hwnd = nullptr;
std::atomic<bool> g_quit { false };
std::thread g_worker;
SenderServer* g_srv = nullptr;
MirrorSession g_mirror;
ID3D11Device* g_dev = nullptr;
/// `--synthetic`: pencere listesi olmayan bir oturumda (SSH = Session 0) yayın hattını
/// pencere olmadan sınamak için; kullanıcı akışında pencere seçilir.
bool g_synthetic = false;

// Boyama geçirdinde doldurulan tıklanabilir bölgeler: yerleşim hesabı bir kez yazılır,
// vuruş denetimi aynı dikdörtgenleri kullanır (iki kopya sapmasın).
enum HitKind { HIT_LANG, HIT_START, HIT_STOP, HIT_WINDOW, HIT_TV };
struct Hit {
    D2D1_RECT_F r;
    HitKind kind;
    int index;
};
std::vector<Hit> g_hits;

std::wstring W(const std::string& s);
void Log(const std::string& line);

void AddEvent(const std::string& s) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g.events.push_back(s);
        if (g.events.size() > 60) g.events.erase(g.events.begin(), g.events.begin() + 20);
    }
    if (g_hwnd) PostMessageW(g_hwnd, kRefresh, 0, 0);
}

/// Başlatma hatası: %TEMP%\PaneCast-ui.log + kutu. SSH'tan (Session 0) koşarken ekran
/// görünmediği için tek kalıcı tanık bu dosya; masaüstünde kullanıcı kutuyu görür.
[[noreturn]] void Fail(const std::string& where, HRESULT hr) {
    char line[256];
    snprintf(line, sizeof(line), "%s hr=0x%08X\n", where.c_str(), static_cast<unsigned>(hr));
    Log(line);
    // Kutu yalnız görünebilir oturumda: Session 0'da (SSH) kimse kapatamaz, ölçümü kilitler
    // (ölçüldü: iki test de görünmez modalyla takılı kald).
    DWORD sid = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sid);
    if (sid != 0)
        MessageBoxW(nullptr, (L"Pane Cast başlatılamadı:\n" + W(line)).c_str(), L"Pane Cast",
                    MB_OK | MB_ICONERROR);
    ExitProcess(1);
}

/// Satırı %TEMP%\PaneCast-ui.log'e ekler: SSH'tan koşarken tek kalıcı tanık.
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

void SetBrush(const D2D1_COLOR_F& c) {
    if (!g_brush) g_rt->CreateSolidColorBrush(c, &g_brush);
    if (g_brush) g_brush->SetColor(c);
}

std::wstring W(const std::string& s) { return Wide(s); }

void Line(const std::wstring& s, const D2D1_RECT_F& r, IDWriteTextFormat* fmt,
          const D2D1_COLOR_F& c) {
    if (s.empty() || !fmt) return;
    SetBrush(c);
    g_rt->DrawText(s.c_str(), static_cast<UINT32>(s.size()), fmt, &r, g_brush,
                   D2D1_DRAW_TEXT_OPTIONS_CLIP, DWRITE_MEASURING_MODE_NATURAL);
}

void Line(const wchar_t* s, const D2D1_RECT_F& r, IDWriteTextFormat* fmt,
          const D2D1_COLOR_F& c) {
    Line(std::wstring(s), r, fmt, c);
}

// d2d1.h'nin C++ söz dizimi (geçerli referans) bir yardım yazımıdır: gerçek COM üyeleri
// işaretçi ister ve adlar Rectangle ile biter (ölçüldü: C2039 'FillRoundedRect' üyesi değil;
// d2d1.h:2543/2550).
void FillRR(const D2D1_RECT_F& r, float rad) {
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, rad, rad);
    g_rt->FillRoundedRectangle(&rr, g_brush);
}

void StrokeRR(const D2D1_RECT_F& r, float rad) {
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, rad, rad);
    g_rt->DrawRoundedRectangle(&rr, g_brush, 1.f);
}

void FillCard(const D2D1_RECT_F& r, bool stroke) {
    SetBrush(t::card);
    FillRR(r, 10.f);
    if (stroke) {
        SetBrush(t::stroke);
        StrokeRR(r, 10.f);
    }
}

/// Kart: zemin + ayıraç + başlık; iç alan başlık satırı düşülerek döner.
D2D1_RECT_F Card(const wchar_t* title, const D2D1_RECT_F& r) {
    FillCard(r, true);
    Line(title, D2D1_RECT_F { r.left + 14, r.top + 10, r.right - 14, r.top + 34 }, fHead, t::dim);
    return { r.left + 14, r.top + 42, r.right - 14, r.bottom - 12 };
}

void Selection(const D2D1_RECT_F& r) {
    SetBrush(t::sel);
    FillRR(r, 6.f);
}

void Button(const wchar_t* label, const D2D1_RECT_F& r, HitKind kind, const D2D1_COLOR_F& fill,
            bool enabled) {
    const D2D1_COLOR_F fc = enabled
                                ? fill
                                : D2D1_COLOR_F { fill.r * 0.45f, fill.g * 0.45f, fill.b * 0.45f,
                                                 0.8f };
    SetBrush(fc);
    FillRR(r, 7.f);
    D2D1_RECT_F txt = r;
    txt.left += 10;
    txt.right -= 10;
    txt.top += 6;
    Line(label, txt, fBody, enabled ? t::text : t::dim);
    g_hits.push_back({r, kind, 0});
}

void Chip(const wchar_t* name, const std::wstring& value, bool good, const D2D1_RECT_F& r) {
    SetBrush(t::page);
    FillRR(r, 5.f);
    const float mid = r.left + (r.right - r.left) * 0.42f;
    Line(name, D2D1_RECT_F { r.left + 8, r.top + 3, mid - 4, r.bottom - 2 }, fSmall, t::dim);
    Line(value, D2D1_RECT_F { mid, r.top + 3, r.right - 8, r.bottom - 2 }, fSmall,
         good ? t::ok : t::warn);
}

/// Süreç yolundan yalnız ad (.exe düşük): satırda alan dar, tam yol gürültü.
std::wstring ProcessName(const std::string& path) {
    const size_t slash = path.find_last_of("\\/");
    std::string name = (slash == std::string::npos) ? path : path.substr(slash + 1);
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".exe") == 0)
        name.erase(name.size() - 4);
    return W(name);
}

void Paint(float wd, float hd) {
    if (wd < 640 || hd < 520) return;

    UiState snap;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        snap = g;
    }
    const bool en = snap.en;

    g_rt->BeginDraw();
    g_rt->Clear(t::page);
    g_hits.clear();

    // ---------- başlık ----------
    Line(L"Pane Cast", D2D1_RECT_F { kMargin, 12, kMargin + 170, 48 }, fTitle, t::text);
    Line(W(kVersion), D2D1_RECT_F { kMargin + 156, 26, kMargin + 260, 48 }, fSmall, t::dim);
    Line(en ? (std::wstring(L"Windows sender  ·  ") + W(HostName()))
            : (std::wstring(L"Windows yayıncısı  ·  ") + W(HostName())),
         D2D1_RECT_F { kMargin, 50, wd - kMargin - 170, 68 }, fSmall, t::dim);
    Button(en ? L"Türkçe" : L"English", D2D1_RECT_F { wd - kMargin - 132, 16, wd - kMargin, 46 },
           HIT_LANG, t::card, true);

    const float col2 = kMargin + (wd - 2 * kMargin) * 0.47f;
    const float top = 78.f;

    // ---------- yayın kaynağı ----------
    const D2D1_RECT_F srcArea = Card(
        en ? L"Capture source" : L"Yayın kaynağı",
        D2D1_RECT_F { kMargin, top, col2 - 12, hd - 176 });
    if (snap.wins.empty()) {
        Line(en ? L"No window found" : L"Pencere bulunamadı",
             D2D1_RECT_F { srcArea.left, srcArea.top, srcArea.right, srcArea.top + 24 }, fBody,
             t::dim);
    }
    float y = srcArea.top;
    for (size_t i = 0; i < snap.wins.size() && y + 34 < srcArea.bottom; ++i, y += 34) {
        const D2D1_RECT_F row { srcArea.left, y, srcArea.right, y + 30 };
        if (static_cast<int>(i) == snap.selWin) Selection(row);
        Line(W(snap.wins[i].title),
             D2D1_RECT_F { row.left + 10, row.top + 4, row.right - 128, row.bottom }, fRow,
             t::text);
        Line(ProcessName(snap.wins[i].process),
             D2D1_RECT_F { row.right - 122, row.top + 7, row.right - 6, row.bottom }, fSmall,
             t::dim);
        g_hits.push_back({row, HIT_WINDOW, static_cast<int>(i)});
    }

    // ---------- TV'ler ----------
    const D2D1_RECT_F tvArea = Card(en ? L"Televisions" : L"TV'ler",
                                    D2D1_RECT_F { col2, top, wd - kMargin, top + 216 });
    if (snap.tvs.empty()) {
        Line(en ? L"Looking for TVs on the network..." : L"Ağda TV aranıyor...",
             D2D1_RECT_F { tvArea.left, tvArea.top, tvArea.right, tvArea.top + 24 }, fBody, t::dim);
    }
    y = tvArea.top;
    for (size_t i = 0; i < snap.tvs.size() && y + 34 < tvArea.bottom; ++i, y += 34) {
        const D2D1_RECT_F row { tvArea.left, y, tvArea.right, y + 30 };
        if (static_cast<int>(i) == snap.selTv) Selection(row);
        Line(W(snap.tvs[i].name), D2D1_RECT_F { row.left + 10, row.top + 4, row.right - 210,
                                                row.bottom }, fRow, t::text);
        Line(W(snap.tvs[i].host), D2D1_RECT_F { row.right - 204, row.top + 7, row.right - 112,
                                                row.bottom }, fSmall, t::dim);
        Line(snap.tvs[i].paired ? (en ? L"paired" : L"eşleşmiş")
                                : (en ? L"not paired" : L"eşleşmemiş"),
             D2D1_RECT_F { row.right - 106, row.top + 7, row.right - 4, row.bottom }, fSmall,
             snap.tvs[i].paired ? t::ok : t::warn);
        g_hits.push_back({row, HIT_TV, static_cast<int>(i)});
    }

    // ---------- durum ----------
    const float stTop = top + 228;
    const D2D1_RECT_F stArea = Card(en ? L"Status" : L"Durum",
                                    D2D1_RECT_F { col2, stTop, wd - kMargin, stTop + 206 });
    const float half = (stArea.right - stArea.left) * 0.5f;
    const std::string inst = "ATVM-" + HostName();
    Chip(en ? L"Listener" : L"Dinleyici", snap.listening ? L"7610 · açık" : L"kapalı",
         snap.listening, { stArea.left, stArea.top, stArea.left + half - 4, stArea.top + 24 });
    Chip(en ? L"Broadcast" : L"Yayın kaydı", snap.advertised ? W(inst) : L"yok",
         snap.advertised, { stArea.left + half + 4, stArea.top, stArea.right, stArea.top + 24 });
    Chip(en ? L"TV count" : L"TV sayısı", std::to_wstring(snap.tvs.size()), !snap.tvs.empty(),
         { stArea.left, stArea.top + 28, stArea.left + half - 4, stArea.top + 52 });
    const std::string srcName = (snap.selWin >= 0 && snap.selWin < static_cast<int>(snap.wins.size()))
                                    ? snap.wins[snap.selWin].title
                                    : std::string(en ? "none selected" : "seçilmedi");
    Chip(en ? L"Source" : L"Kaynak", W(srcName), snap.selWin >= 0,
         { stArea.left + half + 4, stArea.top + 28, stArea.right, stArea.top + 52 });
    Chip(en ? L"Casting" : L"Yayın", snap.casting ? W(snap.castInfo) : L"kapalı", snap.casting,
         { stArea.left, stArea.top + 56, stArea.left + half - 4, stArea.top + 80 });
    Chip(en ? L"Frames" : L"Kare", std::to_wstring(g_mirror.encodedFrames()),
         snap.casting && g_mirror.encodedFrames() > 0,
         { stArea.left + half + 4, stArea.top + 56, stArea.right, stArea.top + 80 });

    Button(en ? L"Start listener" : L"Dinleyiciyi başlat",
           D2D1_RECT_F { stArea.left, stArea.bottom - 44, stArea.left + 164,
                         stArea.bottom - 12 }, HIT_START, t::ok, !snap.listening);
    Button(en ? L"Stop" : L"Durdur",
           D2D1_RECT_F { stArea.left + 172, stArea.bottom - 44, stArea.left + 268,
                         stArea.bottom - 12 }, HIT_STOP, t::bad, snap.listening);
    if (!snap.lastError.empty())
        Line(W("hata: " + snap.lastError),
             D2D1_RECT_F { stArea.left, stArea.bottom - 70, stArea.right, stArea.bottom - 50 },
             fSmall, t::bad);

    // ---------- olaylar ----------
    const D2D1_RECT_F evArea = Card(en ? L"Events" : L"Olaylar",
                                    D2D1_RECT_F { kMargin, hd - 164, wd - kMargin, hd - kMargin });
    float ey = evArea.top;
    const size_t first = snap.events.size() > 4 ? snap.events.size() - 4 : 0;
    for (size_t i = first; i < snap.events.size() && ey + 22 < evArea.bottom; ++i, ey += 21)
        Line(W(snap.events[i]), D2D1_RECT_F { evArea.left, ey, evArea.right, ey + 20 }, fMono,
             t::dim);

    g_rt->EndDraw();
}

std::wstring g_shotPath;   // boş değilse: pencere açmadan bellekte çiz ve BMP yaz

/// `--shot <dosya>`: arayüzü bellekte çizip BMP yazıyor. Session 0'da (SSH'tan başlatma)
/// pencere kullanıcının ekranında görünmediği için görsel doğrulamayı kendi kendime
/// yapabilmemin tek yolu; PNG'ye Mac'te çevrilip bakılıyor.
int Shot() {
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = kWinW;
    bi.bmiHeader.biHeight = -kWinH;          // üstten alta satır sırası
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
    const RECT rc { 0, 0, kWinW, kWinH };
    hr = dcRt->BindDC(dc, &rc);
    if (FAILED(hr)) Fail("BindDC", hr);
    g_rt = dcRt;
    Paint(static_cast<float>(kWinW), static_cast<float>(kWinH));

    BITMAPFILEHEADER fh = {};
    fh.bfType = 0x4D42;                                   // "BM"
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

    dcRt->Release();
    if (g_brush) g_brush->Release();
    g_brush = nullptr;
    g_rt = nullptr;
    DeleteObject(bmp);
    DeleteDC(dc);
    ReleaseDC(nullptr, screen);
    return 0;
}

void Worker() {
    const std::string host = HostName();
    const std::string id = KeyStore::DeviceId();
    while (!g_quit.load()) {
        std::vector<TvReply> tvs = QueryPresence(host, id, 1.2);
        std::vector<WinItem> wins = ShareableWindows(g_hwnd);
        {
            std::lock_guard<std::mutex> lk(g_mu);
            const bool sameCount = g.wins.size() == wins.size();
            g.tvs = std::move(tvs);
            g.wins = std::move(wins);
            if (g.selWin >= static_cast<int>(g.wins.size()) || !sameCount) g.selWin = -1;
            if (g.selTv >= static_cast<int>(g.tvs.size())) g.selTv = -1;
        }
        if (g_hwnd) PostMessageW(g_hwnd, kRefresh, 0, 0);
        for (int i = 0; i < 15 && !g_quit.load(); ++i) Sleep(200);
    }
}

void StartListener() {
    if (!g_srv) {
        g_srv = new SenderServer();
        g_srv->onLog = [](const std::string& s) { AddEvent(s); };
        g_srv->onResume = [](const std::shared_ptr<TvSession>& s) {
            HWND target = nullptr;
            std::string title;
            {
                std::lock_guard<std::mutex> lk(g_mu);
                if (g.selWin >= 0 && g.selWin < static_cast<int>(g.wins.size())) {
                    target = g.wins[g.selWin].hwnd;
                    title = g.wins[g.selWin].title;
                }
            }
            if (!target && !g_synthetic) {
                AddEvent("yayın reddedildi: önce bir pencere seç");
                s->Reject("cap_error: pencere seçilmedi");
                return;
            }
            if (!g_dev) g_dev = OpenVideoDevice([](const std::string& m) { AddEvent(m); });
            if (!g_dev) {
                s->Reject("cap_error: D3D11 aygıtı yok");
                return;
            }
            AddEvent("yayın istendi: " + s->name() + " → " + title);
            MirrorSettings m;
            m.hwnd = target;
            m.synthetic = g_synthetic;
            m.mediaHost = s->mediaHost();
            m.mediaPort = s->mediaPort();
            m.fps = 60;
            m.bitrate = 12000000;
            m.onLog = [](const std::string& x) { AddEvent(x); };
            std::string err;
            if (!g_mirror.Start(g_dev, m, &err)) {
                AddEvent("yayın hattı açılamadı: " + err);
                s->Reject("cap_error: " + err);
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
            si.audioPayloadType = -1;          // ses yolu henüz Windows'ta yok (ADR-007 izi)
            const bool ok = s->AnnounceStart(si);
            const std::string info = std::to_string(si.width) + "x" + std::to_string(si.height) +
                                     " · " + std::to_string(m.fps) + " fps · " +
                                     g_mirror.codecName();
            {
                std::lock_guard<std::mutex> lk(g_mu);
                g.casting = ok;
                g.castInfo = info;
            }
            AddEvent(ok ? ("yayın açık: " + info) : "TV yayını onaylamadı ya da süre doldu");
            if (!ok) g_mirror.Stop();
            if (g_hwnd) PostMessageW(g_hwnd, kRefresh, 0, 0);
        };
        g_srv->onIdrRequest = [](const std::string& h) {
            AddEvent("IDR isteği: " + h);
            g_mirror.RequestKeyframe();
        };
        g_srv->onTvStop = [](const std::string& h) {
            AddEvent("TV yayını durdurdu: " + h);
            g_mirror.Stop();
            std::lock_guard<std::mutex> lk(g_mu);
            g.casting = false;
        };
    }
    const bool ok = g_srv->Start(7610, true);
    std::lock_guard<std::mutex> lk(g_mu);
    g.listening = g_srv->listening();
    g.advertised = g_srv->advertised();
    g.lastError = ok ? std::string() : g_srv->lastError();
}

void StopListener() {
    g_mirror.Stop();       // kaynak bırakma sırası: yayın hattı dinleyiciden önce
    if (g_srv) g_srv->Stop();
    std::lock_guard<std::mutex> lk(g_mu);
    g.listening = false;
    g.advertised = false;
    g.casting = false;
}

void OnClick(LPARAM lp) {
    const float x = static_cast<float>(GET_X_LPARAM(lp));
    const float yy = static_cast<float>(GET_Y_LPARAM(lp));
    for (const Hit& h : g_hits) {
        if (x < h.r.left || x > h.r.right || yy < h.r.top || yy > h.r.bottom) continue;
        switch (h.kind) {
            case HIT_LANG: {
                std::lock_guard<std::mutex> lk(g_mu);
                g.en = !g.en;
                break;
            }
            case HIT_WINDOW: {
                std::lock_guard<std::mutex> lk(g_mu);
                g.selWin = (g.selWin == h.index) ? -1 : h.index;
                break;
            }
            case HIT_TV: {
                std::lock_guard<std::mutex> lk(g_mu);
                g.selTv = (g.selTv == h.index) ? -1 : h.index;
                break;
            }
            case HIT_START: StartListener(); break;
            case HIT_STOP: StopListener(); break;
        }
        InvalidateRect(g_hwnd, nullptr, FALSE);
        return;
    }
}

/// Hedef: önce donanım/varsayılan. Session 0'da (SSH'tan başlatma) GPU hedefi kurulmuyor
/// — ölçüldü: 0x887A0022 — ve GPU'suz oturumlarda da düşebilir; yazılımsal hedefe düş.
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
        case kRefresh:
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        case WM_LBUTTONDOWN:
            OnClick(lp);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_CLOSE:
            g_quit.store(true);
            if (g_worker.joinable()) g_worker.join();
            StopListener();
            DestroyWindow(h);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
    SetProcessDPIAware();
    int argc = 0;
    if (LPWSTR* av = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        for (int i = 1; i < argc; ++i) {
            if (_wcsicmp(av[i], L"--synthetic") == 0) g_synthetic = true;
            if (i + 1 < argc && _wcsicmp(av[i], L"--shot") == 0) g_shotPath = av[i + 1];
        }
        LocalFree(av);
    }
    const bool shotMode = !g_shotPath.empty();
    Log(std::string("MODE=") + (shotMode ? "shot" : "ui") + " argc=" + std::to_string(argc) +
        " hedef=" + (shotMode ? Narrow(g_shotPath) : std::string("-")) + "\n");
    const HANDLE one = CreateMutexW(nullptr, TRUE, L"Local\\PaneCastSenderSingle");
    if (!shotMode && GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxW(nullptr, L"Pane Cast zaten çalışıyor.", L"Pane Cast", MB_OK | MB_ICONINFORMATION);
        return 0;
    }
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(co)) Fail("CoInitializeEx", co);

    const std::string note = KeyStore::Prepare();
    const std::string id = KeyStore::DeviceId();

    const HRESULT f1 = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &g_d2d);
    if (FAILED(f1) || !g_d2d) Fail("D2D1CreateFactory", f1);
    const HRESULT f2 = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                           reinterpret_cast<IUnknown**>(&g_dw));
    if (FAILED(f2) || !g_dw) Fail("DWriteCreateFactory", f2);
    auto mk = [&](const wchar_t* face, FLOAT size, DWRITE_FONT_WEIGHT weight, bool ellipsis) {
        IDWriteTextFormat* f = nullptr;
        if (FAILED(g_dw->CreateTextFormat(face, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                          DWRITE_FONT_STRETCH_NORMAL, size, L"", &f)))
            return static_cast<IDWriteTextFormat*>(nullptr);
        if (ellipsis) {
            IDWriteInlineObject* el = nullptr;
            if (SUCCEEDED(g_dw->CreateEllipsisTrimmingSign(f, &el)) && el) {
                const DWRITE_TRIMMING tr { DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
                f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                f->SetTrimming(&tr, el);
                el->Release();
            }
        }
        return f;
    };
    fTitle = mk(L"Segoe UI", 24.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, false);
    fHead = mk(L"Segoe UI", 13.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, false);
    fBody = mk(L"Segoe UI", 15.f, DWRITE_FONT_WEIGHT_NORMAL, false);
    fSmall = mk(L"Segoe UI", 12.f, DWRITE_FONT_WEIGHT_NORMAL, true);
    fRow = mk(L"Segoe UI", 14.f, DWRITE_FONT_WEIGHT_NORMAL, true);
    fMono = mk(L"Consolas", 12.f, DWRITE_FONT_WEIGHT_NORMAL, true);
    if (!g_shotPath.empty()) return Shot();

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"PaneCastSenderWindow";
    RegisterClassExW(&wc);
    g_hwnd = CreateWindowW(wc.lpszClassName,
                           (std::wstring(L"Pane Cast  ·  ") + W(kVersion)).c_str(),
                           WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, kWinW, kWinH,
                           nullptr, nullptr, inst, nullptr);
    if (!g_hwnd) Fail("CreateWindowW", HRESULT_FROM_WIN32(GetLastError()));

    AddEvent(id.empty() ? "kimlik üretilemedi" : ("yayıncı kimliği hazır (" + std::to_string(id.size()) + " karakter)"));
    if (!note.empty()) AddEvent("depo taşındı: " + note);
    AddEvent("ağda TV aranıyor — dinleyici için Başlat'a bas");

    ShowWindow(g_hwnd, SW_SHOWDEFAULT);
    UpdateWindow(g_hwnd);
    // Mac yayıncısı da açılışta kendini duyurur (NetService.publish): dinleyici + mDNS
    // kullanıcı tıklamasına bırakılmaz; düğme yalnız duraklat/başlat denetimidir.
    StartListener();
    g_worker = std::thread(Worker);

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    g_quit.store(true);
    if (g_worker.joinable()) g_worker.join();
    StopListener();
    delete g_srv;
    g_srv = nullptr;
    if (g_dev) { g_dev->Release(); g_dev = nullptr; }
    if (g_brush) g_brush->Release();
    if (g_rt) g_rt->Release();
    if (g_d2d) g_d2d->Release();
    if (g_dw) g_dw->Release();
    CoUninitialize();
    if (one) CloseHandle(one);
    return static_cast<int>(m.wParam);
}
