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

/// Klavye olayı: PIN alanına rakam yazmak ve Enter/Esc göndermek için. Ekran klavyesi
/// ya da WM_CHAR post etmek gerçek tuş akışı sayılmaz — ölçüm kullanıcının yaptığını yapmalı.
void TypeKeys(HWND hwnd, const char* text) {
    SetForegroundWindow(hwnd);
    Sleep(150);
    for (const char* q = text; *q; ++q) {
        const SHORT scan = VkKeyScanA(*q);
        WORD vk = 0;
        bool shift = false;
        if (*q == '\n') vk = VK_RETURN;
        else if (scan == -1) continue;
        else {
            vk = static_cast<WORD>(LOBYTE(scan));
            shift = (HIBYTE(scan) & 1) != 0;
        }
        INPUT in[4] = {};
        int n = 0;
        if (shift) {
            in[n].type = INPUT_KEYBOARD;
            in[n].ki.wVk = VK_SHIFT;
            ++n;
        }
        in[n].type = INPUT_KEYBOARD;
        in[n].ki.wVk = vk;
        INPUT up = in[n];
        up.ki.dwFlags = KEYEVENTF_KEYUP;
        ++n;
        in[n] = up;
        ++n;
        if (shift) {
            in[n] = up;
            in[n].ki.wVk = VK_SHIFT;
            in[n].ki.dwFlags = KEYEVENTF_KEYUP;
            ++n;
        }
        SendInput(static_cast<UINT>(n), in, sizeof(INPUT));
        Sleep(60);
    }
    // Kullanıcı kodu yazıp ENTER'a basıyor: ölçüm de aynı sırayı yapsın.
    INPUT enter[2] = {};
    enter[0].type = INPUT_KEYBOARD;
    enter[0].ki.wVk = VK_RETURN;
    enter[1] = enter[0];
    enter[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SetForegroundWindow(hwnd);
    SendInput(2, enter, sizeof(INPUT));
    printf("TUS=%s+ENTER\n", text);
}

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
    std::string titleSub, typeText;
    int dblX = 0, dblY = 0;
    bool pickRow = false, pickStart = false, pickTv = false, tvDbl = false;
    bool pickIp = false, pickAdd = false;
    int clickKind = -1;                      // --click <tur>: o türdeki ilk isabete tık
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--post") == 0) usePost = true;
        if (strcmp(argv[i], "--row") == 0) pickRow = true;
        if (strcmp(argv[i], "--start") == 0) pickStart = true;
        if (strcmp(argv[i], "--tv") == 0) pickTv = true;
        // Sabit koordinat vermek liste tazelenince satırı ıskalayabiliyor: --tvdbl satırı
        // tıklamadan HEMEN önce günlükteki son isabet karesinden bulur.
        if (strcmp(argv[i], "--tvdbl") == 0) tvDbl = true;
        if (strcmp(argv[i], "--ip") == 0) pickIp = true;
        if (strcmp(argv[i], "--add") == 0) pickAdd = true;
        if (i + 1 < argc && strcmp(argv[i], "--click") == 0) clickKind = atoi(argv[++i]);
        if (i + 2 < argc && strcmp(argv[i], "--dbl") == 0) {
            dblX = atoi(argv[i + 1]);
            dblY = atoi(argv[i + 2]);
            i += 2;
        }
        if (i + 1 < argc && strcmp(argv[i], "--type") == 0) typeText = argv[++i];
        if (i + 1 < argc && strcmp(argv[i], "--title") == 0) titleSub = argv[++i];
    }
    if (pickRow || pickStart || pickTv || tvDbl || pickIp || pickAdd || clickKind >= 0 ||
        dblX > 0 || !typeText.empty()) {
        Sleep(900);                       // konsolun liste etkisi geçsin, döküm tazelensin
        HWND w = FindWindowW(L"PaneCastSenderWindow", nullptr);
        if (!w) { printf("TIK=0 pencere_bulunamadi\n"); return 1; }
        int cx = 0, cy = 0;
        // Sıra önemli: kendi pencerelerimiz listeyi kaydırıyor. Önce kaynak satırı
        // seçilir, sonra TV satırı (o tarafta liste yerleşmiş olur), en son Başlat.
        if (pickRow && RowCenter(9, titleSub.c_str(), &cx, &cy)) {
            SetForegroundWindow(w); Sleep(120); ClickAt(w, cx, cy, usePost);
            printf("PENCERE_SATIR %d,%d\n", cx, cy); Sleep(600);
        }
        if (pickTv && RowCenter(10, nullptr, &cx, &cy)) {
            SetForegroundWindow(w); Sleep(120); ClickAt(w, cx, cy, usePost);
            printf("TV_SATIR %d,%d\n", cx, cy); Sleep(600);
        }
        if (pickStart && RowCenter(12, nullptr, &cx, &cy)) {
            SetForegroundWindow(w); Sleep(120); ClickAt(w, cx, cy, usePost);
            printf("BASLAT %d,%d\n", cx, cy);
        }
        if (clickKind >= 0 && RowCenter(clickKind, nullptr, &cx, &cy)) {
            SetForegroundWindow(w); Sleep(120); ClickAt(w, cx, cy, usePost);
            printf("TUR%d_TIK %d,%d\n", clickKind, cx, cy); Sleep(400);
        }
        if (pickIp && RowCenter(6, nullptr, &cx, &cy)) {
            SetForegroundWindow(w); Sleep(120); ClickAt(w, cx, cy, usePost);
            printf("ADRES_ALANI %d,%d\n", cx, cy); Sleep(400);
        }
        if (pickAdd && RowCenter(8, nullptr, &cx, &cy)) {
            SetForegroundWindow(w); Sleep(120); ClickAt(w, cx, cy, usePost);
            printf("EKLE %d,%d\n", cx, cy); Sleep(400);
        }
        if (tvDbl && dblX == 0) {
            int tx = 0, ty = 0;
            if (RowCenter(10, nullptr, &tx, &ty)) { dblX = tx; dblY = ty; }
            else printf("TVDBL=satir_yok\n");
        }
        if (dblX > 0 && dblY > 0) {
            SetForegroundWindow(w);
            Sleep(120);
            ClickAt(w, dblX, dblY, usePost);
            Sleep(150);                       // arayüzün çift tık penceresi 450 ms
            ClickAt(w, dblX, dblY, usePost);
            printf("CIFtTIK %d,%d\n", dblX, dblY);
        }
        if (!typeText.empty()) {
            Sleep(600);                       // diyalog ağ turundan sonra açılıyor
            TypeKeys(w, typeText.c_str());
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
