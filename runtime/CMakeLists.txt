# ---------------------------------------------------------------------------
# ShPPC: the recompiled game code (generated/ppc), compiled as one static lib.
# ---------------------------------------------------------------------------
file(GLOB ND_PPC_SOURCES CONFIGURE_DEPENDS ${ND_GENERATED_DIR}/ppc_recomp.*.cpp)
add_library(ShPPC STATIC ${ND_PPC_SOURCES} ${ND_GENERATED_DIR}/ppc_func_mapping.cpp)

target_include_directories(ShPPC PUBLIC
    ${ND_GENERATED_DIR}
    ${XR_DIR}/thirdparty/simde
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

# Every generated file sees our hooks first (timebase, checked indirect calls).
set(ND_HOOKS_HEADER ${CMAKE_CURRENT_SOURCE_DIR}/include/nd_ppc_hooks.h)

if(MSVC) # clang-cl
    target_compile_options(ShPPC PUBLIC /FI${ND_HOOKS_HEADER} -msse4.1)
    # Always optimise the generated code: unoptimised it uses enormous stack frames.
    target_compile_options(ShPPC PRIVATE /W0 /O2 /clang:-fno-strict-aliasing)
else()
    target_compile_options(ShPPC PUBLIC "SHELL:-include \"${ND_HOOKS_HEADER}\"" -msse4.1)
    target_compile_options(ShPPC PRIVATE -w -O2 -fno-strict-aliasing)
endif()

# The 113k-line declarations header is included by all ~440 files.
target_precompile_headers(ShPPC PRIVATE ${ND_GENERATED_DIR}/ppc_recomp_shared.h)

# ---------------------------------------------------------------------------
# NeverDeadRecomp: the host program
# ---------------------------------------------------------------------------
find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_package(Threads REQUIRED)

file(GLOB_RECURSE ND_RUNTIME_SOURCES CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/*.h)
file(GLOB_RECURSE ND_KERNEL_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/kernel/*.cpp)

# Logging stubs for every import not implemented under src/kernel.
set(ND_STUBS_CPP ${CMAKE_CURRENT_BINARY_DIR}/import_stubs.cpp)
add_custom_command(
    OUTPUT ${ND_STUBS_CPP}
    COMMAND Python3::Interpreter ${ND_ROOT}/tools/gen_import_stubs.py
            ${ND_GENERATED_DIR}/ppc_recomp_shared.h
            ${CMAKE_CURRENT_SOURCE_DIR}/src/kernel
            ${ND_STUBS_CPP}
    DEPENDS ${ND_ROOT}/tools/gen_import_stubs.py ${ND_GENERATED_DIR}/ppc_recomp_shared.h ${ND_KERNEL_SOURCES}
    COMMENT "Generating import stubs")

# The renderer bridge is compiled with Xenia's settings (C++17, its include paths).
list(FILTER ND_RUNTIME_SOURCES EXCLUDE REGEX "/src/(gpu/xenia_bridge|apu/xenia_apu_bridge)\\.cpp$")
if(ND_RENDERER)
    add_library(ShRenderer STATIC ${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/xenia_bridge.cpp
                            ${CMAKE_CURRENT_SOURCE_DIR}/src/apu/xenia_apu_bridge.cpp)
    xe_target(ShRenderer)
    target_include_directories(ShRenderer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${XE_TP}/stb ${ND_VERSION_INCLUDE})
    target_link_libraries(ShRenderer PUBLIC xe_gpu xe_apu)
    if(WIN32)
        target_link_libraries(ShRenderer PUBLIC xe_gpu_d3d12 dxguid)
        target_compile_definitions(ShRenderer PRIVATE ND_HAVE_D3D12=1)
    endif()
else()
    add_library(ShRenderer STATIC ${CMAKE_CURRENT_SOURCE_DIR}/renderer_stub/renderer_stub.cpp
                            ${CMAKE_CURRENT_SOURCE_DIR}/renderer_stub/apu_stub.cpp)
    target_include_directories(ShRenderer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
endif()

add_executable(NeverDeadRecomp ${ND_RUNTIME_SOURCES} ${ND_STUBS_CPP})
# The splash picture, inside the program (splash_art.cpp).
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/src/splash_art.cpp PROPERTIES
                            COMPILE_DEFINITIONS "ND_SPLASH_FILE=\"${CMAKE_SOURCE_DIR}/launcher/splash.jpg\""
                            OBJECT_DEPENDS "${CMAKE_SOURCE_DIR}/launcher/splash.jpg")
if(WIN32)
    # The game's icon (launcher/game.ico): the exe and its window (Xenia loads MAINICON).
    target_sources(NeverDeadRecomp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/neverdeadrecomp.rc)
    set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/neverdeadrecomp.rc PROPERTIES
                                OBJECT_DEPENDS "${CMAKE_SOURCE_DIR}/launcher/game.ico;${CMAKE_SOURCE_DIR}/launcher/versioninfo.rc")
endif()
# XenonUtils headers come via the XenonUtils link (after ShPPC, so the generated
# ppc_context.h wins over the template of the same name).
target_include_directories(NeverDeadRecomp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${XR_DIR}/thirdparty/TinySHA1 ${ND_VERSION_INCLUDE})
target_link_libraries(NeverDeadRecomp PRIVATE ShPPC ShRenderer XenonUtils Threads::Threads)
if(ND_HAVE_SDL)
    target_link_libraries(NeverDeadRecomp PRIVATE SDL2::SDL2-static)
    target_compile_definitions(NeverDeadRecomp PRIVATE ND_HAVE_SDL=1)
endif()

if(WIN32)
    target_compile_definitions(NeverDeadRecomp PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
    if(MINGW)
        target_link_libraries(NeverDeadRecomp PRIVATE xinput1_4 winmm dxgi mfplat mfreadwrite mfuuid ole32)
        # Guest code recurses deeply; give the main thread a big stack too.
        # The map file lets tools/resolve_profile.py name profiled addresses.
        target_link_options(NeverDeadRecomp PRIVATE -Wl,--stack,16777216 -Wl,-Map=$<TARGET_FILE_DIR:NeverDeadRecomp>/NeverDeadRecomp.map)
        # A windowed app (no console window); main() stays the entry point.
        target_link_options(NeverDeadRecomp PRIVATE -Wl,--subsystem,windows)
        # Release builds drop the symbol/debug sections (the .map above keeps the names for
        # tools/resolve_profile.py); smaller exe, fewer antivirus false positives.
        target_link_options(NeverDeadRecomp PRIVATE $<$<CONFIG:Release>:-s>)
    else()
        target_link_libraries(NeverDeadRecomp PRIVATE xinput winmm dxgi mfplat mfreadwrite mfuuid ole32)
        target_link_options(NeverDeadRecomp PRIVATE /MAP:$<TARGET_FILE_DIR:NeverDeadRecomp>/NeverDeadRecomp.map /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup)
    endif()
endif()
if(MSVC)
    target_compile_options(NeverDeadRecomp PRIVATE /clang:-fno-strict-aliasing -Wno-unused-parameter)
    # Guest code recurses deeply; give the main thread a big stack too.
    target_link_options(NeverDeadRecomp PRIVATE /STACK:16777216)
else()
    target_compile_options(NeverDeadRecomp PRIVATE -fno-strict-aliasing -Wall -Wno-unused-parameter -Wno-unused-function)
endif()
