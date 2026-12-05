// PaneCast — Windows yayıncısı: "TV ekranı" sanal monitörü (bkz. VirtualDisplay.h).
#include "VirtualDisplay.h"

#include <cfgmgr32.h>
#include <newdev.h>
#include <sddl.h>
#include <setupapi.h>
#include <winioctl.h>

#include <initguid.h>
#include "../driver/PaneCastDisplayIoctl.h"

#include <set>
#include <vector>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "newdev.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "user32.lib")

namespace atvm {

namespace {

constexpr DWORD kPollMs = 50;
// INF'teki donanım kimliği; REG_MULTI_SZ olduğu için çift sonlandırıcı.
constexpr wchar_t kHardwareId[] = L"Root\\PaneCastDisplay\0";

// ROOT altındaki (var olan ya da hayalet) PaneCastDisplay aygıtları; `remove` ise kaldırır.
int ForEachRootDevice(bool remove, DWORD* err)
{
    *err = ERROR_SUCCESS;
    HDEVINFO set = SetupDiGetClassDevsW(nullptr, L"ROOT", nullptr, DIGCF_ALLCLASSES);
    if (set == INVALID_HANDLE_VALUE) {
        *err = GetLastError();
        return 0;
    }
    int n = 0;
    SP_DEVINFO_DATA d = {};
    d.cbSize = sizeof(d);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &d); ++i) {
        wchar_t ids[512] = {};
        if (!SetupDiGetDeviceRegistryPropertyW(set, &d, SPDRP_HARDWAREID, nullptr, reinterpret_cast<BYTE*>(ids),
                                               sizeof(ids) - 2 * sizeof(wchar_t), nullptr))
            continue;
        bool match = false;
        for (const wchar_t* id = ids; *id; id += wcslen(id) + 1)
            if (_wcsicmp(id, kHardwareId) == 0) match = true;
        if (!match) continue;
        if (remove && !SetupDiCallClassInstaller(DIF_REMOVE, set, &d)) {
            *err = GetLastError();
            continue;
        }
        ++n;
    }
    SetupDiDestroyDeviceInfoList(set);
    return n;
}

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

bool SameLuid(const LUID& a, const LUID& b)
{
    return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}

// Windows yeni monitöre kendiliğinden kip kurmadıysa hedefin yolunu elle açar: etkin düzen olduğu
// gibi kalır, hedef boş bir kaynakla eklenir, kipi ve konumu Windows seçer (SDC_ALLOW_CHANGES).
// Klon denetiminden bağımsızdır. Dönüş: SetDisplayConfig sonucu ya da ERROR_NOT_FOUND.
LONG ActivateTarget(LUID luid, UINT32 targetId)
{
    UINT32 np = 0, nm = 0;
    LONG rc = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm);
    if (rc != ERROR_SUCCESS) return rc;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
    rc = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr);
    if (rc != ERROR_SUCCESS) return rc;
    paths.resize(np);
    modes.resize(nm);

    UINT32 na = 0, nma = 0;
    rc = GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &na, &nma);
    if (rc != ERROR_SUCCESS) return rc;
    std::vector<DISPLAYCONFIG_PATH_INFO> all(na);
    std::vector<DISPLAYCONFIG_MODE_INFO> allModes(nma);
    rc = QueryDisplayConfig(QDC_ALL_PATHS, &na, all.data(), &nma, allModes.data(), nullptr);
    if (rc != ERROR_SUCCESS) return rc;
    for (UINT32 i = 0; i < na; ++i) {
        DISPLAYCONFIG_PATH_INFO p = all[i];
        if (p.targetInfo.id != targetId || !SameLuid(p.targetInfo.adapterId, luid) || !p.targetInfo.targetAvailable)
            continue;
        bool busy = false;
        for (const auto& a : paths)
            if (a.sourceInfo.id == p.sourceInfo.id && SameLuid(a.sourceInfo.adapterId, p.sourceInfo.adapterId))
                busy = true;
        if (busy) continue;
        p.flags = DISPLAYCONFIG_PATH_ACTIVE;
        p.sourceInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
        p.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
        paths.push_back(p);
        return SetDisplayConfig(UINT32(paths.size()), paths.data(), UINT32(modes.size()), modes.data(),
                                SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES |
                                    SDC_SAVE_TO_DATABASE);
    }
    return ERROR_NOT_FOUND;
}

