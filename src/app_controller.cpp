#include "app_controller.h"

#include <algorithm>
#include <string>

namespace {

constexpr wchar_t kTargetExeName[] = L"Spotify.exe";
constexpr wchar_t kAppRegKey[] = L"Software\\ProcessAudioBooster";
constexpr wchar_t kRunRegKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValueName[] = L"ProcessAudioBooster";

std::wstring GetCurrentExecutablePath() {
    wchar_t buffer[MAX_PATH] = {};
    const DWORD len = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return {};
    }
    return std::wstring(buffer, len);
}

}  // namespace

AppController::AppController() {
    LoadSettings();
    engine_.SetGain(static_cast<float>(gainPercent_) / 100.0f);
    if (!startupInitialized_) {
        SetStartupEnabled(true);
        startupInitialized_ = true;
        SaveSettings();
    } else if (IsStartupEnabled()) {
        // Keep startup path synced if the executable moved (e.g. after install).
        SetStartupEnabled(true);
    }
    if (boostEnabled_) {
        PollTarget();
    }
}

AppController::~AppController() {
    Shutdown();
}

void AppController::SetBoostEnabled(bool enabled) {
    if (boostEnabled_ == enabled) {
        return;
    }
    boostEnabled_ = enabled;
    SaveSettings();

    if (!boostEnabled_) {
        Detach();
    } else {
        PollTarget();
    }
}

void AppController::SetGainPercent(int percent) {
    const int clamped = std::clamp(percent, 0, 1000);
    if (gainPercent_.load(std::memory_order_acquire) == clamped) {
        return;
    }
    gainPercent_.store(clamped, std::memory_order_release);
    engine_.SetGain(static_cast<float>(clamped) / 100.0f);
    SaveSettings();
}

bool AppController::PollTarget() {
    if (!boostEnabled_) {
        if (mutedPid_ != 0 || engine_.IsRunning()) {
            Detach();
            return true;
        }
        return false;
    }

    if (mutedPid_ != 0) {
        if (!IsProcessAlive(mutedPid_) || !engine_.IsRunning()) {
            Detach();
            // Immediately check if another Spotify audio process is already active.
            const DWORD nextPid = FindAudioProcessPidByName(kTargetExeName);
            if (nextPid != 0) {
                AttachToPid(nextPid);
            }
            return true;
        }
        if (engine_.ConsumeReattenuateRequest()) {
            SetProcessTreeVolume(mutedPid_.load(std::memory_order_acquire), 0.01f, false, nullptr);
        }
        return false;
    }

    const DWORD spotifyPid = FindAudioProcessPidByName(kTargetExeName);
    if (spotifyPid != 0) {
        AttachToPid(spotifyPid);
        return mutedPid_ != 0;
    }

    return false;
}

bool AppController::IsStartupEnabled() const {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegKey, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) {
        return false;
    }

    DWORD type = 0;
    DWORD size = 0;
    const LONG res = RegQueryValueExW(key, kRunValueName, nullptr, &type, nullptr, &size);
    RegCloseKey(key);
    return (res == ERROR_SUCCESS && type == REG_SZ && size > sizeof(wchar_t));
}

bool AppController::SetStartupEnabled(bool enabled) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(
            HKEY_CURRENT_USER,
            kRunRegKey,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &key,
            nullptr) != ERROR_SUCCESS) {
        return false;
    }

    bool ok = false;
    if (enabled) {
        const std::wstring exePath = GetCurrentExecutablePath();
        if (!exePath.empty()) {
            const std::wstring quoted = L"\"" + exePath + L"\"";
            const DWORD bytes = static_cast<DWORD>((quoted.size() + 1) * sizeof(wchar_t));
            ok = (RegSetValueExW(
                      key,
                      kRunValueName,
                      0,
                      REG_SZ,
                      reinterpret_cast<const BYTE*>(quoted.c_str()),
                      bytes) == ERROR_SUCCESS);
        }
    } else {
        const LONG res = RegDeleteValueW(key, kRunValueName);
        ok = (res == ERROR_SUCCESS || res == ERROR_FILE_NOT_FOUND);
    }

    RegCloseKey(key);
    return ok;
}

