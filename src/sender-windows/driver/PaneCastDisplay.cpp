// PaneCastDisplay: IddCx indirect display driver exposing one virtual monitor (the "TV screen").
// The monitor is off while the driver is loaded; the sender turns it on for a stream through
// IOCTL_PANECAST_MONITOR_ON and off with IOCTL_PANECAST_MONITOR_OFF. Frames are not processed
// here: the sender captures the monitor like any other display. The driver only drains the
// swap-chain so the compositor keeps running.

#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <wudfwdm.h>
#include <wdf.h>
#include <iddcx.h>
#include <dxgi1_5.h>
#include <d3d11.h>
#include <cstdarg>
#include <cstdio>
#include <new>

#include <initguid.h>
#include "PaneCastDisplayIoctl.h"

namespace {

struct Mode { UINT w, h, hz; };
constexpr Mode kModes[] = { {1920, 1080, 60}, {2560, 1440, 60}, {1280, 720, 60} };
constexpr UINT kModeCount = sizeof(kModes) / sizeof(kModes[0]);

// Fixed container id so Windows keeps the same layout for this monitor across sessions.
// {B3E07C21-58A4-4D7B-8F16-0C9D2E4A7F35}
constexpr GUID kContainerId = { 0xb3e07c21, 0x58a4, 0x4d7b, { 0x8f, 0x16, 0x0c, 0x9d, 0x2e, 0x4a, 0x7f, 0x35 } };

BYTE g_edid[128];

// Diagnostics: one line per callback with its status. The UMDF host runs as LocalService;
// `winCore install-display` creates the folder writable for it. Falls back to the host's temp folder.
SRWLOCK g_logLock = SRWLOCK_INIT;

void Log(const char* fmt, ...)
{
    char line[512];
    SYSTEMTIME t;
    GetLocalTime(&t);
    int n = snprintf(line, sizeof(line), "%02u:%02u:%02u.%03u [%lu] ", t.wHour, t.wMinute, t.wSecond,
                     t.wMilliseconds, GetCurrentThreadId());
    if (n < 0) return;
    va_list ap;
    va_start(ap, fmt);
    const int room = int(sizeof(line)) - n - 2;
    int m = vsnprintf(line + n, size_t(room), fmt, ap);
    va_end(ap);
    if (m < 0) return;
    n += m < room ? m : room - 1;
    line[n++] = '\r';
    line[n++] = '\n';
    OutputDebugStringA(line);

    AcquireSRWLockExclusive(&g_logLock);
    wchar_t path[MAX_PATH];
    HANDLE f = INVALID_HANDLE_VALUE;
    if (ExpandEnvironmentStringsW(PANECAST_DRIVER_LOG_DIR L"\\driver.log", path, MAX_PATH))
        f = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        DWORD len = GetTempPathW(MAX_PATH - 32, path);
        if (len && len < MAX_PATH - 32) {
            wcscat_s(path, L"PaneCastDisplay.log");
            f = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
        }
    }
    if (f != INVALID_HANDLE_VALUE) {
        DWORD wrote = 0;
        WriteFile(f, line, DWORD(n), &wrote, nullptr);
        CloseHandle(f);
    }
    ReleaseSRWLockExclusive(&g_logLock);
}

void PutTiming(BYTE* d, UINT clk10k, UINT ha, UINT hb, UINT va, UINT vb,
               UINT hfp, UINT hs, UINT vfp, UINT vs, UINT wmm, UINT hmm, BYTE flags)
{
    d[0] = BYTE(clk10k & 0xFF);
    d[1] = BYTE(clk10k >> 8);
    d[2] = BYTE(ha & 0xFF);
    d[3] = BYTE(hb & 0xFF);
    d[4] = BYTE(((ha >> 8) << 4) | (hb >> 8));
    d[5] = BYTE(va & 0xFF);
    d[6] = BYTE(vb & 0xFF);
    d[7] = BYTE(((va >> 8) << 4) | (vb >> 8));
    d[8] = BYTE(hfp & 0xFF);
    d[9] = BYTE(hs & 0xFF);
    d[10] = BYTE(((vfp & 0xF) << 4) | (vs & 0xF));
    d[11] = BYTE(((hfp >> 8) << 6) | ((hs >> 8) << 4) | ((vfp >> 4) << 2) | (vs >> 4));
    d[12] = BYTE(wmm & 0xFF);
    d[13] = BYTE(hmm & 0xFF);
    d[14] = BYTE(((wmm >> 8) << 4) | (hmm >> 8));
    d[15] = 0;
    d[16] = 0;
    d[17] = flags;
}

