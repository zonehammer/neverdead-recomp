#include "game.h"
#include "input.h"
#include "log.h"
#include "memory.h"
#include "gpu/renderer.h"
#include "profiler.h"
#include "options.h"
#include "camscan.h"
#include "keybinds.h"
#include "photo.h"
#include "music.h"

#include <atomic>
#include <cmath>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <xinput.h>
#endif
#if ND_HAVE_SDL
#define SDL_MAIN_HANDLED
#include <SDL.h>
#include <thread>
#endif

// Controllers: with SDL2 (Windows builds), any pad SDL knows - PlayStation 4/5,
// Xbox, Switch Pro and others - through one input thread that owns SDL, with
// hot-plugging and rumble; pads take guest users 0-3 in the order they connect.
// Without SDL, or if it fails to start, XInput pads (Xbox-compatible only).
//
// Pad 0 is the union of: the first controller, the keyboard
// (Windows, keybinds.h and neverdead.ini key_*) and ND_AUTOPRESS (any platform), so the game can be
// driven with no controller attached and in automated test runs.
//
// ND_AUTOPRESS: a script of steps, run in turn from ND_AUTOPRESS_DELAY seconds
// after launch (default 50, i.e. after the intro videos), repeated forever
// unless it ends with EXIT. Steps, separated by commas:
//   A, START, ...       tap the button (held 0.2 s; the step takes 2 s); A+B taps both
//   WAIT:5              nothing for 5 s
//   TAP:DOWN:0.3        a quick tap (0.08 s), the next step 0.3 s after it
//   MENU                open or close the F1 menu
//   PROMPTS:n           change the button prompts option (0-3)
//   HOLD:RT:3           hold a button (or LT / RT) for 3 s
//   MOVE:UP:3           left stick UP / DOWN / LEFT / RIGHT for 3 s
//   LOOK:LEFT:1         right stick likewise
//   HOLD:LT:3:LEFT      hold a button with the right stick pushed (sword swings)
//   MOUSE:x:y[:s]       move the mouse by that many counts, over s seconds (native look only)
//   MOUSEBG:x:y:s       the same, with the following steps run meanwhile
//   FPS:n               change the frame rate option
//   EFFECT:n:percent    one of the game's picture effects (effects.h, from 0)
//   FILTER:n:percent    screen filter n at that strength
//   EXIT                quit cleanly (logs "Autopress: script finished")
// tools/soak_test.py uses this to play through the menus and the first level.
//
// ND_RECORD_INPUT=<file> records controller 0 (pads, keyboard and mouse, as the
// game sees them) to a file; ND_REPLAY=<file> plays such a recording back, at
// the same times after launch (tools/soak_test.py --record).

namespace nd
{
    void RequestMemoryDump();   // memdump.cpp
    namespace
    {
        constexpr uint16_t kUp = 0x0001, kDown = 0x0002, kLeft = 0x0004, kRight = 0x0008,
                           kStart = 0x0010, kBack = 0x0020, kLThumb = 0x0040, kRThumb = 0x0080,
                           kLB = 0x0100, kRB = 0x0200, kA = 0x1000, kB = 0x2000, kX = 0x4000, kY = 0x8000;

        struct NamedButton { const char* name; uint16_t bit; };
        constexpr NamedButton kNames[] = {
            { "UP", kUp }, { "DOWN", kDown }, { "LEFT", kLeft }, { "RIGHT", kRight },
            { "START", kStart }, { "BACK", kBack }, { "LTHUMB", kLThumb }, { "RTHUMB", kRThumb },
            { "LB", kLB }, { "RB", kRB }, { "A", kA }, { "B", kB }, { "X", kX }, { "Y", kY },
        };

        const auto s_start = std::chrono::steady_clock::now();

        // ND_SCRIPT_ONLY=1 (tests): the real controllers, keyboard and mouse are left
        // alone, so a test copy can run while the PC is in use.
        bool ScriptOnly()
        {
            static const bool on = [] {
                const char* v = std::getenv("ND_SCRIPT_ONLY");
                return v && v[0] == '1';
            }();
            return on;
        }

        // ND_AUTOPRESS MOUSE steps: counts handed to TakeLookDelta over a time.
        std::mutex s_testMouseLock;
        struct TestMouse { int x = 0, y = 0, sentX = 0, sentY = 0; double begin = 0, seconds = 0; } s_testMouse;

        double TestClock() { return std::chrono::duration<double>(std::chrono::steady_clock::now() - s_start).count(); }

        void StartTestMouse(int x, int y, double seconds)
        {
            std::lock_guard lock(s_testMouseLock);
            s_testMouse = { x, y, 0, 0, TestClock(), seconds };
        }

        bool TakeTestMouse(double& dx, double& dy)
        {
            std::lock_guard lock(s_testMouseLock);
            TestMouse& m = s_testMouse;
            double part = m.seconds > 0 ? std::min(1.0, (TestClock() - m.begin) / m.seconds) : 1.0;
            int x = int(std::lround(m.x * part)), y = int(std::lround(m.y * part));
            dx = x - m.sentX, dy = y - m.sentY;
            m.sentX = x, m.sentY = y;
            return dx != 0 || dy != 0;
        }

        struct AutoPress
        {
            enum class Kind { Tap, QuickTap, Wait, Hold, Move, Look, Menu, Prompts, Mouse, Fps, Effect, Filter, Exit };
            struct Step { Kind kind; uint16_t bits; int trigger; int dx, dy; double seconds; };
            std::vector<Step> steps;
            double delay = 50.0, total = 0;
            bool once = false;

            // A button, LT / RT, or several at once: "LTHUMB+RTHUMB".
            static bool Button(const std::string& name, uint16_t& bits, int& trigger)
            {
                bits = 0;
                trigger = 0;
                size_t p = 0;
                while (p <= name.size())
                {
                    size_t e = name.find('+', p);
                    if (e == std::string::npos) e = name.size();
                    std::string one = name.substr(p, e - p);
                    p = e + 1;
                    bool found = false;
                    if (one == "LT") trigger |= 1, found = true;
                    if (one == "RT") trigger |= 2, found = true;
                    for (auto& n : kNames)
                        if (one == n.name)
                            bits |= n.bit, found = true;
                    if (!found)
                        return false;
                }
                return bits || trigger;
            }

            static bool Direction(const std::string& name, int& dx, int& dy)
            {
                dx = name == "LEFT" ? -1 : name == "RIGHT" ? 1 : 0;
                dy = name == "DOWN" ? -1 : name == "UP" ? 1 : 0;
                return dx || dy;
            }

