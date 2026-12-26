// The splash picture (launcher/splash.jpg), kept inside the program on every system.
#pragma once

#include <cstddef>
#include <cstdint>

namespace nd::splash_art
{
    const uint8_t* Data();
    size_t Size();
}
