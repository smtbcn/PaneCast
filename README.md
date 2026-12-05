# PaneCast

[English](README.md) | [Türkçe](README.tr.md)

Pick a window on your Mac and it appears full-screen on your Android TV, together with
that app's audio. The app is muted on the Mac while every other app keeps playing there.
Everything stays on your local network: no account, no cloud, no telemetry.

- Mac or Windows → Android TV. The Windows sender is new in 0.2.15 and unsigned (see Windows below).
- Window-only capture: the rest of your desktop is never sent.
- Open source, MIT.

## Download

Get the latest build from [GitHub Releases](../../releases):

| Platform | File |
|---|---|
| macOS (universal, Apple silicon + Intel) | `PaneCast-<version>-macOS.dmg` (or `.zip`) |
| Android TV | `PaneCast-Receiver-<version>.apk` |
| Windows 10 2004+ / 11 | `PaneCast-<version>-Windows.zip` (unsigned, from 0.2.15); optional `PaneCast-<version>-Windows-VirtualDisplay-TestSigned.zip` (Windows 11 only, see below) |

Check downloads against `SHA256SUMS.txt` from the same release.

## Install

**Mac**

1. Open the `.dmg` and drag PaneCast to Applications.
2. Start PaneCast. macOS asks for **Screen Recording** and **System Audio Recording**;
   allow both (System Settings → Privacy & Security). Restart the app if macOS asks you to.

**Windows** (from 0.2.15)