            AutoPress()
            {
                const char* env = std::getenv("ND_AUTOPRESS");
                if (!env || !*env)
                    return;
                if (const char* d = std::getenv("ND_AUTOPRESS_DELAY"))
                    delay = std::atof(d);
                std::string s(env);
                for (auto& c : s) c = char(std::toupper((unsigned char)c));
                size_t p = 0;
                while (p <= s.size())
                {
                    size_t e = s.find(',', p);
                    if (e == std::string::npos) e = s.size();
                    std::string tok = s.substr(p, e - p);
                    p = e + 1;
                    tok.erase(std::remove(tok.begin(), tok.end(), ' '), tok.end());
                    if (tok.empty())
                        continue;
                    std::vector<std::string> part;
                    for (size_t q = 0;;)
                    {
                        size_t c = tok.find(':', q);
                        part.push_back(tok.substr(q, c == std::string::npos ? std::string::npos : c - q));
                        if (c == std::string::npos) break;
                        q = c + 1;
                    }
                    Step step{ Kind::Tap, 0, 0, 0, 0, 2.0 };
                    bool ok = false;
                    if (part[0] == "EXIT")
                        step.kind = Kind::Exit, step.seconds = 0, ok = true;
                    else if (part[0] == "MENU")
                        step.kind = Kind::Menu, ok = true;
                    else if (part[0] == "PROMPTS" && part.size() == 2)
                        step.kind = Kind::Prompts, step.trigger = std::atoi(part[1].c_str()), ok = true;
                    else if (part[0] == "TAP" && part.size() == 3)
                    {
                        step.kind = Kind::QuickTap;
                        step.seconds = std::atof(part[2].c_str());
                        ok = Button(part[1], step.bits, step.trigger);
                    }
                    else if ((part[0] == "EFFECT" || part[0] == "FILTER") && part.size() == 3)
                    {
                        step.kind = part[0] == "EFFECT" ? Kind::Effect : Kind::Filter;
                        step.dx = std::atoi(part[1].c_str()), step.dy = std::atoi(part[2].c_str());
                        ok = true;
                    }
                    else if (part[0] == "FPS" && part.size() == 2)
                        step.kind = Kind::Fps, step.trigger = std::atoi(part[1].c_str()), ok = true;
                    else if ((part[0] == "MOUSE" || part[0] == "MOUSEBG") && (part.size() == 3 || part.size() == 4))
                    {
                        step.kind = Kind::Mouse;
                        step.dx = std::atoi(part[1].c_str()), step.dy = std::atoi(part[2].c_str());
                        step.trigger = part.size() == 4 ? int(std::atof(part[3].c_str()) * 1000) : 0;
                        step.seconds = 1.0 + step.trigger / 1000.0;
                        if (part[0] == "MOUSEBG")   // the next steps run while it moves
                            step.seconds = 0.1;
                        ok = true;
                    }
                    else if (part[0] == "WAIT" && part.size() == 2)
                        step.kind = Kind::Wait, step.seconds = std::atof(part[1].c_str()), ok = true;
                    else if (part[0] == "HOLD" && (part.size() == 3 || part.size() == 4))
                    {
                        step.kind = Kind::Hold;
                        step.seconds = std::atof(part[2].c_str());
                        ok = Button(part[1], step.bits, step.trigger) &&
                             (part.size() == 3 || Direction(part[3], step.dx, step.dy));
                    }
                    else if ((part[0] == "MOVE" || part[0] == "LOOK") && part.size() == 3)
                    {
                        step.kind = part[0] == "MOVE" ? Kind::Move : Kind::Look;
                        step.seconds = std::atof(part[2].c_str());
                        ok = Direction(part[1], step.dx, step.dy);
                    }
                    else if (part.size() == 1)
                        ok = Button(part[0], step.bits, step.trigger);
                    if (!ok)
                    {
                        Log("Input: ND_AUTOPRESS step \"%s\" not understood; skipped", tok.c_str());
                        continue;
                    }
                    if (step.kind == Kind::Exit)
                        once = true;
                    total += step.seconds;
                    steps.push_back(step);
                }
                Log("Input: ND_AUTOPRESS with %zu steps (%.0f s), starting after %.0f s%s", steps.size(), total, delay,
                    once ? ", then exiting" : "");
            }

            // What the script holds now; false when it isn't running.
            bool Now(uint16_t& bits, uint8_t& lt, uint8_t& rt, int16_t& lx, int16_t& ly, int16_t& rx, int16_t& ry) const
            {
                if (steps.empty())
                    return false;
                double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - s_start).count() - delay;
                if (t < 0 || total <= 0)
                    return false;
                if (!once)
                    t = std::fmod(t, total);
                static size_t s_logged = SIZE_MAX;
                for (size_t i = 0; i < steps.size(); i++)
                {
                    const Step& st = steps[i];
                    if (st.kind == Kind::Exit && t >= 0)
                    {
                        Log("Autopress: script finished");
                        LogFlush();
                        renderer_host::ExitProcess();
                    }
                    if (t >= st.seconds)
                    {
                        t -= st.seconds;
                        continue;
                    }
                    if (s_logged != i)
                    {
                        s_logged = i;
                        Log("Autopress: step %zu of %zu", i + 1, steps.size());
                        if (st.kind == Kind::Menu)
                            renderer::ToggleOverlay();
                        if (st.kind == Kind::Prompts)
                            options::SetButtonPrompts(st.trigger);
                        if (st.kind == Kind::Fps)
                            options::SetFps(st.trigger);
                        if (st.kind == Kind::Effect)
                            options::SetEffect(st.dx, st.dy), renderer::RefreshOptions(), Log("Input: effect %d at %d%%", st.dx, st.dy);
                        if (st.kind == Kind::Filter)
                            options::SetScreenFilter(st.dx, st.dy), renderer::RefreshOptions(), Log("Input: filter %d at %d%%", st.dx, st.dy);
                        if (st.kind == Kind::Mouse)
                            StartTestMouse(st.dx, st.dy, st.trigger / 1000.0);
                    }
                    bool down = st.kind == Kind::Hold || (st.kind == Kind::Tap && t < 0.2) || (st.kind == Kind::QuickTap && t < 0.08);
                    if (down)
                    {
                        bits |= st.bits;
                        if (st.trigger & 1) lt = 255;
                        if (st.trigger & 2) rt = 255;
                    }
                    if (st.kind == Kind::Move)
                        lx = int16_t(st.dx * 32767), ly = int16_t(st.dy * 32767);
                    if (st.kind == Kind::Look)
                        rx = int16_t(st.dx * 20000), ry = int16_t(st.dy * 20000);
                    if (st.kind == Kind::Hold && (st.dx || st.dy))
                        rx = int16_t(st.dx * 32767), ry = int16_t(st.dy * 32767);
                    return true;
                }
                return false;
            }
        };
        const AutoPress& Auto() { static AutoPress a; return a; }
        std::atomic<bool> s_scriptRunning{ false };
        std::atomic<uint16_t> s_scriptButtons{ 0 };   // what the script holds now
        std::atomic<int16_t> s_scriptLx{ 0 }, s_scriptLy{ 0 };

        // ---- Recording and replay (ND_RECORD_INPUT / ND_REPLAY) ----
        // One line per change: seconds since launch, buttons (hex), LT, RT, LX, LY, RX, RY.
        struct InputEvent { double t; uint16_t buttons; uint8_t lt, rt; int16_t lx, ly, rx, ry; };

        double SinceStart()
        {
            return std::chrono::duration<double>(std::chrono::steady_clock::now() - s_start).count();
        }

        struct Recorder
        {
            std::FILE* file = nullptr;
            InputEvent last{};
            std::mutex lock;
            Recorder()
            {
                const char* path = std::getenv("ND_RECORD_INPUT");
                if (!path || !*path)
                    return;
                file = std::fopen(path, "w");
                Log(file ? "Input: recording controller 0 to %s" : "Input: can't write the recording %s", path);
                if (file)
                    std::fprintf(file, "# ND input recording: seconds buttons lt rt lx ly rx ry\n");
            }
            // Sticks are rounded so a resting stick's noise isn't recorded.
            static int16_t Round(int16_t v)
            {
                int r = (int(v) + (v >= 0 ? 1024 : -1024)) / 2048 * 2048;
                return int16_t(std::clamp(r, -32768, 32767));
            }
            void Note(const HostPadState& s)
            {
                if (!file)
                    return;
                InputEvent e{ SinceStart(), s.buttons, s.leftTrigger, s.rightTrigger,
                              Round(s.lx), Round(s.ly), Round(s.rx), Round(s.ry) };
                std::lock_guard g(lock);
                if (e.buttons == last.buttons && e.lt == last.lt && e.rt == last.rt && e.lx == last.lx &&
                    e.ly == last.ly && e.rx == last.rx && e.ry == last.ry)
                    return;
                last = e;
                std::fprintf(file, "%.3f %04X %u %u %d %d %d %d\n", e.t, e.buttons, e.lt, e.rt, e.lx, e.ly, e.rx, e.ry);
                std::fflush(file);
            }
        };
        Recorder& Recording() { static Recorder r; return r; }