void PutText(BYTE* d, BYTE tag, const char* text)
{
    d[0] = d[1] = d[2] = 0;
    d[3] = tag;
    d[4] = 0;
    UINT i = 0;
    for (; text[i] && i < 13; ++i) d[5 + i] = BYTE(text[i]);
    if (i < 13) d[5 + i++] = 0x0A;
    for (; i < 13; ++i) d[5 + i] = 0x20;
}

void BuildEdid()
{
    BYTE* e = g_edid;
    ZeroMemory(e, sizeof(g_edid));
    const BYTE header[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
    CopyMemory(e, header, 8);
    e[8] = 0x41; e[9] = 0xC3;          // manufacturer "PNC"
    e[10] = 0x01; e[11] = 0x00;        // product code
    e[16] = 1; e[17] = 2026 - 1990;    // week, year
    e[18] = 1; e[19] = 3;              // EDID 1.3
    e[20] = 0x80;                      // digital input
    e[21] = 53; e[22] = 30;            // cm
    e[23] = 120;                       // gamma 2.2
    e[24] = 0x0A;                      // RGB, preferred timing in first descriptor
    const BYTE chroma[10] = { 0xEE, 0x91, 0xA3, 0x54, 0x4C, 0x99, 0x26, 0x0F, 0x50, 0x54 };
    CopyMemory(e + 25, chroma, 10);
    e[38] = 0x81; e[39] = 0xC0;        // standard timing 1280x720@60
    for (int i = 40; i < 54; i += 2) { e[i] = 0x01; e[i + 1] = 0x01; }
    PutTiming(e + 54, 14850, 1920, 280, 1080, 45, 88, 44, 4, 5, 531, 299, 0x1E);
    PutTiming(e + 72, 24150, 2560, 160, 1440, 41, 48, 32, 3, 5, 531, 299, 0x1A);
    PutText(e + 90, 0xFC, "Pane Cast TV");
    // Range limits: 24-75 Hz vertical, 15-100 kHz horizontal, 250 MHz max pixel clock.
    BYTE* r = e + 108;
    r[3] = 0xFD; r[5] = 24; r[6] = 75; r[7] = 15; r[8] = 100; r[9] = 25; r[10] = 0x00; r[11] = 0x0A;
    for (int i = 12; i < 18; ++i) r[i] = 0x20;
    BYTE sum = 0;
    for (int i = 0; i < 127; ++i) sum = BYTE(sum + e[i]);
    e[127] = BYTE(0x100 - sum);
}

DISPLAYCONFIG_VIDEO_SIGNAL_INFO Signal(const Mode& m, UINT divider)
{
    DISPLAYCONFIG_VIDEO_SIGNAL_INFO s = {};
    s.pixelRate = UINT64(m.hz) * m.w * m.h;
    s.hSyncFreq.Numerator = m.hz * m.h;
    s.hSyncFreq.Denominator = 1;
    s.vSyncFreq.Numerator = m.hz;
    s.vSyncFreq.Denominator = 1;
    s.activeSize.cx = m.w;
    s.activeSize.cy = m.h;
    s.totalSize = s.activeSize;
    s.AdditionalSignalInfo.videoStandard = 255;
    s.AdditionalSignalInfo.vSyncFreqDivider = divider;
    s.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
    return s;
}

// Swap-chain drain: acquire each frame and hand it straight back.
struct Drain {
    IDDCX_SWAPCHAIN chain = nullptr;
    HANDLE ready = nullptr;   // owned by IddCx
    HANDLE stop = nullptr;
    HANDLE thread = nullptr;
    ID3D11Device* device = nullptr;
};

struct Display {
    SRWLOCK lock = SRWLOCK_INIT;         // adapter + monitor state
    IDDCX_ADAPTER adapter = nullptr;
    bool adapterReady = false;
    IDDCX_MONITOR monitor = nullptr;
    LUID osLuid = {};
    UINT osTarget = 0;
    SRWLOCK drainLock = SRWLOCK_INIT;
    Drain* drain = nullptr;
};

Display* g_display = nullptr;

DWORD WINAPI DrainLoop(void* param)
{
    Drain* r = static_cast<Drain*>(param);
    IDXGIDevice* dxgi = nullptr;
    HRESULT hr = r->device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi));
    if (SUCCEEDED(hr)) {
        IDARG_IN_SWAPCHAINSETDEVICE in = {};
        in.pDevice = dxgi;
        hr = IddCxSwapChainSetDevice(r->chain, &in);
        dxgi->Release();
    }
    HANDLE waits[2] = { r->ready, r->stop };
    while (SUCCEEDED(hr)) {
        IDARG_OUT_RELEASEANDACQUIREBUFFER buf = {};
        hr = IddCxSwapChainReleaseAndAcquireBuffer(r->chain, &buf);
        if (hr == E_PENDING) {
            DWORD w = WaitForMultipleObjects(2, waits, FALSE, 16);
            if (w == WAIT_OBJECT_0 || w == WAIT_TIMEOUT) { hr = S_OK; continue; }
            break;
        }
        if (FAILED(hr)) break;
        if (buf.MetaData.pSurface) buf.MetaData.pSurface->Release();
        hr = IddCxSwapChainFinishedProcessingFrame(r->chain);
        if (WaitForSingleObject(r->stop, 0) == WAIT_OBJECT_0) break;
    }
    Log("DrainLoop exit hr=0x%08lX", hr);
    // Deleting the swap-chain tells the OS to hand out a new one if the monitor is still there.
    WdfObjectDelete(reinterpret_cast<WDFOBJECT>(r->chain));
    r->chain = nullptr;
    return 0;
}