// Sürücü günlüğü klasörü (PANECAST_DRIVER_LOG_DIR). UMDF ana süreci LocalService olarak koşar;
// klasör LocalService ve Users için değiştirme, SYSTEM/Administrators için tam izinle kurulur.
DWORD PrepareDriverLogDir()
{
    wchar_t dir[MAX_PATH] = {};
    if (!ExpandEnvironmentStringsW(PANECAST_DRIVER_LOG_DIR, dir, MAX_PATH)) return GetLastError();
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1301bf;;;LS)(A;OICI;0x1301bf;;;BU)", SDDL_REVISION_1, &sd,
            nullptr))
        return GetLastError();
    SECURITY_ATTRIBUTES sa = {sizeof(sa), sd, FALSE};
    DWORD err = ERROR_SUCCESS;
    if (!CreateDirectoryW(dir, &sa)) {
        err = GetLastError();
        if (err == ERROR_ALREADY_EXISTS)
            err = SetFileSecurityW(dir, DACL_SECURITY_INFORMATION, sd) ? ERROR_SUCCESS : GetLastError();
    }
    LocalFree(sd);
    return err;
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

DWORD VirtualDisplay::InstallDevice(const std::wstring& infPath, bool* rebootRequired)
{
    if (rebootRequired) *rebootRequired = false;
    wchar_t inf[MAX_PATH] = {};
    if (!GetFullPathNameW(infPath.c_str(), MAX_PATH, inf, nullptr)) return GetLastError();
    DWORD err = ERROR_SUCCESS;
    // Aygıt zaten varsa ikinci kök aygıt (ikinci bağdaştırıcı) oluşturulmaz; yalnız sürücü bağlanır.
    if (ForEachRootDevice(false, &err) == 0) {
        if (err != ERROR_SUCCESS) return err;
        GUID cls = {};
        wchar_t clsName[MAX_CLASS_NAME_LEN] = {};
        if (!SetupDiGetINFClassW(inf, &cls, clsName, MAX_CLASS_NAME_LEN, nullptr)) return GetLastError();
        HDEVINFO set = SetupDiCreateDeviceInfoList(&cls, nullptr);
        if (set == INVALID_HANDLE_VALUE) return GetLastError();
        SP_DEVINFO_DATA d = {};
        d.cbSize = sizeof(d);
        if (!SetupDiCreateDeviceInfoW(set, clsName, &cls, nullptr, nullptr, DICD_GENERATE_ID, &d) ||
            !SetupDiSetDeviceRegistryPropertyW(set, &d, SPDRP_HARDWAREID, reinterpret_cast<const BYTE*>(kHardwareId),
                                               sizeof(kHardwareId)) ||
            !SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &d))
            err = GetLastError();
        SetupDiDestroyDeviceInfoList(set);
        if (err != ERROR_SUCCESS) return err;
    }
    // Günlük klasörü sürücü başlamadan hazır olmalı; olmazsa sürücü kendi geçici klasörüne yazar.
    PrepareDriverLogDir();
    BOOL reboot = FALSE;
    if (!UpdateDriverForPlugAndPlayDevicesW(nullptr, kHardwareId, inf, INSTALLFLAG_FORCE, &reboot))
        return GetLastError();
    if (rebootRequired) *rebootRequired = reboot != FALSE;
    return ERROR_SUCCESS;
}

DWORD VirtualDisplay::RemoveDevice(int* removed)
{
    DWORD err = ERROR_SUCCESS;
    const int n = ForEachRootDevice(true, &err);
    if (removed) *removed = n;
    return err;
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

// Etkin ekran düzenini (yollar + kipler) monitör açılmadan önce saklar; "genişlet"e çevrilirse
// TurnOff bunu geri yükler.
void VirtualDisplay::SaveTopology()
{
    savedPaths_.clear();
    savedModes_.clear();
    UINT32 np = 0, nm = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS) return;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) != ERROR_SUCCESS)
        return;
    paths.resize(np);
    modes.resize(nm);
    savedPaths_ = std::move(paths);
    savedModes_ = std::move(modes);
}