        struct Replay
        {
            std::vector<InputEvent> events;
            Replay()
            {
                const char* path = std::getenv("ND_REPLAY");
                if (!path || !*path)
                    return;
                if (std::FILE* f = std::fopen(path, "r"))
                {
                    char line[160];
                    while (std::fgets(line, sizeof(line), f))
                    {
                        InputEvent e{};
                        unsigned b, lt, rt;
                        int lx, ly, rx, ry;
                        if (line[0] == '#' ||
                            std::sscanf(line, "%lf %x %u %u %d %d %d %d", &e.t, &b, &lt, &rt, &lx, &ly, &rx, &ry) != 8)
                            continue;
                        e.buttons = uint16_t(b), e.lt = uint8_t(lt), e.rt = uint8_t(rt);
                        e.lx = int16_t(lx), e.ly = int16_t(ly), e.rx = int16_t(rx), e.ry = int16_t(ry);
                        events.push_back(e);
                    }
                    std::fclose(f);
                }
                Log("Input: replaying %zu input changes from %s (%.0f s)", events.size(), path,
                    events.empty() ? 0.0 : events.back().t);
            }
            // The recorded state now; after the end, waits 10 s and exits cleanly.
            void Now(uint16_t& bits, uint8_t& lt, uint8_t& rt, int16_t& lx, int16_t& ly, int16_t& rx, int16_t& ry) const
            {
                if (events.empty())
                    return;
                double t = SinceStart();
                // ND_REPLAY_STAY=1: at the end, control goes back to the player
                // (a recording that gets you somewhere, e.g. a fight to test).
                static const bool stay = [] {
                    const char* v = std::getenv("ND_REPLAY_STAY");
                    return v && v[0] == '1';
                }();
                if (stay && t > events.back().t + 0.5)
                {
                    static bool said = false;
                    if (!said)
                    {
                        said = true;
                        Log("Input: end of the recording; the controls are yours");
                    }
                    return;
                }
                if (t > events.back().t + 10)
                {
                    Log("Autopress: script finished (end of the recording)");
                    LogFlush();
                    renderer_host::ExitProcess();
                }
                auto it = std::upper_bound(events.begin(), events.end(), t,
                                           [](double v, const InputEvent& e) { return v < e.t; });
                if (it == events.begin())
                    return;
                const InputEvent& e = *(it - 1);
                bits |= e.buttons;
                lt = std::max(lt, e.lt), rt = std::max(rt, e.rt);
                lx = e.lx, ly = e.ly, rx = e.rx, ry = e.ry;
            }
        };
        const Replay& Replaying() { static Replay r; return r; }

#ifdef _WIN32
        // keybinds::kActions order: 4 move directions, then these buttons
        // (0 = a trigger: lt, rt).
        constexpr uint16_t kActionBits[keybinds::kActionCount] = {
            0, 0, 0, 0, kA, kB, kX, kY, kLB, kRB, 0, 0, kLThumb, kRThumb, kStart, kBack, kUp, kDown, kLeft, kRight,
        };
        enum { kMoveUp, kMoveDown, kMoveLeft, kMoveRight, kTriggerL = 10, kTriggerR = 11 };

        // Parsed bindings, rebuilt when neverdead.ini / the overlay changes one.
        std::vector<int> s_keys[keybinds::kActionCount];
        int s_keysVersion = -1;

        bool ActionHeld(int action)
        {
            for (int vk : s_keys[action])
                if (GetAsyncKeyState(vk) & 0x8000)
                    return true;
            return false;
        }

        // The keyboard only counts while this process's console (or, later, window)
        // is in the foreground, so typing elsewhere doesn't drive the game.
        bool OurWindowFocused()
        {
            HWND fg = GetForegroundWindow();
            if (!fg)
                return false;
            // (The console counts only before the game window opens: with the game
            // started from a command prompt, switching to it no longer drives the game.)
            if (fg == GetConsoleWindow())
                return !renderer::Running();
            DWORD pid = 0;
            GetWindowThreadProcessId(fg, &pid);
            return pid == GetCurrentProcessId();
        }

        // ---- Mouse aim: mouse movement drives the right stick ----
        // While the game window is in front (and the F1 overlay closed) the cursor
        // is hidden, kept in the window and re-centred after every read; the
        // movement since the last read, as a speed, becomes a stick deflection.
        struct MouseState
        {
            bool captured = false;
            POINT center{};
            double accX = 0, accY = 0;
            std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
            double stickX = 0, stickY = 0;
            double directX = 0, directY = 0;   // pixels not yet taken by the pad hook (direct aim)
            double lookX = 0, lookY = 0;       // pixels not yet taken by the camera hook (mouselook.cpp)
            std::chrono::steady_clock::time_point lastLook{};   // the camera hook's last call
        };
        MouseState s_mouse;
        std::mutex s_mouseLock;

        uint16_t BindingBits(const std::string& name, uint8_t& lt, uint8_t& rt)
        {
            if (name == "LT") { lt = 255; return 0; }
            if (name == "RT") { rt = 255; return 0; }
            for (auto& n : kNames)
                if (name == n.name)
                    return n.bit;
            return 0;
        }

        void ReleaseMouse()
        {
            if (!s_mouse.captured)
                return;
            ClipCursor(nullptr);
            renderer::SetCursorHidden(false);
            s_mouse.captured = false;
            s_mouse.stickX = s_mouse.stickY = 0;
            s_mouse.directX = s_mouse.directY = 0;
            s_mouse.lookX = s_mouse.lookY = 0;
        }

        // The third-person camera takes the mouse itself (mouselook.cpp) while its
        // hook keeps asking; elsewhere the mouse goes to the right stick.
        bool NativeLookActive()
        {
            return options::MouseAim() && options::MouseNative() &&
                   std::chrono::steady_clock::now() - s_mouse.lastLook < std::chrono::milliseconds(300);
        }

        void AddMouseButtons(uint16_t& buttons, uint8_t& lt, uint8_t& rt)
        {
            static constexpr int kButtons[5] = { VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2 };
            for (int i = 0; i < 5; i++)
                if (GetAsyncKeyState(kButtons[i]) & 0x8000)
                    buttons |= BindingBits(options::MouseBinding(i), lt, rt);
        }

