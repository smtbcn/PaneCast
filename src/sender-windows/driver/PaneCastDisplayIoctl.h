// Shared between the PaneCastDisplay driver and the sender app.
#pragma once

#include <guiddef.h>

// {6C1A9E4B-3D52-4F8A-9B7E-2A41C0D5E813}
DEFINE_GUID(GUID_DEVINTERFACE_PANECAST_DISPLAY,
    0x6c1a9e4b, 0x3d52, 0x4f8a, 0x9b, 0x7e, 0x2a, 0x41, 0xc0, 0xd5, 0xe8, 0x13);

#define PANECAST_IOCTL(fn) CTL_CODE(0x22 /* FILE_DEVICE_UNKNOWN */, (fn), 0 /* METHOD_BUFFERED */, 0 /* FILE_ANY_ACCESS */)
#define IOCTL_PANECAST_MONITOR_ON  PANECAST_IOCTL(0x900)
#define IOCTL_PANECAST_MONITOR_OFF PANECAST_IOCTL(0x901)
#define IOCTL_PANECAST_STATUS      PANECAST_IOCTL(0x902)

#define PANECAST_STATUS_VERSION 1

// Driver diagnostics log folder (environment-expanded). The driver host runs as LocalService, so
// `winCore install-display` creates this folder with write access for it.
#define PANECAST_DRIVER_LOG_DIR L"%ProgramData%\\PaneCast"

typedef struct PaneCastDisplayStatus {
    UINT32 Version;
    UINT32 AdapterReady;
    UINT32 MonitorOn;
    UINT32 OsTargetId;   // DISPLAYCONFIG target id of the monitor while it is on
    LUID OsAdapterLuid;  // DISPLAYCONFIG adapter id of the monitor while it is on
} PaneCastDisplayStatus;
