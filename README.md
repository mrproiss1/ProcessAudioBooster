# ProcessAudioBooster

Lightweight native Windows C++20 system-tray utility that boosts `Spotify.exe` audio past 100% (`0%` to `1000%`) using Windows 10/11 WASAPI Application Loopback (`ActivateAudioInterfaceAsync` + `AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS`) with no virtual audio cables and no third-party libraries.

## Download & Install
Download either installer from the [Releases](https://github.com/mrproiss1/ProcessAudioBooster/releases) page:
- **MSI Installer:** `ProcessAudioBooster-1.0.0-x64.msi`
- **EXE Installer:** `ProcessAudioBooster-1.0.0-x64-Setup.exe`
- **Portable EXE:** `ProcessAudioBooster.exe`

## Where to Access It After Installing
After running either the `.msi` or `.exe` installer, **Process Audio Booster** installs to `%LOCALAPPDATA%\Programs\ProcessAudioBooster`, starts automatically, and registers itself to run on Windows reboot.

1. **System Tray (bottom-right taskbar):** Click the green speaker icon in the Windows system tray (check the `^` hidden icons arrow if it is collapsed).
   - **Left-click** to open the compact control popup (`0%`–`1000%` slider + clickable numeric input, enable/bypass toggle, startup toggle, Exit).
   - **Right-click** for the quick context menu.
2. **Windows Search / Start Menu:** Press the Windows key, type **Process Audio Booster**, and click the shortcut. If it is already running in the tray, opening the shortcut pops the volume controls straight up.

## Features
- **Spotify Auto-Attach:** Automatically detects `Spotify.exe` audio sessions, attenuates the direct session to 1% (`-40 dB`) to avoid double audio while preserving 32-bit float loopback fidelity, and restores Spotify's original volume on bypass, Spotify exit, or shutdown.
- **Persistent Settings:** Remembers your boost level (`0%`–`1000%`) and enable state across restarts and reboots (`HKCU\Software\ProcessAudioBooster`).
- **Real-Time Audio Engine:** Runs on a dedicated `"Pro Audio"` MMCSS thread (`AvSetMmThreadCharacteristicsW`) with a `tanh` soft-clipper above `0.85` and automatic recovery if the default audio device changes.

## Build From Source (Windows 10/11 + MSVC + CMake)
```powershell
cmake -S . -B build -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Release
cmake --build build
```
