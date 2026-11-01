// PaneCast — Windows arayüzünü DIŞARDAN süren test aracı: gerçek fare olayı gönderir.
//
// Neden: bugüne kadeki uçtan uca ölçümler arayüzün kendi `--autocast` kancasıyla yapıldı;
// o kanak Başlat'ı kod içinden çağırıyor, kullanıcının tıkladığı yoldan geçmiyordu
// (kullanıcı itirazı: "sen arka kapıdan yapıyorsun, bu testleri anlamsız kılıyor").
// Bu araç istemci koordinatlarını arayüzün `--hits` dökümünden alır ve ya gerçek giriş
// (SendInput, varsayılan) ya da kuyruk mesajı (PostMessage, `--post`) ile tıklar.
//
// Kullanım: winClick <x> <y> [<x> <y> ...] [--post]
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <string>

namespace {

void ClickAt(HWND hwnd, int cx, int cy, bool usePost) {
    if (usePost) {
        const LPARAM lp = MAKELPARAM(static_cast<SHORT>(cx), static_cast<SHORT>(cy));
        PostMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, lp);
        Sleep(60);
        PostMessageW(hwnd, WM_LBUTTONUP, 0, lp);
        return;
    }
    POINT pt {cx, cy};
    ClientToScreen(hwnd, &pt);
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    const DWORD ax = static_cast<DWORD>((pt.x - vx) * 65535.0 / (vw - 1) + 0.5);
    const DWORD ay = static_cast<DWORD>((pt.y - vy) * 65535.0 / (vh - 1) + 0.5);
    INPUT in[3] = {};
    in[0].type = INPUT_MOUSE;
    in[0].mi.dx = static_cast<LONG>(ax);
    in[0].mi.dy = static_cast<LONG>(ay);
    in[0].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
    in[1] = in[0];
    in[1].mi.dwFlags |= MOUSEEVENTF_LEFTDOWN;
    in[2] = in[0];
    in[2].mi.dwFlags |= MOUSEEVENTF_LEFTUP;
    const UINT sent = SendInput(3, in, sizeof(INPUT));
    printf("GIRDI_CIKTI=%u hedef=%d,%d ekran=%d,%d\n", sent, cx, cy, pt.x, pt.y);
}

/// Arayüzün SONS ISABET dökümünden bir satır merkezi: tur=<kind> (nokta=<wantIndex> ve
/// ad=<titleSub> süzgeçleriyle). Döküm %TEMP%\PaneCast-ui.log'da ~2 sn'de bir tazelenir;
/// tıklamadan HEMEN önce okumak, kendi konsolumuzun listeyi kaydırmasını da etkisiz kılar.
bool RowCenter(int kind, const char* titleSub, int* cx, int* cy) {
    char path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, path)) return false;
    std::string log = std::string(path) + "PaneCast-ui.log";
    FILE* f = fopen(log.c_str(), "rb");
    if (!f) return false;
    std::string all;
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) all.append(buf, n);
    fclose(f);
    const std::string needle = "tur=" + std::to_string(kind) + " ";
    // Son bloğu baştan değil SONDAN arayıp başlık süzgeciyle gez: yalnız son satıra
    // bakmak, hedef listede son sırada değilse hiçbir şey bulamıyordu (ölçüldü).
    size_t limit = all.size();
    for (;;) {
        const size_t at = all.rfind(needle, limit);
        if (at == std::string::npos) return false;
        const std::string tail = all.substr(at, 600);
        int idx = -1, mx = 0, my = 0;
        const bool parsed =
            sscanf(tail.c_str(), "tur=%d nokta=%d merkez=%d,%d", &idx, &idx, &mx, &my) == 4;
        if (parsed && (!titleSub || !*titleSub || tail.find(titleSub) != std::string::npos)) {
            *cx = mx;
            *cy = my;
            return true;
        }
        if (at == 0) return false;
        limit = at - 1;
    }
}

}  // namespace

int main(int argc, char** argv) {
    // Kendi konsol penceresi EnumWindows listesine girip arayüzdeki satırları kaydırıyordu:
    // ölçümde "Chrome satırına tık" bir sonraki turda başka bir pencereye denk geliyordu
    // (ölçüldü: cmd.exe yayını). Tıklamadan önce konsoldan ayrış.
    FreeConsole();
    bool usePost = false;
    std::string titleSub;
    bool pickRow = false, pickStart = false, pickTv = false;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--post") == 0) usePost = true;
        if (strcmp(argv[i], "--row") == 0) pickRow = true;
        if (strcmp(argv[i], "--start") == 0) pickStart = true;
        if (strcmp(argv[i], "--tv") == 0) pickTv = true;
        if (i + 1 < argc && strcmp(argv[i], "--title") == 0) titleSub = argv[++i];
    }
    if (pickRow || pickStart || pickTv) {
        Sleep(900);                       // konsolun liste etkisi geçsin, döküm tazelensin
        HWND w = FindWindowW(L"PaneCastSenderWindow", nullptr);
        if (!w) { printf("TIK=0 pencere_bulunamadi\n"); return 1; }
        int cx = 0, cy = 0;
        if (pickTv && RowCenter(10, nullptr, &cx, &cy)) {
            SetForegroundWindow(w); Sleep(120); ClickAt(w, cx, cy, usePost);
            printf("TV_SATIR %d,%d\n", cx, cy); Sleep(500);
        }
        if (pickRow && RowCenter(9, titleSub.c_str(), &cx, &cy)) {
            SetForegroundWindow(w); Sleep(120); ClickAt(w, cx, cy, usePost);
            printf("PENCERE_SATIR %d,%d\n", cx, cy); Sleep(500);
        }
        if (pickStart && RowCenter(12, nullptr, &cx, &cy)) {
            SetForegroundWindow(w); Sleep(120); ClickAt(w, cx, cy, usePost);
            printf("BASLAT %d,%d\n", cx, cy);
        }
        printf("BITT=1\n");
        return 0;
    }
    for (int i = 1; i < argc; ++i)
        if (strcmp(argv[i], "--post") == 0) usePost = true;

    HWND hwnd = FindWindowW(L"PaneCastSenderWindow", nullptr);
    if (!hwnd) {
        printf("TIK=0 pencere_bulunamadi (PaneCastSenderWindow)\n");
        return 1;
    }
    printf("PENCERE=%lld%s\n", static_cast<long long>(reinterpret_cast<UINT_PTR>(hwnd)),
           usePost ? " yolla=post" : " yolla=giris");

    POINT old {};
    GetCursorPos(&old);
    for (int i = 1; i + 1 < argc; i += 2) {
        if (argv[i][0] == '-') continue;
        const int x = atoi(argv[i]);
        const int y = atoi(argv[i + 1]);
        if (x <= 0 || y <= 0) continue;
        SetForegroundWindow(hwnd);
        Sleep(120);
        ClickAt(hwnd, x, y, usePost);
        printf("TIK %d,%d\n", x, y);
        Sleep(500);                       // arayüz tıklamayı işlesin, liste otursun
    }
    SetCursorPos(old.x, old.y);           // kullanıcının imlecini eski yerine bırak
    Sleep(600);
    printf("BITT=1\n");
    return 0;
}
