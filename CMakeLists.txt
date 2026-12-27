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
        src/Platform/MetalGpu.mm
        src/Platform/GpuMetal.mm
        src/Platform/Ir3MslHost.mm
        src/Platform/MacInput.mm
        src/Platform/MacDisplay.mm)
    set(EMULATOR_LIBRARIES "-framework Hypervisor" "-framework AppKit" "-framework Metal" "-framework VideoToolbox" "-framework CoreMedia"
        "-framework CoreVideo" "-framework CoreFoundation" "-framework QuartzCore" "-framework IOSurface" "-framework Accelerate" compression)
elseif(WIN32)
    # Windows has no hypervisor API for ARM64 guests, so the guest runs on the software interpreter
    # and the GPU model renders with its software rasteriser.
    if(NOT MINGW)
        message(FATAL_ERROR "Build the Windows version with MinGW-w64 (MSYS2 UCRT64 or CLANG64); MSVC is not supported")
    endif()
    option(DM2Q_NATIVE_CPU "Optimise for the CPU of the machine that builds the emulator" ON)
    add_compile_definitions(_FILE_OFFSET_BITS=64 WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
    if(DM2Q_NATIVE_CPU)
        add_compile_options(-march=native)
    endif()
    list(APPEND EMULATOR_SOURCES
        src/Platform/WinDisplay.cpp
        src/Platform/HvfDisabled.cpp
        src/Platform/HostVideoDisabled.cpp
        src/Platform/MetalDisabled.cpp)
    # GCC ignores #pragma STDC FENV_ACCESS; these files switch rounding modes at run time.
    set_source_files_properties(src/Arm32Vfp.cpp src/Arm32Neon.cpp PROPERTIES
        COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:GNU>:-frounding-math;-Wno-unknown-pragmas>")
    set(EMULATOR_LIBRARIES ws2_32 iphlpapi bcrypt winmm gdi32 user32)
else()
    message(FATAL_ERROR "The emulator requires macOS on Apple silicon, or Windows with MinGW-w64")
endif()

add_library(dm2q-core STATIC ${EMULATOR_SOURCES})
target_link_libraries(dm2q-core PUBLIC ${EMULATOR_LIBRARIES})
target_include_directories(dm2q-core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src/Include)
target_link_libraries(dm2q-core PUBLIC Threads::Threads)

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
