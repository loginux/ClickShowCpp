#include <windows.h>
#include <objidl.h>
#include <oaidl.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <gdiplus.h>
#include <objbase.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cwchar>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "resource.h"
#include "version.h"
#include "settings.h"
#include "counts.h"
#include "input.h"
#include "overlay.h"
#include "util.h"

namespace {

constexpr UINT_PTR kTimerSave = 2;
constexpr UINT_PTR kTimerCounts = 3;
constexpr UINT_PTR kTimerScreenshot = 4;
constexpr UINT_PTR kTimerRefreshCounts = 5;
// Interactive screenshot tools can stay open longer than a PrintScreen blink.
constexpr UINT kScreenshotHideMs = 5000;

constexpr UINT kTrayMessage = WM_APP + 1;

constexpr wchar_t kHomepageUrl[] = L"https://github.com/loginux/ClickShowCpp";
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValue[] = L"ClickShowCpp";

// Control IDs indexed by clickshow::ButtonIndex. Keeping these tables next to
// the button constants means adding a button only requires one edit per row.
constexpr UINT kColorButtonIds[clickshow::kButtonCount] = {
    IDC_BTN_COLOR_LEFT, IDC_BTN_COLOR_MIDDLE, IDC_BTN_COLOR_RIGHT,
    IDC_BTN_COLOR_X1, IDC_BTN_COLOR_X2,
};
constexpr UINT kButtonCheckboxIds[clickshow::kButtonCount] = {
    IDC_CHK_BTN_LEFT, IDC_CHK_BTN_MIDDLE, IDC_CHK_BTN_RIGHT,
    IDC_CHK_BTN_X1, IDC_CHK_BTN_X2,
};

HINSTANCE g_instance = nullptr;
HWND g_mainWindow = nullptr;
// LoadImageW copies; DestroyIcon is ours to call. WM_SETICON does not take
// ownership, and Windows does not free window icons on destruction.
HICON g_mainBigIcon = nullptr;
HICON g_mainSmallIcon = nullptr;
HMENU g_trayMenu = nullptr;
NOTIFYICONDATAW g_trayIcon{};
bool g_trayIconAdded = false;
bool g_trayIconOwned = false;
std::atomic<bool> g_exiting{false};
std::atomic<bool> g_shuttingDown{false};
bool g_saveFailureNotified = false;
UINT g_taskbarCreatedMessage = 0;
ULONG_PTR g_gdiplusToken = 0;

clickshow::Settings g_settings;
clickshow::SettingsStore g_settingsStore;
clickshow::CountStore g_counts;
clickshow::KeyCountStore g_keyCounts;
clickshow::Overlay g_overlay;
HWND g_countInfoWindow = nullptr;
HWND g_keyFrequencyWindow = nullptr;
int g_keyFrequencyLimit = 5;
clickshow::RawInput g_rawInput;

struct ButtonState {
    bool down = false;
    POINT point{};
    ULONGLONG tick = 0;
};

ButtonState g_buttonStates[clickshow::kButtonCount]{};

void SaveSettingsOnly();
void SaveCountsOnly();
void NotifySaveFailure();
void UpdateCountsUi();
void UpdateCountTexts(HWND window);
void ScheduleSave();
void SetControlsFromSettings();
void CenterWindowOnNearestMonitor(HWND window);
void SetSafeDefaultButton(HWND window);
void ShowKeyFrequency();
void ShowMainWindow();
void ExitApplication();
void OnInputButton(clickshow::InputButton button, bool down, POINT point);
void OnInputMove(POINT point);
void OnPrintScreen();
void OnInputKey(BYTE vkey);
void SaveCountsOnly();
bool IsAutoStartEnabled();
bool SetAutoStart(bool enable);
void AddTrayIcon();
void RemoveTrayIcon();
int ColorButtonIndex(UINT controlId);
int CheckboxButtonIndex(UINT controlId);
bool IsLightColor(COLORREF color);
void DrawColorButton(const DRAWITEMSTRUCT* item);
void ChooseColorForButton(UINT controlId);

void NotifySaveFailure() {
    if (g_saveFailureNotified || g_shuttingDown.load() || g_exiting.load()) {
        return;
    }
    g_saveFailureNotified = true;
    MessageBoxW(g_mainWindow, L"设置或计数保存失败，本次改动可能不会保留。", L"ClickShow",
                MB_OK | MB_ICONWARNING | MB_TOPMOST);
}

void SaveSettingsOnly() {
    if (!g_settingsStore.Save(g_settings)) {
        clickshow::LogError(L"SaveSettings", L"写入设置失败");
        NotifySaveFailure();
    }
}

void SaveCountsOnly() {
    if (!g_counts.Save()) {
        clickshow::LogError(L"SaveCounts", L"写入计数失败");
        NotifySaveFailure();
    }
    if (!g_keyCounts.Save()) {
        clickshow::LogError(L"SaveKeyCounts", L"写入键盘计数失败");
        NotifySaveFailure();
    }
}

void UpdateCountsUi() {
    if (g_mainWindow == nullptr || !IsWindowVisible(g_mainWindow)) {
        return;
    }

    // Counts only make sense while their feature is enabled: when the user turns
    // mouse/keyboard counting off, hide the matching labels instead of showing
    // stale numbers. Shown/hidden together so the grid never shifts per-row.
    static constexpr int kMouseCountIds[] = {
        IDC_LBL_MOUSETOTAL, IDC_TXT_MOUSETOTAL, IDC_BTN_RESET_MOUSECOUNT,
        IDC_TXT_BTN_LEFT, IDC_TXT_BTN_MIDDLE,
        IDC_TXT_BTN_RIGHT, IDC_TXT_BTN_X1, IDC_TXT_BTN_X2,
    };
    const int mouseCmd = g_settings.enableClickCount ? SW_SHOW : SW_HIDE;
    for (int id : kMouseCountIds) {
        ShowWindow(GetDlgItem(g_mainWindow, id), mouseCmd);
    }
    const int keyCmd = g_settings.enableKeyboardCount ? SW_SHOW : SW_HIDE;
    ShowWindow(GetDlgItem(g_mainWindow, IDC_LBL_KEYTOTAL), keyCmd);
    ShowWindow(GetDlgItem(g_mainWindow, IDC_TXT_KEYTOTAL), keyCmd);
    ShowWindow(GetDlgItem(g_mainWindow, IDC_BTN_RESET_KEYCOUNT), keyCmd);

    UpdateCountTexts(g_mainWindow);
}

void ScheduleSave() {
    if (g_mainWindow != nullptr) {
        // Re-arming the same timer id resets the 100 ms window, so a slider
        // drag or rapid toggling produces a single write after it settles.
        SetTimer(g_mainWindow, kTimerSave, 100, nullptr);
    }
}

void SetControlsFromSettings() {
    if (g_mainWindow == nullptr) {
        return;
    }

    auto setCheck = [&](int controlId, bool value) {
        CheckDlgButton(g_mainWindow, controlId, value ? BST_CHECKED : BST_UNCHECKED);
    };
    setCheck(IDC_CHK_CIRCLE, g_settings.enableClickCircle);
    setCheck(IDC_CHK_HOVER, g_settings.enableHoverDot);
    setCheck(IDC_CHK_COUNT, g_settings.enableClickCount);
    setCheck(IDC_CHK_KEYCOUNT, g_settings.enableKeyboardCount);
    setCheck(IDC_CHK_AUTOSTART, IsAutoStartEnabled());

    auto setSlider = [&](int controlId, int value, int minimum, int maximum) {
        SendDlgItemMessageW(g_mainWindow, controlId, TBM_SETRANGE, TRUE, MAKELPARAM(minimum, maximum));
        SendDlgItemMessageW(g_mainWindow, controlId, TBM_SETTICFREQ, 10, 0);
        SendDlgItemMessageW(g_mainWindow, controlId, TBM_SETPOS, TRUE, value);
    };
    setSlider(IDC_SLIDER_SIZE, g_settings.indicatorSize, 50, 400);
    setSlider(IDC_SLIDER_HOVER, g_settings.hoverDotSize, 10, 150);

    SetDlgItemTextW(g_mainWindow, IDC_TXT_SIZE, std::to_wstring(g_settings.indicatorSize).c_str());
    SetDlgItemTextW(g_mainWindow, IDC_TXT_HOVER, std::to_wstring(g_settings.hoverDotSize).c_str());

    for (int index = 0; index < clickshow::kButtonCount; ++index) {
        setCheck(kButtonCheckboxIds[index], g_settings.buttons[index].enabled);
        InvalidateRect(GetDlgItem(g_mainWindow, kColorButtonIds[index]), nullptr, TRUE);
    }
    InvalidateRect(GetDlgItem(g_mainWindow, IDC_BTN_COLOR_HOVER), nullptr, TRUE);

    UpdateCountsUi();
}

std::wstring NormalizeRunValue(std::wstring value) {
    // Strip surrounding whitespace and the quotes we add around the path.
    const size_t begin = value.find_first_not_of(L" \t");
    if (begin == std::wstring::npos) {
        return {};
    }
    const size_t end = value.find_last_not_of(L" \t");
    value = value.substr(begin, end - begin + 1);
    while (!value.empty() && value.back() == L'\0') {
        value.pop_back();
    }
    if (value.size() >= 2 && value.front() == L'"' && value.back() == L'"') {
        value = value.substr(1, value.size() - 2);
    }
    return value;
}

bool IsAutoStartEnabled() {
    const std::wstring executable = clickshow::GetExePath();
    if (executable.empty()) {
        return false;
    }

    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return false;
    }
    wchar_t buffer[1024]{};
    DWORD size = sizeof(buffer);
    DWORD type = 0;
    const LSTATUS status = RegQueryValueExW(key, kRunValue, nullptr, &type,
                                            reinterpret_cast<LPBYTE>(buffer), &size);
    RegCloseKey(key);
    if (status != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) ||
        size < sizeof(wchar_t) || size > sizeof(buffer)) {
        return false;
    }

    // A stale value from an old install (or another app) must not show as
    // "enabled": compare the actual command with this executable.
    const std::wstring value = NormalizeRunValue(
        std::wstring(buffer, size / sizeof(wchar_t)));
    return !value.empty() &&
           CompareStringOrdinal(value.c_str(), -1, executable.c_str(), -1, TRUE) == CSTR_EQUAL;
}

