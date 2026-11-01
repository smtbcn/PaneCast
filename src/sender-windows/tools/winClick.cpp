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

}  // namespace

int main(int argc, char** argv) {
    bool usePost = false;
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