void StopDrain(Display* d)
{
    AcquireSRWLockExclusive(&d->drainLock);
    Drain* r = d->drain;
    d->drain = nullptr;
    ReleaseSRWLockExclusive(&d->drainLock);
    if (!r) return;
    SetEvent(r->stop);
    WaitForSingleObject(r->thread, INFINITE);
    CloseHandle(r->thread);
    CloseHandle(r->stop);
    r->device->Release();
    delete r;
}

ID3D11Device* CreateDeviceOn(LUID luid)
{
    IDXGIFactory5* factory = nullptr;
    if (FAILED(CreateDXGIFactory2(0, __uuidof(IDXGIFactory5), reinterpret_cast<void**>(&factory)))) return nullptr;
    IDXGIAdapter1* adapter = nullptr;
    HRESULT hr = factory->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter1), reinterpret_cast<void**>(&adapter));
    factory->Release();
    if (FAILED(hr)) return nullptr;
    ID3D11Device* device = nullptr;
    hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                           nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr);
    adapter->Release();
    return SUCCEEDED(hr) ? device : nullptr;
}

NTSTATUS MonitorOn(Display* d)
{
    NTSTATUS st = STATUS_SUCCESS;
    AcquireSRWLockExclusive(&d->lock);
    if (!d->adapterReady) {
        st = STATUS_DEVICE_NOT_READY;
    } else if (!d->monitor) {
        IDDCX_MONITOR_INFO info = {};
        info.Size = sizeof(info);
        info.MonitorType = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_WIRED;
        info.ConnectorIndex = 0;
        info.MonitorDescription.Size = sizeof(info.MonitorDescription);
        info.MonitorDescription.Type = IDDCX_MONITOR_DESCRIPTION_TYPE_EDID;
        info.MonitorDescription.DataSize = sizeof(g_edid);
        info.MonitorDescription.pData = g_edid;
        info.MonitorContainerId = kContainerId;

        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT(&attr);
        IDARG_IN_MONITORCREATE in = {};
        in.ObjectAttributes = &attr;
        in.pMonitorInfo = &info;
        IDARG_OUT_MONITORCREATE out = {};
        st = IddCxMonitorCreate(d->adapter, &in, &out);
        Log("IddCxMonitorCreate st=0x%08lX", st);
        if (NT_SUCCESS(st)) {
            IDARG_OUT_MONITORARRIVAL arrival = {};
            st = IddCxMonitorArrival(out.MonitorObject, &arrival);
            Log("IddCxMonitorArrival st=0x%08lX luid=%08lX:%08lX target=%u", st, arrival.OsAdapterLuid.HighPart,
                arrival.OsAdapterLuid.LowPart, arrival.OsTargetId);
            if (NT_SUCCESS(st)) {
                d->monitor = out.MonitorObject;
                d->osLuid = arrival.OsAdapterLuid;
                d->osTarget = arrival.OsTargetId;
            } else {
                WdfObjectDelete(reinterpret_cast<WDFOBJECT>(out.MonitorObject));
            }
        }
    }
    ReleaseSRWLockExclusive(&d->lock);
    Log("MonitorOn st=0x%08lX", st);
    return st;
}

