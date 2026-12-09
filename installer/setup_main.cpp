#include "setup_resource.h"

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;

namespace {

constexpr wchar_t kAppName[] = L"Process Audio Booster";
constexpr wchar_t kExeName[] = L"ProcessAudioBooster.exe";
constexpr wchar_t kUninstallExeName[] = L"Uninstall.exe";
constexpr wchar_t kTrayWndClass[] = L"ProcessAudioBoosterTrayWnd";
constexpr wchar_t kRunRegKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValueName[] = L"ProcessAudioBooster";
constexpr wchar_t kUninstallRegKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\ProcessAudioBooster";
constexpr wchar_t kVersion[] = L"1.0.0";

std::wstring GetKnownFolder(REFKNOWNFOLDERID id) {
    PWSTR raw = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &raw)) && raw) {
        out = raw;
        CoTaskMemFree(raw);
    }
    return out;
}

std::wstring GetSelfPath() {
    wchar_t buf[MAX_PATH] = {};
    const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return (len > 0 && len < MAX_PATH) ? std::wstring(buf, len) : std::wstring{};
}

void StopRunningApp() {
    HWND hwnd = FindWindowW(kTrayWndClass, nullptr);
    if (hwnd) {
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
        for (int i = 0; i < 20; ++i) {
            Sleep(100);
            if (!FindWindowW(kTrayWndClass, nullptr)) {
                break;
            }
        }
    }
}

bool ExtractPayload(const fs::path& destExe) {
    HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_PAYLOAD_EXE), RT_RCDATA);
    if (!res) {
        return false;
    }
    HGLOBAL loaded = LoadResource(nullptr, res);
    if (!loaded) {
        return false;
    }
    const void* data = LockResource(loaded);
    const DWORD size = SizeofResource(nullptr, res);
    if (!data || size == 0) {
        return false;
    }

    std::ofstream out(destExe, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    return out.good();
}

bool CreateStartMenuShortcut(const fs::path& targetExe, const fs::path& shortcutPath) {
    IShellLinkW* link = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link));
    if (FAILED(hr) || !link) {
        return false;
    }

    link->SetPath(targetExe.c_str());
    link->SetWorkingDirectory(targetExe.parent_path().c_str());
    link->SetDescription(L"Spotify Per-Process WASAPI Audio Booster");
    link->SetIconLocation(targetExe.c_str(), 0);

    IPersistFile* pf = nullptr;
    hr = link->QueryInterface(IID_PPV_ARGS(&pf));
    if (SUCCEEDED(hr) && pf) {
        hr = pf->Save(shortcutPath.c_str(), TRUE);
        pf->Release();
    }
    link->Release();
    return SUCCEEDED(hr);
}

void SetRegString(HKEY root, const wchar_t* subKey, const wchar_t* name, const std::wstring& value) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(root, subKey, 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &key, nullptr) == ERROR_SUCCESS) {
        const DWORD bytes = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
        RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()), bytes);
        RegCloseKey(key);
    }
}

void DeleteRegValue(HKEY root, const wchar_t* subKey, const wchar_t* name) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, subKey, 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS) {
        RegDeleteValueW(key, name);
        RegCloseKey(key);
    }
}

int DoUninstall() {
    StopRunningApp();

    const fs::path localAppData = GetKnownFolder(FOLDERID_LocalAppData);
    const fs::path installDir = localAppData / L"Programs" / L"ProcessAudioBooster";
    const fs::path startMenu = GetKnownFolder(FOLDERID_Programs);
    const fs::path shortcut = startMenu / L"Process Audio Booster.lnk";

    std::error_code ec;
    fs::remove(shortcut, ec);
    fs::remove(installDir / kExeName, ec);
    DeleteRegValue(HKEY_CURRENT_USER, kRunRegKey, kRunValueName);
    RegDeleteTreeW(HKEY_CURRENT_USER, kUninstallRegKey);

    // Schedule removal of Uninstall.exe and folder after this process exits.
    const std::wstring cmd = L"/c ping 127.0.0.1 -n 2 >nul & rmdir /s /q \"" + installDir.wstring() + L"\"";
    ShellExecuteW(nullptr, L"open", L"cmd.exe", cmd.c_str(), nullptr, SW_HIDE);

    MessageBoxW(
        nullptr,
        L"Process Audio Booster has been uninstalled.",
        kAppName,
        MB_OK | MB_ICONINFORMATION);
    return 0;
}

