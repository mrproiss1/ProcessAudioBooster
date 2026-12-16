#pragma once

#include <windows.h>
#include <atomic>
#include <thread>

// Captures a single process tree's audio via WASAPI Application Loopback,
// applies real-time gain + soft clipping, and renders to the default playback device.
class AudioEngine {
public:
    AudioEngine() = default;
    ~AudioEngine();

    AudioEngine(const AudioEngine&) = delete;
    AudioEngine& operator=(const AudioEngine&) = delete;

    // Starts capturing targetPid and rendering amplified audio.
    // compensationGain scales up an attenuated source session (e.g. 100.0f for 0.01f source volume).
    // Waits until WASAPI capture + render streams have initialized and started.
    bool Start(DWORD targetPid, float compensationGain = 1.0f);

    // Stops the audio thread and releases WASAPI resources.
    void Stop();

    bool IsRunning() const { return running_.load(std::memory_order_acquire); }
    DWORD TargetPid() const { return targetPid_.load(std::memory_order_acquire); }

    // Sets linear gain factor in [0.0f, 10.0f] (0% to 1000%).
    void SetGain(float gain);
    float GetGain() const { return gain_.load(std::memory_order_acquire); }

    // Returns true once if raw loopback samples exceeded the attenuated ceiling,
    // indicating the target process created or reset an un-attenuated audio session.
    bool ConsumeReattenuateRequest() {
        return reattenuateRequested_.exchange(false, std::memory_order_acq_rel);
    }

private:
    void AudioThreadMain(DWORD targetPid, HANDLE initEvent);

    std::atomic<bool> running_{false};
    std::atomic<bool> initOk_{false};
    std::atomic<bool> reattenuateRequested_{false};
    std::atomic<DWORD> targetPid_{0};
    std::atomic<float> gain_{1.0f};
    std::atomic<float> compensationGain_{1.0f};

    HANDLE stopEvent_ = nullptr;
    std::thread worker_;
};
