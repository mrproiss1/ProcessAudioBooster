#include "tray_window.h"
#include "resource.h"

#include <commctrl.h>
#include <shellapi.h>

#include <cwchar>

namespace {

constexpr wchar_t kWindowClassName[] = L"ProcessAudioBoosterTrayWnd";
constexpr UINT kTrayIconId = 1;
constexpr UINT kWmTrayIcon = WM_APP + 1;
constexpr UINT kWmShowPopup = WM_APP + 2;
constexpr UINT kWmApiSetGain = WM_APP + 3;
constexpr UINT kWmApiSetEnabled = WM_APP + 4;
constexpr UINT_PTR kTimerPollId = 1;
constexpr unsigned short kLocalApiPort = 47891;

constexpr int kIdSliderGain = 101;
constexpr int kIdCheckEnable = 102;
constexpr int kIdCheckStartup = 103;
constexpr int kIdBtnExit = 104;
constexpr int kIdEditGain = 105;

constexpr int kMenuOpen = 1001;
constexpr int kMenuToggle = 1002;
constexpr int kMenuStartup = 1003;
constexpr int kMenuExit = 1004;

}  // namespace

TrayWindow::TrayWindow(AppController& controller) : controller_(controller) {}

TrayWindow::~TrayWindow() {
    Destroy();
}

bool TrayWindow::Create(HINSTANCE instance) {
    instance_ = instance;
    taskbarCreatedMsg_ = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &TrayWindow::WndProcSetup;
    wc.hInstance = instance_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = kWindowClassName;
    wc.hIcon = LoadIconW(instance_, MAKEINTRESOURCEW(IDI_APP_ICON));
    wc.hIconSm = static_cast<HICON>(LoadImageW(
        instance_,
        MAKEINTRESOURCEW(IDI_APP_ICON),
        IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON),
        GetSystemMetrics(SM_CYSMICON),
        LR_DEFAULTCOLOR));

    if (!RegisterClassExW(&wc)) {
        return false;
    }

    hwnd_ = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        kWindowClassName,
        L"Spotify Audio Booster",
        WS_POPUP | WS_BORDER,
        0, 0, 300, 180,
        nullptr,
        nullptr,
        instance_,
        this);

    if (!hwnd_) {
        return false;
    }

    dpi_ = GetDpiForWindow(hwnd_);
    if (dpi_ == 0) {
        dpi_ = 96;
    }

    NONCLIENTMETRICSW ncm{};
    ncm.cbSize = sizeof(ncm);
    if (SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, dpi_)) {
        uiFont_ = CreateFontIndirectW(&ncm.lfMessageFont);
    }

    CreateControls();
    LayoutControls();
    SyncControlsFromController();
    AddOrUpdateTrayIcon();
    SetTimer(hwnd_, kTimerPollId, 1000, nullptr);

    apiServer_.Start(
        kLocalApiPort,
        [this]() {
            return BoosterStatusSnapshot{
                controller_.GainPercent(),
                controller_.IsBoostEnabled(),
                controller_.IsAttached(),
            };
        },
        [this](int percent) {
            if (hwnd_) {
                PostMessageW(hwnd_, kWmApiSetGain, static_cast<WPARAM>(percent), 0);
            }
        },
        [this](bool enabled) {
            if (hwnd_) {
                PostMessageW(hwnd_, kWmApiSetEnabled, enabled ? 1 : 0, 0);
            }
        });
    return true;
}

