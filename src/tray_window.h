#pragma once

#include "app_controller.h"
#include "local_api_server.h"

#include <windows.h>

class TrayWindow {
public:
    explicit TrayWindow(AppController& controller);
    ~TrayWindow();

    TrayWindow(const TrayWindow&) = delete;
    TrayWindow& operator=(const TrayWindow&) = delete;

    bool Create(HINSTANCE instance);
    void Destroy();

private:
    static LRESULT CALLBACK WndProcSetup(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK WndProcThunk(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void CreateControls();
    void LayoutControls();
    void AddOrUpdateTrayIcon();
    void RemoveTrayIcon();
    void ShowPopup();
    void HidePopup();
    void ShowContextMenu();
    void UpdateStatusLabel();
    void UpdateGainEdit();
    void ApplyGainFromEdit(bool normalizeText);
    void SyncControlsFromController();
    int ScaleDpi(int value) const;

    AppController& controller_;
    LocalApiServer apiServer_;
    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    HFONT uiFont_ = nullptr;
    UINT taskbarCreatedMsg_ = 0;
    UINT dpi_ = 96;
    bool trayAdded_ = false;
    bool updatingUi_ = false;

    HWND labelStatus_ = nullptr;
    HWND labelGain_ = nullptr;
    HWND editGain_ = nullptr;
    HWND labelPercent_ = nullptr;
    HWND sliderGain_ = nullptr;
    HWND checkEnable_ = nullptr;
    HWND checkStartup_ = nullptr;
    HWND btnExit_ = nullptr;
};
