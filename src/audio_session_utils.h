#pragma once

#include <windows.h>
#include <string>
#include <vector>

struct AudioProcessInfo {
    DWORD pid = 0;
    std::wstring name;
    bool active = false;
};

// Enumerates running processes that currently hold a non-expired audio session
// on the default multimedia render endpoint.
std::vector<AudioProcessInfo> EnumerateAudioProcesses();

// Finds the best matching PID for a target executable name (e.g. L"Spotify.exe")
// among non-expired audio sessions, preferring an actively playing session.
// Returns 0 if no matching session is found.
DWORD FindAudioProcessPidByName(const wchar_t* exeName);

// Sets master volume (0.0f..1.0f) and mute state on all audio sessions belonging
// to rootPid and its descendant child processes on the default render endpoint.
// If outPreviousVolume is non-null, writes the first matched session's previous volume.
bool SetProcessTreeVolume(DWORD rootPid, float volume, bool mute, float* outPreviousVolume = nullptr);

// Returns true if the given process ID is still running.
bool IsProcessAlive(DWORD pid);