        // Fills the right stick and mouse-button presses; false if not aiming.
        bool MouseAim(int16_t& rx, int16_t& ry, uint16_t& buttons, uint8_t& lt, uint8_t& rt)
        {
            std::lock_guard lock(s_mouseLock);
            HWND fg = GetForegroundWindow();
            bool game = fg && fg != GetConsoleWindow() && (options::MouseAim() || photo::Active()) &&
                        !renderer::OverlayOpen();
            if (game)
            {
                DWORD pid = 0;
                GetWindowThreadProcessId(fg, &pid);
                game = pid == GetCurrentProcessId();
            }
            if (!game)
            {
                ReleaseMouse();
                return false;
            }
            RECT rc;
            GetClientRect(fg, &rc);
            POINT tl{ rc.left, rc.top }, br{ rc.right, rc.bottom };
            ClientToScreen(fg, &tl);
            ClientToScreen(fg, &br);
            RECT clip{ tl.x, tl.y, br.x, br.y };
            POINT center{ (tl.x + br.x) / 2, (tl.y + br.y) / 2 };
            // The cursor outside the window (Windows didn't let us keep it in -
            // another window, a second screen): no mouse aim, or its distance to
            // the centre counted again on every read and the stick stayed held.
            if (POINT now; GetCursorPos(&now) &&
                (now.x < tl.x || now.x >= br.x || now.y < tl.y || now.y >= br.y))
            {
                ReleaseMouse();
                return false;
            }
            if (!s_mouse.captured)
            {
                s_mouse.captured = true;
                renderer::SetCursorHidden(true);
                SetCursorPos(center.x, center.y);
                s_mouse.center = center;
                s_mouse.accX = s_mouse.accY = 0;
                s_mouse.last = std::chrono::steady_clock::now();
            }
            ClipCursor(&clip);
            POINT p;
            if (GetCursorPos(&p))
            {
                s_mouse.accX += p.x - s_mouse.center.x;
                s_mouse.accY += p.y - s_mouse.center.y;
                s_mouse.directX += p.x - s_mouse.center.x;
                s_mouse.directY += p.y - s_mouse.center.y;
            }
            SetCursorPos(center.x, center.y);
            s_mouse.center = center;
            if (photo::Active())
            {
                // Photo mode flies its own camera with the mouse.
                photo::AddMouse(s_mouse.directX, s_mouse.directY);
                s_mouse.directX = s_mouse.directY = s_mouse.lookX = s_mouse.lookY = 0;
                s_mouse.accX = s_mouse.accY = 0;
                s_mouse.stickX = s_mouse.stickY = 0;
                AddMouseButtons(buttons, lt, rt);
                return true;
            }
            if (NativeLookActive())
            {
                s_mouse.lookX += s_mouse.directX;
                s_mouse.lookY += s_mouse.directY;
                s_mouse.directX = s_mouse.directY = 0;
                s_mouse.accX = s_mouse.accY = 0;
                s_mouse.stickX = s_mouse.stickY = 0;
                AddMouseButtons(buttons, lt, rt);
                return true;
            }
            s_mouse.lookX = s_mouse.lookY = 0;
            if (options::MouseDirect())
            {
                // The pad hook takes the movement; the stick is left to the controller.
                s_mouse.accX = s_mouse.accY = 0;
                s_mouse.stickX = s_mouse.stickY = 0;
                AddMouseButtons(buttons, lt, rt);
                return true;
            }
            s_mouse.directX = s_mouse.directY = 0;
            // Turn the movement into a speed every few ms, so several reads in one
            // frame don't see zero and make the stick jitter.
            auto now = std::chrono::steady_clock::now();
            double dt = std::chrono::duration<double>(now - s_mouse.last).count();
            if (dt >= 0.004)
            {
                dt = std::min(dt, 0.05);
                double vx = s_mouse.accX / dt, vy = s_mouse.accY / dt;   // pixels per second
                s_mouse.accX = s_mouse.accY = 0;
                s_mouse.last = now;
                // Sensitivity 50: 1200 px/s is a full deflection; 100: 600 px/s.
                double k = options::MouseSensitivity() / 100.0 / 600.0;
                double tx = vx * k, ty = -vy * k;
                if (options::MouseInvertY())
                    ty = -ty;
                double mag = std::sqrt(tx * tx + ty * ty);
                if (mag > 0.002)
                {
                    // Past the game's dead zone (~24%) so slow movements still turn.
                    constexpr double kDeadZone = 0.24;
                    double out = std::min(1.0, kDeadZone + (1.0 - kDeadZone) * mag);
                    tx = tx / mag * out;
                    ty = ty / mag * out;
                }
                else
                    tx = ty = 0;
                s_mouse.stickX = 0.5 * s_mouse.stickX + 0.5 * tx;
                s_mouse.stickY = 0.5 * s_mouse.stickY + 0.5 * ty;
                if (std::abs(s_mouse.stickX) < 0.01) s_mouse.stickX = 0;
                if (std::abs(s_mouse.stickY) < 0.01) s_mouse.stickY = 0;
            }
            rx = int16_t(std::clamp(s_mouse.stickX, -1.0, 1.0) * 32767);
            ry = int16_t(std::clamp(s_mouse.stickY, -1.0, 1.0) * 32767);
            AddMouseButtons(buttons, lt, rt);
            return true;
        }

