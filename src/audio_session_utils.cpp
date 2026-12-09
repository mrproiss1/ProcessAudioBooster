#include "audio_session_utils.h"

#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <tlhelp32.h>
#include <wrl/client.h>

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

using Microsoft::WRL::ComPtr;

namespace {

std::wstring GetProcessExecutableName(DWORD pid) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) {
        return {};
    }

    wchar_t buffer[MAX_PATH] = {};
    DWORD size = MAX_PATH;
    std::wstring result;
    if (QueryFullProcessImageNameW(process, 0, buffer, &size) && size > 0) {
        std::wstring fullPath(buffer, size);
        const size_t slash = fullPath.find_last_of(L"\\/");
        result = (slash != std::wstring::npos) ? fullPath.substr(slash + 1) : fullPath;
    }
    CloseHandle(process);
    return result;
}

std::unordered_set<DWORD> CollectProcessTreePids(DWORD rootPid) {
    std::unordered_set<DWORD> pids;
    if (rootPid == 0) {
        return pids;
    }
    pids.insert(rootPid);

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return pids;
    }

    std::unordered_map<DWORD, std::vector<DWORD>> children;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            children[entry.th32ParentProcessID].push_back(entry.th32ProcessID);
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);

    std::vector<DWORD> stack{rootPid};
    while (!stack.empty()) {
        const DWORD current = stack.back();
        stack.pop_back();
        const auto it = children.find(current);
        if (it == children.end()) {
            continue;
        }
        for (DWORD child : it->second) {
            if (pids.insert(child).second) {
                stack.push_back(child);
            }
        }
    }

    return pids;
}

HRESULT OpenDefaultSessionEnumerator(ComPtr<IAudioSessionEnumerator>& outEnum) {
    ComPtr<IMMDeviceEnumerator> deviceEnum;
    HRESULT hr = CoCreateInstance(
        __uuidof(MMDeviceEnumerator),
        nullptr,
        CLSCTX_ALL,
        IID_PPV_ARGS(&deviceEnum));
    if (FAILED(hr)) {
        return hr;
    }

    ComPtr<IMMDevice> device;
    hr = deviceEnum->GetDefaultAudioEndpoint(eRender, eConsole, &device);
    if (FAILED(hr)) {
        return hr;
    }

    ComPtr<IAudioSessionManager2> sessionMgr;
    hr = device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, &sessionMgr);
    if (FAILED(hr)) {
        return hr;
    }

    return sessionMgr->GetSessionEnumerator(&outEnum);
}

}  // namespace

std::vector<AudioProcessInfo> EnumerateAudioProcesses() {
    std::vector<AudioProcessInfo> results;
    ComPtr<IAudioSessionEnumerator> sessionEnum;
    if (FAILED(OpenDefaultSessionEnumerator(sessionEnum)) || !sessionEnum) {
        return results;
    }

    int count = 0;
    if (FAILED(sessionEnum->GetCount(&count))) {
        return results;
    }

    const DWORD selfPid = GetCurrentProcessId();
    std::unordered_map<DWORD, AudioProcessInfo> byPid;

    for (int i = 0; i < count; ++i) {
        ComPtr<IAudioSessionControl> control;
        if (FAILED(sessionEnum->GetSession(i, &control)) || !control) {
            continue;
        }

        ComPtr<IAudioSessionControl2> control2;
        if (FAILED(control.As(&control2)) || !control2) {
            continue;
        }

        DWORD pid = 0;
        if (FAILED(control2->GetProcessId(&pid)) || pid == 0 || pid == selfPid) {
            continue;
        }

        AudioSessionState state = AudioSessionStateInactive;
        if (FAILED(control->GetState(&state)) || state == AudioSessionStateExpired) {
            continue;
        }

        const bool isActive = (state == AudioSessionStateActive);
        auto it = byPid.find(pid);
        if (it != byPid.end()) {
            it->second.active = it->second.active || isActive;
            continue;
        }

        std::wstring exeName = GetProcessExecutableName(pid);
        if (exeName.empty()) {
            continue;
        }

        byPid.emplace(pid, AudioProcessInfo{pid, std::move(exeName), isActive});
    }

    results.reserve(byPid.size());
    for (auto& [pid, info] : byPid) {
        results.push_back(std::move(info));
    }

    std::sort(results.begin(), results.end(), [](const AudioProcessInfo& a, const AudioProcessInfo& b) {
        if (a.active != b.active) {
            return a.active > b.active;
        }
        const int cmp = _wcsicmp(a.name.c_str(), b.name.c_str());
        if (cmp != 0) {
            return cmp < 0;
        }
        return a.pid < b.pid;
    });

    return results;
}

DWORD FindAudioProcessPidByName(const wchar_t* exeName) {
    if (!exeName || exeName[0] == L'\0') {
        return 0;
    }
    const auto processes = EnumerateAudioProcesses();
    DWORD fallbackPid = 0;
    for (const auto& proc : processes) {
        if (_wcsicmp(proc.name.c_str(), exeName) == 0) {
            if (proc.active) {
                return proc.pid;
            }
            if (fallbackPid == 0) {
                fallbackPid = proc.pid;
            }
        }
    }
    return fallbackPid;
}

bool SetProcessTreeVolume(DWORD rootPid, float volume, bool mute, float* outPreviousVolume) {
    if (rootPid == 0) {
        return false;
    }

    const float clampedVol = std::clamp(volume, 0.0f, 1.0f);
    const std::unordered_set<DWORD> targetPids = CollectProcessTreePids(rootPid);
    ComPtr<IAudioSessionEnumerator> sessionEnum;
    if (FAILED(OpenDefaultSessionEnumerator(sessionEnum)) || !sessionEnum) {
        return false;
    }

    int count = 0;
    if (FAILED(sessionEnum->GetCount(&count))) {
        return false;
    }

    bool modifiedAny = false;
    bool capturedPrev = false;
    for (int i = 0; i < count; ++i) {
        ComPtr<IAudioSessionControl> control;
        if (FAILED(sessionEnum->GetSession(i, &control)) || !control) {
            continue;
        }

        ComPtr<IAudioSessionControl2> control2;
        if (FAILED(control.As(&control2)) || !control2) {
            continue;
        }

        DWORD pid = 0;
        if (FAILED(control2->GetProcessId(&pid)) || !targetPids.contains(pid)) {
            continue;
        }

        ComPtr<ISimpleAudioVolume> simpleVol;
        if (SUCCEEDED(control.As(&simpleVol)) && simpleVol) {
            if (outPreviousVolume && !capturedPrev) {
                float prev = 1.0f;
                if (SUCCEEDED(simpleVol->GetMasterVolume(&prev))) {
                    *outPreviousVolume = prev;
                    capturedPrev = true;
                }
            }
            const HRESULT hrMute = simpleVol->SetMute(mute ? TRUE : FALSE, nullptr);
            const HRESULT hrVol = simpleVol->SetMasterVolume(clampedVol, nullptr);
            if (SUCCEEDED(hrMute) || SUCCEEDED(hrVol)) {
                modifiedAny = true;
            }
        }
    }

    return modifiedAny;
}

bool IsProcessAlive(DWORD pid) {
    if (pid == 0) {
        return false;
    }
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!process) {
        return false;
    }
    const DWORD waitResult = WaitForSingleObject(process, 0);
    CloseHandle(process);
    return waitResult == WAIT_TIMEOUT;
}