bool VirtualDisplay::RestoreTopology()
{
    if (savedPaths_.empty()) return false;
    // Monitör düşerken Windows düzeni yeniden kurabiliyor: kısa aralıkla bir kez daha denenir.
    LONG rc = ERROR_GEN_FAILURE;
    for (int i = 0; i < 3; ++i) {
        rc = SetDisplayConfig(UINT32(savedPaths_.size()), savedPaths_.data(), UINT32(savedModes_.size()),
                              savedModes_.empty() ? nullptr : savedModes_.data(),
                              SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES |
                                  SDC_SAVE_TO_DATABASE);
        if (rc == ERROR_SUCCESS) break;
        Sleep(300);
    }
    if (rc != ERROR_SUCCESS) err_ = DWORD(rc);
    return rc == ERROR_SUCCESS;
}

bool VirtualDisplay::TurnOn(DWORD timeoutMs)
{
    monitor_ = nullptr;
    gdiName_.clear();
    cloned_ = false;
    topologyExtended_ = false;
    before_.clear();
    for (const auto& m : Monitors()) before_.insert(m.second);
    const std::set<std::wstring>& before = before_;
    SaveTopology();

    if (!Send(IOCTL_PANECAST_MONITOR_ON, nullptr, 0)) return false;
    on_ = true;

    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    // Windows'a yeni monitörü kendisi bağlaması için 1 sn tanınır; sonra yol bir kez elle açılır.
    const ULONGLONG activateAt = GetTickCount64() + 1000;
    bool extended = false;
    bool activated = false;
    LONG activateRc = ERROR_SUCCESS;
    do {
        PaneCastDisplayStatus st = {};
        if (Send(IOCTL_PANECAST_STATUS, &st, sizeof(st)) && st.MonitorOn) {
            Target t = TargetSource(st.OsAdapterLuid, st.OsTargetId);
            if (!t.gdiName.empty()) {
                cloned_ = t.cloned;
                if (cloned_) {
                    // Kullanıcı kararı: TV ayrı ekran olmalı. Windows yeni monitörü yinelenmiş
                    // düzende açtıysa düzen bir kez "genişlet"e alınır (yönetici gerekmez).
                    if (!extended) {
                        extended = true;
                        topologyExtended_ = SetDisplayConfig(0, nullptr, 0, nullptr,
                                                             SDC_APPLY | SDC_TOPOLOGY_EXTEND) == ERROR_SUCCESS;
                    }
                } else if (HMONITOR m = MonitorByName(t.gdiName)) {
                    gdiName_ = t.gdiName;
                    monitor_ = m;
                    return true;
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
                // Hedef hiçbir etkin yolda yok: monitör geldi ama masaüstüne bağlanmadı.
                if (!activated && GetTickCount64() >= activateAt) {
                    activated = true;
                    activateRc = ActivateTarget(st.OsAdapterLuid, st.OsTargetId);
                }
            }
        }
        Sleep(kPollMs);
    } while (GetTickCount64() < deadline);
    // klon düzen genişletilemedi / elle açma reddedildi (SetDisplayConfig kodu) / zaman aşımı
    err_ = cloned_ ? ERROR_INVALID_STATE : (activateRc != ERROR_SUCCESS ? DWORD(activateRc) : ERROR_TIMEOUT);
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
    // Düzen "genişlet"e çevrilmişse (yinelenmiş düzen ayrılmıştı) monitör düştükten sonra eski
    // düzen geri yüklenir; bunun için düşmesi beklenir (adı bilinmese de: TurnOn öncesi
    // olmayan monitör kalmayana dek).
    const bool restore = topologyExtended_;
    topologyExtended_ = false;
    if (name.empty() && !restore) return true;
    const ULONGLONG deadline = GetTickCount64() + (restore && timeoutMs < 3000 ? 3000 : timeoutMs);
    auto stillThere = [&] {
        if (!name.empty()) return MonitorByName(name) != nullptr;
        for (const auto& m : Monitors())
            if (!before_.count(m.second)) return true;
        return false;
    };
    while (stillThere()) {
        if (GetTickCount64() >= deadline) {
            err_ = ERROR_TIMEOUT;
            if (restore) RestoreTopology();
            return false;
        }
        Sleep(kPollMs);
    }
    return restore ? RestoreTopology() : true;
}

}  // namespace atvm
