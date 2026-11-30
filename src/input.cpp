#include "input.h"
#include "util.h"

#include <algorithm>
#include <cstdlib>
#include <utility>

namespace clickshow {
namespace {

// A gesture tool may swallow a physical click and replay it as a complete
// synthetic down/up pair right after the button is released. Such a replay is
// recognised by: (a) hDevice == nullptr (injected, not a real device) and
// (b) arriving within this window after that button's last UP. 50 ms is well
// above the measured 3..18 ms replay delay but far below human double-clicks.
constexpr DWORD kSyntheticReplayWindowMs = 50;

// Raw Input often reports modifier keys with their generic VK (VK_SHIFT etc.).
// Resolve them to the physical left/right code using the scan code so the
// heatmap can show each key separately. Numeric keypad keys are resolved by
// make code as well: with Num Lock off Windows reports navigation VKeys, which
// would otherwise be indistinguishable from the main navigation cluster.
BYTE PhysicalVirtualKey(USHORT vkey, USHORT makeCode, USHORT flags) {
    const bool extended = (flags & RI_KEY_E0) != 0;
    // Pause uses make code 0x45 with RI_KEY_E1, the same byte as Num Lock.
    // Do not mistake it for a numpad key.
    const bool e1 = (flags & RI_KEY_E1) != 0;

    if (extended) {
        switch (makeCode) {
        case 0x1C:
            return static_cast<BYTE>(PhysicalKey::NumpadEnter);
        case 0x35:
            return static_cast<BYTE>(PhysicalKey::NumpadDivide);
        default:
            break;
        }
    } else if (!e1) {
        switch (makeCode) {
        case 0x45:
            return static_cast<BYTE>(PhysicalKey::NumLock);
        case 0x37:
            return static_cast<BYTE>(PhysicalKey::NumpadMultiply);
        case 0x4A:
            return static_cast<BYTE>(PhysicalKey::NumpadSubtract);
        case 0x47:
            return static_cast<BYTE>(PhysicalKey::Numpad7);
        case 0x48:
            return static_cast<BYTE>(PhysicalKey::Numpad8);
        case 0x49:
            return static_cast<BYTE>(PhysicalKey::Numpad9);
        case 0x4E:
            return static_cast<BYTE>(PhysicalKey::NumpadAdd);
        case 0x4B:
            return static_cast<BYTE>(PhysicalKey::Numpad4);
        case 0x4C:
            return static_cast<BYTE>(PhysicalKey::Numpad5);
        case 0x4D:
            return static_cast<BYTE>(PhysicalKey::Numpad6);
        case 0x4F:
            return static_cast<BYTE>(PhysicalKey::Numpad1);
        case 0x50:
            return static_cast<BYTE>(PhysicalKey::Numpad2);
        case 0x51:
            return static_cast<BYTE>(PhysicalKey::Numpad3);
        case 0x52:
            return static_cast<BYTE>(PhysicalKey::Numpad0);
        case 0x53:
            return static_cast<BYTE>(PhysicalKey::NumpadDecimal);
        default:
            break;
        }
    }

    switch (vkey) {
    case VK_SHIFT:
        return makeCode == 0x36 ? VK_RSHIFT : VK_LSHIFT;
    case VK_CONTROL:
        return extended ? VK_RCONTROL : VK_LCONTROL;
    case VK_MENU:
        return extended ? VK_RMENU : VK_LMENU;
    default:
        return static_cast<BYTE>(vkey);
    }
}

// Remote-control / KVM software takes the mouse over by parking the local
// cursor at a fixed spot (the screen centre in the measured case), hiding it,
// and forwarding the raw movement to the remote machine. The physical button
// presses still reach us as ordinary Raw Input packets, but the KVM tool
// swallows them with a low-level hook so they never reach a local window.
//
// Raw Input is a separate path from WH_MOUSE_LL, so we see those clicks even
// though the desktop does not. The tell is that the cursor stops following
// the mouse: the raw movement keeps accumulating while GetCursorPos() stays
// put.
//
// Measured on a real KVM session: the cursor froze at (960,540) for the whole
// session while raw movement accumulated (715,109) within 150 ms. Normal
// local operation always moves the cursor with the mouse.
//
// The cursor cannot move past the edge of the virtual desktop either, so
// movement that pushes further outwards is ignored (see IsPushingOutwards).
constexpr ULONGLONG kParkedFreezeMs = 150;
constexpr LONG kParkedMinTravel = 40;
// Upper bound on how long a takeover may suppress counting. A genuine KVM /
// remote-control session ends with the cursor moving; a pointer-locked game
// does not, so it needs this escape hatch.
constexpr ULONGLONG kRemoteControlMaxMs = 30000;
// Auto-repeat gaps are tens of milliseconds; three seconds can only be a lost
// UP packet, never a held key.
constexpr ULONGLONG kKeyDownStaleMs = 3000;

}  // namespace

ATOM RawInput::classAtom_ = 0;

RawInput::~RawInput() {
    Stop();
}

bool RawInput::Start(HINSTANCE instance, InputCallbacks callbacks) {
    if (window_ != nullptr) {
        return true;
    }

    callbacks_ = std::move(callbacks);

    if (classAtom_ == 0) {
        WNDCLASSEXW windowClass{};
        windowClass.cbSize = sizeof(windowClass);
        windowClass.lpfnWndProc = WndProc;
        windowClass.hInstance = instance;
        windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        windowClass.lpszClassName = L"ClickShowRawInputWindow";
        classAtom_ = RegisterClassExW(&windowClass);
        if (classAtom_ == 0) {
            LogError(L"RawInput.RegisterClass", Win32ErrorMessage(GetLastError()));
            return false;
        }
    }

    window_ = CreateWindowExW(0, L"ClickShowRawInputWindow", L"", 0, 0, 0, 0, 0,
                              HWND_MESSAGE, nullptr, instance, this);
    if (window_ == nullptr) {
        LogError(L"RawInput.CreateWindow", Win32ErrorMessage(GetLastError()));
        return false;
    }

    RAWINPUTDEVICE devices[2]{};
    devices[0].usUsagePage = 0x01;
    devices[0].usUsage = 0x02; // mouse
    devices[0].dwFlags = RIDEV_INPUTSINK;
    devices[0].hwndTarget = window_;

    devices[1].usUsagePage = 0x01;
    devices[1].usUsage = 0x06; // keyboard
    devices[1].dwFlags = RIDEV_INPUTSINK;
    devices[1].hwndTarget = window_;

    if (!RegisterRawInputDevices(devices, 2, sizeof(RAWINPUTDEVICE))) {
        LogError(L"RawInput.RegisterDevices", Win32ErrorMessage(GetLastError()));
        DestroyWindow(window_);
        window_ = nullptr;
        return false;
    }

    return true;
}

void RawInput::Stop() {
    if (window_ == nullptr) {
        return;
    }

    RAWINPUTDEVICE devices[2]{};
    devices[0].usUsagePage = 0x01;
    devices[0].usUsage = 0x02;
    devices[0].dwFlags = RIDEV_REMOVE;
    devices[0].hwndTarget = nullptr;

    devices[1].usUsagePage = 0x01;
    devices[1].usUsage = 0x06;
    devices[1].dwFlags = RIDEV_REMOVE;
    devices[1].hwndTarget = nullptr;

    RegisterRawInputDevices(devices, 2, sizeof(RAWINPUTDEVICE));

    DestroyWindow(window_);
    window_ = nullptr;
    // Forget the cached cursor position so a restart re-notifies the overlay.
    hasPosition_ = false;
    lastPosition_ = POINT{};
    for (int i = 0; i < kButtonSlotCount; ++i) {
        hasLastUp_[i] = false;
        lastUpTick_[i] = 0;
    }
    std::fill(std::begin(keyDown_), std::end(keyDown_), false);
    std::fill(std::begin(keyDownSince_), std::end(keyDownSince_), 0ULL);
    hasParkedCursor_ = false;
    parkedCursor_ = POINT{};
    parkedTravelX_ = 0;
    parkedTravelY_ = 0;
    parkedSince_ = 0;
    remoteControl_ = false;
}

void RawInput::ResetKeyStates() {
    std::fill(std::begin(keyDown_), std::end(keyDown_), false);
    std::fill(std::begin(keyDownSince_), std::end(keyDownSince_), 0ULL);
}

LRESULT CALLBACK RawInput::WndProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        auto* self = reinterpret_cast<RawInput*>(create->lpCreateParams);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return TRUE;
    }

    auto* self = reinterpret_cast<RawInput*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_INPUT && self != nullptr) {
        self->HandleInput(lParam);
        // Microsoft requires DefWindowProc for WM_INPUT (both RIM_INPUT and
        // RIM_INPUTSINK) so the system can perform its cleanup for the raw
        // input buffer. Returning early used to skip that step.
        return DefWindowProcW(window, message, wParam, lParam);
    }
    if (message == WM_DESTROY) {
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

bool RawInput::IsPushingOutwards(POINT cursor, LONG dx, LONG dy) const {
    // The cursor cannot leave the virtual desktop, so movement pointing away
    // from the screen leaves it in place for a legitimate reason.
    const int left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (width <= 0 || height <= 0) {
        return false;
    }
    const int right = left + width;
    const int bottom = top + height;

    return (cursor.x <= left && dx < 0) || (cursor.x >= right - 1 && dx > 0) ||
           (cursor.y <= top && dy < 0) || (cursor.y >= bottom - 1 && dy > 0);
}

bool RawInput::TrackRemoteControl(POINT cursor, LONG dx, LONG dy, bool absolute) {
    const ULONGLONG now = GetTickCount64();

    if (!hasParkedCursor_) {
        parkedCursor_ = cursor;
        parkedTravelX_ = 0;
        parkedTravelY_ = 0;
        parkedSince_ = now;
        hasParkedCursor_ = true;
        return remoteControl_;
    }

    const bool cursorMoved = cursor.x != parkedCursor_.x || cursor.y != parkedCursor_.y;
    if (cursorMoved) {
        // The cursor follows the mouse again: the local user is back in
        // control, so any external takeover is over.
        parkedCursor_ = cursor;
        parkedTravelX_ = 0;
        parkedTravelY_ = 0;
        parkedSince_ = now;
        gaveUp_ = false;
        if (remoteControl_) {
            remoteControl_ = false;
            LogError(L"RawInput.RemoteControl", L"鼠标交还本地控制，恢复计数");
        }
        return false;
    }

    // Pointer-locked games park the cursor in the middle of the screen and keep
    // sending deltas, which matches the takeover heuristic exactly. The cursor
    // never moves there, so without a time limit the app would stay suppressed
    // for the entire game session. After a generous window, stop suppressing
    // until the cursor moves again (i.e. the real state changed).
    if (remoteControl_ && now - remoteSince_ >= kRemoteControlMaxMs) {
        remoteControl_ = false;
        gaveUp_ = true;
        LogError(L"RawInput.RemoteControl",
                 L"接管持续超过 30 秒，判定为指针锁定，恢复计数");
        return false;
    }
    if (gaveUp_) {
        return false;
    }

    if (absolute) {
        // An absolute-position packet carries normalised screen coordinates
        // (0..65535) in lLastX/lLastY, not a delta, so it must not count
        // towards the travel budget. The cursor still did not move, so the
        // freeze timer keeps running: "how long has the cursor been still"
        // must not depend on which kind of packet arrived.
        return remoteControl_;
    }

    if (dx == 0 && dy == 0) {
        return remoteControl_;
    }

    if (IsPushingOutwards(cursor, dx, dy)) {
        // Blocked by the screen edge, not held in place: keep the state as is
        // but do not count the travel towards the takeover threshold.
        return remoteControl_;
    }

    // Travel is cumulative distance, not net displacement: add each packet's
    // absolute delta independently so back-and-forth movement does not cancel
    // itself out. Clamp each accumulator at the threshold once it reaches it,
    // keeping both non-negative and preventing LONG overflow from repeated
    // packets; their sum is therefore bounded as well.
    parkedTravelX_ += std::abs(dx);
    if (parkedTravelX_ >= kParkedMinTravel) {
        parkedTravelX_ = kParkedMinTravel;
    }
    parkedTravelY_ += std::abs(dy);
    if (parkedTravelY_ >= kParkedMinTravel) {
        parkedTravelY_ = kParkedMinTravel;
    }
    const LONG travel = parkedTravelX_ + parkedTravelY_;
    const ULONGLONG frozenMs = now - parkedSince_;

    if (!remoteControl_ && travel >= kParkedMinTravel &&
        frozenMs >= kParkedFreezeMs) {
        remoteControl_ = true;
        remoteSince_ = now;
        LogError(L"RawInput.RemoteControl",
                  L"检测到鼠标被远程控制软件接管，忽略此时的点击");
    }
    return remoteControl_;
}

LRESULT RawInput::HandleInput(LPARAM lParam) {
    // GetMessageTime() is only meaningful while a message is being dispatched;
    // WndProc calls us directly for WM_INPUT, so this is the packet timestamp.
    // Unlike GetTickCount64() it is not affected by queue backlog.
    const LONG msgTime = GetMessageTime();

    RAWINPUT input{};
    UINT size = sizeof(input);
    // pcbSize is in/out: on success it holds the number of bytes copied (which
    // is smaller than sizeof(RAWINPUT) for keyboard packets), so comparing the
    // return value against it is meaningless. Check for the -1 error sentinel
    // and a plausible payload length instead.
    const UINT copied = GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT,
                                        &input, &size, sizeof(RAWINPUTHEADER));
    if (copied == static_cast<UINT>(-1) || size < sizeof(RAWINPUTHEADER) ||
        size > sizeof(input)) {
        return 0;
    }

    if (input.header.dwType == RIM_TYPEMOUSE) {
        POINT point{};
        if (!GetCursorPos(&point)) {
            return 0;
        }
        const RAWMOUSE& mouse = input.data.mouse;
        const bool synthetic = (input.header.hDevice == nullptr);

        // A KVM / remote-control tool parks the cursor and swallows the
        // clicks with a low-level hook, but Raw Input still delivers them.
        // While the mouse is taken over the clicks belong to the remote
        // machine, so they must not be counted nor shown here.
        const bool absolute = (mouse.usFlags & MOUSE_MOVE_ABSOLUTE) != 0;
        const bool remoteControl =
            TrackRemoteControl(point, mouse.lLastX, mouse.lLastY, absolute);

        auto deliver = [&](USHORT downFlag, USHORT upFlag, InputButton button) {
            const int index = static_cast<int>(button);
            if ((mouse.usButtonFlags & downFlag) != 0 && callbacks_.onButton &&
                !remoteControl) {
                // Unsigned subtraction stays correct across the 32-bit
                // GetMessageTime wrap-around (~49.7 days).
                const DWORD gap = static_cast<DWORD>(msgTime) -
                    static_cast<DWORD>(lastUpTick_[index]);
                const bool replay = synthetic && hasLastUp_[index] &&
                    gap < kSyntheticReplayWindowMs;
                if (!replay) {
                    callbacks_.onButton(button, true, point);
                }
            }
            if ((mouse.usButtonFlags & upFlag) != 0) {
                lastUpTick_[index] = msgTime;
                hasLastUp_[index] = true;
                // The UP is always delivered, even while the mouse is taken
                // over. main.cpp keeps a per-button "down" flag that is only
                // cleared by the UP callback, so delivering the UP keeps both
                // sides balanced: a DOWN that was suppressed leaves the flag
                // false and the UP is ignored by main.cpp's own guard.
                if (callbacks_.onButton) {
                    callbacks_.onButton(button, false, point);
                }
            }
        };

        deliver(RI_MOUSE_LEFT_BUTTON_DOWN, RI_MOUSE_LEFT_BUTTON_UP, InputButton::Left);
        deliver(RI_MOUSE_MIDDLE_BUTTON_DOWN, RI_MOUSE_MIDDLE_BUTTON_UP, InputButton::Middle);
        deliver(RI_MOUSE_RIGHT_BUTTON_DOWN, RI_MOUSE_RIGHT_BUTTON_UP, InputButton::Right);
        deliver(RI_MOUSE_BUTTON_4_DOWN, RI_MOUSE_BUTTON_4_UP, InputButton::X1);
        deliver(RI_MOUSE_BUTTON_5_DOWN, RI_MOUSE_BUTTON_5_UP, InputButton::X2);

        // Raw Input sends a packet for every button/wheel event too. Only
        // notify the hover overlay when the cursor actually moved, otherwise a
        // high-polling-rate mouse causes needless redraws and timer wakeups.
        const bool positionChanged = !hasPosition_ ||
            point.x != lastPosition_.x || point.y != lastPosition_.y;
        if (positionChanged) {
            lastPosition_ = point;
            hasPosition_ = true;
            if (callbacks_.onMove) {
                callbacks_.onMove(point);
            }
        }
    } else if (input.header.dwType == RIM_TYPEKEYBOARD) {
        const RAWKEYBOARD& keyboard = input.data.keyboard;
        const bool keyDown = keyboard.Message == WM_KEYDOWN || keyboard.Message == WM_SYSKEYDOWN;

        if (keyDown && keyboard.VKey == VK_SNAPSHOT) {
            if (callbacks_.onPrintScreen) {
                callbacks_.onPrintScreen();
            }
        } else if (keyDown && keyboard.VKey == 'S') {
            const bool winDown = (GetKeyState(VK_LWIN) & 0x8000) != 0 || (GetKeyState(VK_RWIN) & 0x8000) != 0;
            const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if (winDown && shiftDown && callbacks_.onPrintScreen) {
                callbacks_.onPrintScreen();
            }
        }

        // Count one event per physical press. Raw Input has no documented
        // auto-repeat flag (RI_KEY_REPEAT is absent from the SDK headers), so
        // track the down/up edge ourselves: while a key is held Windows keeps
        // sending WM_KEYDOWN packets, but only the first one crosses the edge.
        const bool keyUp = keyboard.Message == WM_KEYUP || keyboard.Message == WM_SYSKEYUP;
        const USHORT vkey = keyboard.VKey;
        if (vkey < 256 && callbacks_.onKey) {
            // Track edges by the resolved physical code, not the reported VK:
            // main Enter and numpad Enter (or left/right Shift) can share a VK
            // but must not suppress each other's down edge.
            const BYTE code = PhysicalVirtualKey(
                vkey, keyboard.MakeCode, keyboard.Flags);
            if (keyDown) {
                // A hotkey or a filter driver can swallow the UP packet. If the
                // key has been "held" for far longer than any auto-repeat gap,
                // treat this packet as a fresh press instead of a repeat;
                // otherwise that key would never count again this session.
                const ULONGLONG now = GetTickCount64();
                const bool stale = keyDown_[code] &&
                    now - keyDownSince_[code] > kKeyDownStaleMs;
                if (!keyDown_[code] || stale) {
                    keyDown_[code] = true;
                    keyDownSince_[code] = now;
                    callbacks_.onKey(code);
                }
            } else if (keyUp) {
                keyDown_[code] = false;
            }
        }
    }

    return 0;
}

}
