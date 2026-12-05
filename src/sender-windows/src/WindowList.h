// PaneCast — Windows yayıncısı: yayınlanabilir pencere listesi.
//
// Mac'teki `WindowCapture.shareableWindows()` karşılığı. Filtre incelikli olduğu için
// tek yerde duruyor (arayüz ve `winCore list-windows` aynı kopyayı kullanır; iki kopya
// zamanla sapardı): görünür, araç çubuğu penceresi olmayan, DWM tarafından örtülmüş
// olmayan (UWP'nin gizli pencereleri) ve başlığı olan pencereler.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dwmapi.h>

#include <string>
#include <vector>

#include "Text.h"

namespace atvm {

struct WinItem {
    HWND hwnd = nullptr;
    std::string title;
    std::string process;
    /// Sahip süreç: pencere kapanınca HWND'den okunamaz, aynı uygulamanın başka penceresi bununla bulunur.
    DWORD pid = 0;
};

inline BOOL CALLBACK CollectWindowCb(HWND h, LPARAM lp) {
    auto* out = reinterpret_cast<std::vector<WinItem>*>(lp);
    if (!IsWindowVisible(h)) return TRUE;
    // Küçültülmüş pencere yayına verilmez: WGC onlar için kare üretmiyor (ölçüldü:
    // `arrived=0` ve DWM çerçevesi 1920x360 gibi bozuk ölçüler).
    if (IsIconic(h)) return TRUE;
    if (GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) return TRUE;
    // Kendi pencerelerimiz hem listede yer almaz hem de GetWindowTextW'ye hiç gitmez:
    // aynı süreçteki pencere için bu çağrı WM_GETTEXT'i arayüz iş parçacığına gönderip
    // bekliyor; arayüz bu iş parçacığını join ederken kapanış kilitleniyordu (ölçüldü).
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid == GetCurrentProcessId()) return TRUE;
    int cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
        cloaked != 0)
        return TRUE;
    WCHAR title[256] = {};
    if (GetWindowTextW(h, title, 256) < 1) return TRUE;
    std::string pname;
    HANDLE pr = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (pr) {
        WCHAR buf[MAX_PATH] = {};
        DWORD len = MAX_PATH;
        if (QueryFullProcessImageNameW(pr, 0, buf, &len)) pname = Narrow(buf);
        CloseHandle(pr);
    }
    out->push_back({h, Narrow(title), pname, pid});
    return TRUE;
}

/// Bu sürecin pencereleri dışarıda kalır: kullanıcı kendi uygulamasını yayın kaynağı olarak görmemeli.
inline std::vector<WinItem> ShareableWindows() {
    std::vector<WinItem> all;
    HDESK hDesk = OpenDesktopW(L"Default", 0, FALSE, DESKTOP_ENUMERATE | DESKTOP_READOBJECTS);
    if (hDesk) {
        EnumDesktopWindows(hDesk, &CollectWindowCb, reinterpret_cast<LPARAM>(&all));
        CloseDesktop(hDesk);
    } else {
        EnumWindows(&CollectWindowCb, reinterpret_cast<LPARAM>(&all));
    }
    return all;
}

}  // namespace atvm
