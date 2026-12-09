#include "app_controller.h"
#include "tray_window.h"

#include <windows.h>
#include <commctrl.h>
#include <objbase.h>

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    HANDLE singleInstanceMutex = CreateMutexW(nullptr, TRUE, L"Local\\ProcessAudioBooster_SingleInstance");
    if (singleInstanceMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(L"ProcessAudioBoosterTrayWnd", nullptr);
        if (existing) {
            PostMessageW(existing, WM_APP + 2, 0, 0);
        }
        CloseHandle(singleInstanceMutex);
        return 0;
    }

    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (FAILED(coHr)) {
        if (singleInstanceMutex) {
            CloseHandle(singleInstanceMutex);
        }
        return 1;
    }

    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_BAR_CLASSES | ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);

    {
        AppController controller;
        TrayWindow tray(controller);
        if (!tray.Create(instance)) {
            CoUninitialize();
            if (singleInstanceMutex) {
                CloseHandle(singleInstanceMutex);
            }
            return 1;
        }

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (!IsDialogMessageW(GetActiveWindow(), &msg)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }

        controller.Shutdown();
    }

    CoUninitialize();
    if (singleInstanceMutex) {
        CloseHandle(singleInstanceMutex);
    }
    return 0;
}