void TrayWindow::Destroy() {
    apiServer_.Stop();
    if (hwnd_) {
        KillTimer(hwnd_, kTimerPollId);
        RemoveTrayIcon();
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    if (uiFont_) {
        DeleteObject(uiFont_);
        uiFont_ = nullptr;
    }
    if (instance_) {
        UnregisterClassW(kWindowClassName, instance_);
        instance_ = nullptr;
    }
}

LRESULT CALLBACK TrayWindow::WndProcSetup(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        auto* self = static_cast<TrayWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&TrayWindow::WndProcThunk));
        return self->HandleMessage(hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK TrayWindow::WndProcThunk(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* self = reinterpret_cast<TrayWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) {
        return self->HandleMessage(hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT TrayWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (taskbarCreatedMsg_ != 0 && msg == taskbarCreatedMsg_) {
        trayAdded_ = false;
        AddOrUpdateTrayIcon();
        return 0;
    }

    switch (msg) {
        case kWmShowPopup: {
            ShowPopup();
            return 0;
        }

        case kWmApiSetGain: {
            controller_.SetGainPercent(static_cast<int>(wParam));
            SyncControlsFromController();
            AddOrUpdateTrayIcon();
            return 0;
        }

        case kWmApiSetEnabled: {
            controller_.SetBoostEnabled(wParam != 0);
            SyncControlsFromController();
            AddOrUpdateTrayIcon();
            return 0;
        }

        case kWmTrayIcon: {
            const UINT event = LOWORD(lParam);
            if (event == WM_LBUTTONUP) {
                if (IsWindowVisible(hwnd_)) {
                    HidePopup();
                } else {
                    ShowPopup();
                }
            } else if (event == WM_RBUTTONUP) {
                ShowContextMenu();
            }
            return 0;
        }

        case WM_COMMAND: {
            const int id = LOWORD(wParam);
            const int code = HIWORD(wParam);
            if (id == kIdEditGain && !updatingUi_) {
                if (code == EN_CHANGE) {
                    ApplyGainFromEdit(false);
                } else if (code == EN_KILLFOCUS) {
                    ApplyGainFromEdit(true);
                }
            } else if (id == IDOK) {
                ApplyGainFromEdit(true);
            } else if (id == kIdCheckEnable && code == BN_CLICKED) {
                const bool checked = (SendMessageW(checkEnable_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                controller_.SetBoostEnabled(checked);
                SyncControlsFromController();
                AddOrUpdateTrayIcon();
            } else if (id == kIdCheckStartup && code == BN_CLICKED) {
                const bool checked = (SendMessageW(checkStartup_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                controller_.SetStartupEnabled(checked);
                SyncControlsFromController();
            } else if (id == kIdBtnExit && code == BN_CLICKED) {
                controller_.Shutdown();
                PostQuitMessage(0);
            }
            return 0;
        }

        case WM_HSCROLL: {
            if (reinterpret_cast<HWND>(lParam) == sliderGain_) {
                const int pos = static_cast<int>(SendMessageW(sliderGain_, TBM_GETPOS, 0, 0));
                controller_.SetGainPercent(pos);
                UpdateGainEdit();
                AddOrUpdateTrayIcon();
            }
            return 0;
        }

        case WM_TIMER: {
            if (wParam == kTimerPollId && controller_.PollTarget()) {
                UpdateStatusLabel();
                AddOrUpdateTrayIcon();
            }
            return 0;
        }

        case WM_ACTIVATE: {
            if (LOWORD(wParam) == WA_INACTIVE) {
                HidePopup();
            }
            return 0;
        }

        case WM_CTLCOLORSTATIC: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetBkMode(hdc, TRANSPARENT);
            return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
        }

        case WM_QUERYENDSESSION:
            return TRUE;

        case WM_ENDSESSION:
        case WM_CLOSE: {
            controller_.Shutdown();
            PostQuitMessage(0);
            return 0;
        }

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

void TrayWindow::CreateControls() {
    auto makeCtrl = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int id) -> HWND {
        HWND h = CreateWindowExW(
            0, cls, text, WS_CHILD | WS_VISIBLE | style,
            0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance_, nullptr);
        if (h && uiFont_) {
            SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(uiFont_), FALSE);
        }
        return h;
    };

    labelStatus_ = makeCtrl(L"STATIC", L"Target: Spotify.exe", 0, 0);
    labelGain_ = makeCtrl(L"STATIC", L"Boost Gain (0-1000):", 0, 0);
    editGain_ = makeCtrl(L"EDIT", L"150", ES_NUMBER | ES_RIGHT | WS_BORDER | WS_TABSTOP, kIdEditGain);
    labelPercent_ = makeCtrl(L"STATIC", L"%", 0, 0);
    sliderGain_ = makeCtrl(TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_AUTOTICKS | WS_TABSTOP, kIdSliderGain);
    checkEnable_ = makeCtrl(L"BUTTON", L"Enable Spotify Boost", BS_AUTOCHECKBOX | WS_TABSTOP, kIdCheckEnable);
    checkStartup_ = makeCtrl(L"BUTTON", L"Run at Windows startup", BS_AUTOCHECKBOX | WS_TABSTOP, kIdCheckStartup);
    btnExit_ = makeCtrl(L"BUTTON", L"Exit", BS_PUSHBUTTON | WS_TABSTOP, kIdBtnExit);

    SendMessageW(editGain_, EM_SETLIMITTEXT, 4, 0);
    SendMessageW(sliderGain_, TBM_SETRANGE, TRUE, MAKELPARAM(0, 1000));
    SendMessageW(sliderGain_, TBM_SETTICFREQ, 100, 0);
    SendMessageW(sliderGain_, TBM_SETPOS, TRUE, controller_.GainPercent());
}

void TrayWindow::LayoutControls() {
    const int pad = ScaleDpi(12);
    const int gap = ScaleDpi(8);
    const int width = ScaleDpi(300);
    const int innerW = width - pad * 2;
    const int rowH = ScaleDpi(24);
    const int labelH = ScaleDpi(18);
    const int sliderH = ScaleDpi(32);

    int y = pad;
    MoveWindow(labelStatus_, pad, y, innerW, labelH, FALSE);
    y += labelH + pad;

    const int editW = ScaleDpi(56);
    const int pctW = ScaleDpi(16);
    const int gainLabelW = innerW - editW - pctW - ScaleDpi(6);
    MoveWindow(labelGain_, pad, y + ScaleDpi(3), gainLabelW, labelH, FALSE);
    MoveWindow(editGain_, pad + gainLabelW + ScaleDpi(2), y, editW, ScaleDpi(22), FALSE);
    MoveWindow(labelPercent_, pad + gainLabelW + editW + ScaleDpi(6), y + ScaleDpi(3), pctW, labelH, FALSE);
    y += ScaleDpi(24) + ScaleDpi(2);

    MoveWindow(sliderGain_, pad, y, innerW, sliderH, FALSE);
    y += sliderH + gap;

    MoveWindow(checkEnable_, pad, y, innerW, rowH, FALSE);
    y += rowH + ScaleDpi(4);

    const int exitW = ScaleDpi(64);
    MoveWindow(checkStartup_, pad, y, innerW - exitW - gap, rowH, FALSE);
    MoveWindow(btnExit_, pad + innerW - exitW, y, exitW, rowH, FALSE);
    y += rowH + pad;

    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, width, y, SWP_NOMOVE | SWP_NOACTIVATE);
}

void TrayWindow::AddOrUpdateTrayIcon() {
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = kWmTrayIcon;
    HICON smallIcon = static_cast<HICON>(LoadImageW(
        instance_,
        MAKEINTRESOURCEW(IDI_APP_ICON),
        IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON),
        GetSystemMetrics(SM_CYSMICON),
        LR_DEFAULTCOLOR));
    nid.hIcon = smallIcon ? smallIcon : LoadIconW(instance_, MAKEINTRESOURCEW(IDI_APP_ICON));

    if (!controller_.IsBoostEnabled()) {
        swprintf_s(nid.szTip, L"Spotify Booster (Bypassed)");
    } else if (controller_.IsAttached()) {
        swprintf_s(nid.szTip, L"Spotify Booster: %d%% (Active)", controller_.GainPercent());
    } else {
        swprintf_s(nid.szTip, L"Spotify Booster: %d%% (Waiting)", controller_.GainPercent());
    }

    const DWORD action = trayAdded_ ? NIM_MODIFY : NIM_ADD;
    if (Shell_NotifyIconW(action, &nid)) {
        trayAdded_ = true;
    }
    if (smallIcon) {
        DestroyIcon(smallIcon);
    }
}

void TrayWindow::RemoveTrayIcon() {
    if (!trayAdded_) {
        return;
    }
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = kTrayIconId;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    trayAdded_ = false;
}

void TrayWindow::ShowPopup() {
    controller_.PollTarget();
    SyncControlsFromController();

    RECT rc{};
    GetWindowRect(hwnd_, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;

    RECT workArea{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    const int margin = ScaleDpi(8);
    const int x = workArea.right - w - margin;
    const int y = workArea.bottom - h - margin;

    SetWindowPos(hwnd_, HWND_TOPMOST, x, y, w, h, SWP_SHOWWINDOW);
    SetForegroundWindow(hwnd_);
}

void TrayWindow::HidePopup() {
    ShowWindow(hwnd_, SW_HIDE);
}

void TrayWindow::ShowContextMenu() {
    HMENU menu = CreatePopupMenu();
    if (!menu) {
        return;
    }
    AppendMenuW(menu, MF_STRING, kMenuOpen, L"Open Controls");
    AppendMenuW(
        menu,
        MF_STRING | (controller_.IsBoostEnabled() ? MF_CHECKED : MF_UNCHECKED),
        kMenuToggle,
        L"Enable Spotify Boost");
    AppendMenuW(
        menu,
        MF_STRING | (controller_.IsStartupEnabled() ? MF_CHECKED : MF_UNCHECKED),
        kMenuStartup,
        L"Run at Windows startup");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuExit, L"Exit");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd_);
    const UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd_, nullptr);
    DestroyMenu(menu);

    if (cmd == kMenuOpen) {
        ShowPopup();
    } else if (cmd == kMenuToggle) {
        controller_.SetBoostEnabled(!controller_.IsBoostEnabled());
        SyncControlsFromController();
        AddOrUpdateTrayIcon();
    } else if (cmd == kMenuStartup) {
        controller_.SetStartupEnabled(!controller_.IsStartupEnabled());
        SyncControlsFromController();
    } else if (cmd == kMenuExit) {
        controller_.Shutdown();
        PostQuitMessage(0);
    }
}

void TrayWindow::UpdateStatusLabel() {
    wchar_t buf[96]{};
    if (!controller_.IsBoostEnabled()) {
        swprintf_s(buf, L"Target: Spotify.exe (Bypassed)");
    } else if (controller_.IsAttached()) {
        swprintf_s(buf, L"Target: Spotify.exe (Active, PID %lu)", controller_.AttachedPid());
    } else {
        swprintf_s(buf, L"Target: Spotify.exe (Waiting for Spotify...)");
    }
    SetWindowTextW(labelStatus_, buf);
}

void TrayWindow::UpdateGainEdit() {
    wchar_t buf[16]{};
    swprintf_s(buf, L"%d", controller_.GainPercent());
    updatingUi_ = true;
    SetWindowTextW(editGain_, buf);
    updatingUi_ = false;
}

void TrayWindow::ApplyGainFromEdit(bool normalizeText) {
    wchar_t buf[16]{};
    GetWindowTextW(editGain_, buf, 16);
    if (buf[0] == L'\0') {
        if (normalizeText) {
            UpdateGainEdit();
        }
        return;
    }

    int val = _wtoi(buf);
    const bool outOfRange = (val < 0 || val > 1000);
    if (val < 0) {
        val = 0;
    } else if (val > 1000) {
        val = 1000;
    }

    controller_.SetGainPercent(val);
    SendMessageW(sliderGain_, TBM_SETPOS, TRUE, controller_.GainPercent());
    AddOrUpdateTrayIcon();

    if (normalizeText || outOfRange) {
        UpdateGainEdit();
        SendMessageW(editGain_, EM_SETSEL, 0, -1);
    }
}

void TrayWindow::SyncControlsFromController() {
    UpdateStatusLabel();
    SendMessageW(sliderGain_, TBM_SETPOS, TRUE, controller_.GainPercent());
    UpdateGainEdit();
    SendMessageW(checkEnable_, BM_SETCHECK, controller_.IsBoostEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(checkStartup_, BM_SETCHECK, controller_.IsStartupEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
}

int TrayWindow::ScaleDpi(int value) const {
    return MulDiv(value, static_cast<int>(dpi_), 96);
}
