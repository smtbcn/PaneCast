// PaneCast — Windows yayıncısı: "TV ekranı" sanal monitörü (bkz. VirtualDisplay.h).
#include "VirtualDisplay.h"

#include <cfgmgr32.h>
#include <winioctl.h>

#include <initguid.h>
#include "../driver/PaneCastDisplayIoctl.h"

#include <set>
#include <vector>

#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "user32.lib")

namespace atvm {

namespace {

constexpr DWORD kPollMs = 50;

std::wstring InterfacePath()
{
    ULONG len = 0;
    GUID guid = GUID_DEVINTERFACE_PANECAST_DISPLAY;
    if (CM_Get_Device_Interface_List_SizeW(&len, &guid, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS ||
        len <= 1)
        return {};
    std::vector<wchar_t> list(len);
    if (CM_Get_Device_Interface_ListW(&guid, nullptr, list.data(), len, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) !=
        CR_SUCCESS)
        return {};
    return std::wstring(list.data());  // çok-dizinin ilk öğesi; tek aygıt var
}

struct Target {
    std::wstring gdiName;
    bool cloned = false;
};

// Sürücünün bildirdiği DISPLAYCONFIG hedefinin kaynak adı (\\.\DISPLAYn). Aynı kaynağı başka bir
// etkin yol da kullanıyorsa monitör klon düzendedir.
Target TargetSource(LUID luid, UINT32 targetId)
{
    Target t;
    UINT32 np = 0, nm = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS) return t;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) != ERROR_SUCCESS)
        return t;
    for (UINT32 i = 0; i < np; ++i) {
        const DISPLAYCONFIG_PATH_INFO& p = paths[i];
        if (p.targetInfo.id != targetId || p.targetInfo.adapterId.LowPart != luid.LowPart ||
            p.targetInfo.adapterId.HighPart != luid.HighPart)
            continue;
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src = {};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof(src);
        src.header.adapterId = p.sourceInfo.adapterId;
        src.header.id = p.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS) return t;
        t.gdiName = src.viewGdiDeviceName;
        for (UINT32 j = 0; j < np; ++j) {
            if (j != i && paths[j].sourceInfo.id == p.sourceInfo.id &&
                paths[j].sourceInfo.adapterId.LowPart == p.sourceInfo.adapterId.LowPart &&
                paths[j].sourceInfo.adapterId.HighPart == p.sourceInfo.adapterId.HighPart)
                t.cloned = true;
        }
        return t;
    }
    return t;
}

BOOL CALLBACK CollectMonitor(HMONITOR m, HDC, LPRECT, LPARAM param)
{
    MONITORINFOEXW info = {};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(m, &info)) reinterpret_cast<std::vector<std::pair<HMONITOR, std::wstring>>*>(param)
                                       ->emplace_back(m, info.szDevice);
    return TRUE;
}

std::vector<std::pair<HMONITOR, std::wstring>> Monitors()
{
    std::vector<std::pair<HMONITOR, std::wstring>> all;
    EnumDisplayMonitors(nullptr, nullptr, CollectMonitor, reinterpret_cast<LPARAM>(&all));
    return all;
}

HMONITOR MonitorByName(const std::wstring& gdiName)
{
    for (const auto& m : Monitors())
        if (m.second == gdiName) return m.first;
    return nullptr;
}

}  // namespace

VirtualDisplay::~VirtualDisplay()
{
    if (on_) TurnOff(1000);
    if (dev_ != INVALID_HANDLE_VALUE) CloseHandle(dev_);
}

bool VirtualDisplay::DriverPresent()
{
    return !InterfacePath().empty();
}

bool VirtualDisplay::Open()
{
    if (dev_ != INVALID_HANDLE_VALUE) return true;
    std::wstring path = InterfacePath();
    if (path.empty()) {
        err_ = ERROR_DEVICE_NOT_CONNECTED;
        return false;
    }
    dev_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                       OPEN_EXISTING, 0, nullptr);
    if (dev_ == INVALID_HANDLE_VALUE) {
        err_ = GetLastError();
        return false;
    }
    return true;
}

bool VirtualDisplay::Send(DWORD code, void* out, DWORD outSize)
{
    if (!Open()) return false;
    DWORD got = 0;
    if (!DeviceIoControl(dev_, code, nullptr, 0, out, outSize, &got, nullptr)) {
        err_ = GetLastError();
        return false;
    }
    return true;
}

bool VirtualDisplay::TurnOn(DWORD timeoutMs)
{
    monitor_ = nullptr;
    gdiName_.clear();
    cloned_ = false;
    std::set<std::wstring> before;
    for (const auto& m : Monitors()) before.insert(m.second);

    if (!Send(IOCTL_PANECAST_MONITOR_ON, nullptr, 0)) return false;
    on_ = true;

    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    do {
        PaneCastDisplayStatus st = {};
        if (Send(IOCTL_PANECAST_STATUS, &st, sizeof(st)) && st.MonitorOn) {
            Target t = TargetSource(st.OsAdapterLuid, st.OsTargetId);
            if (!t.gdiName.empty()) {
                cloned_ = t.cloned;
                if (HMONITOR m = MonitorByName(t.gdiName)) {
                    gdiName_ = t.gdiName;
                    monitor_ = m;
                    return !cloned_;
                }
            } else {
                // Hedef eşleşmezse yedek: açılıştan sonra beliren tek yeni monitör.
                std::vector<std::pair<HMONITOR, std::wstring>> fresh;
                for (const auto& m : Monitors())
                    if (!before.count(m.second)) fresh.push_back(m);
                if (fresh.size() == 1) {
                    monitor_ = fresh[0].first;
                    gdiName_ = fresh[0].second;
                    return true;
                }
            }
        }
        Sleep(kPollMs);
    } while (GetTickCount64() < deadline);
    err_ = ERROR_TIMEOUT;
    return false;
}

bool VirtualDisplay::TurnOff(DWORD timeoutMs)
{
    const std::wstring name = gdiName_;
    monitor_ = nullptr;
    gdiName_.clear();
    cloned_ = false;
    if (!Send(IOCTL_PANECAST_MONITOR_OFF, nullptr, 0)) return false;
    on_ = false;
    if (name.empty()) return true;
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    while (MonitorByName(name)) {
        if (GetTickCount64() >= deadline) {
            err_ = ERROR_TIMEOUT;
            return false;
        }
        Sleep(kPollMs);
    }
    return true;
}

}  // namespace atvm
