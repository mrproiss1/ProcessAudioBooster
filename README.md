# ProcessAudioBooster

Lightweight native C++20 per-process Spotify audio booster (`0%` to `1000%`) for **Windows 10/11**, **Linux (PipeWire / PulseAudio)**, and **macOS 14.2+**, with **zero virtual audio cables** and **zero third-party frameworks**.

## Downloads
Download the installer for your OS from the [Releases](https://github.com/mrproiss1/ProcessAudioBooster/releases) page:
- **Windows 10/11 (x64 — Tested):** `ProcessAudioBooster-1.2.0-x64.msi` (recommended), `ProcessAudioBooster-1.2.0-x64-Setup.exe`, or portable `ProcessAudioBooster.exe`
- **Linux (Beta — PipeWire / PulseAudio):** `ProcessAudioBooster-1.2.0-linux-amd64.deb` or `ProcessAudioBooster-1.2.0-linux-x86_64.tar.gz` (after installing `.deb`, run `process-audio-booster &` once or re-login)
- **macOS 14.2+ (Beta — Universal Apple Silicon + Intel):** `ProcessAudioBooster-1.2.0-macos.pkg` or `ProcessAudioBooster-1.2.0-macos.zip` (experimental; unsigned/ad-hoc signed, requires System Audio Recording permission)

## How It Works Per OS (Zero Virtual Cables)
- **Windows 10/11:** Uses WASAPI Application Loopback (`ActivateAudioInterfaceAsync` + `AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS`) on a `"Pro Audio"` MMCSS thread, attenuates Spotify's direct session to `1%` (`-40 dB`), applies `100x * gain` with a `tanh` soft-clipper and real-time anti-spike guard, and renders to the default playback device.
- **Linux (PipeWire / PulseAudio):** Connects directly to `libpulse` (`pipewire-pulse` or PulseAudio) and boosts only Spotify's `sink-input` volume natively (`0%`–`1000%`) with zero added latency.
- **macOS 14.2+:** Uses Apple's native Core Audio Process Tap (`AudioHardwareCreateProcessTap` + `CATapDescription` with `CATapMuted`) inside a private Core Audio Aggregate Device IOProc with soft-clipping and a menu-bar icon. *(First run prompts once for macOS System Audio Recording permission.)*

All three platforms run the same `127.0.0.1:47891` localhost bridge so the **[Spotify Audio Booster](https://github.com/mrproiss1/spicetify-audio-booster)** Spicetify Marketplace extension works identically across Windows, Linux, and macOS.

## Build From Source
- **Windows (MSVC + CMake):**
  ```powershell
  cmake -S . -B build -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Release
  cmake --build build
  ```
- **Linux (g++ / CMake / libpulse-dev):**
  ```bash
  cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
  cmake --build build
  ```
- **macOS 14.2+ (Xcode CLT + CMake):**
  ```bash
  cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_DEPLOYMENT_TARGET=14.2
  cmake --build build
  ```
