#pragma once

#include <windows.h>
#include <atomic>
#include <functional>
#include <thread>

struct BoosterStatusSnapshot {
    int gainPercent = 150;
    bool boostEnabled = true;
    bool attached = false;
};

// Lightweight 127.0.0.1-only HTTP bridge for the Spicetify companion extension.
class LocalApiServer {
public:
    using StatusFn = std::function<BoosterStatusSnapshot()>;
    using SetGainFn = std::function<void(int)>;
    using SetEnabledFn = std::function<void(bool)>;

    LocalApiServer() = default;
    ~LocalApiServer();

    LocalApiServer(const LocalApiServer&) = delete;
    LocalApiServer& operator=(const LocalApiServer&) = delete;

    bool Start(unsigned short port, StatusFn getStatus, SetGainFn setGain, SetEnabledFn setEnabled);
    void Stop();

private:
    void ServerThreadMain();
    void HandleClient(uintptr_t clientSock);

    unsigned short port_ = 47891;
    StatusFn getStatus_;
    SetGainFn setGain_;
    SetEnabledFn setEnabled_;

    std::atomic<bool> running_{false};
    std::atomic<uintptr_t> listenSock_{static_cast<uintptr_t>(~0ULL)};
    std::thread worker_;
};
