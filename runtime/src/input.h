// Host controller backend (XInput on Windows; an idle virtual pad elsewhere).
// Kept free of <windows.h> so it never collides with the kernel's status constants.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace nd
{
    struct HostPadState
    {
        uint32_t packet = 0;
        uint16_t buttons = 0;       // XINPUT_GAMEPAD_* bit layout (same as the 360)
        uint8_t leftTrigger = 0, rightTrigger = 0;
        int16_t lx = 0, ly = 0, rx = 0, ry = 0;
    };

    bool HostPadConnected(uint32_t user);
    bool HostPadGetState(uint32_t user, HostPadState& out);
    bool HostPadSetVibration(uint32_t user, uint16_t left, uint16_t right);
    // Every connected controller merged (buttons ORed, the strongest stick wins),
    // keyboard left out: the F1 menu's controller navigation reads this.
    bool OverlayPadState(HostPadState& out);
    // Names of the controllers in guest slots 0-3 (empty = none), for the overlay.
    std::vector<std::string> ConnectedControllers();
    // The first connected controller is a PlayStation one (DualShock / DualSense).
    bool PlayStationControllerConnected();
    // Diagnostics (camscan.cpp): forces player 1's right stick while on.
    void SetRightStickOverride(bool on, int16_t rx = 0, int16_t ry = 0);
    // Direct mouse aim: the mouse movement (pixels) since the last call; false while
    // the mouse isn't captured for aiming or direct aim is off.
    bool TakeMouseDelta(double& dx, double& dy);
    // A startup logo movie is playing (kernel/fs.cpp): with skip_intro, the skip button
    // (NeverDead: Start) is tapped, and the sound is off (kernel/misc.cpp), until it closes.
    void SetIntroMoviePlaying(bool playing);
    bool SkippingIntro();
    // Mouse movement (pixels) for the camera's native look hook (mouselook.cpp)
    // since its last call; false if the mouse isn't aiming. Calling it also keeps
    // the mouse away from the right stick for the next 300 ms.
    bool TakeLookDelta(double& dx, double& dy);
    // The camera isn't taking the look stick now: the mouse goes back to it at once.
    void EndLook();
    // The mouse is pushing the emulated right stick.
    bool MouseOnStick();
}
