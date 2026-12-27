cmake_minimum_required(VERSION 3.20)

project(Dm2qEmulator CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

set(CMAKE_CXX_FLAGS_RELEASE "-O3 -g")
set(CMAKE_CXX_FLAGS_DEBUG "-O0 -g")

add_compile_options(
    -fno-exceptions
    -fno-rtti
    -Wall
    -Wextra
    -Wno-unused-parameter
)

find_package(Threads REQUIRED)

# The emulated phone. yupik (SM7325, Galaxy M52 5G SM-M526B) is this fork's, and the default on Windows. kalama (SM8550,
# Galaxy S23+ SM-S916B) is the original one. Addresses, interrupts, clocks, memory map and identities are each phone's own;
# the device models are shared.
if(WIN32)
    set(DM2Q_SOC_DEFAULT "yupik")
else()
    set(DM2Q_SOC_DEFAULT "kalama")
endif()
set(DM2Q_SOC "${DM2Q_SOC_DEFAULT}" CACHE STRING "Emulated SoC: kalama (SM8550) or yupik (SM7325)")
set_property(CACHE DM2Q_SOC PROPERTY STRINGS kalama yupik)
if(DM2Q_SOC STREQUAL "yupik")
    add_compile_definitions(DM2Q_SOC_YUPIK=1)
elseif(NOT DM2Q_SOC STREQUAL "kalama")
    message(FATAL_ERROR "DM2Q_SOC must be kalama or yupik, not ${DM2Q_SOC}")
endif()

file(GLOB EMULATOR_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp)
list(REMOVE_ITEM EMULATOR_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/Main.cpp)

if(APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
    enable_language(OBJCXX ASM)
    set(CMAKE_OBJCXX_STANDARD 20)
    add_compile_options(-mcpu=native $<$<CONFIG:Release>:-flto=thin>)
    add_link_options($<$<CONFIG:Release>:-flto=thin>)
    list(APPEND EMULATOR_SOURCES
        src/Platform/HvfMac.cpp
        src/Platform/Arm32Hvf.cpp
        src/Platform/Arm32Jit.cpp
        src/Platform/Arm32JitArm.cpp
        src/Platform/Arm32JitOps.cpp
        src/Platform/Arm32JitThumb.cpp
        src/Platform/JitMemory.cpp
        src/Platform/HostVideoMac.cpp
        src/Platform/HostAudioDisabled.cpp
        src/Platform/MetalGpu.mm
        src/Platform/GpuMetal.mm
        src/Platform/Ir3MslHost.mm
        src/Platform/MacInput.mm
        src/Platform/MacDisplay.mm)
    set(EMULATOR_LIBRARIES "-framework Hypervisor" "-framework AppKit" "-framework Metal" "-framework VideoToolbox" "-framework CoreMedia"
        "-framework CoreVideo" "-framework CoreFoundation" "-framework QuartzCore" "-framework IOSurface" "-framework Accelerate" compression)
elseif(WIN32)
    # Windows has no hypervisor API for ARM64 guests, so the guest runs on the software interpreter
    # and the GPU model renders on the host GPU through OpenGL 4.6 (GpuGl.cpp), or with its software rasteriser when there is none.
    if(NOT MINGW)
        message(FATAL_ERROR "Build the Windows version with MinGW-w64 (MSYS2 UCRT64 or CLANG64); MSVC is not supported")
    endif()
    option(DM2Q_NATIVE_CPU "Optimise for the CPU of the machine that builds the emulator" ON)
    add_compile_definitions(_FILE_OFFSET_BITS=64 WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
    if(DM2Q_NATIVE_CPU)
        add_compile_options(-march=native)
    endif()
    # Link-time optimisation inlines the interpreter's per-instruction calls across files (Interpreter, Mmu, Decoder,
    # Clock, Exception): ~1.25x on the M52 boot (fixed 1.5e9-instruction run), at the price of slower links.
    option(DM2Q_LTO "Link-time optimisation for Release builds" OFF)
    if(DM2Q_LTO AND CMAKE_BUILD_TYPE STREQUAL "Release")
        add_compile_options(-flto=auto)
        add_link_options(-flto=auto)
    endif()
    list(APPEND EMULATOR_SOURCES
        src/Platform/WinDisplay.cpp
        src/Platform/WinAudio.cpp
        src/Platform/HvfDisabled.cpp
        src/Platform/HostVideoDisabled.cpp
        src/Platform/GlApi.cpp
        src/Platform/GlProgramCache.cpp
        src/Platform/GpuGl.cpp)
    # GCC ignores #pragma STDC FENV_ACCESS; these files switch rounding modes at run time.
    set_source_files_properties(src/Arm32Vfp.cpp src/Arm32Neon.cpp PROPERTIES
        COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:GNU>:-frounding-math;-Wno-unknown-pragmas>")
    set(EMULATOR_LIBRARIES ws2_32 iphlpapi bcrypt winmm gdi32 user32 comctl32 opengl32)
else()
    message(FATAL_ERROR "The emulator requires macOS on Apple silicon, or Windows with MinGW-w64")
endif()

add_library(dm2q-core STATIC ${EMULATOR_SOURCES})
target_link_libraries(dm2q-core PUBLIC ${EMULATOR_LIBRARIES})
target_include_directories(dm2q-core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src/Include)
target_link_libraries(dm2q-core PUBLIC Threads::Threads)

# Repeats recorded a6xx ring submissions without the guest (see tools/gpureplay/Main.cpp). Not part of the default build.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tools/gpureplay/Main.cpp)
    add_executable(gpu-replay EXCLUDE_FROM_ALL ${CMAKE_CURRENT_SOURCE_DIR}/tools/gpureplay/Main.cpp)
    target_link_libraries(gpu-replay PRIVATE dm2q-core)
    if(WIN32)
        target_link_options(gpu-replay PRIVATE -static -Wl,--stack,8388608)
    endif()
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/src/Main.cpp)
    add_executable(dm2q-emu ${CMAKE_CURRENT_SOURCE_DIR}/src/Main.cpp)
    target_link_libraries(dm2q-emu PRIVATE dm2q-core)
    if(APPLE)
        add_custom_command(TARGET dm2q-emu POST_BUILD COMMAND codesign --force --sign -
            --entitlements ${CMAKE_CURRENT_SOURCE_DIR}/tools/macos/entitlements.plist $<TARGET_FILE:dm2q-emu>)
    elseif(WIN32)
        # A self-contained .exe that runs outside the MSYS2 shell, with the 8 MiB main-thread stack
        # macOS gives (Windows defaults to 1 MiB).
        target_link_options(dm2q-emu PRIVATE -static -Wl,--stack,8388608)
    endif()
endif()