int DoInstall() {
    const fs::path localAppData = GetKnownFolder(FOLDERID_LocalAppData);
    const fs::path startMenu = GetKnownFolder(FOLDERID_Programs);
    if (localAppData.empty() || startMenu.empty()) {
        MessageBoxW(nullptr, L"Could not resolve user installation folders.", kAppName, MB_OK | MB_ICONERROR);
        return 1;
    }

    StopRunningApp();

    const fs::path installDir = localAppData / L"Programs" / L"ProcessAudioBooster";
    const fs::path installedExe = installDir / kExeName;
    const fs::path uninstallerExe = installDir / kUninstallExeName;
    const fs::path shortcutPath = startMenu / L"Process Audio Booster.lnk";

    std::error_code ec;
    fs::create_directories(installDir, ec);
    if (!ExtractPayload(installedExe)) {
        MessageBoxW(
            nullptr,
            L"Failed to extract ProcessAudioBooster.exe. Please close any running instance and try again.",
            kAppName,
            MB_OK | MB_ICONERROR);
        return 1;
    }

    const std::wstring selfPath = GetSelfPath();
    if (!selfPath.empty() && fs::path(selfPath) != uninstallerExe) {
        fs::copy_file(selfPath, uninstallerExe, fs::copy_options::overwrite_existing, ec);
    }

    CreateStartMenuShortcut(installedExe, shortcutPath);

    // Register startup on reboot.
    SetRegString(HKEY_CURRENT_USER, kRunRegKey, kRunValueName, L"\"" + installedExe.wstring() + L"\"");

    // Register in Windows Installed Apps / Add or Remove Programs.
    SetRegString(HKEY_CURRENT_USER, kUninstallRegKey, L"DisplayName", kAppName);
    SetRegString(HKEY_CURRENT_USER, kUninstallRegKey, L"DisplayVersion", kVersion);
    SetRegString(HKEY_CURRENT_USER, kUninstallRegKey, L"Publisher", L"mrproiss1");
    SetRegString(HKEY_CURRENT_USER, kUninstallRegKey, L"InstallLocation", installDir.wstring());
    SetRegString(HKEY_CURRENT_USER, kUninstallRegKey, L"DisplayIcon", installedExe.wstring() + L",0");
    SetRegString(HKEY_CURRENT_USER, kUninstallRegKey, L"UninstallString", L"\"" + uninstallerExe.wstring() + L"\" --uninstall");

    // Launch immediately.
    ShellExecuteW(nullptr, L"open", installedExe.c_str(), nullptr, installDir.c_str(), SW_SHOWNORMAL);

    const std::wstring msg =
        L"Process Audio Booster has been installed and started.\n\n"
        L"Where to access it:\n"
        L"1. System Tray (bottom-right taskbar): Left-click the green speaker icon to adjust boost (0% - 1000%), or right-click for quick controls.\n"
        L"2. Start Menu: Search for \"Process Audio Booster\" anytime.\n\n"
        L"It will also start automatically on Windows reboot and remember your boost level.";

    MessageBoxW(nullptr, msg.c_str(), kAppName, MB_OK | MB_ICONINFORMATION);
    return 0;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR cmdLine, int) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const bool isUninstall = (cmdLine && wcsstr(cmdLine, L"--uninstall") != nullptr);
    const int result = isUninstall ? DoUninstall() : DoInstall();
    CoUninitialize();
    return result;
}