        uint16_t KeyboardButtons(uint8_t& lt, uint8_t& rt, int16_t& lx, int16_t& ly, int16_t& rx, int16_t& ry)
        {
            if (!OurWindowFocused())
            {
                std::lock_guard lock(s_mouseLock);
                ReleaseMouse();
                return 0;
            }
            // F1: settings overlay.
            // Media keys: your music (music.cpp).
            static bool mNext = false, mPrev = false, mPlay = false;
            bool nextNow = (GetAsyncKeyState(VK_MEDIA_NEXT_TRACK) & 0x8000) != 0;
            bool prevNow = (GetAsyncKeyState(VK_MEDIA_PREV_TRACK) & 0x8000) != 0;
            bool playNow = (GetAsyncKeyState(VK_MEDIA_PLAY_PAUSE) & 0x8000) != 0;
            if (options::MusicMode() != 0)
            {
                if (nextNow && !mNext) music::Next();
                if (prevNow && !mPrev) music::Previous();
                if (playNow && !mPlay) music::TogglePause();
            }
            mNext = nextNow, mPrev = prevNow, mPlay = playNow;
            // F5: photo mode; F12: screenshot.
            static bool f5 = false, f12 = false;
            bool f5Now = (GetAsyncKeyState(VK_F5) & 0x8000) != 0;
#if GAME_WET
            if (f5Now && !f5)
                photo::RequestToggle();
#endif
            f5 = f5Now;
            bool f12Now = (GetAsyncKeyState(VK_F12) & 0x8000) != 0;
            if (f12Now && !f12)
                renderer::SaveScreenshot();
            f12 = f12Now;
            static bool f1 = false;
            bool f1Now = (GetAsyncKeyState(VK_F1) & 0x8000) != 0;
            if (f1Now && !f1)
                renderer::ToggleOverlay();
            f1 = f1Now;
            if (renderer::OverlayOpen())
            {
                std::lock_guard lock(s_mouseLock);
                ReleaseMouse();
                return 0;
            }
            uint16_t b = 0;
            if (int v = options::KeyBindingsVersion(); v != s_keysVersion)
            {
                s_keysVersion = v;
                for (int i = 0; i < keybinds::kActionCount; i++)
                    s_keys[i] = keybinds::Parse(options::KeyBinding(i));
            }
            for (int i = 0; i < keybinds::kActionCount; i++)
                if (kActionBits[i] && ActionHeld(i))
                    b |= kActionBits[i];
            if (ActionHeld(kTriggerL)) lt = 255;
            if (ActionHeld(kTriggerR)) rt = 255;
            // WASD: left stick.
            int mx = (ActionHeld(kMoveRight) ? 1 : 0) - (ActionHeld(kMoveLeft) ? 1 : 0);
            int my = (ActionHeld(kMoveUp) ? 1 : 0) - (ActionHeld(kMoveDown) ? 1 : 0);
            if (mx || my)
            {
                double scale = (mx && my) ? 0.7071 : 1.0;
                lx = int16_t(mx * 32767 * scale);
                ly = int16_t(my * 32767 * scale);
            }
            MouseAim(rx, ry, b, lt, rt);
            // F9: trace the next two frames' draws to xenia_gpu.log.
            static bool f9 = false;
            bool f9Now = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
            if (f9Now && !f9)
            {
                if (GetAsyncKeyState(VK_CONTROL) & 0x8000)
                {
                    // Ctrl+F9: the textures this frame's draws read, to texdump\.
                    Log("Input: Ctrl+F9 - saving this frame's textures to texdump");
                    renderer::RequestTextureDump();
                }
                else if (GetAsyncKeyState(VK_SHIFT) & 0x8000)
                {
                    Log("Input: Shift+F9 - pass probe (about 30 s; the screen flickers)");
                    renderer::RequestPassProbe();
                }
                else
                {
                    Log("Input: F9 - tracing the next 2 frames' draws to xenia_gpu.log");
                    renderer::RequestDrawTrace(2);
                }
            }
            f9 = f9Now;
            // F3: dump the game's memory to frames\memdump_<n>.bin (diagnostics).
            static bool f3 = false;
            bool f3Now = (GetAsyncKeyState(VK_F3) & 0x8000) != 0;
            if (f3Now && !f3)
            {
                Log("Input: F3 - memory dump at the next frame");
                RequestMemoryDump();
            }
            f3 = f3Now;
            // F4: drop every GPU copy of guest memory (diagnosing glitches: if the
            // picture recovers, the GPU side held stale data; if not, guest memory
            // itself is wrong).
            static bool f4 = false;
            bool f4Now = (GetAsyncKeyState(VK_F4) & 0x8000) != 0;
            if (f4Now && !f4)
                InvalidateAllPhysical();
            f4 = f4Now;
            // F6: 30 / 60 / 120 / 144 / 165 / 240 FPS / the monitor rate.
            static bool f6 = false;
            bool f6Now = (GetAsyncKeyState(VK_F6) & 0x8000) != 0;
            if (f6Now && !f6)
                options::CycleFps();
            f6 = f6Now;
            // F11: fullscreen.
            static bool f11 = false;
            bool f11Now = (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
            if (f11Now && !f11)
                renderer::ToggleFullscreen();
            f11 = f11Now;
            // F7: camera finder (camscan.txt) for direct mouse aim.
            static bool f7 = false;
            bool f7Now = (GetAsyncKeyState(VK_F7) & 0x8000) != 0;
            if (f7Now && !f7)
            {
                if (GetAsyncKeyState(VK_CONTROL) & 0x8000)
                    camscan::StartProjScan();
                else if (GetAsyncKeyState(VK_SHIFT) & 0x8000)
                    camscan::StartPadReaders();
                else
                    camscan::Start();
            }
            f7 = f7Now;
            // F8: save the next 48 frames (frames/burst_*.png) for diagnosing glitches.
            static bool f8 = false;
            bool f8Now = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
            if (f8Now && !f8)
                renderer::RequestBurstCapture();
            f8 = f8Now;
            // F10: start / stop the sampling profiler (profile.txt).
            static bool f10 = false;
            bool f10Now = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
            if (f10Now && !f10)
                profiler::Toggle();
            f10 = f10Now;
            return b;
        }
#endif

        void LogButtons(uint16_t buttons)
        {
            static std::mutex lock;
            static uint16_t last = 0;
            static int logged = 0;
            std::lock_guard g(lock);
            if (buttons == last)
                return;
            uint16_t pressed = buttons & ~last;
            last = buttons;
            if (!pressed || logged >= 300)
                return;
            logged++;
            std::string names;
            for (auto& n : kNames)
                if (pressed & n.bit)
                    names += std::string(names.empty() ? "" : "+") + n.name;
            Log("Input: pressed %s%s", names.c_str(), logged == 300 ? " (further presses not logged)" : "");
        }

#if ND_HAVE_SDL
        // ---- SDL backend: one thread owns SDL (init, events, reads, rumble) ----
        struct SdlSlot
        {
            SDL_GameController* pad = nullptr;
            SDL_JoystickID id = -1;
            std::string name;
            bool playstation = false;
            HostPadState state;
            uint16_t wantLow = 0, wantHigh = 0;     // rumble the game asked for
            uint16_t sentLow = 0, sentHigh = 0;
            uint64_t sentAt = 0;
            // The same controller seen twice (e.g. an 8BitDo's XInput and HID
            // sides): every press matches one on an earlier controller. Such
            // a mirror is left out, or each press would count twice.
            uint16_t pressBits = 0, pendingBits = 0;
            uint64_t pressAt = 0, pendingAt = 0;
            int matches = 0;
            bool mirror = false;
        };
        std::mutex s_sdlLock;
        SdlSlot s_sdl[4];
        std::atomic<int> s_sdlState{ 0 };   // 0 not started, 1 starting, 2 running, 3 failed

        uint16_t SdlButtons(SDL_GameController* c)
        {
            struct Map { SDL_GameControllerButton b; uint16_t bit; };
            static constexpr Map kMap[] = {
                { SDL_CONTROLLER_BUTTON_DPAD_UP, kUp }, { SDL_CONTROLLER_BUTTON_DPAD_DOWN, kDown },
                { SDL_CONTROLLER_BUTTON_DPAD_LEFT, kLeft }, { SDL_CONTROLLER_BUTTON_DPAD_RIGHT, kRight },
                { SDL_CONTROLLER_BUTTON_START, kStart }, { SDL_CONTROLLER_BUTTON_BACK, kBack },
                { SDL_CONTROLLER_BUTTON_TOUCHPAD, kBack },      // PlayStation touchpad click
                { SDL_CONTROLLER_BUTTON_LEFTSTICK, kLThumb }, { SDL_CONTROLLER_BUTTON_RIGHTSTICK, kRThumb },
                { SDL_CONTROLLER_BUTTON_LEFTSHOULDER, kLB }, { SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, kRB },
                // Positional: A = bottom (Cross), B = right (Circle), X = left (Square), Y = top (Triangle).
                { SDL_CONTROLLER_BUTTON_A, kA }, { SDL_CONTROLLER_BUTTON_B, kB },
                { SDL_CONTROLLER_BUTTON_X, kX }, { SDL_CONTROLLER_BUTTON_Y, kY },
            };
            uint16_t b = 0;
            for (auto& m : kMap)
                if (SDL_GameControllerGetButton(c, m.b))
                    b |= m.bit;
            return b;
        }

        int16_t InvertAxis(int16_t v) { return v == -32768 ? 32767 : int16_t(-v); }
        uint8_t TriggerByte(int16_t v) { return uint8_t(v <= 0 ? 0 : (int32_t(v) * 255 + 16383) / 32767); }

        void SdlOpen(int deviceIndex)
        {
            if (!SDL_IsGameController(deviceIndex))
                return;
            SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(deviceIndex);
            std::lock_guard lock(s_sdlLock);
            for (auto& slot : s_sdl)
                if (slot.pad && slot.id == id)
                    return;
            for (int i = 0; i < 4; i++)
            {
                SdlSlot& slot = s_sdl[i];
                if (slot.pad)
                    continue;
                SDL_GameController* c = SDL_GameControllerOpen(deviceIndex);
                if (!c)
                    return;
                slot = SdlSlot{};
                slot.pad = c;
                slot.id = id;
                const char* name = SDL_GameControllerName(c);
                slot.name = name ? name : "Controller";
                SDL_GameControllerType type = SDL_GameControllerGetType(c);
                slot.playstation = type == SDL_CONTROLLER_TYPE_PS3 || type == SDL_CONTROLLER_TYPE_PS4 ||
                                   type == SDL_CONTROLLER_TYPE_PS5;
                SDL_GameControllerSetPlayerIndex(c, i);
                if (SDL_GameControllerHasLED(c))
                    SDL_GameControllerSetLED(c, 0xE0, 0x30, 0x10);   // light bar: orange-red
                Log("Input: controller %d connected: %s", i + 1, slot.name.c_str());
                return;
            }
            Log("Input: a 5th controller was ignored (the game supports 4)");
        }

        void SdlClose(SDL_JoystickID id)
        {
            std::lock_guard lock(s_sdlLock);
            for (int i = 0; i < 4; i++)
                if (s_sdl[i].pad && s_sdl[i].id == id)
                {
                    Log("Input: controller %d disconnected: %s", i + 1, s_sdl[i].name.c_str());
                    SDL_GameControllerClose(s_sdl[i].pad);
                    s_sdl[i] = SdlSlot{};
                }
        }

        void SdlThread()
        {
            SDL_SetMainReady();
            SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
            SDL_SetHint(SDL_HINT_JOYSTICK_THREAD, "1");   // device notifications on SDL's own thread
            SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4_RUMBLE, "1");
            SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5_RUMBLE, "1");
            SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5_PLAYER_LED, "1");
            if (SDL_Init(SDL_INIT_GAMECONTROLLER) != 0)
            {
                Log("Input: SDL could not start (%s); using XInput (Xbox controllers only)", SDL_GetError());
                s_sdlState = 3;
                return;
            }
            SDL_version v;
            SDL_GetVersion(&v);
            Log("Input: SDL %d.%d.%d controllers (PlayStation, Xbox and others)", v.major, v.minor, v.patch);
            s_sdlState = 2;
            for (;;)
            {
                // Messages for SDL's hidden windows created on this thread.
                MSG msg;
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
                {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
                SDL_Event e;
                while (SDL_PollEvent(&e))
                {
                    if (e.type == SDL_CONTROLLERDEVICEADDED)
                        SdlOpen(e.cdevice.which);
                    else if (e.type == SDL_CONTROLLERDEVICEREMOVED)
                        SdlClose(e.cdevice.which);
                }
                uint64_t now = uint64_t(SDL_GetTicks64());
                {
                    std::lock_guard lock(s_sdlLock);
                    for (auto& slot : s_sdl)
                    {
                        if (!slot.pad)
                            continue;
                        HostPadState st;
                        st.buttons = SdlButtons(slot.pad);
                        st.leftTrigger = TriggerByte(SDL_GameControllerGetAxis(slot.pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT));
                        st.rightTrigger = TriggerByte(SDL_GameControllerGetAxis(slot.pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT));
                        st.lx = SDL_GameControllerGetAxis(slot.pad, SDL_CONTROLLER_AXIS_LEFTX);
                        st.ly = InvertAxis(SDL_GameControllerGetAxis(slot.pad, SDL_CONTROLLER_AXIS_LEFTY));
                        st.rx = SDL_GameControllerGetAxis(slot.pad, SDL_CONTROLLER_AXIS_RIGHTX);
                        st.ry = InvertAxis(SDL_GameControllerGetAxis(slot.pad, SDL_CONTROLLER_AXIS_RIGHTY));
                        st.packet = slot.state.packet;
                        if (st.buttons != slot.state.buttons || st.leftTrigger != slot.state.leftTrigger ||
                            st.rightTrigger != slot.state.rightTrigger || st.lx != slot.state.lx ||
                            st.ly != slot.state.ly || st.rx != slot.state.rx || st.ry != slot.state.ry)
                            st.packet++;
                        if (uint16_t pressed = st.buttons & ~slot.state.buttons)
                        {
                            slot.pressBits = pressed;
                            slot.pressAt = now;
                            if (!slot.mirror && !slot.pendingBits)
                            {
                                slot.pendingBits = pressed;
                                slot.pendingAt = now;
                            }
                        }
                        slot.state = st;
                        // Rumble: send changes at once, and refresh a running one before
                        // SDL's duration runs out.
                        uint16_t low = options::Vibration() ? slot.wantLow : 0;
                        uint16_t high = options::Vibration() ? slot.wantHigh : 0;
                        if (slot.mirror)
                            low = high = 0;
                        if (low != slot.sentLow || high != slot.sentHigh || ((low || high) && now - slot.sentAt > 500))
                        {
                            SDL_GameControllerRumble(slot.pad, low, high, 1000);
                            slot.sentLow = low;
                            slot.sentHigh = high;
                            slot.sentAt = now;
                        }
                    }
                    // A press is checked 80 ms later against presses on earlier controllers.
                    for (int j = 1; j < 4; j++)
                    {
                        SdlSlot& slot = s_sdl[j];
                        if (!slot.pad || !slot.pendingBits || now - slot.pendingAt < 80)
                            continue;
                        int twin = -1;
                        for (int i = 0; i < j; i++)
                        {
                            const SdlSlot& o = s_sdl[i];
                            uint64_t d = o.pressAt > slot.pendingAt ? o.pressAt - slot.pendingAt : slot.pendingAt - o.pressAt;
                            if (o.pad && !o.mirror && (o.pressBits & slot.pendingBits) && d <= 80)
                                twin = i;
                        }
                        slot.pendingBits = 0;
                        slot.matches = twin >= 0 ? slot.matches + 1 : 0;
                        if (slot.matches >= 3)
                        {
                            slot.mirror = true;
                            Log("Input: controller %d (%s) repeats every press of controller %d - the same controller "
                                "seen twice; ignoring it", j + 1, slot.name.c_str(), twin + 1);
                        }
                    }
                }
                SDL_Delay(2);
            }
        }

        // True once SDL is running (starts it on first use).
        bool SdlReady()
        {
            int expected = 0;
            if (s_sdlState.compare_exchange_strong(expected, 1))
                std::thread(SdlThread).detach();
            while (s_sdlState.load() == 1)
                std::this_thread::yield();
            return s_sdlState.load() == 2;
        }
