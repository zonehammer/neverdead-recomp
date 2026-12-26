// Puts the file in the program as it is (.incbin): no tool, no copy next to the exe.
#include "splash_art.h"

#ifdef _WIN32
#define ART_SECTION ".section .rdata,\"dr\"\n"
#else
#define ART_SECTION ".section .rodata\n"
#endif
__asm__(ART_SECTION ".balign 16\n.globl nd_splash_jpg\nnd_splash_jpg:\n.incbin \"" ND_SPLASH_FILE
        "\"\n.globl nd_splash_jpg_end\nnd_splash_jpg_end:\n.byte 0\n.text\n");
extern "C" const uint8_t nd_splash_jpg[], nd_splash_jpg_end[];

namespace nd::splash_art
{
    const uint8_t* Data() { return nd_splash_jpg; }
    size_t Size() { return size_t(nd_splash_jpg_end - nd_splash_jpg); }
}