void AppController::Shutdown() {
    Detach();
}

void AppController::LoadSettings() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kAppRegKey, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) {
        return;
    }

    DWORD val = 0;
    DWORD size = sizeof(val);
    DWORD type = 0;
    if (RegQueryValueExW(key, L"GainPercent", nullptr, &type, reinterpret_cast<BYTE*>(&val), &size) == ERROR_SUCCESS &&
        type == REG_DWORD) {
        gainPercent_ = std::clamp(static_cast<int>(val), 0, 1000);
    }

    size = sizeof(val);
    if (RegQueryValueExW(key, L"BoostEnabled", nullptr, &type, reinterpret_cast<BYTE*>(&val), &size) == ERROR_SUCCESS &&
        type == REG_DWORD) {
        boostEnabled_ = (val != 0);
    }

    size = sizeof(val);
    if (RegQueryValueExW(key, L"StartupInitialized", nullptr, &type, reinterpret_cast<BYTE*>(&val), &size) == ERROR_SUCCESS &&
        type == REG_DWORD) {
        startupInitialized_ = (val != 0);
    }

    RegCloseKey(key);
}

void AppController::SaveSettings() const {
    HKEY key = nullptr;
    if (RegCreateKeyExW(
            HKEY_CURRENT_USER,
            kAppRegKey,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &key,
            nullptr) != ERROR_SUCCESS) {
        return;
    }

    const DWORD gain = static_cast<DWORD>(gainPercent_.load(std::memory_order_acquire));
    const DWORD enabled = boostEnabled_.load(std::memory_order_acquire) ? 1u : 0u;
    const DWORD startupInit = startupInitialized_ ? 1u : 0u;
    RegSetValueExW(key, L"GainPercent", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&gain), sizeof(gain));
    RegSetValueExW(key, L"BoostEnabled", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&enabled), sizeof(enabled));
    RegSetValueExW(key, L"StartupInitialized", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&startupInit), sizeof(startupInit));
    RegCloseKey(key);
}

void AppController::AttachToPid(DWORD pid) {
    Detach();
    if (pid == 0 || !IsProcessAlive(pid)) {
        return;
    }

    // Windows WASAPI Process Loopback taps post-ISimpleAudioVolume, so SetMute(TRUE)
    // silences the loopback stream. Attenuating the target session to 1% (-40 dB) keeps
    // the direct output inaudible while preserving full 32-bit float mantissa precision,
    // which AudioEngine compensates by 100x before applying user boost gain.
    //
    // IMPORTANT: Attenuate Spotify FIRST and wait for Windows' internal session volume
    // ramp to settle before starting the 100x-compensated loopback engine, otherwise
    // the first ~200ms of un-attenuated audio would be multiplied by 100x.
    constexpr float kAttenuatedVolume = 0.01f;
    constexpr float kCompensationGain = 1.0f / kAttenuatedVolume;

    float prevVol = 1.0f;
    if (!SetProcessTreeVolume(pid, kAttenuatedVolume, false, &prevVol)) {
        return;
    }
    savedVolume_ = (prevVol > 0.02f) ? prevVol : 1.0f;

    // Allow Windows Audio Engine's volume ramp (~50-120ms) to fully settle to 0.01f.
    Sleep(150);

    engine_.SetGain(static_cast<float>(gainPercent_.load(std::memory_order_acquire)) / 100.0f);
    if (!engine_.Start(pid, kCompensationGain)) {
        SetProcessTreeVolume(pid, savedVolume_, false, nullptr);
        savedVolume_ = 1.0f;
        return;
    }

    mutedPid_.store(pid, std::memory_order_release);
}

void AppController::Detach() {
    engine_.Stop();
    const DWORD pid = mutedPid_.exchange(0, std::memory_order_acq_rel);
    if (pid != 0) {
        SetProcessTreeVolume(pid, savedVolume_, false, nullptr);
        savedVolume_ = 1.0f;
    }
}