#endif

#ifdef _WIN32
        // XInputGetState on an empty slot can take a millisecond or more; look at
        // empty slots again only every second (hot-plugging).
        bool XInputRead(uint32_t user, XINPUT_STATE& s)
        {
            static std::atomic<uint64_t> s_retryAt[4];
            uint64_t now = uint64_t(GetTickCount64());
            if (user >= 4 || now < s_retryAt[user].load(std::memory_order_relaxed))
                return false;
            if (XInputGetState(user, &s) == ERROR_SUCCESS)
                return true;
            s_retryAt[user] = now + 1000;
            return false;
        }
#endif
    }

    bool PlayStationControllerConnected()
    {
#if ND_HAVE_SDL
        if (SdlReady())
        {
            std::lock_guard lock(s_sdlLock);
            for (auto& slot : s_sdl)
                if (slot.pad)
                    return slot.playstation;   // the first connected pad decides
        }
#endif
        return false;
    }

    std::vector<std::string> ConnectedControllers()
    {
        std::vector<std::string> out;
#if ND_HAVE_SDL
        if (SdlReady())
        {
            std::lock_guard lock(s_sdlLock);
            for (auto& slot : s_sdl)
                out.push_back(slot.pad ? slot.name : std::string());
            return out;
        }
#endif
#ifdef _WIN32
        for (uint32_t i = 0; i < 4; i++)
        {
            XINPUT_STATE s;
            out.push_back(XInputRead(i, s) ? "Xbox controller (XInput)" : "");
        }
#endif
        return out;
    }

    namespace
    {
        std::atomic<bool> s_stickOverride{ false };
        std::atomic<int> s_overrideRx{ 0 }, s_overrideRy{ 0 };
    }

    void SetRightStickOverride(bool on, int16_t rx, int16_t ry)
    {
        s_overrideRx = rx;
        s_overrideRy = ry;
        s_stickOverride = on;
    }

    bool TakeMouseDelta(double& dx, double& dy)
    {
        dx = dy = 0;
#ifdef _WIN32
        std::lock_guard lock(s_mouseLock);
        if (!s_mouse.captured || !options::MouseDirect())
            return false;
        dx = s_mouse.directX;
        dy = s_mouse.directY;
        s_mouse.directX = s_mouse.directY = 0;
        return true;
#else
        return false;
#endif
    }

    namespace
    {
        std::atomic<bool> s_introPlaying{ false };
        std::atomic<double> s_introSince{ 0 };
    }

    void SetIntroMoviePlaying(bool playing)
    {
        if (playing && !s_introPlaying)
            s_introSince = SinceStart();
        if (playing != s_introPlaying.load() && options::SkipIntro())
            Log(playing ? "Skip intro: skipping the startup logo" : "Skip intro: done");
        s_introPlaying = playing;
    }

    bool SkippingIntro() { return s_introPlaying && options::SkipIntro(); }

