#pragma once

#include "audio_engine.h"
#include "audio_session_utils.h"

#include <windows.h>
#include <atomic>

class AppController {
public:
    AppController();
    ~AppController();

    AppController(const AppController&) = delete;
    AppController& operator=(const AppController&) = delete;

    void SetBoostEnabled(bool enabled);
    bool IsBoostEnabled() const { return boostEnabled_.load(std::memory_order_acquire); }

    void SetGainPercent(int percent);
    int GainPercent() const { return gainPercent_.load(std::memory_order_acquire); }

    bool IsAttached() const { return mutedPid_.load(std::memory_order_acquire) != 0 && engine_.IsRunning(); }
    DWORD AttachedPid() const { return mutedPid_.load(std::memory_order_acquire); }

    // Polls for Spotify.exe audio sessions, auto-attaching when available
    // and cleaning up when Spotify closes. Returns true if attachment state changed.
    bool PollTarget();

    // Windows startup (HKCU\Software\Microsoft\Windows\CurrentVersion\Run) helpers.
    bool IsStartupEnabled() const;
    bool SetStartupEnabled(bool enabled);

    // Stops audio capture/render and restores original process mute state.
    void Shutdown();

private:
    void LoadSettings();
    void SaveSettings() const;
    void AttachToPid(DWORD pid);
    void Detach();

    AudioEngine engine_;
    std::atomic<DWORD> mutedPid_{0};
    float savedVolume_ = 1.0f;
    std::atomic<bool> boostEnabled_{true};
    bool startupInitialized_ = false;
    std::atomic<int> gainPercent_{150};
};
