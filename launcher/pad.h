// The launcher with a controller: D-pad or left stick moves, left / right change an
// option, A selects, B goes back, LB / RB change section, Start plays. The smaller
// windows, lists and message boxes work too.
//
// Controllers are read through SDL, as in the game (PlayStation, Xbox and others), on a
// thread of their own; a timer on the window's thread turns presses into the keys the
// window already understands. Without SDL: XInput (Xbox controllers only).
#pragma once

#include <windows.h>
#include <xinput.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <string>
#include <thread>

#if LAUNCHER_HAVE_SDL
#define SDL_MAIN_HANDLED
#include <SDL.h>
#endif

namespace launcher_pad
{
    // What differs between the launchers.
    struct Host
    {
        HWND window = nullptr;
        int testText = 0;                       // the id of the Controller test window's text
        std::function<HWND()> lit;              // the highlighted row
        std::function<HWND()> tab;              // the open section
        std::function<void(int)> section;       // go this many sections on
        std::function<void()> play;
        std::function<int()> menuAt;            // in the list that opened: which choice is the current one
        std::function<void(bool, bool)> changed;   // connected, PlayStation
        WPARAM tabEnter = VK_RIGHT;             // the key that goes from a section into its options
    };
    inline Host s_host;

    enum : uint32_t { kUp = 1, kDown = 2, kLeft = 4, kRight = 8, kA = 16, kB = 32, kLB = 64, kRB = 128, kStart = 256 };

    // ---- Reading the controllers ----
    inline std::atomic<uint32_t> s_buttons{ 0 };
    inline std::atomic<bool> s_connected{ false }, s_playstation{ false }, s_stop{ false };
    inline std::thread s_thread;

    // A stick pushed most of the way, one direction at a time. y: down is positive.
    inline uint32_t Stick(int x, int y)
    {
        constexpr int kReach = 17000;
        if (std::max(std::abs(x), std::abs(y)) < kReach)
            return 0;
        return std::abs(x) > std::abs(y) ? (x < 0 ? kLeft : kRight) : (y < 0 ? kUp : kDown);
    }

    inline void ReadXInput()
    {
        typedef DWORD(WINAPI * GetState)(DWORD, XINPUT_STATE*);
        GetState get = nullptr;
        for (const wchar_t* name : { L"xinput1_4.dll", L"xinput9_1_0.dll" })
            if (HMODULE x = get ? nullptr : LoadLibraryW(name))
                get = reinterpret_cast<GetState>(reinterpret_cast<void*>(GetProcAddress(x, "XInputGetState")));
        for (int wait[4] = {}; get && !s_stop; Sleep(8))
        {
            uint32_t all = 0;
            bool any = false;
            for (DWORD i = 0; i < 4; i++)
            {
                if (wait[i] > 0 && wait[i]--)   // asking for a missing controller is slow: once a second
                    continue;
                XINPUT_STATE st{};
                if (get(i, &st) != ERROR_SUCCESS)
                {
                    wait[i] = 125;
                    continue;
                }
                any = true;
                static const struct { WORD from; uint32_t to; } kMap[] = {
                    { XINPUT_GAMEPAD_DPAD_UP, kUp }, { XINPUT_GAMEPAD_DPAD_DOWN, kDown }, { XINPUT_GAMEPAD_DPAD_LEFT, kLeft },
                    { XINPUT_GAMEPAD_DPAD_RIGHT, kRight }, { XINPUT_GAMEPAD_A, kA }, { XINPUT_GAMEPAD_B, kB },
                    { XINPUT_GAMEPAD_LEFT_SHOULDER, kLB }, { XINPUT_GAMEPAD_RIGHT_SHOULDER, kRB }, { XINPUT_GAMEPAD_START, kStart } };
                for (auto& m : kMap)
                    if (st.Gamepad.wButtons & m.from)
                        all |= m.to;
                all |= Stick(st.Gamepad.sThumbLX, -int(st.Gamepad.sThumbLY));
            }
            s_buttons = all;
            s_connected = any;
        }
    }