#ifdef _WIN32
    namespace
    {
        // Raw mouse counts (WM_INPUT), read on a hidden message-only window of their
        // own, so the native look gets the mouse's own movement: no Windows pointer
        // speed or "Enhance pointer precision" acceleration, unlike the cursor.
        std::atomic<long long> s_rawX{ 0 }, s_rawY{ 0 };
        std::atomic<bool> s_rawOk{ false };

        LRESULT CALLBACK RawWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
        {
            if (msg == WM_INPUT)
            {
                RAWINPUT ri;
                UINT size = sizeof(ri);
                if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) != UINT(-1) &&
                    ri.header.dwType == RIM_TYPEMOUSE && !(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE))
                {
                    s_rawX += ri.data.mouse.lLastX;
                    s_rawY += ri.data.mouse.lLastY;
                }
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        }

        void StartRawMouse()
        {
            static std::once_flag once;
            std::call_once(once, [] {
                if (std::getenv("ND_NO_RAW_MOUSE"))
                    return;
                std::thread([] {
                    WNDCLASSW wc{};
                    wc.lpfnWndProc = RawWndProc;
                    wc.hInstance = GetModuleHandleW(nullptr);
                    wc.lpszClassName = L"NeverDeadRawMouse";
                    RegisterClassW(&wc);
                    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
                    RAWINPUTDEVICE rid{ 0x01, 0x02, RIDEV_INPUTSINK, hwnd };   // generic desktop / mouse
                    if (!hwnd || !RegisterRawInputDevices(&rid, 1, sizeof(rid)))
                    {
                        Log("Raw mouse: unavailable (error %lu); native look uses the cursor", GetLastError());
                        return;
                    }
                    s_rawOk = true;
                    Log("Raw mouse: on");
                    MSG m;
                    while (GetMessageW(&m, nullptr, 0, 0) > 0)
                        DispatchMessageW(&m);
                }).detach();
            });
        }
    }