bool SetAutoStart(bool enable) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE,
                        nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return false;
    }

    bool ok = true;
    if (enable) {
        const std::wstring executable = clickshow::GetExePath();
        if (executable.empty()) {
            ok = false;
        } else {
            // Quote the path: the Run key splits unquoted command lines on
            // spaces, which breaks installs under "Program Files" and allows
            // a stray C:\Program.exe to be picked up instead.
            const std::wstring command = L"\"" + executable + L"\"";
            ok = RegSetValueExW(key, kRunValue, 0, REG_SZ,
                                reinterpret_cast<const BYTE*>(command.c_str()),
                                static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
        }
    } else {
        const LSTATUS status = RegDeleteValueW(key, kRunValue);
        ok = status == ERROR_SUCCESS || status == ERROR_FILE_NOT_FOUND;
    }

    RegCloseKey(key);
    return ok;
}

void CenterWindowOnNearestMonitor(HWND window) {
    RECT rect{};
    if (window == nullptr || !GetWindowRect(window, &rect)) {
        return;
    }
    POINT point{};
    GetCursorPos(&point);
    HMONITOR monitor = MonitorFromPoint(point, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) {
        return;
    }
    const RECT& work = info.rcWork;
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    const int x = work.left + (work.right - work.left - width) / 2;
    const int y = work.top + (work.bottom - work.top - height) / 2;
    SetWindowPos(window, nullptr, x, y, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

void SetSafeDefaultButton(HWND window) {
    if (window == nullptr) {
        return;
    }
    // The template's first push button is "defaults". Make a harmless button
    // the default so Enter cannot silently reset all user settings.
    SendMessageW(window, DM_SETDEFID, IDC_BTN_COUNT_INFO, 0);
}

void ShowMainWindow() {
    if (g_mainWindow == nullptr) {
        return;
    }
    if (IsIconic(g_mainWindow)) {
        ShowWindow(g_mainWindow, SW_RESTORE);
    } else {
        ShowWindow(g_mainWindow, SW_SHOW);
    }
    SetForegroundWindow(g_mainWindow);
    SetSafeDefaultButton(g_mainWindow);
    SetTimer(g_mainWindow, kTimerRefreshCounts, 1000, nullptr);
    UpdateCountsUi();
}

void ExitApplication() {
    if (g_exiting) {
        return;
    }
    g_exiting = true;
    g_shuttingDown = true;
    if (g_mainWindow != nullptr) {
        DestroyWindow(g_mainWindow);
    } else {
        PostQuitMessage(0);
    }
}

void OnInputButton(clickshow::InputButton button, bool down, POINT point) {
    if (g_exiting) {
        return;
    }

    const int index = static_cast<int>(button);
    if (index < 0 || index >= clickshow::kButtonCount) {
        return;
    }

    if (down) {
        g_buttonStates[index] = ButtonState{true, point, GetTickCount64()};

        if (g_settings.enableClickCount) {
            g_counts.Add(index);
            UpdateCountsUi();
        }

        if (g_settings.enableClickCircle && g_settings.buttons[index].enabled && !g_overlay.IsHidden()) {
            g_overlay.ShowRipple(index, true, point);
        }
    } else {
        ButtonState& state = g_buttonStates[index];
        if (!state.down) {
            return;
        }
        state.down = false;

        const long long dx = static_cast<long long>(point.x) - state.point.x;
        const long long dy = static_cast<long long>(point.y) - state.point.y;
        // Screen coordinates are physical pixels; scale the 200 logical px
        // threshold so the gesture feels the same on 150%/200% displays.
        const long long threshold = 200LL *
            static_cast<long long>(clickshow::GetDpiForPoint(point)) / 96LL;
        const bool movedFar = dx * dx + dy * dy > threshold * threshold;
        const bool longPress = GetTickCount64() - state.tick > 500;

        if (g_settings.enableClickCircle && g_settings.buttons[index].enabled &&
            !g_overlay.IsHidden() && (movedFar || longPress)) {
            g_overlay.ShowRipple(index, false, point);
        }
    }
}

void OnInputMove(POINT point) {
    if (g_exiting) {
        return;
    }
    g_overlay.UpdateHover(point);
}

void OnPrintScreen() {
    if (g_exiting) {
        return;
    }
    g_overlay.HideForScreenshot();
    if (g_mainWindow != nullptr) {
        // Interactive capture tools can stay open for seconds. Re-arming the
        // same timer id extends the hidden window if another print key arrives.
        SetTimer(g_mainWindow, kTimerScreenshot, kScreenshotHideMs, nullptr);
    }
}

void OnInputKey(BYTE vkey) {
    if (g_exiting || !g_settings.enableKeyboardCount) {
        return;
    }
    g_keyCounts.Add(vkey);
    // The dialog reads counts on each paint; a cheap invalidate keeps it live
    // while open without polling on a timer.
    if (g_countInfoWindow != nullptr && IsWindowVisible(g_countInfoWindow)) {
        InvalidateRect(g_countInfoWindow, nullptr, FALSE);
    }
}

void AddTrayIcon() {
    if (g_mainWindow == nullptr || g_trayIconAdded) {
        return;
    }

    // TaskbarCreated re-adds the icon; release the previously loaded one
    // before resetting the NOTIFYICONDATA structure.
    if (g_trayIcon.hIcon != nullptr && g_trayIconOwned) {
        DestroyIcon(g_trayIcon.hIcon);
    }
    g_trayIconOwned = false;

    g_trayIcon = NOTIFYICONDATAW{};
    g_trayIcon.cbSize = sizeof(g_trayIcon);
    g_trayIcon.hWnd = g_mainWindow;
    g_trayIcon.uID = 1;
    g_trayIcon.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_trayIcon.uCallbackMessage = kTrayMessage;

    HICON icon = static_cast<HICON>(LoadImageW(
        g_instance, MAKEINTRESOURCEW(IDI_CLICKSHOW), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    if (icon != nullptr) {
        g_trayIconOwned = true;
    } else {
        // IDI_APPLICATION is a shared system icon; do not DestroyIcon it.
        icon = LoadIconW(nullptr, IDI_APPLICATION);
    }
    g_trayIcon.hIcon = icon;
    wcscpy_s(g_trayIcon.szTip, ARRAYSIZE(g_trayIcon.szTip), L"ClickShow\n鼠标点击提示器\n点击打开");

    if (Shell_NotifyIconW(NIM_ADD, &g_trayIcon)) {
        g_trayIconAdded = true;
    } else {
        clickshow::LogError(L"Tray.Add", clickshow::Win32ErrorMessage(GetLastError()));
    }

    if (g_trayMenu == nullptr) {
        g_trayMenu = CreatePopupMenu();
        AppendMenuW(g_trayMenu, MF_STRING, IDM_OPEN, L"打开");
        AppendMenuW(g_trayMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(g_trayMenu, MF_STRING, IDM_EXIT, L"退出");
    }
}

void RemoveTrayIcon() {
    if (g_trayIconAdded) {
        Shell_NotifyIconW(NIM_DELETE, &g_trayIcon);
        g_trayIconAdded = false;
    }
    if (g_trayIcon.hIcon != nullptr && g_trayIconOwned) {
        DestroyIcon(g_trayIcon.hIcon);
        g_trayIconOwned = false;
    }
    g_trayIcon.hIcon = nullptr;
    if (g_trayMenu != nullptr) {
        DestroyMenu(g_trayMenu);
        g_trayMenu = nullptr;
    }
}

int ButtonIndexFromControlId(UINT controlId, const UINT (&ids)[clickshow::kButtonCount]) {
    for (int index = 0; index < clickshow::kButtonCount; ++index) {
        if (ids[index] == controlId) {
            return index;
        }
    }
    return -1;
}

int ColorButtonIndex(UINT controlId) {
    return ButtonIndexFromControlId(controlId, kColorButtonIds);
}

int CheckboxButtonIndex(UINT controlId) {
    return ButtonIndexFromControlId(controlId, kButtonCheckboxIds);
}

bool IsLightColor(COLORREF color) {
    const int luminance = (GetRValue(color) * 299 + GetGValue(color) * 587 + GetBValue(color) * 114) / 1000;
    return luminance > 140;
}

void DrawColorButton(const DRAWITEMSTRUCT* item) {
    if (item == nullptr || item->CtlType != ODT_BUTTON) {
        return;
    }

    COLORREF color = RGB(0, 0, 0);
    if (item->CtlID == IDC_BTN_COLOR_HOVER) {
        color = g_settings.hoverDotColor;
    } else {
        const int index = ColorButtonIndex(item->CtlID);
        if (index < 0) {
            return;
        }
        color = g_settings.buttons[index].color;
    }

    HBRUSH brush = CreateSolidBrush(color);
    FillRect(item->hDC, &item->rcItem, brush);
    DeleteObject(brush);
    FrameRect(item->hDC, &item->rcItem, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));

    SetBkMode(item->hDC, TRANSPARENT);
    SetTextColor(item->hDC, IsLightColor(color) ? RGB(0, 0, 0) : RGB(255, 255, 255));
    RECT textRect = item->rcItem;
    DrawTextW(item->hDC, L"颜色", -1, &textRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    if ((item->itemState & ODS_FOCUS) != 0) {
        RECT focusRect = item->rcItem;
        InflateRect(&focusRect, -2, -2);
        DrawFocusRect(item->hDC, &focusRect);
    }
}

void ChooseColorForButton(UINT controlId) {
    const bool hover = controlId == IDC_BTN_COLOR_HOVER;
    const int index = ColorButtonIndex(controlId);
    if (!hover && index < 0) {
        return;
    }

    COLORREF initial = hover ? g_settings.hoverDotColor : g_settings.buttons[index].color;
    static COLORREF customColors[16]{};

    CHOOSECOLORW choice{};
    choice.lStructSize = sizeof(choice);
    choice.hwndOwner = g_mainWindow;
    choice.rgbResult = initial;
    choice.lpCustColors = customColors;
    choice.Flags = CC_FULLOPEN | CC_RGBINIT;

    if (!ChooseColorW(&choice)) {
        return;
    }

    if (hover) {
        g_settings.hoverDotColor = choice.rgbResult;
    } else {
        g_settings.buttons[index].color = choice.rgbResult;
    }

    InvalidateRect(GetDlgItem(g_mainWindow, controlId), nullptr, TRUE);
    ScheduleSave();
}

// --- Keyboard heatmap ----------------------------------------------------

// One visible key: virtual key code plus width in "key units" (1.0 = a normal
// letter key). Layout follows a 104-key ANSI board; rows are laid out left to
// right in the order listed here.
struct HeatKey {
    BYTE vkey;
    int widthMilli; // width in 1/1000 key units, to express 1.25/1.75/2.25 etc.
    const wchar_t* label; // nullptr => derive from vkey
    int rowSpan = 1; // numpad +/- keys occupy two physical rows
};

struct HeatRow {
    const HeatKey* keys;
    int count;
};

constexpr HeatKey kRowNumber[] = {
    {VK_OEM_3, 1000, L"`"},  {'1', 1000, nullptr}, {'2', 1000, nullptr},
    {'3', 1000, nullptr},    {'4', 1000, nullptr}, {'5', 1000, nullptr},
    {'6', 1000, nullptr},    {'7', 1000, nullptr}, {'8', 1000, nullptr},
    {'9', 1000, nullptr},    {'0', 1000, nullptr}, {VK_OEM_MINUS, 1000, L"-"},
    {VK_OEM_PLUS, 1000, L"="}, {VK_BACK, 2000, L"Backspace"},
};
constexpr HeatKey kRowQ[] = {
    {VK_TAB, 1500, L"Tab"},  {'Q', 1000, nullptr},  {'W', 1000, nullptr},
    {'E', 1000, nullptr},    {'R', 1000, nullptr},  {'T', 1000, nullptr},
    {'Y', 1000, nullptr},    {'U', 1000, nullptr},  {'I', 1000, nullptr},
    {'O', 1000, nullptr},    {'P', 1000, nullptr},  {VK_OEM_4, 1000, L"["},
    {VK_OEM_6, 1000, L"]"},  {VK_OEM_5, 1500, L"\\"},
};
constexpr HeatKey kRowA[] = {
    {VK_CAPITAL, 1750, L"Caps"}, {'A', 1000, nullptr}, {'S', 1000, nullptr},
    {'D', 1000, nullptr},        {'F', 1000, nullptr}, {'G', 1000, nullptr},
    {'H', 1000, nullptr},        {'J', 1000, nullptr}, {'K', 1000, nullptr},
    {'L', 1000, nullptr},        {VK_OEM_1, 1000, L";"}, {VK_OEM_7, 1000, L"'"},
    {VK_RETURN, 2250, L"Enter"},
};
constexpr HeatKey kRowZ[] = {
    {VK_LSHIFT, 2250, L"Shift"}, {'Z', 1000, nullptr}, {'X', 1000, nullptr},
    {'C', 1000, nullptr},        {'V', 1000, nullptr}, {'B', 1000, nullptr},
    {'N', 1000, nullptr},        {'M', 1000, nullptr}, {VK_OEM_COMMA, 1000, L","},
    {VK_OEM_PERIOD, 1000, L"."}, {VK_OEM_2, 1000, L"/"}, {VK_RSHIFT, 2750, L"Shift"},
};
constexpr HeatKey kRowBottom[] = {
    {VK_LCONTROL, 1250, L"Ctrl"}, {VK_LWIN, 1250, L"Win"}, {VK_LMENU, 1250, L"Alt"},
    {VK_SPACE, 6250, L""},        {VK_RMENU, 1250, L"Alt"}, {VK_RWIN, 1250, L"Win"},
    {VK_APPS, 1250, L"Menu"},     {VK_RCONTROL, 1250, L"Ctrl"},
};
// Function row: Esc, F1..F12 (grouped in fours), then Print Screen / Scroll
// Lock / Pause. Drawn at the very top, spanning the full width.
constexpr HeatKey kRowFunction[] = {
    {VK_ESCAPE, 1000, L"Esc"}, {VK_F1, 1000, L"F1"}, {VK_F2, 1000, L"F2"},
    {VK_F3, 1000, L"F3"},      {VK_F4, 1000, L"F4"}, {VK_F5, 1000, L"F5"},
    {VK_F6, 1000, L"F6"},      {VK_F7, 1000, L"F7"}, {VK_F8, 1000, L"F8"},
    {VK_F9, 1000, L"F9"},      {VK_F10, 1000, L"F10"}, {VK_F11, 1000, L"F11"},
    {VK_F12, 1000, L"F12"},
};
constexpr HeatKey kRowSys[] = {
    {VK_SNAPSHOT, 1000, L"PrtSc"}, {VK_SCROLL, 1000, L"ScrLk"}, {VK_PAUSE, 1000, L"Pause"},
};
// Navigation cluster (3 columns x 2 rows), sitting to the right of the main
// block and above the arrow keys, like a real 104-key board.
constexpr HeatKey kClusterTop[] = {
    {VK_INSERT, 1000, L"Ins"}, {VK_HOME, 1000, L"Home"}, {VK_PRIOR, 1000, L"PgUp"},
};
constexpr HeatKey kClusterBottom[] = {
    {VK_DELETE, 1000, L"Del"}, {VK_END, 1000, L"End"}, {VK_NEXT, 1000, L"PgDn"},
};
constexpr HeatKey kArrowKeys[] = {
    {VK_UP, 1000, L"Up"}, {VK_LEFT, 1000, L"Left"},
    {VK_DOWN, 1000, L"Down"}, {VK_RIGHT, 1000, L"Right"},
};

// Main block: 5 rows (function row is drawn separately, above). Each row is 15
// key-units wide; the first key of each row is progressively wider, which gives
// the letter columns their natural left-to-right stagger.
constexpr HeatRow kHeatRows[] = {
    {kRowNumber, static_cast<int>(std::size(kRowNumber))},
    {kRowQ,      static_cast<int>(std::size(kRowQ))},
    {kRowA,      static_cast<int>(std::size(kRowA))},
    {kRowZ,      static_cast<int>(std::size(kRowZ))},
    {kRowBottom, static_cast<int>(std::size(kRowBottom))},
};

constexpr BYTE Nk(clickshow::PhysicalKey key) {
    return static_cast<BYTE>(key);
}

// Numeric keypad cluster, aligned with rows 1..5 of the main block. The + and
// Enter keys span two rows, matching a full-size keyboard.
constexpr HeatKey kNumpadNumLock[] = {
    {Nk(clickshow::PhysicalKey::NumLock), 1000, L"Num"},
    {Nk(clickshow::PhysicalKey::NumpadDivide), 1000, L"/"},
    {Nk(clickshow::PhysicalKey::NumpadMultiply), 1000, L"*"},
    {Nk(clickshow::PhysicalKey::NumpadSubtract), 1000, L"-"},
};
constexpr HeatKey kNumpad7[] = {
    {Nk(clickshow::PhysicalKey::Numpad7), 1000, L"7"},
    {Nk(clickshow::PhysicalKey::Numpad8), 1000, L"8"},
    {Nk(clickshow::PhysicalKey::Numpad9), 1000, L"9"},
    {Nk(clickshow::PhysicalKey::NumpadAdd), 1000, L"+", 2},
};
constexpr HeatKey kNumpad4[] = {
    {Nk(clickshow::PhysicalKey::Numpad4), 1000, L"4"},
    {Nk(clickshow::PhysicalKey::Numpad5), 1000, L"5"},
    {Nk(clickshow::PhysicalKey::Numpad6), 1000, L"6"},
};
constexpr HeatKey kNumpad1[] = {
    {Nk(clickshow::PhysicalKey::Numpad1), 1000, L"1"},
    {Nk(clickshow::PhysicalKey::Numpad2), 1000, L"2"},
    {Nk(clickshow::PhysicalKey::Numpad3), 1000, L"3"},
    {Nk(clickshow::PhysicalKey::NumpadEnter), 1000, L"Ent", 2},
};
constexpr HeatKey kNumpad0[] = {
    {Nk(clickshow::PhysicalKey::Numpad0), 2000, L"0"},
    {Nk(clickshow::PhysicalKey::NumpadDecimal), 1000, L"."},
};

constexpr HeatRow kNumpadRows[] = {
    {kNumpadNumLock, static_cast<int>(std::size(kNumpadNumLock))},
    {kNumpad7,       static_cast<int>(std::size(kNumpad7))},
    {kNumpad4,       static_cast<int>(std::size(kNumpad4))},
    {kNumpad1,       static_cast<int>(std::size(kNumpad1))},
    {kNumpad0,       static_cast<int>(std::size(kNumpad0))},
};

std::wstring HeatKeyLabel(const HeatKey& key) {
    if (key.label != nullptr) {
        return key.label;
    }
    if (key.vkey >= '0' && key.vkey <= '9') {
        return std::wstring(1, static_cast<wchar_t>(key.vkey));
    }
    return std::wstring(1, static_cast<wchar_t>(key.vkey));
}

// Soft green -> yellow -> orange heat ramp (low saturation, easy on the eyes).
// Shared by the heatmap and the frequency bars so there is only one palette.
struct HeatStop {
    double at;
    int r, g, b;
};
constexpr HeatStop kHeatStops[] = {
    {0.00, 169, 208, 142},  // A9D08E soft green
    {0.22, 217, 225, 160},  // D9E1A0 yellow-green
    {0.45, 255, 217, 102},  // FFD966 warm yellow
    {0.68, 244, 177, 131},  // F4B183 light orange
    {0.86, 237, 125, 49},   // ED7D31 orange
    {1.00, 197, 90, 17},    // C55A11 deep orange
};

// Interpolate the ramp at position t in [0,1] (no gamma). The heatmap applies
// gamma and the "never pressed" white separately; the frequency bars sample
// this evenly so all ten ranks stay visually distinct.
COLORREF HeatRampColor(double t) {
    t = std::clamp(t, 0.0, 1.0);
    for (size_t i = 1; i < std::size(kHeatStops); ++i) {
        if (t > kHeatStops[i].at) {
            continue;
        }
        const HeatStop& lo = kHeatStops[i - 1];
        const HeatStop& hi = kHeatStops[i];
        const double span = hi.at - lo.at;
        const double f = span > 0.0 ? (t - lo.at) / span : 0.0;
        return RGB(static_cast<int>(lo.r + (hi.r - lo.r) * f),
                   static_cast<int>(lo.g + (hi.g - lo.g) * f),
                   static_cast<int>(lo.b + (hi.b - lo.b) * f));
    }
    const HeatStop& last = kHeatStops[std::size(kHeatStops) - 1];
    return RGB(last.r, last.g, last.b);
}

// Untouched keys keep the light neutral colour so the board still reads as a
// keyboard rather than a block of colour. Gamma keeps the long tail visible.
COLORREF HeatColor(double ratio) {
    if (ratio <= 0.0) {
        return RGB(246, 246, 246);
    }
    return HeatRampColor(std::pow(std::min(1.0, ratio), 0.45));
}

constexpr int kHeatKeyGap = 3;
constexpr int kHeatRowGap = 5;
// Function row (row 0) + 5 main rows (rows 1..5). Row height is computed from
// the area and this count; the nav cluster and arrow keys occupy rows 1-2 and
// 4-5 respectively on the right side.
constexpr int kHeatRowCount = 6;
// Horizontal geometry in key-units (1.0 = a standard letter key):
//   main block      0 .. 15
//   nav cluster     15.5 .. 18.5   (3 columns, right of the main block)
//   gap
//   numpad          19.5 .. 23.5   (4 columns)
constexpr double kHeatMainUnits = 15.0;
constexpr double kHeatClusterX = 15.5;
constexpr double kHeatClusterWidth = 3.0;
constexpr double kHeatNumpadX = 19.5;
constexpr double kHeatNumpadWidth = 4.0;
constexpr double kHeatTotalUnits = 23.5; // full drawn width in key units
constexpr int kHeatNumpadFirstRow = 1;   // numpad aligns with the number row

void TrackHeatMax(uint64_t& maxCount, const HeatRow& row) {
    for (int i = 0; i < row.count; ++i) {
        maxCount = (std::max)(maxCount, g_keyCounts.Get(row.keys[i].vkey));
    }
}

// Quantised palette: at most 33 brushes and 4 fonts for the whole process.
// Creating these per key per paint cost ~100 GDI allocations on every keystroke.
// Any key that was pressed at all is lifted off index 0, so a rare key never
// looks untouched next to a heavily used one.
int HeatIndex(double ratio) {
    int index = std::clamp(static_cast<int>(std::lround(ratio * 32.0)), 0, 32);
    if (ratio > 0.0 && index == 0) {
        index = 1;
    }
    return index;
}

HBRUSH HeatBrush(double ratio) {
    static HBRUSH brushes[33]{};
    const int index = HeatIndex(ratio);
    if (brushes[index] == nullptr) {
        brushes[index] = CreateSolidBrush(HeatColor(index / 32.0));
    }
    return brushes[index];
}

HFONT HeatFont(int fontSize) {
    static HFONT fonts[4]{};
    const int size = std::clamp(fontSize, 10, 13);
    const int index = size - 10;
    if (fonts[index] == nullptr) {
        fonts[index] = CreateFontW(-size, 0, 0, 0, FW_MEDIUM, FALSE, FALSE, FALSE,
                                   DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                                   CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
    }
    return fonts[index];
}

void DrawHeatKey(HDC dc, const HeatKey& key, int x, int y, int keyHeight,
                 double unitWidth, uint64_t maxCount) {
    const int width = static_cast<int>(unitWidth * key.widthMilli / 1000.0) - kHeatKeyGap;
    const int height = keyHeight * key.rowSpan + kHeatRowGap * (key.rowSpan - 1);
    const uint64_t count = g_keyCounts.Get(key.vkey);
    const double ratio = maxCount > 0 ? static_cast<double>(count) / maxCount : 0.0;
    RECT cell{x, y, x + width, y + height};

    FillRect(dc, &cell, HeatBrush(ratio));
    FrameRect(dc, &cell, static_cast<HBRUSH>(GetStockObject(GRAY_BRUSH)));

    // The thermal ramp runs into very dark fills, so the label has to flip to
    // white on those cells or it disappears against its own background.
    const COLORREF fill = HeatColor(HeatIndex(ratio) / 32.0);
    const int luma = (GetRValue(fill) * 299 + GetGValue(fill) * 587 +
                      GetBValue(fill) * 114) / 1000;
    SetTextColor(dc, luma < 140 ? RGB(255, 255, 255) : RGB(30, 30, 30));
    const std::wstring label = HeatKeyLabel(key);
    RECT labelRect = cell;
    labelRect.bottom = cell.top + height / 2;
    DrawTextW(dc, label.c_str(), -1, &labelRect,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOCLIP);

    if (count > 0) {
        const std::wstring text = std::to_wstring(count);
        RECT countRect = cell;
        countRect.top = cell.top + height / 2;
        DrawTextW(dc, text.c_str(), -1, &countRect,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOCLIP);
    }
}

void DrawKeyboardHeatmap(HDC dc, const RECT& area) {
    uint64_t maxCount = 0;
    for (const HeatRow& row : kHeatRows) {
        TrackHeatMax(maxCount, row);
    }
    for (const HeatRow& row : kNumpadRows) {
        TrackHeatMax(maxCount, row);
    }
    for (const HeatKey& key : kRowFunction) {
        maxCount = (std::max)(maxCount, g_keyCounts.Get(key.vkey));
    }
    for (const HeatKey& key : kRowSys) {
        maxCount = (std::max)(maxCount, g_keyCounts.Get(key.vkey));
    }
    for (const HeatKey& key : kClusterTop) {
        maxCount = (std::max)(maxCount, g_keyCounts.Get(key.vkey));
    }
    for (const HeatKey& key : kClusterBottom) {
        maxCount = (std::max)(maxCount, g_keyCounts.Get(key.vkey));
    }
    maxCount = (std::max)(maxCount, g_keyCounts.Get(VK_UP));
    maxCount = (std::max)(maxCount, g_keyCounts.Get(VK_LEFT));
    maxCount = (std::max)(maxCount, g_keyCounts.Get(VK_DOWN));
    maxCount = (std::max)(maxCount, g_keyCounts.Get(VK_RIGHT));

    const int keyHeight =
        (area.bottom - area.top - (kHeatRowCount - 1) * kHeatRowGap) / kHeatRowCount;
    const double unitWidth =
        static_cast<double>(area.right - area.left) / kHeatTotalUnits;
    const int rowPitch = keyHeight + kHeatRowGap;
    const int clusterX = area.left + static_cast<int>(kHeatClusterX * unitWidth);
    const int numpadX = area.left + static_cast<int>(kHeatNumpadX * unitWidth);

    // Scale the label font with the cell height so shrinking the dialog keeps
    // the text inside the keys instead of spilling across rows.
    const int fontSize = (std::max)(10, (std::min)(13, keyHeight / 2));
    HFONT font = HeatFont(fontSize);
    HFONT oldFont = static_cast<HFONT>(SelectObject(dc, font));
    SetBkMode(dc, TRANSPARENT);

    // --- Function row (row 0): Esc, F1..F12, then PrtSc/ScrLk/Pause. ---
    {
        // Esc + F1..F12 fill the same 15 key-units as the number row, so F12's
        // right edge lines up with Backspace's. The 2 spare units are split
        // evenly across the three group gaps (after Esc, F4 and F8), which also
        // makes those gaps a bit wider than the old half-unit.
        constexpr int kFunctionKeys = static_cast<int>(std::size(kRowFunction));
        static_assert(kFunctionKeys == 13, "Esc + F1..F12 occupy 13 key units");
        constexpr int kFunctionGaps = 3;
        const double groupGap =
            (kHeatMainUnits - kFunctionKeys) * unitWidth / kFunctionGaps;

        double x = static_cast<double>(area.left);
        const int y = area.top;
        for (int i = 0; i < kFunctionKeys; ++i) {
            DrawHeatKey(dc, kRowFunction[i], static_cast<int>(x), y, keyHeight,
                        unitWidth, maxCount);
            x += unitWidth;
            // Wider gap after Esc (i==0), after F4 (i==4) and after F8 (i==8).
            if (i == 0 || i == 4 || i == 8) {
                x += groupGap;
            }
        }
        // System keys sit at the far right, above the nav cluster.
        double sx = static_cast<double>(clusterX);
        for (const HeatKey& key : kRowSys) {
            DrawHeatKey(dc, key, static_cast<int>(sx), y, keyHeight, unitWidth, maxCount);
            sx += unitWidth * key.widthMilli / 1000.0;
        }
    }

    // --- Main block: 5 rows (rows 1..5), each 15 units wide. ---
    // Accumulate in floating point: rounding each key to int made a 15-unit row
    // end up ~9px short (13 keys x 0.72px lost), which pulled Backspace's right
    // edge away from F12 above it.
    for (int r = 0; r < static_cast<int>(std::size(kHeatRows)); ++r) {
        const HeatRow& row = kHeatRows[r];
        double x = static_cast<double>(area.left);
        const int y = area.top + (r + 1) * rowPitch;
        for (int i = 0; i < row.count; ++i) {
            const HeatKey& key = row.keys[i];
            DrawHeatKey(dc, key, static_cast<int>(x), y, keyHeight, unitWidth, maxCount);
            x += unitWidth * key.widthMilli / 1000.0;
        }
    }

    // --- Nav cluster (3x2): rows 1..2, right of the main block. ---
    {
        double x = static_cast<double>(clusterX);
        const int yTop = area.top + 1 * rowPitch;
        for (const HeatKey& key : kClusterTop) {
            DrawHeatKey(dc, key, static_cast<int>(x), yTop, keyHeight, unitWidth, maxCount);
            x += unitWidth * key.widthMilli / 1000.0;
        }
        x = static_cast<double>(clusterX);
        const int yBottom = area.top + 2 * rowPitch;
        for (const HeatKey& key : kClusterBottom) {
            DrawHeatKey(dc, key, static_cast<int>(x), yBottom, keyHeight, unitWidth, maxCount);
            x += unitWidth * key.widthMilli / 1000.0;
        }
    }

    // --- Arrow keys (inverted T): Up on the middle column of row 4, then
    // Left/Down/Right across row 5, all full-height keys. ---
    {
        const int colW = static_cast<int>(unitWidth);
        const int yUp = area.top + 4 * rowPitch;
        const int yLr = area.top + 5 * rowPitch;
        DrawHeatKey(dc, HeatKey{VK_UP, 1000, L"Up"}, clusterX + colW, yUp,
                    keyHeight, unitWidth, maxCount);
        DrawHeatKey(dc, HeatKey{VK_LEFT, 1000, L"Left"}, clusterX, yLr,
                    keyHeight, unitWidth, maxCount);
        DrawHeatKey(dc, HeatKey{VK_DOWN, 1000, L"Down"}, clusterX + colW, yLr,
                    keyHeight, unitWidth, maxCount);
        DrawHeatKey(dc, HeatKey{VK_RIGHT, 1000, L"Right"}, clusterX + 2 * colW,
                    yLr, keyHeight, unitWidth, maxCount);
    }

    // --- Numpad: 4 columns, rows 1..5. ---
    for (int r = 0; r < static_cast<int>(std::size(kNumpadRows)); ++r) {
        const HeatRow& row = kNumpadRows[r];
        double x = static_cast<double>(numpadX);
        const int y = area.top + (kHeatNumpadFirstRow + r) * rowPitch;
        for (int i = 0; i < row.count; ++i) {
            const HeatKey& key = row.keys[i];
            DrawHeatKey(dc, key, static_cast<int>(x), y, keyHeight, unitWidth, maxCount);
            x += unitWidth * key.widthMilli / 1000.0;
        }
    }

    SelectObject(dc, oldFont);
}

// --- Key frequency ranking ------------------------------------------------

struct FrequencyEntry {
    uint64_t count;
    BYTE vkey;
    std::wstring name;
};

// Display names are built once from the same HeatKey tables the heatmap uses,
// so the ranking and the heatmap can never disagree about what a key is called.
// Numpad keys live in a reserved VK range and get an explicit prefix; the
// left/right modifier pairs share one label on the heatmap but must be told
// apart in a sorted list.
std::vector<std::wstring> BuildKeyDisplayNames() {
    std::vector<std::wstring> names(256);
    for (int vkey = 0; vkey < 256; ++vkey) {
        names[vkey] = clickshow::Format(L"VK 0x%02X", vkey);
    }
    auto assign = [&](const HeatKey& key) {
        names[key.vkey] = HeatKeyLabel(key);
    };
    for (const HeatKey& key : kRowFunction) assign(key);
    for (const HeatKey& key : kRowSys) assign(key);
    for (const HeatKey& key : kClusterTop) assign(key);
    for (const HeatKey& key : kClusterBottom) assign(key);
    for (const HeatKey& key : kArrowKeys) assign(key);
    for (const HeatRow& row : kHeatRows) {
        for (int i = 0; i < row.count; ++i) assign(row.keys[i]);
    }
    for (const HeatRow& row : kNumpadRows) {
        for (int i = 0; i < row.count; ++i) assign(row.keys[i]);
    }

    names[VK_SPACE] = L"空格";
    names[VK_LSHIFT] = L"左Shift";
    names[VK_RSHIFT] = L"右Shift";
    names[VK_LCONTROL] = L"左Ctrl";
    names[VK_RCONTROL] = L"右Ctrl";
    names[VK_LMENU] = L"左Alt";
    names[VK_RMENU] = L"右Alt";
    names[VK_LWIN] = L"左Win";
    names[VK_RWIN] = L"右Win";

    auto numpad = [&](clickshow::PhysicalKey key, const wchar_t* label) {
        names[static_cast<BYTE>(key)] = std::wstring(L"小键盘 ") + label;
    };
    numpad(clickshow::PhysicalKey::NumLock, L"Num");
    numpad(clickshow::PhysicalKey::NumpadDivide, L"/");
    numpad(clickshow::PhysicalKey::NumpadMultiply, L"*");
    numpad(clickshow::PhysicalKey::NumpadSubtract, L"-");
    numpad(clickshow::PhysicalKey::Numpad7, L"7");
    numpad(clickshow::PhysicalKey::Numpad8, L"8");
    numpad(clickshow::PhysicalKey::Numpad9, L"9");
    numpad(clickshow::PhysicalKey::NumpadAdd, L"+");
    numpad(clickshow::PhysicalKey::Numpad4, L"4");
    numpad(clickshow::PhysicalKey::Numpad5, L"5");
    numpad(clickshow::PhysicalKey::Numpad6, L"6");
    numpad(clickshow::PhysicalKey::Numpad1, L"1");
    numpad(clickshow::PhysicalKey::Numpad2, L"2");
    numpad(clickshow::PhysicalKey::Numpad3, L"3");
    numpad(clickshow::PhysicalKey::NumpadEnter, L"Enter");
    numpad(clickshow::PhysicalKey::Numpad0, L"0");
    numpad(clickshow::PhysicalKey::NumpadDecimal, L".");
    return names;
}

const std::wstring& KeyDisplayName(BYTE vkey) {
    static const std::vector<std::wstring> names = BuildKeyDisplayNames();
    return names[vkey];
}

std::vector<FrequencyEntry> GetTopFrequencies(int limit) {
    std::vector<FrequencyEntry> entries;
    for (int vkey = 0; vkey < 256; ++vkey) {
        const uint64_t count = g_keyCounts.Get(static_cast<BYTE>(vkey));
        if (count > 0) {
            entries.push_back({count, static_cast<BYTE>(vkey), KeyDisplayName(static_cast<BYTE>(vkey))});
        }
    }
    // Descending by count; stable sort keeps ascending vkey order for ties,
    // so the same data always produces the same list on every opening.
    std::stable_sort(entries.begin(), entries.end(),
                     [](const FrequencyEntry& left, const FrequencyEntry& right) {
                         return left.count > right.count;
                     });
    if (static_cast<int>(entries.size()) > limit) {
        entries.resize(limit);
    }
    return entries;
}

// Sample the shared ramp evenly across [0.12, 1.0]: rank 0 = deep orange,
// rank 9 = soft green. Skipping the bottom of the ramp avoids the near-white
// "never pressed" colour, and even spacing keeps adjacent ranks close in hue
// instead of the gamma-compressed jumps the heatmap uses.
HBRUSH FrequencyBarBrush(int rank) {
    static HBRUSH brushes[10]{};
    const int index = std::clamp(rank, 0, 9);
    if (brushes[index] == nullptr) {
        const double t = 1.0 - 0.88 * index / 9.0;
        brushes[index] = CreateSolidBrush(HeatRampColor(t));
    }
    return brushes[index];
}

HBRUSH FrequencyTrackBrush() {
    static HBRUSH brush = CreateSolidBrush(RGB(240, 240, 240));
    return brush;
}

HFONT FrequencyFont(int pixelHeight) {
    static HFONT fonts[13]{}; // 10..22 px
    const int index = std::clamp(pixelHeight, 10, 22);
    if (fonts[index - 10] == nullptr) {
        fonts[index - 10] = CreateFontW(-index, 0, 0, 0, FW_MEDIUM, FALSE, FALSE, FALSE,
                                        DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                                        CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
    }
    return fonts[index - 10];
}

void DrawFrequencyChart(HDC dc, const RECT& area, const std::vector<FrequencyEntry>& entries) {
    if (entries.empty()) {
        RECT textArea = area;
        DrawTextW(dc, L"暂无按键计数", -1, &textArea,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return;
    }

    const UINT dpi = clickshow::GetDpiForWindowSafe(g_keyFrequencyWindow);
    const int nameWidth = MulDiv(96, static_cast<int>(dpi), 96);
    const int valueWidth = MulDiv(60, static_cast<int>(dpi), 96);
    const int gap = MulDiv(10, static_cast<int>(dpi), 96);
    const int rows = static_cast<int>(entries.size());
    const int rowHeight = (area.bottom - area.top) / rows;
    const int barHeight = (std::min)(MulDiv(17, static_cast<int>(dpi), 96), rowHeight - gap);
    const int barLeft = area.left + nameWidth + gap;
    const int barRight = area.right - valueWidth - gap;
    const int barWidth = barRight - barLeft;
    const uint64_t maxCount = entries.front().count;

    const int fontHeight = std::clamp(MulDiv(13, static_cast<int>(dpi), 96), 10, 22);
    HFONT oldFont = static_cast<HFONT>(SelectObject(dc, FrequencyFont(fontHeight)));
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(30, 30, 30));

    for (int i = 0; i < rows; ++i) {
        const FrequencyEntry& entry = entries[i];
        const int top = area.top + i * rowHeight;
        const int center = top + rowHeight / 2;
        const int barTop = center - barHeight / 2;

        RECT nameRect{area.left, top, area.left + nameWidth, top + rowHeight};
        DrawTextW(dc, entry.name.c_str(), -1, &nameRect,
                  DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

        RECT track{barLeft, barTop, barRight, barTop + barHeight};
        FillRect(dc, &track, FrequencyTrackBrush());
        int fillWidth = maxCount > 0
            ? static_cast<int>(static_cast<uint64_t>(barWidth) * entry.count / maxCount)
            : 0;
        fillWidth = (std::max)(fillWidth, 1);
        RECT bar{barLeft, barTop, barLeft + fillWidth, barTop + barHeight};
        FillRect(dc, &bar, FrequencyBarBrush(i));

        const std::wstring value = std::to_wstring(entry.count);
        RECT valueRect{barRight + gap, top, area.right, top + rowHeight};
        DrawTextW(dc, value.c_str(), -1, &valueRect,
                  DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    }

    SelectObject(dc, oldFont);
}

// Refreshes every count label: the two totals plus one label per mouse button.
// These controls live on the MAIN window now, so pass g_mainWindow. Called from
// the main window's WM_INITDIALOG, the periodic refresh timer, and both reset
// handlers so the numbers stay live while the main window is open.
// Every label holds the bare number: the text is right-aligned (RTEXT) inside a
// fixed 8-digit-wide box so values of different lengths line up on the right.
void UpdateCountTexts(HWND window) {
    static constexpr int kButtonTextIds[clickshow::kButtonCount] = {
        IDC_TXT_BTN_LEFT, IDC_TXT_BTN_MIDDLE, IDC_TXT_BTN_RIGHT,
        IDC_TXT_BTN_X1, IDC_TXT_BTN_X2,
    };

    SetDlgItemTextW(window, IDC_TXT_KEYTOTAL,
                    std::to_wstring(g_keyCounts.Total()).c_str());
    SetDlgItemTextW(window, IDC_TXT_MOUSETOTAL,
                    std::to_wstring(g_counts.Total()).c_str());
    for (int i = 0; i < clickshow::kButtonCount; ++i) {
        // The row already has a checkbox naming the button, so the value label
        // shows the bare number only; the prefix would just crowd the colour
        // swatch it sits next to.
        SetDlgItemTextW(window, kButtonTextIds[i],
                        std::to_wstring(g_counts.Get(i)).c_str());
    }
}

INT_PTR CALLBACK CountInfoDlgProc(HWND window, UINT message, WPARAM wParam, LPARAM) {
    switch (message) {
    case WM_INITDIALOG: {
        g_countInfoWindow = window;
        CenterWindowOnNearestMonitor(window);
        // Focus is assigned in ShowCountInfo() after the window is shown;
        // SetFocus() during WM_INITDIALOG has no effect on a hidden window.
        return TRUE;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(window, &ps);
        RECT client{};
        GetClientRect(window, &client);
        // The dialog template is in dialog units, which Windows scales with the
        // monitor DPI, but the client rect is in physical pixels. Scale the
        // fixed margins the same way so the drawn panel stays clear of the
        // (DPI-scaled) close button on high-DPI screens instead of colliding.
        // All counts now live on the main window, so this page is nothing but
        // the keyboard heatmap plus the close button.
        const UINT dpi = clickshow::GetDpiForWindowSafe(window);
        const int margin = MulDiv(10, static_cast<int>(dpi), 96);
        // The close button sits at y=6 with height 17 (bottom edge ~23 DLU);
        // leave a generous gap below it.
        const int topGap = MulDiv(40, static_cast<int>(dpi), 96);
        const int bottomGap = MulDiv(6, static_cast<int>(dpi), 96);
        RECT keyArea{client.left + margin, client.top + topGap,
                     client.right - margin, client.bottom - bottomGap};
        DrawKeyboardHeatmap(dc, keyArea);
        EndPaint(window, &ps);
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDC_BTN_KEY_FREQUENCY:
            ShowKeyFrequency();
            return TRUE;
        case IDCLOSE:
        case IDCANCEL:
            ShowWindow(window, SW_HIDE);
            return TRUE;
        default:
            break;
        }
        break;
    case WM_CLOSE:
        ShowWindow(window, SW_HIDE);
        return TRUE;
    case WM_DESTROY:
        g_countInfoWindow = nullptr;
        return TRUE;
    default:
        break;
    }
    return FALSE;
}

void FocusStatsCloseButton(HWND window) {
    // A hidden window cannot own focus, so this must run after ShowWindow().
    // DM_SETDEFID also keeps Enter from activating the destructive reset button.
    SendMessageW(window, DM_SETDEFID, IDCLOSE, 0);
    SetFocus(GetDlgItem(window, IDCLOSE));
}

INT_PTR CALLBACK KeyFrequencyDlgProc(HWND window, UINT message, WPARAM wParam, LPARAM) {
    switch (message) {
    case WM_INITDIALOG: {
        g_keyFrequencyWindow = window;
        CenterWindowOnNearestMonitor(window);
        CheckDlgButton(window, IDC_RADIO_TOP5, BST_CHECKED);
        return TRUE;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(window, &ps);
        RECT client{};
        GetClientRect(window, &client);
        const UINT dpi = clickshow::GetDpiForWindowSafe(window);
        const int margin = MulDiv(12, static_cast<int>(dpi), 96);
        // Start the chart just below the radio controls. Measuring their real
        // bottom edge avoids a fixed DLU guess: the radio row's pixel height
        // varies with font/DPI, and an undersized gap let the first bar sit
        // under the radios (they paint on top as child windows).
        int topGap = MulDiv(30, static_cast<int>(dpi), 96);
        if (HWND radio = GetDlgItem(window, IDC_RADIO_TOP5); radio != nullptr) {
            RECT radioRect{};
            GetWindowRect(radio, &radioRect);
            MapWindowPoints(nullptr, window, reinterpret_cast<POINT*>(&radioRect), 2);
            const int radioBottom = static_cast<int>(radioRect.bottom - client.top)
                                    + MulDiv(6, static_cast<int>(dpi), 96);
            topGap = (std::max)(topGap, radioBottom);
        }
        const int bottomGap = MulDiv(12, static_cast<int>(dpi), 96);
        RECT chart{client.left + margin, client.top + topGap,
                   client.right - margin, client.bottom - bottomGap};
        const std::vector<FrequencyEntry> entries = GetTopFrequencies(g_keyFrequencyLimit);
        DrawFrequencyChart(dc, chart, entries);
        EndPaint(window, &ps);
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDC_RADIO_TOP5:
            g_keyFrequencyLimit = 5;
            CheckDlgButton(window, IDC_RADIO_TOP5, BST_CHECKED);
            CheckDlgButton(window, IDC_RADIO_TOP10, BST_UNCHECKED);
            // Erase the old chart first: names/values are drawn with a
            // transparent background, so a 10->5 switch would otherwise
            // leave the removed rows ghosted on the client area.
            InvalidateRect(window, nullptr, TRUE);
            return TRUE;
        case IDC_RADIO_TOP10:
            g_keyFrequencyLimit = 10;
            CheckDlgButton(window, IDC_RADIO_TOP5, BST_UNCHECKED);
            CheckDlgButton(window, IDC_RADIO_TOP10, BST_CHECKED);
            InvalidateRect(window, nullptr, TRUE);
            return TRUE;
        case IDCANCEL:
            ShowWindow(window, SW_HIDE);
            return TRUE;
        default:
            break;
        }
        break;
    case WM_CLOSE:
        ShowWindow(window, SW_HIDE);
        return TRUE;
    case WM_DESTROY:
        g_keyFrequencyWindow = nullptr;
        return TRUE;
    default:
        break;
    }
    return FALSE;
}

void ShowKeyFrequency() {
    // Counts are read in WM_PAINT, so an already-open window always redraws
    // with the latest values; no timer or snapshot bookkeeping is needed.
    if (g_keyFrequencyWindow != nullptr && IsWindow(g_keyFrequencyWindow)) {
        ShowWindow(g_keyFrequencyWindow, SW_SHOW);
        SetForegroundWindow(g_keyFrequencyWindow);
        InvalidateRect(g_keyFrequencyWindow, nullptr, TRUE);
        return;
    }
    g_keyFrequencyWindow = CreateDialogParamW(g_instance, MAKEINTRESOURCEW(IDD_KEY_FREQUENCY),
                                              nullptr, KeyFrequencyDlgProc, 0);
    if (g_keyFrequencyWindow != nullptr) {
        ShowWindow(g_keyFrequencyWindow, SW_SHOW);
    }
}

void ShowCountInfo() {
    if (g_countInfoWindow != nullptr && IsWindow(g_countInfoWindow)) {
        ShowWindow(g_countInfoWindow, SW_SHOW);
        SetForegroundWindow(g_countInfoWindow);
        FocusStatsCloseButton(g_countInfoWindow);
        InvalidateRect(g_countInfoWindow, nullptr, FALSE);
        return;
    }
    g_countInfoWindow = CreateDialogParamW(g_instance, MAKEINTRESOURCEW(IDD_COUNT_INFO),
                                          nullptr, CountInfoDlgProc, 0);
    if (g_countInfoWindow != nullptr) {
        ShowWindow(g_countInfoWindow, SW_SHOW);
        FocusStatsCloseButton(g_countInfoWindow);
    }
}

INT_PTR CALLBACK MainDlgProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (g_taskbarCreatedMessage != 0 && message == g_taskbarCreatedMessage) {
        g_trayIconAdded = false;
        AddTrayIcon();
        return TRUE;
    }

    switch (message) {
    case WM_INITDIALOG: {
        g_mainWindow = window;
        SetWindowTextW(window, L"ClickShow " CLICKSHOW_VERSION_WSTRING L" (C++)");

        HICON bigIcon = static_cast<HICON>(LoadImageW(
            g_instance, MAKEINTRESOURCEW(IDI_CLICKSHOW), IMAGE_ICON,
            GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
        HICON smallIcon = static_cast<HICON>(LoadImageW(
            g_instance, MAKEINTRESOURCEW(IDI_CLICKSHOW), IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
        if (bigIcon != nullptr) {
            g_mainBigIcon = bigIcon;
            SendMessageW(window, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(bigIcon));
        }
        if (smallIcon != nullptr) {
            g_mainSmallIcon = smallIcon;
            SendMessageW(window, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(smallIcon));
        }

        SetControlsFromSettings();
        UpdateCountTexts(window);
        CenterWindowOnNearestMonitor(window);
        return TRUE;
    }

    case WM_COMMAND: {
        const UINT controlId = LOWORD(wParam);
        switch (controlId) {
        case IDC_CHK_CIRCLE:
            g_settings.enableClickCircle = IsDlgButtonChecked(window, IDC_CHK_CIRCLE) == BST_CHECKED;
            ScheduleSave();
            return TRUE;

        case IDC_CHK_HOVER:
            g_settings.enableHoverDot = IsDlgButtonChecked(window, IDC_CHK_HOVER) == BST_CHECKED;
            ScheduleSave();
            return TRUE;

        case IDC_CHK_COUNT:
            g_settings.enableClickCount = IsDlgButtonChecked(window, IDC_CHK_COUNT) == BST_CHECKED;
            UpdateCountsUi();
            ScheduleSave();
            return TRUE;

        case IDC_CHK_KEYCOUNT:
            g_settings.enableKeyboardCount = IsDlgButtonChecked(window, IDC_CHK_KEYCOUNT) == BST_CHECKED;
            g_rawInput.ResetKeyStates();
            UpdateCountsUi();
            ScheduleSave();
            return TRUE;

        case IDC_CHK_AUTOSTART: {
            const bool enable = IsDlgButtonChecked(window, IDC_CHK_AUTOSTART) == BST_CHECKED;
            if (!SetAutoStart(enable)) {
                MessageBoxW(window, L"无法保存开机自动启动设置。", L"ClickShow",
                            MB_OK | MB_ICONWARNING);
                CheckDlgButton(window, IDC_CHK_AUTOSTART, enable ? BST_UNCHECKED : BST_CHECKED);
            }
            return TRUE;
        }

        case IDC_BTN_COUNT_INFO:
            ShowCountInfo();
            return TRUE;

        case IDC_BTN_RESET_MOUSECOUNT:
            if (MessageBoxW(window, L"确定要重置所有鼠标点击计数吗？", L"ClickShow",
                            MB_YESNO | MB_ICONQUESTION) == IDYES) {
                g_counts.Reset();
                SaveCountsOnly();
                UpdateCountTexts(window);
            }
            return TRUE;

        case IDC_BTN_RESET_KEYCOUNT:
            if (MessageBoxW(window, L"确定要重置所有键盘计数吗？", L"ClickShow",
                            MB_YESNO | MB_ICONQUESTION) == IDYES) {
                g_keyCounts.Reset();
                SaveCountsOnly();
                UpdateCountTexts(window);
                g_rawInput.ResetKeyStates();
            }
            return TRUE;

        case IDC_BTN_DEFAULT: {
            const clickshow::Settings defaults = clickshow::Settings::Defaults();
            g_settings.enableClickCircle = defaults.enableClickCircle;
            g_settings.enableHoverDot = defaults.enableHoverDot;
            g_settings.enableClickCount = defaults.enableClickCount;
            g_settings.enableKeyboardCount = defaults.enableKeyboardCount;
            g_settings.indicatorSize = defaults.indicatorSize;
            g_settings.hoverDotSize = defaults.hoverDotSize;
            g_settings.hoverDotColor = defaults.hoverDotColor;
            g_settings.hoverDotAlpha = defaults.hoverDotAlpha;
            for (int index = 0; index < clickshow::kButtonCount; ++index) {
                g_settings.buttons[index].enabled = defaults.buttons[index].enabled;
                g_settings.buttons[index].color = defaults.buttons[index].color;
                g_settings.buttons[index].alpha = defaults.buttons[index].alpha;
            }
            SetControlsFromSettings();
            g_rawInput.ResetKeyStates();
            ScheduleSave();
            return TRUE;
        }

        case IDC_BTN_HOME:
            ShellExecuteW(window, L"open", kHomepageUrl, nullptr, nullptr, SW_SHOWNORMAL);
            return TRUE;

        case IDC_BTN_EXIT:
            ExitApplication();
            return TRUE;

        case IDM_OPEN:
            ShowMainWindow();
            return TRUE;

        case IDM_EXIT:
            ExitApplication();
            return TRUE;

        case IDC_BTN_COLOR_LEFT:
        case IDC_BTN_COLOR_MIDDLE:
        case IDC_BTN_COLOR_RIGHT:
        case IDC_BTN_COLOR_X1:
        case IDC_BTN_COLOR_X2:
        case IDC_BTN_COLOR_HOVER:
            ChooseColorForButton(controlId);
            return TRUE;

        case IDC_CHK_BTN_LEFT:
        case IDC_CHK_BTN_MIDDLE:
        case IDC_CHK_BTN_RIGHT:
        case IDC_CHK_BTN_X1:
        case IDC_CHK_BTN_X2: {
            const int index = CheckboxButtonIndex(controlId);
            if (index >= 0) {
                g_settings.buttons[index].enabled = IsDlgButtonChecked(window, controlId) == BST_CHECKED;
                ScheduleSave();
            }
            return TRUE;
        }

        default:
            break;
        }
        break;
    }

    case WM_HSCROLL: {
        HWND slider = reinterpret_cast<HWND>(lParam);
        if (slider == nullptr) {
            break;
        }
        const int controlId = GetDlgCtrlID(slider);
        if (controlId == IDC_SLIDER_SIZE) {
            const int value = static_cast<int>(SendMessageW(slider, TBM_GETPOS, 0, 0));
            g_settings.indicatorSize = value;
            SetDlgItemTextW(window, IDC_TXT_SIZE, std::to_wstring(value).c_str());
            ScheduleSave();
            return TRUE;
        }
        if (controlId == IDC_SLIDER_HOVER) {
            const int value = static_cast<int>(SendMessageW(slider, TBM_GETPOS, 0, 0));
            g_settings.hoverDotSize = value;
            SetDlgItemTextW(window, IDC_TXT_HOVER, std::to_wstring(value).c_str());
            ScheduleSave();
            return TRUE;
        }
        break;
    }

    case WM_DRAWITEM:
        DrawColorButton(reinterpret_cast<const DRAWITEMSTRUCT*>(lParam));
        return TRUE;

    case WM_TIMER:
        switch (wParam) {
        case clickshow::kOverlayTimerId:
            g_overlay.Tick();
            return TRUE;
        case kTimerSave:
            SaveSettingsOnly();
            g_overlay.ApplySettings(g_settings);
            KillTimer(window, kTimerSave);
            return TRUE;
        case kTimerCounts:
            SaveCountsOnly();
            return TRUE;
        case kTimerScreenshot:
            g_overlay.RestoreAfterScreenshot();
            KillTimer(window, kTimerScreenshot);
            return TRUE;
        case kTimerRefreshCounts:
            // Counts change from global input while the main window is open;
            // keep the labels live without waiting for a repaint.
            UpdateCountTexts(window);
            return TRUE;
        default:
            break;
        }
        break;

    case kTrayMessage: {
        const UINT event = static_cast<UINT>(lParam);
        if (event == WM_LBUTTONUP || event == WM_LBUTTONDBLCLK) {
            ShowMainWindow();
            return TRUE;
        }
        if (event == WM_RBUTTONUP || event == WM_CONTEXTMENU) {
            if (g_trayMenu != nullptr) {
                POINT point{};
                GetCursorPos(&point);
                SetForegroundWindow(window);
                TrackPopupMenu(g_trayMenu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | TPM_LEFTALIGN,
                               point.x, point.y, 0, window, nullptr);
                PostMessageW(window, WM_NULL, 0, 0);
            }
            return TRUE;
        }
        break;
    }

    case WM_CLOSE:
        if (g_exiting) {
            DestroyWindow(window);
        } else {
            KillTimer(window, kTimerRefreshCounts);
            ShowWindow(window, SW_HIDE);
        }
        return TRUE;

    case WM_SYSCOMMAND:
        if ((wParam & 0xFFF0) == SC_MINIMIZE) {
            KillTimer(window, kTimerRefreshCounts);
            ShowWindow(window, SW_HIDE);
            return TRUE;
        }
        break;

    case WM_DISPLAYCHANGE:
    case WM_DPICHANGED:
        clickshow::InvalidateDpiCache();
        break;

    case WM_QUERYENDSESSION:
        g_shuttingDown = true;
        // A DialogProc's BOOL return value only says "I handled this message";
        // the actual answer to WM_QUERYENDSESSION lives in DWLP_MSGRESULT.
        // Returning TRUE alone leaves the result at 0, so Windows treats this
        // window as vetoing shutdown (Winsrv event 10001).
        SetWindowLongPtr(window, DWLP_MSGRESULT, TRUE);
        return TRUE;

    case WM_ENDSESSION:
        // Windows may terminate the process right after this message without
        // ever sending WM_DESTROY. Counts are only flushed every 10 minutes,
        // so persist everything we have in memory right now.
        if (wParam != FALSE) {
            SaveSettingsOnly();
            SaveCountsOnly();
        }
        return TRUE;

    case WM_DESTROY:
        KillTimer(window, kTimerSave);
        KillTimer(window, kTimerCounts);
        KillTimer(window, kTimerScreenshot);
        KillTimer(window, kTimerRefreshCounts);
        KillTimer(window, clickshow::kOverlayTimerId);

        // Match OnClosed: settings first, then stop input, then counts and tray.
        SaveSettingsOnly();
        if (g_countInfoWindow != nullptr) {
            DestroyWindow(g_countInfoWindow);
            g_countInfoWindow = nullptr;
        }
        g_rawInput.Stop();
        g_overlay.Stop();
        SaveCountsOnly();
        RemoveTrayIcon();
        // Free the icons loaded for this window; WM_SETICON never owned them.
        if (g_mainBigIcon != nullptr) {
            DestroyIcon(g_mainBigIcon);
            g_mainBigIcon = nullptr;
        }
        if (g_mainSmallIcon != nullptr) {
            DestroyIcon(g_mainSmallIcon);
            g_mainSmallIcon = nullptr;
        }
        // Stop touching this HWND from any later callback: Windows may recycle
        // the handle value once the message loop finishes.
        g_mainWindow = nullptr;
        PostQuitMessage(0);
        return TRUE;

    default:
        break;
    }

    return FALSE;
}

}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    g_instance = instance;

    // CreateMutex only sets the last error to ERROR_ALREADY_EXISTS when the
    // named mutex already exists; when it creates a new one it leaves the last
    // error untouched. Zero it first so a stale code from an earlier CRT/Win32
    // call cannot be mistaken for "already running" on a genuinely first launch.
    SetLastError(ERROR_SUCCESS);
    HANDLE instanceMutex = CreateMutexW(nullptr, TRUE, L"Local\\ClickShowCpp.SingleInstance");
    if (instanceMutex != nullptr && GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxW(nullptr, L"ClickShow 已在运行。\n请查看系统托盘。", L"ClickShow",
                    MB_OK | MB_ICONINFORMATION);
        CloseHandle(instanceMutex);
        return 0;
    }

    const bool comInitialized = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));

    INITCOMMONCONTROLSEX commonControls{};
    commonControls.dwSize = sizeof(commonControls);
    commonControls.dwICC = ICC_BAR_CLASSES | ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&commonControls);

    Gdiplus::GdiplusStartupInput gdiplusInput;
    if (Gdiplus::GdiplusStartup(&g_gdiplusToken, &gdiplusInput, nullptr) != Gdiplus::Ok) {
        MessageBoxW(nullptr, L"初始化 GDI+ 失败。", L"ClickShow", MB_OK | MB_ICONERROR);
        if (comInitialized) {
            CoUninitialize();
        }
        if (instanceMutex != nullptr) {
            CloseHandle(instanceMutex);
        }
        return 1;
    }

    g_settings = g_settingsStore.Load();
    if (g_settingsStore.ConsumeLoadError()) {
        MessageBoxW(nullptr, L"配置文件损坏了，设置已恢复为默认值。", L"ClickShow",
                    MB_OK | MB_ICONWARNING | MB_TOPMOST);
        g_settingsStore.Save(g_settings);
    }
    g_counts.Load();
    g_keyCounts.Load();

    g_mainWindow = CreateDialogParamW(instance, MAKEINTRESOURCEW(IDD_MAIN), nullptr, MainDlgProc, 0);
    if (g_mainWindow == nullptr) {
        MessageBoxW(nullptr, L"创建主窗口失败。", L"ClickShow", MB_OK | MB_ICONERROR);
        Gdiplus::GdiplusShutdown(g_gdiplusToken);
        if (comInitialized) {
            CoUninitialize();
        }
        if (instanceMutex != nullptr) {
            CloseHandle(instanceMutex);
        }
        return 1;
    }

    g_taskbarCreatedMessage = RegisterWindowMessageW(L"TaskbarCreated");
    AddTrayIcon();

    if (!g_overlay.Start(instance, g_mainWindow, g_settings)) {
        clickshow::LogError(L"Startup.Overlay", L"覆盖层初始化失败");
    }

    clickshow::InputCallbacks callbacks;
    callbacks.onButton = OnInputButton;
    callbacks.onMove = OnInputMove;
    callbacks.onPrintScreen = OnPrintScreen;
    callbacks.onKey = OnInputKey;
    if (!g_rawInput.Start(instance, std::move(callbacks))) {
        clickshow::LogError(L"Startup.RawInput", L"全局输入初始化失败");
        MessageBoxW(nullptr, L"初始化全局鼠标输入失败，点击特效可能无法工作。", L"ClickShow",
                    MB_OK | MB_ICONWARNING | MB_TOPMOST);
    }

    SetTimer(g_mainWindow, kTimerCounts, 10 * 60 * 1000, nullptr);
    // kTimerRefreshCounts starts only while the main window is visible.

    MSG message{};
    int exitCode = 0;
    for (;;) {
        const BOOL result = GetMessageW(&message, nullptr, 0, 0);
        if (result == 0) {
            exitCode = static_cast<int>(message.wParam);
            break;
        }
        if (result == -1) {
            // Message loop failed unexpectedly; WM_DESTROY may never run, so
            // do not lose the in-memory settings and counts.
            SaveSettingsOnly();
            SaveCountsOnly();
            break;
        }
        const bool handledByStats = g_countInfoWindow != nullptr &&
            IsWindowVisible(g_countInfoWindow) && IsDialogMessageW(g_countInfoWindow, &message);
        if (!handledByStats && !IsDialogMessageW(g_mainWindow, &message)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }

    g_rawInput.Stop();
    g_overlay.Stop();
    RemoveTrayIcon();

    Gdiplus::GdiplusShutdown(g_gdiplusToken);
    if (comInitialized) {
        CoUninitialize();
    }
    if (instanceMutex != nullptr) {
        CloseHandle(instanceMutex);
    }
    return exitCode;
}