1. Extract the `.zip` and run `PaneCast.exe`.
2. The `.exe` is **not code-signed**. SmartScreen shows "Windows protected your PC" for an unrecognized app; choose More info → Run anyway. Antivirus may warn too. Check the download against `SHA256SUMS.txt` first.
3. TV screen mode works without any driver: you pick one of your real monitors and that monitor is cast. A separate virtual TV display is an optional, test-signed driver in its own download; see [Windows: virtual display driver](#windows-virtual-display-driver-experimental-optional) before installing it.
4. Audio capture needs Windows 10 build 20348 or newer. On older builds the stream is silent.

**Android TV**

1. Sideload the `.apk`: copy it to the TV and open it from a file manager, or
   `adb install PaneCast-Receiver-<version>.apk`. Allow installs from that source if asked.
2. Open PaneCast on the TV. It shows a pairing code.

## Use

1. Put the Mac and the TV on the same network. Discovery is automatic (mDNS).
2. The first time, pair once: enter the code shown on the TV. The code never crosses the network.
3. Start a cast from either side: choose a window on the Mac, or ask for a stream from the TV.
4. The window shows full-screen on the TV with its audio. Stop from either side.

## Language

Both apps speak Turkish and English. The macOS sender follows your system language and has a
**Dil · Sistem / English / Türkçe** popup in the header row that switches the whole interface live —
including the numbers ("23,4 Mbps", "%12" in Turkish; "23.4 Mbps", "12%" in English). The Android TV
receiver follows the TV's system language: put the TV in Turkish for Turkish screens, English for
English ones. Diagnostic output that is not on screen — the sender's raw log file and the receiver's
`logcat` lines — stays Turkish, because it is written for whoever reads a bug report, not for the
person holding the remote.

## Requirements

| | Minimum |
|---|---|
| Mac | macOS 14.2 for app audio isolation; macOS 14.0 works as video-only fallback |
| Android TV | Android 8.0 (API 26). Tested on an Android 11 TV |
| Network | Same LAN; wired Mac and 5 GHz Wi-Fi TV used for the numbers below |

The TV needs a hardware H.264 decoder (there is no software fallback).

## TV display mode

Pick **TV display (separate screen)** in the app to cast a whole virtual display instead of one window. The Mac opens a TV-sized 1920x1080 display named "PaneCast TV"; windows you move there (full screen is fine) and their audio play on the TV. Apps that leave that display are un-muted on the Mac again. Because the virtual display is always visible, switching apps on your main display no longer freezes the cast (a full-screen window on the main display is hidden by macOS when you switch away). CLI: `mirror --tv <ip> --tv-display`.

- System Settings → Desktop & Dock → "Displays have separate Spaces" must stay on (the default).
- The mode relies on a private macOS API (CoreGraphics virtual displays). A future macOS update could break it; the app then disables the mode with a message instead of crashing.

### Windows: virtual display driver (experimental, optional)

Without any driver, the Windows sender's TV screen mode casts one of your real monitors, which you
pick in the app. The Mac sender adds a separate display instead. For the same on Windows there is an
optional virtual display driver (IddCx, user-mode UMDF 2, no kernel code) in its own download,
`PaneCast-<version>-Windows-VirtualDisplay-TestSigned.zip`. It is not part of the main zip because
installing it lowers Windows protections. With it installed, a separate 1920x1080 display is added
while a cast runs, windows you move onto it show on the TV, and it is removed when the cast ends.
If your displays were mirrored (Duplicate) when the cast started, PaneCast extends them for the cast
and puts the earlier layout back when the cast ends. If the virtual display cannot be turned on,
PaneCast casts the monitor you selected and shows a warning instead of stopping. Windows 11 may draw
its taskbar on the extra display, so the taskbar shows on the TV too (Settings → Personalization →
Taskbar → "Show my taskbar on all displays" turns that off; PaneCast never changes it).

What you need first, and what it costs:

- **Windows 11, build 22000 or newer.** The driver uses UMDF 2.33, which ships with Windows 11. Windows 10
  is not supported and `install-display.ps1` refuses to run there (not tried on Windows 10).
- **Secure Boot off and test signing on.** The driver is signed with a self-made test certificate,
  because there is no production driver signature. Windows loads such a driver only with test signing
  on, which needs Secure Boot off in the firmware. In an administrator terminal run
  `bcdedit /set testsigning on` and restart. A "Test Mode" watermark then shows on the desktop. Test
  signing weakens the check that blocks unsigned drivers for the whole system, not only for this driver.
- **A certificate that this PC then trusts.** Installing adds the self-signed certificate
  "PaneCast Test Driver Signing" (Code Signing usage only) to the machine's **Trusted Root
  Certification Authorities** and **Trusted Publishers** stores. This PC then trusts anything signed
  with that certificate's private key. The private key is not in the download; it stays on the
  developer's build PC. Whoever holds it could sign code this PC accepts, for as long as the
  certificate stays installed. Uninstalling removes it.

Install, once, in an administrator PowerShell in the extracted folder:

```powershell
powershell -ExecutionPolicy Bypass -File .\install-display.ps1
```

The flag applies to this one call only. The zip comes from the internet, so you can instead run
`Unblock-File .\*` in the folder first; `install-display.cmd` ("Run as administrator") makes the same
call. The script stops without changing anything if the Windows build is older than 22000 or test
signing is not active. Otherwise it adds the certificate to the two stores, creates the device
`Root\PaneCastDisplay`, installs the driver into the driver store and creates `%ProgramData%\PaneCast`
(driver log). If the install fails, the certificates it added are removed again.

Uninstall, in an administrator PowerShell in the same folder:

```powershell
powershell -ExecutionPolicy Bypass -File .\install-display.ps1 -Uninstall
```

This removes the device, the driver package from the driver store (`pnputil /delete-driver`), the
certificate from both stores and `%ProgramData%\PaneCast`, then prints a reminder to run
`bcdedit /set testsigning off` and restart (and to turn Secure Boot back on in the firmware if you
turned it off). The script does not change test signing or Secure Boot itself.

Honest limits: the driver is test-signed, not production-signed, and the Windows executables are
unsigned, so SmartScreen and antivirus may warn about them. A production-signed driver is planned,
not available. Tested on one Windows 11 PC. The Windows sender first ships in 0.2.15.

## Performance

Measured on one setup: Mac mini M4 on Ethernet, Android 11 TV on 5 GHz Wi-Fi. Other
networks and devices will differ.

| Metric | Result | Source |
|---|---|---|
| Capture | 1080p60 | Measured |
| Rendered on TV | ~58 fps, 0 dropped frames over 60 s | Measured |
| Decode-to-render latency | p50 ≈ 9 ms | Measured (TV-side) |
| Audio/video sync error | p95 ≈ 5–8 ms | Measured (software timestamps) |
| Loss recovery | 0 unrecovered packets at 1% and 3% injected loss | Measured |

Windows sender, window cast at 1080p60: ~58-60 fps rendered on the TV and encode p50 ≈ 8 ms (Measured). It uses the Microsoft DX12 encoder; the NVIDIA and Intel encoders are not used in this version.

These are software timestamps. They do **not** prove glass-to-glass latency; that was not measured.

## How it works

```
Mac                                                       Android TV
ScreenCaptureKit (one window) → VideoToolbox H.264 ─┐
                                 RTP/UDP, pacing,   ├──→  RTP → MediaCodec (hardware) → screen
                                 NACK retransmit  ──┘
Core Audio process tap (that app only) → L16 RTP ───────→  jitter buffer → AudioTrack
shared clock for A/V sync
TCP control channel (pairing, start/stop)  ←────────────→  mDNS discovery
```

- Video: window capture, hardware H.264, RTP over UDP with paced sending and NACK retransmission of lost packets.
- Audio: a Core Audio process tap captures only the chosen app, sent as 16-bit PCM over RTP and played through a jitter buffer. Video and audio share one clock for lip sync.
- Control and discovery: TCP control channel; mDNS finds the TV and the Mac.
- Wire details: [`docs/protocol.md`](docs/protocol.md).

## Privacy

No account, no cloud, no telemetry, no analytics. PaneCast talks only to the devices on your
local network that you pair with. It needs no internet connection to run.

## Security

- Pairing uses an ephemeral key exchange confirmed by the on-screen code; the code never crosses the network.
- **The media stream (video and audio) is not encrypted on the LAN.** Someone on the same network who can capture traffic could view it. Use a network you trust.
- Details and how to report problems: [`SECURITY.md`](SECURITY.md).

## Limitations

- Audio isolation is **per application, not per browser tab**: casting a browser window sends and mutes all audio of that browser app.
- Minimized windows and some Spaces can stop capture.
- One TV, one session at a time.
- Windows sender: unsigned `.exe`, optional test-signed display driver (Windows 11 only), no audio on Windows builds older than 20348.
- Unprotected media stream (see Security).

## Build from source

Sender (macOS): developed with Xcode 27 / Swift 6.4 on macOS 26; the package targets macOS 14.

```bash
./scripts/build-sender-app.sh debug      # → artifacts/build/PaneCast.app
(cd src/sender-macos && swift test)
```

Screen Recording is only granted to a real `.app` bundle, so run the bundle, not the raw binary.

Receiver (Android TV): JDK 17, Gradle 8.14, Android SDK (platform 36).

```bash
cd receiver && gradle assembleDebug       # no third-party dependencies, no AndroidX
```

Release builds and signing: [`docs/RELEASING.md`](docs/RELEASING.md).

## Contributing

See [`CONTRIBUTING.md`](CONTRIBUTING.md). Short version: measured improvements over new
features, no new runtime dependencies, no personal data in the repository.

## License

[MIT](LICENSE).