    inline void Read()
    {
#if LAUNCHER_HAVE_SDL
        SDL_SetMainReady();
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");   // SDL has no window here; Tick() checks ours
        SDL_SetHint(SDL_HINT_JOYSTICK_THREAD, "1");
        if (SDL_Init(SDL_INIT_GAMECONTROLLER) == 0)
        {
            SDL_GameController* pads[8] = {};
            while (!s_stop)
            {
                SDL_Event e;
                while (SDL_PollEvent(&e))
                {
                    if (e.type == SDL_CONTROLLERDEVICEADDED)
                    {
                        SDL_GameController* c = SDL_GameControllerOpen(e.cdevice.which);
                        auto free = std::find(std::begin(pads), std::end(pads), nullptr);
                        if (c && free != std::end(pads) && std::find(std::begin(pads), std::end(pads), c) == std::end(pads))
                            *free = c;
                        else if (c)
                            SDL_GameControllerClose(c);   // one open too many
                    }
                    else if (e.type == SDL_CONTROLLERDEVICEREMOVED)
                        for (auto& c : pads)
                            if (c && c == SDL_GameControllerFromInstanceID(e.cdevice.which))
                            {
                                SDL_GameControllerClose(c);
                                c = nullptr;
                            }
                }
                // All of them together: Steam can show one controller as two.
                uint32_t all = 0;
                bool any = false, ps = false;
                for (auto* c : pads)
                {
                    if (!c)
                        continue;
                    static const struct { SDL_GameControllerButton from; uint32_t to; } kMap[] = {
                        { SDL_CONTROLLER_BUTTON_DPAD_UP, kUp }, { SDL_CONTROLLER_BUTTON_DPAD_DOWN, kDown },
                        { SDL_CONTROLLER_BUTTON_DPAD_LEFT, kLeft }, { SDL_CONTROLLER_BUTTON_DPAD_RIGHT, kRight },
                        { SDL_CONTROLLER_BUTTON_A, kA }, { SDL_CONTROLLER_BUTTON_B, kB },
                        { SDL_CONTROLLER_BUTTON_LEFTSHOULDER, kLB }, { SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, kRB },
                        { SDL_CONTROLLER_BUTTON_START, kStart } };
                    for (auto& m : kMap)
                        if (SDL_GameControllerGetButton(c, m.from))
                            all |= m.to;
                    all |= Stick(SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTX), SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTY));
                    const SDL_GameControllerType type = SDL_GameControllerGetType(c);
                    ps |= type == SDL_CONTROLLER_TYPE_PS3 || type == SDL_CONTROLLER_TYPE_PS4 || type == SDL_CONTROLLER_TYPE_PS5;
                    any = true;
                }
                s_buttons = all;
                s_playstation = ps;
                s_connected = any;
                SDL_Delay(8);
            }
            for (auto* c : pads)
                if (c)
                    SDL_GameControllerClose(c);
            SDL_Quit();
            return;
        }