#endif

    bool TakeLookDelta(double& dx, double& dy)
    {
        dx = dy = 0;
#ifdef _WIN32
        StartRawMouse();
        std::lock_guard lock(s_mouseLock);
        auto now = std::chrono::steady_clock::now();
        const bool resumed = now - s_mouse.lastLook > std::chrono::milliseconds(300);
        s_mouse.lastLook = now;
        long long rx = s_rawX.exchange(0), ry = s_rawY.exchange(0);
        if (TakeTestMouse(dx, dy))
            return true;
        if (ScriptOnly() || !s_mouse.captured || !options::MouseAim())
            return false;
        double cx = s_mouse.lookX, cy = s_mouse.lookY;
        s_mouse.lookX = s_mouse.lookY = 0;
        if (resumed)   // what moved while the camera wasn't asking (a menu, a scene, a swing) isn't a turn
            return true;
        dx = s_rawOk ? double(rx) : cx;
        dy = s_rawOk ? double(ry) : cy;
        return true;
#else
        return TakeTestMouse(dx, dy);
#endif
    }

    void EndLook()
    {
#ifdef _WIN32
        std::lock_guard lock(s_mouseLock);
        s_mouse.lastLook = {};
        s_mouse.lookX = s_mouse.lookY = 0;
#endif
        StartTestMouse(0, 0, 0);
    }

    bool MouseOnStick()
    {
#ifdef _WIN32
        std::lock_guard lock(s_mouseLock);
        return s_mouse.stickX != 0 || s_mouse.stickY != 0;
#else
        return false;
#endif
    }

    // The controller last pressed or moved (0-3); 0 until another one is used.
    static uint32_t ActivePad()
    {
        static uint32_t s_active = 0;
        static uint32_t s_lastPacket[4] = {};
        static bool s_seen[4] = {};
#if ND_HAVE_SDL
        if (SdlReady())
        {
            std::lock_guard lock(s_sdlLock);
            for (uint32_t i = 0; i < 4; i++)
            {
                auto& slot = s_sdl[i];
                if (!slot.pad || slot.mirror)
                {
                    s_seen[i] = false;
                    continue;
                }
                uint32_t pk = slot.state.packet;
                if (s_seen[i] && pk != s_lastPacket[i] && i != s_active)
                {
                    s_active = i;
                    Log("Input: controller %u (%s) is now player 1", i + 1, slot.name.c_str());
                }
                s_lastPacket[i] = pk;
                s_seen[i] = true;
            }
            if (!s_sdl[s_active].pad || s_sdl[s_active].mirror)
                for (uint32_t i = 0; i < 4; i++)
                    if (s_sdl[i].pad && !s_sdl[i].mirror)
                    {
                        s_active = i;
                        break;
                    }
            return s_active;
        }
#endif
#ifdef _WIN32
        bool activeThere = false;
        for (uint32_t i = 0; i < 4; i++)
        {
            XINPUT_STATE st;
            if (!XInputRead(i, st))
            {
                s_seen[i] = false;
                continue;
            }
            if (i == s_active)
                activeThere = true;
            if (s_seen[i] && st.dwPacketNumber != s_lastPacket[i] && i != s_active)
            {
                s_active = i;
                activeThere = true;
                Log("Input: controller %u is now player 1", i + 1);
            }
            s_lastPacket[i] = st.dwPacketNumber;
            s_seen[i] = true;
        }
        if (!activeThere)
            for (uint32_t i = 0; i < 4; i++)
                if (s_seen[i])
                {
                    s_active = i;
                    break;
                }
#endif
        return s_active;
    }

    // ND_PADS_ALL=1 (diagnostics): controllers 2-4 read as connected and at rest.
    static bool AllPadsConnected()
    {
        static const bool on = std::getenv("ND_PADS_ALL") != nullptr;
        return on;
    }

    // NeverDead is one player: every controller plugged in drives player 1
    // (the one last used), and players 2-4 read as unplugged - with a second
    // controller showing as player 2 the title screen ignored Start.

    bool HostPadConnected(uint32_t user)
    {
        if (user < 4 && AllPadsConnected())
            return true;
        if (user != 0)
            return false;
#if ND_HAVE_SDL
        if (SdlReady())
        {
            std::lock_guard lock(s_sdlLock);
            return user == 0 || (user < 4 && s_sdl[user].pad && !s_sdl[user].mirror);
        }
#endif
#ifdef _WIN32
        XINPUT_STATE s;
        if (XInputRead(user, s))
            return true;
#endif
        return user == 0;   // keyboard / virtual pad
    }

    namespace
    {
        bool ReadPad(uint32_t user, HostPadState& out);
    }

    // The game reads the controller many times a frame (more while the sword is
    // out), and a fresh read of player 1 costs dozens of system calls: every
    // bound key, the foreground window, the mouse clip and cursor. At 60+ FPS that
    // was most of the main thread. One fresh read per millisecond is shared by
    // all the reads in it, so the game still sees input within a millisecond.
    bool HostPadGetState(uint32_t user, HostPadState& out)
    {
        if (user != 0)
            return ReadPad(user, out);
        static std::mutex lock;
        static HostPadState last;
        static bool lastOk = false;
        static std::chrono::steady_clock::time_point at{};
        static uint32_t reads = 0, fresh = 0;
        static std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
        std::lock_guard g(lock);
        auto now = std::chrono::steady_clock::now();
        reads++;
        if (now - at >= std::chrono::milliseconds(1))
        {
            lastOk = ReadPad(0, last);
            at = now;
            fresh++;
        }
        if (now - since >= std::chrono::seconds(10))
        {
            double secs = std::chrono::duration<double>(now - since).count();
            Log("Input: %.0f controller reads/s by the game, %.0f fresh", reads / secs, fresh / secs);
            reads = fresh = 0;
            since = now;
        }
        out = last;
        return lastOk;
    }

    namespace
    {
    bool ReadPad(uint32_t user, HostPadState& out)
    {
        out = {};
        if (user != 0 && !AllPadsConnected())
            return false;
        bool connected = user < 4 && AllPadsConnected();
        uint32_t player = user;
        if (user == 0)
            user = ActivePad();
#if ND_HAVE_SDL
        bool viaSdl = SdlReady();
        if (viaSdl)
        {
            std::lock_guard lock(s_sdlLock);
            if (user < 4 && s_sdl[user].pad && !s_sdl[user].mirror)
            {
                connected = true;
                out = s_sdl[user].state;
            }
        }
#else
        constexpr bool viaSdl = false;
#endif
        (void)viaSdl;
#ifdef _WIN32
        XINPUT_STATE s;
        if (!viaSdl && XInputRead(user, s))
        {
            connected = true;
            out.packet = s.dwPacketNumber;
            out.buttons = s.Gamepad.wButtons;
            out.leftTrigger = s.Gamepad.bLeftTrigger;
            out.rightTrigger = s.Gamepad.bRightTrigger;
            out.lx = s.Gamepad.sThumbLX;
            out.ly = s.Gamepad.sThumbLY;
            out.rx = s.Gamepad.sThumbRX;
            out.ry = s.Gamepad.sThumbRY;
        }
#endif
        if (ScriptOnly())
            out = {};
        if (player != 0)
            return connected;
        user = 0;

        // Back + Start: the F1 menu, so it works from the sofa. The game never sees
        // the pair, nor any button still held when the menu opens or closes (B
        // closing it mustn't also press B in the game).
        static bool s_combo = false, s_wasOpen = false;
        static uint16_t s_hidden = 0;
        bool comboNow = (out.buttons & (kBack | kStart)) == (kBack | kStart);
        if (comboNow && !s_combo)
        {
            Log("Input: Back + Start - F1 menu");
            renderer::ToggleOverlay();
        }
        s_combo = comboNow;
        bool openNow = renderer::OverlayOpen();
        if (comboNow || openNow != s_wasOpen)
            s_hidden |= out.buttons;
        s_wasOpen = openNow;
        s_hidden &= out.buttons;
        out.buttons &= ~s_hidden;

        uint16_t extra = 0;
        int16_t klx = 0, kly = 0, krx = 0, kry = 0;
        // skip_intro: taps (0.1 s every 0.4 s) while a startup logo movie plays.
        // NeverDead's logo ignores A; Start skips it.
        if (s_introPlaying && options::SkipIntro())
        {
            double t = SinceStart() - s_introSince;
            if (t > 30)   // never longer than any intro (in case the end is never seen)
                s_introPlaying = false;
            if (t > 0.3 && std::fmod(t, 0.4) < 0.1)
                extra |= GAME_ND ? kStart : kA;
        }
        uint16_t scripted = 0;
        s_scriptRunning = Auto().Now(scripted, out.leftTrigger, out.rightTrigger, klx, kly, krx, kry);
        s_scriptButtons = scripted;
        s_scriptLx = s_scriptRunning ? klx : int16_t(0);
        s_scriptLy = s_scriptRunning ? kly : int16_t(0);
        extra |= scripted;
        Replaying().Now(extra, out.leftTrigger, out.rightTrigger, klx, kly, krx, kry);
#ifdef _WIN32
        if (!ScriptOnly())
            extra |= KeyboardButtons(out.leftTrigger, out.rightTrigger, klx, kly, krx, kry);
#endif
        // Keyboard / mouse sticks win over a resting controller stick.
        auto merge = [](int16_t& pad, int16_t kb) {
            if (kb && std::abs(int(kb)) > std::abs(int(pad)))
                pad = kb;
        };
        merge(out.lx, klx);
        merge(out.ly, kly);
        merge(out.rx, krx);
        merge(out.ry, kry);
        if (s_stickOverride.load())
        {
            out.rx = krx = int16_t(s_overrideRx.load());   // (krx/kry feed the packet number below)
            out.ry = kry = int16_t(s_overrideRy.load());
        }
        // The packet number must change whenever the state does.
        static std::atomic<uint64_t> s_lastExtra{ 0 };
        static std::atomic<uint32_t> s_extraPackets{ 0 };
        uint64_t extraState = (uint64_t(extra) | uint64_t(uint16_t(klx)) << 16 | uint64_t(uint16_t(kly)) << 32 |
                               uint64_t(uint16_t(krx ^ (kry << 3))) << 48) ^
                              (uint64_t(out.leftTrigger) << 8) ^ (uint64_t(out.rightTrigger) << 24);
        if (s_lastExtra.exchange(extraState) != extraState)
            s_extraPackets++;
        out.packet += s_extraPackets.load() << 20;
        out.buttons |= extra;
        // L3 + R3 together: photo mode.
        static bool thumbs = false;
        bool thumbsNow = (out.buttons & (kLThumb | kRThumb)) == (kLThumb | kRThumb);
#if GAME_WET
        if (thumbsNow && !thumbs)
            photo::RequestToggle();
#endif
        thumbs = thumbsNow;
        if (photo::Active())
        {
            // The camera gets the controls; the game sees a controller at rest.
            photo::NotePad(out);
            out.buttons = 0;
            out.leftTrigger = out.rightTrigger = 0;
            out.lx = out.ly = out.rx = out.ry = 0;
        }
        if (openNow)
        {
            // The menu has the controller; the game sees one at rest.
            out.buttons = 0;
            out.leftTrigger = out.rightTrigger = 0;
            out.lx = out.ly = out.rx = out.ry = 0;
        }
        LogButtons(out.buttons);
        Recording().Note(out);
        return true;
    }
    }

    bool OverlayPadState(HostPadState& out)
    {
        out = {};
        if (s_scriptRunning)   // ND_AUTOPRESS drives the menu alone, so a test run is repeatable
        {
            out.buttons = s_scriptButtons;
            out.lx = s_scriptLx;
            out.ly = s_scriptLy;
            return true;
        }
        bool any = false;
        auto add = [&](const HostPadState& s) {
            any = true;
            out.buttons |= s.buttons;
            out.leftTrigger = std::max(out.leftTrigger, s.leftTrigger);
            out.rightTrigger = std::max(out.rightTrigger, s.rightTrigger);
            auto pick = [](int16_t& a, int16_t b) { if (std::abs(int(b)) > std::abs(int(a))) a = b; };
            pick(out.lx, s.lx);
            pick(out.ly, s.ly);
            pick(out.rx, s.rx);
            pick(out.ry, s.ry);
        };
#if ND_HAVE_SDL
        if (SdlReady())
        {
            std::lock_guard lock(s_sdlLock);
            for (auto& slot : s_sdl)
                if (slot.pad)
                    add(slot.state);
            return any;
        }
#endif
#ifdef _WIN32
        for (uint32_t i = 0; i < 4; i++)
        {
            XINPUT_STATE s;
            if (XInputRead(i, s))
            {
                HostPadState h;
                h.buttons = s.Gamepad.wButtons;
                h.leftTrigger = s.Gamepad.bLeftTrigger;
                h.rightTrigger = s.Gamepad.bRightTrigger;
                h.lx = s.Gamepad.sThumbLX;
                h.ly = s.Gamepad.sThumbLY;
                h.rx = s.Gamepad.sThumbRX;
                h.ry = s.Gamepad.sThumbRY;
                add(h);
            }
        }
#endif
        return any;
    }

    bool HostPadSetVibration(uint32_t user, uint16_t left, uint16_t right)
    {
#if ND_HAVE_SDL
        if (SdlReady())
        {
            std::lock_guard lock(s_sdlLock);
            if (user < 4 && s_sdl[user].pad)
            {
                s_sdl[user].wantLow = left;
                s_sdl[user].wantHigh = right;
                return true;
            }
            return user == 0;
        }
#endif
#ifdef _WIN32
        if (!options::Vibration())
            left = right = 0;
        XINPUT_VIBRATION v{ left, right };
        if (user < 4 && XInputSetState(user, &v) == ERROR_SUCCESS)
            return true;
#else
        (void)left; (void)right;
#endif
        return user == 0;
    }
}