NTSTATUS MonitorOff(Display* d)
{
    NTSTATUS st = STATUS_SUCCESS;
    AcquireSRWLockExclusive(&d->lock);
    if (d->monitor) {
        st = IddCxMonitorDeparture(d->monitor);
        Log("IddCxMonitorDeparture st=0x%08lX", st);
        d->monitor = nullptr;
        d->osLuid = {};
        d->osTarget = 0;
    }
    ReleaseSRWLockExclusive(&d->lock);
    return st;
}

// ---- IddCx callbacks ----

VOID NTAPI EvtIoControl(WDFDEVICE, WDFREQUEST request, size_t, size_t, ULONG code)
{
    Display* d = g_display;
    NTSTATUS st;
    ULONG_PTR info = 0;
    switch (code) {
    case IOCTL_PANECAST_MONITOR_ON:
        st = MonitorOn(d);
        break;
    case IOCTL_PANECAST_MONITOR_OFF:
        st = MonitorOff(d);
        break;
    case IOCTL_PANECAST_STATUS: {
        PaneCastDisplayStatus* s = nullptr;
        st = WdfRequestRetrieveOutputBuffer(request, sizeof(*s), reinterpret_cast<PVOID*>(&s), nullptr);
        if (NT_SUCCESS(st)) {
            AcquireSRWLockShared(&d->lock);
            s->Version = PANECAST_STATUS_VERSION;
            s->AdapterReady = d->adapterReady ? 1 : 0;
            s->MonitorOn = d->monitor ? 1 : 0;
            s->OsTargetId = d->osTarget;
            s->OsAdapterLuid = d->osLuid;
            ReleaseSRWLockShared(&d->lock);
            info = sizeof(*s);
        }
        break;
    }
    default:
        st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }
    WdfRequestCompleteWithInformation(request, st, info);
}

