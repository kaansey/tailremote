# Windows host

Install via the single-file `TailRemote-windows-x64-setup.exe` installer (or extract the portable `.zip` and run `TailRemote.exe` in the signed-in desktop session). Install Tailscale, connect it to the tailnet and enable HTTPS (or switch to LAN / VPN mode). The native Win32 panel uses the Windows system libraries. The tray menu opens the panel or quits the host. Use the HTTPS address shown in the panel on another tailnet device.

## Command-line build

Use PowerShell, CMake 3.24+, Visual Studio 2022 C++ Build Tools with the target architecture and a recent Windows 10/11 SDK. The IDE is optional. The build script verifies downloaded SDKs and headers and writes intermediate files under LocalAppData/TailRemoteBuild.

```powershell
.\windows\build.ps1 -Architecture x64
```

No MSYS2, MinGW, or FFmpeg toolchain is required - hardware encoding uses native Windows Media Foundation directly with zero third-party DLLs, and media transport uses the in-tree C TailRTC core.

The host advertises hardware H.265 (HEVC Main Level 5.2) alongside H.264 when a low-latency hardware HEVC encoder is verified at startup, and selects the requested or preferred codec at session startup. It samples encoders available on the capture adapter, tests other adapters when the local choices miss the frame deadline, and falls back to H.264 (with software Media Foundation as last resort) when hardware HEVC is unavailable. The browser can receive WASAPI loopback audio via TailOpus (in-tree RFC 6716 CELT encoder). Encoder availability depends on the GPU driver and installed media components. Windows N editions require the appropriate media components. Desktop Duplication provides the main capture path. The optional monitor/window capture fallback uses Windows Graphics Capture interop available from Windows 10 version 1903. In Display, choose a supported physical resolution or match the viewer's pixel dimensions. Windows keeps the current DPI scaling. Restore returns to the original mode, and closing the last viewer restores temporary changes after a three-second grace period. Virtual displays are supported via 1-click guided installation of the open-source Windows Virtual Display Driver (with Cloudflare R2 mirror and SHA-256 verification).

## Tests

Pass `-UnitTests` (or `-Tests`) when building to compile the Windows CTest unit test suite, then run `ctest` from the build directory:

```powershell
.\windows\build.ps1 -Architecture x64 -UnitTests
ctest --test-dir "$env:LOCALAPPDATA\TailRemoteBuild\build-x64" -C Release --output-on-failure
```

Pass `-HttpTests` to build `tailremote-http-test.exe` for the raw TCP HTTP contract suite in `tests/windows/test_http_contract.py`.

To run the native Win32 panel UI smoke test in an interactive Windows session, run `tests/gui/windows_ui_smoke.ps1`.


## Experimental single-window sessions (development only)

This branch includes a development-only, view-only Windows Graphics Capture
window session. Normal builds do **not** advertise window capture. Enable the
CMake option `-DTAILREMOTE_EXPERIMENTAL_WINDOW_CAPTURE=ON` only for isolated
Windows validation; the feature has not been built or tested on Windows yet.
It requires an unlocked interactive Windows desktop and native WGC support.

The authenticated window picker issues one-time, short-lived selection IDs,
not raw HWNDs. The separate `/api/window-offer` route uses the selected WGC item
and existing encoder/WebRTC pipeline; other windows and monitors are not
substituted when capture fails. Resizing, closing, minimizing, or locking the
selected window ends the session rather than attempting to recapture a changed
HWND. Separate dialogs may need a new selection. The viewer has no keyboard,
mouse, global shortcut, clipboard, file-transfer, or whole-system audio
controls for this mode, and requests to switch its capture source are refused.

Before enabling this option in a release, validate MSVC build and CTest with
both option settings, then use an isolated Windows test host with two synthetic
windows: assert all video belongs to the selected window across covering,
minimizing, resizing, closing/reopening, and locking; verify rejected stale and
cross-peer selection IDs, unauthorized access, audio/input/clipboard and
display-switch requests; verify ordinary desktop streaming remains unchanged.
No third-party capture dependencies are added.