#endif
        ReadXInput();
    }

    // ---- Keys ----
    // Steam can also turn the controller into arrow keys, Enter and Escape. Whichever
    // comes first counts; the same key from the other within this time is dropped.
    constexpr ULONGLONG kTwice = 120;   // ms
    constexpr LPARAM kOurs = 1 << 25;   // a bit of WM_KEYDOWN's lParam that Windows leaves alone
    inline ULONGLONG s_padKey[256] = {}, s_otherKey[256] = {};

    inline LRESULT CALLBACK KeyHook(int code, WPARAM remove, LPARAM lp)
    {
        MSG& m = *reinterpret_cast<MSG*>(lp);
        if (code == HC_ACTION && remove == PM_REMOVE && m.message == WM_KEYDOWN && m.wParam < 256)
        {
            const ULONGLONG now = GetTickCount64();
            if (m.lParam & kOurs)
                m.lParam &= ~kOurs;
            else if (s_padKey[m.wParam] && now - s_padKey[m.wParam] < kTwice)
                m.message = WM_NULL;
            else
                s_otherKey[m.wParam] = now;
        }
        return CallNextHookEx(nullptr, code, remove, lp);
    }
    inline bool Claim(WPARAM key)   // false: the keyboard (or Steam) has just done it
    {
        const ULONGLONG now = GetTickCount64();
        if (s_otherKey[key] && now - s_otherKey[key] < kTwice)
            return false;
        s_padKey[key] = now;
        return true;
    }
    inline void Key(HWND to, WPARAM key)
    {
        if (to)
            PostMessageW(to, WM_KEYDOWN, key, 1 | kOurs);
    }

    // ---- The smaller windows ----
    inline bool Is(HWND h, const wchar_t* cls)
    {
        wchar_t name[64] = {};
        return h && GetClassNameW(h, name, 64) && !lstrcmpiW(name, cls);
    }
    // The nearest control in that direction.
    inline void MoveFocus(HWND window, uint32_t way)
    {
        SendMessageW(window, WM_CHANGEUISTATE, MAKEWPARAM(UIS_CLEAR, UISF_HIDEFOCUS), 0);
        HWND from = GetFocus();
        if (!from || !IsChild(window, from))
        {
            SetFocus(GetNextDlgTabItem(window, nullptr, FALSE));
            return;
        }
        RECT a;
        GetWindowRect(from, &a);
        HWND best = nullptr;
        int bestScore = 0;
        for (HWND h = GetWindow(window, GW_CHILD); h; h = GetWindow(h, GW_HWNDNEXT))
        {
            if (h == from || !IsWindowVisible(h) || !IsWindowEnabled(h) || !(GetWindowLongW(h, GWL_STYLE) & WS_TABSTOP))
                continue;
            RECT b;
            GetWindowRect(h, &b);
            const int dx = ((b.left + b.right) - (a.left + a.right)) / 2, dy = ((b.top + b.bottom) - (a.top + a.bottom)) / 2;
            const int along = way == kUp ? -dy : way == kDown ? dy : way == kLeft ? -dx : dx;
            const int across = std::abs(way & (kUp | kDown) ? dx : dy);
            const int score = along + across * 2;
            if (along > 4 && (!best || score < bestScore))
                best = h, bestScore = score;
        }
        if (best)
            SetFocus(best);
    }

    // ---- What a press does ----
    inline void Press(uint32_t button)
    {
        const WPARAM arrow = button == kUp ? VK_UP : button == kDown ? VK_DOWN : button == kLeft ? VK_LEFT : button == kRight ? VK_RIGHT : 0;
        const WPARAM key = arrow ? arrow : button == kA ? WPARAM(VK_RETURN) : button == kB ? WPARAM(VK_ESCAPE) : 0;
        if (key && !Claim(key))
            return;

        HWND focus = GetFocus();
        HWND window = focus ? GetAncestor(focus, GA_ROOT) : GetActiveWindow();
        GUITHREADINFO gui{};
        gui.cbSize = sizeof(gui);
        if (GetGUIThreadInfo(GetCurrentThreadId(), &gui) && (gui.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE)))
        {
            if (key)
                Key(gui.hwndMenuOwner ? gui.hwndMenuOwner : window, key);   // an open list
            return;
        }
        if (!window)
            return;

        if (window == s_host.window)
        {
            // The mouse can have lit another row than the one with the focus.
            if (HWND lit = s_host.lit(); lit && lit != focus && IsWindowVisible(lit) && IsWindowEnabled(lit))
                SetFocus(lit);
            focus = GetFocus();
            HWND tab = s_host.tab();
            if (!focus || !IsChild(window, focus) || !IsWindowVisible(focus))
            {
                SetFocus(tab);
                focus = tab;
            }
            if (button == kLB || button == kRB)
                s_host.section(button == kLB ? -1 : 1);
            else if (button == kStart)
                s_host.play();
            else if (button == kB)
                SetFocus(tab);
            else if (button == kA && focus == tab)
                Key(focus, s_host.tabEnter);
            else
                Key(focus, key);
            return;
        }
        if (Is(window, L"#32770"))   // a message box, or Windows' own file window
        {
            if (key)
                Key(focus ? focus : window, key);
            return;
        }
        if (s_host.testText && GetDlgItem(window, s_host.testText))
            return;   // the controller test: every button is being tried (Tick closes it)
        if (HWND list = FindWindowExW(window, nullptr, L"SysListView32", nullptr))
        {
            if (button & (kUp | kDown | kLB | kRB))
                SendMessageW(list, WM_VSCROLL, button == kUp ? SB_LINEUP : button == kDown ? SB_LINEDOWN : button == kLB ? SB_PAGEUP : SB_PAGEDOWN, 0);
            else if (button & (kA | kB))
                PostMessageW(window, WM_CLOSE, 0, 0);
            return;
        }
        // The key bindings.
        const bool combo = Is(focus, L"ComboBox");
        if (combo && SendMessageW(focus, CB_GETDROPPEDSTATE, 0, 0))
        {
            if (key)
                Key(focus, key);
        }
        else if (arrow)
            MoveFocus(window, button);
        else if (button == kB)
            PostMessageW(window, WM_CLOSE, 0, 0);
        else if (button == kA && combo)
            SendMessageW(focus, CB_SHOWDROPDOWN, TRUE, 0);
        else if (button == kA && Is(focus, L"Button"))
            PostMessageW(focus, BM_CLICK, 0, 0);
    }

    // Every 15 ms on the window's thread, also while a list or a message box is open.
    inline void CALLBACK Tick(HWND, UINT, UINT_PTR, DWORD)
    {
        static bool connected = false, playstation = false;
        if (connected != s_connected || playstation != s_playstation)
        {
            connected = s_connected, playstation = s_playstation;
            s_host.changed(connected, playstation);
        }

        static uint32_t before = ~0u;   // held since before the window opened: not a press
        static uint32_t repeating = 0;
        static ULONGLONG next = 0, backSince = 0, selected = 0;
        static bool menu = false;
        const uint32_t now = s_buttons;
        const ULONGLONG time = GetTickCount64();
        if (GetWindowThreadProcessId(GetForegroundWindow(), nullptr) != GetCurrentThreadId())
        {
            before = now, repeating = 0, backSince = 0;
            return;
        }

        // A list that A has just opened starts on its current choice.
        GUITHREADINFO gui{};
        gui.cbSize = sizeof(gui);
        const bool open = GetGUIThreadInfo(GetCurrentThreadId(), &gui) && (gui.flags & GUI_POPUPMENUMODE);
        if (open && !menu && time - selected < 600)
            for (int i = s_host.menuAt(); i >= 0; i--)
                Key(gui.hwndMenuOwner, VK_DOWN);
        menu = open;

        // Back held for a second closes the controller test.
        if (now & kB)
        {
            if (!(before & kB))
                backSince = time;
            HWND active = GetActiveWindow();
            if (backSince && time - backSince > 1000 && active && active != s_host.window && s_host.testText && GetDlgItem(active, s_host.testText))
            {
                backSince = 0;
                PostMessageW(active, WM_CLOSE, 0, 0);
            }
        }

        const uint32_t pressed = now & ~before;
        before = now;
        constexpr uint32_t kWays = kUp | kDown | kLeft | kRight;
        if (!(now & repeating))
            repeating = 0;
        for (uint32_t b = kUp; b <= kStart; b <<= 1)
            if (pressed & b)
            {
                if (b & kWays)
                    repeating = b, next = time + 400;
                if (b == kA)
                    selected = time;
                Press(b);
                return;   // one at a time
            }
        if (repeating && time >= next)
        {
            next = time + 90;
            Press(repeating);
        }
    }

    inline std::wstring Guide(bool connected, bool playstation)
    {
        return !connected ? L"" : playstation ? L"Cross select    Circle back    L1 / R1 section    Options play" : L"A select    B back    LB / RB section    Start play";
    }

    inline HHOOK s_hook = nullptr;
    inline void Start(Host host)
    {
        s_host = std::move(host);
        s_hook = SetWindowsHookExW(WH_GETMESSAGE, KeyHook, nullptr, GetCurrentThreadId());
        s_thread = std::thread(Read);
        SetTimer(nullptr, 0, 15, Tick);
    }
    inline void Stop()
    {
        s_stop = true;
        if (s_thread.joinable())
            s_thread.join();
        if (s_hook)
            UnhookWindowsHookEx(s_hook);
        s_hook = nullptr;
    }
}