NTSTATUS NTAPI EvtAdapterInitFinished(IDDCX_ADAPTER, const IDARG_IN_ADAPTER_INIT_FINISHED* in)
{
    AcquireSRWLockExclusive(&g_display->lock);
    g_display->adapterReady = NT_SUCCESS(in->AdapterInitStatus);
    ReleaseSRWLockExclusive(&g_display->lock);
    Log("AdapterInitFinished status=0x%08lX", in->AdapterInitStatus);
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI EvtAdapterCommitModes(IDDCX_ADAPTER, const IDARG_IN_COMMITMODES* in)
{
    Log("CommitModes paths=%u", in->PathCount);
    for (UINT i = 0; i < in->PathCount; ++i) {
        const DISPLAYCONFIG_VIDEO_SIGNAL_INFO& s = in->pPaths[i].TargetVideoSignalInfo;
        Log("  path %u flags=0x%X %ldx%ld vsync=%u/%u", i, UINT(in->pPaths[i].Flags), s.activeSize.cx,
            s.activeSize.cy, s.vSyncFreq.Numerator, s.vSyncFreq.Denominator);
    }
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI EvtParseMonitorDescription(const IDARG_IN_PARSEMONITORDESCRIPTION* in,
                                          IDARG_OUT_PARSEMONITORDESCRIPTION* out)
{
    // The only description we ever pass in is our own EDID, so the mode list is known.
    out->MonitorModeBufferOutputCount = kModeCount;
    out->PreferredMonitorModeIdx = 0;
    Log("ParseMonitorDescription type=%d size=%u buffer=%u", int(in->MonitorDescription.Type),
        in->MonitorDescription.DataSize, in->MonitorModeBufferInputCount);
    if (in->MonitorModeBufferInputCount == 0) return STATUS_SUCCESS;
    if (in->MonitorModeBufferInputCount < kModeCount) return STATUS_BUFFER_TOO_SMALL;
    for (UINT i = 0; i < kModeCount; ++i) {
        IDDCX_MONITOR_MODE& m = in->pMonitorModes[i];
        m = {};
        m.Size = sizeof(m);
        m.Origin = IDDCX_MONITOR_MODE_ORIGIN_MONITORDESCRIPTOR;
        m.MonitorVideoSignalInfo = Signal(kModes[i], 0);
    }
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI EvtGetDefaultDescriptionModes(IDDCX_MONITOR, const IDARG_IN_GETDEFAULTDESCRIPTIONMODES* in,
                                             IDARG_OUT_GETDEFAULTDESCRIPTIONMODES* out)
{
    // Only called for monitors without a description; ours always has an EDID. Answered anyway so
    // the OS never ends up with an empty monitor mode list.
    Log("GetDefaultDescriptionModes buffer=%u", in->DefaultMonitorModeBufferInputCount);
    out->DefaultMonitorModeBufferOutputCount = kModeCount;
    out->PreferredMonitorModeIdx = 0;
    if (in->DefaultMonitorModeBufferInputCount == 0) return STATUS_SUCCESS;
    if (in->DefaultMonitorModeBufferInputCount < kModeCount) return STATUS_BUFFER_TOO_SMALL;
    for (UINT i = 0; i < kModeCount; ++i) {
        IDDCX_MONITOR_MODE& m = in->pDefaultMonitorModes[i];
        m = {};
        m.Size = sizeof(m);
        m.Origin = IDDCX_MONITOR_MODE_ORIGIN_DRIVER;
        m.MonitorVideoSignalInfo = Signal(kModes[i], 0);
    }
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI EvtQueryTargetModes(IDDCX_MONITOR, const IDARG_IN_QUERYTARGETMODES* in,
                                   IDARG_OUT_QUERYTARGETMODES* out)
{
    out->TargetModeBufferOutputCount = kModeCount;
    Log("QueryTargetModes buffer=%u", in->TargetModeBufferInputCount);
    if (in->TargetModeBufferInputCount == 0) return STATUS_SUCCESS;
    if (in->TargetModeBufferInputCount < kModeCount) return STATUS_BUFFER_TOO_SMALL;
    for (UINT i = 0; i < kModeCount; ++i) {
        IDDCX_TARGET_MODE& m = in->pTargetModes[i];
        m = {};
        m.Size = sizeof(m);
        m.TargetVideoSignalInfo.targetVideoSignalInfo = Signal(kModes[i], 1);
        // RequiredBandwidth stays 0: the OS never picks modes whose sum exceeds
        // IDDCX_ADAPTER_CAPS.MaxDisplayPipelineRate, and that is 0 (no pipeline limit).
    }
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI EvtAssignSwapChain(IDDCX_MONITOR, const IDARG_IN_SETSWAPCHAIN* in)
{
    Display* d = g_display;
    Log("AssignSwapChain render=%08lX:%08lX", in->RenderAdapterLuid.HighPart, in->RenderAdapterLuid.LowPart);
    StopDrain(d);
    Drain* r = new (std::nothrow) Drain();
    if (r) r->device = CreateDeviceOn(in->RenderAdapterLuid);
    if (r && r->device) r->stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (r && r->stop) {
        r->chain = in->hSwapChain;
        r->ready = in->hNextSurfaceAvailable;
        r->thread = CreateThread(nullptr, 0, DrainLoop, r, 0, nullptr);
    }
    if (!r || !r->thread) {
        // Without a device the OS needs a fresh swap-chain later; give this one back.
        if (r) {
            if (r->stop) CloseHandle(r->stop);
            if (r->device) r->device->Release();
            delete r;
        }
        Log("AssignSwapChain: no D3D device, swap-chain returned");
        WdfObjectDelete(reinterpret_cast<WDFOBJECT>(in->hSwapChain));
        return STATUS_SUCCESS;
    }
    AcquireSRWLockExclusive(&d->drainLock);
    d->drain = r;
    ReleaseSRWLockExclusive(&d->drainLock);
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI EvtUnassignSwapChain(IDDCX_MONITOR)
{
    Log("UnassignSwapChain");
    StopDrain(g_display);
    return STATUS_SUCCESS;
}

// ---- WDF ----

NTSTATUS EvtD0Entry(WDFDEVICE device, WDF_POWER_DEVICE_STATE)
{
    Display* d = g_display;
    if (d->adapter) return STATUS_SUCCESS;

    IDDCX_ENDPOINT_VERSION version = {};
    version.Size = sizeof(version);
    version.MajorVer = 1;
    IDDCX_ADAPTER_CAPS caps = {};
    caps.Size = sizeof(caps);
    caps.Flags = IDDCX_ADAPTER_FLAGS_NONE;
    caps.MaxMonitorsSupported = 1;
    caps.EndPointDiagnostics.Size = sizeof(caps.EndPointDiagnostics);
    caps.EndPointDiagnostics.TransmissionType = IDDCX_TRANSMISSION_TYPE_OTHER;
    caps.EndPointDiagnostics.GammaSupport = IDDCX_FEATURE_IMPLEMENTATION_NONE;
    caps.EndPointDiagnostics.pEndPointFriendlyName = L"Pane Cast TV";
    caps.EndPointDiagnostics.pEndPointModelName = L"Pane Cast Display";
    caps.EndPointDiagnostics.pEndPointManufacturerName = L"Pane Cast";
    caps.EndPointDiagnostics.pHardwareVersion = &version;
    caps.EndPointDiagnostics.pFirmwareVersion = &version;

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    IDARG_IN_ADAPTER_INIT in = {};
    in.WdfDevice = device;
    in.pCaps = &caps;
    in.ObjectAttributes = &attr;
    IDARG_OUT_ADAPTER_INIT out = {};
    NTSTATUS st = IddCxAdapterInitAsync(&in, &out);
    Log("IddCxAdapterInitAsync st=0x%08lX", st);
    if (NT_SUCCESS(st)) {
        AcquireSRWLockExclusive(&d->lock);
        d->adapter = out.AdapterObject;
        ReleaseSRWLockExclusive(&d->lock);
    }
    return st;
}

VOID EvtDeviceCleanup(WDFOBJECT)
{
    if (!g_display) return;
    StopDrain(g_display);
    delete g_display;
    g_display = nullptr;
}

NTSTATUS EvtDeviceAdd(WDFDRIVER, PWDFDEVICE_INIT init)
{
    if (g_display) return STATUS_DEVICE_ALREADY_ATTACHED;   // one virtual display per machine

    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDeviceD0Entry = EvtD0Entry;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);

    IDD_CX_CLIENT_CONFIG cfg;
    IDD_CX_CLIENT_CONFIG_INIT(&cfg);
    cfg.EvtIddCxDeviceIoControl = EvtIoControl;
    cfg.EvtIddCxAdapterInitFinished = EvtAdapterInitFinished;
    cfg.EvtIddCxAdapterCommitModes = EvtAdapterCommitModes;
    cfg.EvtIddCxParseMonitorDescription = EvtParseMonitorDescription;
    cfg.EvtIddCxMonitorGetDefaultDescriptionModes = EvtGetDefaultDescriptionModes;
    cfg.EvtIddCxMonitorQueryTargetModes = EvtQueryTargetModes;
    cfg.EvtIddCxMonitorAssignSwapChain = EvtAssignSwapChain;
    cfg.EvtIddCxMonitorUnassignSwapChain = EvtUnassignSwapChain;
    NTSTATUS st = IddCxDeviceInitConfig(init, &cfg);
    Log("DeviceAdd IddCxDeviceInitConfig st=0x%08lX", st);
    if (!NT_SUCCESS(st)) return st;

    g_display = new (std::nothrow) Display();
    if (!g_display) return STATUS_INSUFFICIENT_RESOURCES;

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.EvtCleanupCallback = EvtDeviceCleanup;
    WDFDEVICE device = nullptr;
    st = WdfDeviceCreate(&init, &attr, &device);
    if (!NT_SUCCESS(st)) {
        delete g_display;
        g_display = nullptr;
        return st;
    }
    st = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_PANECAST_DISPLAY, nullptr);
    if (!NT_SUCCESS(st)) return st;
    st = IddCxDeviceInitialize(device);
    Log("DeviceAdd IddCxDeviceInitialize st=0x%08lX", st);
    return st;
}

} // namespace

extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT driverObject, PUNICODE_STRING registryPath)
{
    BuildEdid();
    Log("DriverEntry");
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, EvtDeviceAdd);
    return WdfDriverCreate(driverObject, registryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
