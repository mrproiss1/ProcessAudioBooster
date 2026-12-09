# ProcessAudioBooster

Lightweight native Windows C++20 system-tray utility that boosts `Spotify.exe` audio past 100% (`0%` to `1000%`) using Windows 10/11 WASAPI Application Loopback (`ActivateAudioInterfaceAsync` + `AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS`) with no virtual audio cables and no third-party libraries.

## Features
- **Spotify Auto-Attach:** Automatically detects `Spotify.exe` audio sessions, attenuates the direct session to 1% (`-40 dB`) to avoid double audio while preserving 32-bit float loopback fidelity, and restores Spotify's original volume on bypass, Spotify exit, or shutdown.
- **Real-Time Audio Engine:** Runs on a dedicated `"Pro Audio"` MMCSS thread (`AvSetMmThreadCharacteristicsW`) with a `tanh` soft-clipper above `0.85` to prevent harsh digital clipping.
- **Minimal Win32 System Tray UI:** Compact popup with live status, clickable numeric gain input (`0`–`1000%`) synced with a slider, enable/bypass toggle, and Windows startup toggle (`HKCU\Software\Microsoft\Windows\CurrentVersion\Run`).

## Build (Windows 10/11 + MSVC + CMake)
```powershell
cmake -S . -B build -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Release
cmake --build build
```
