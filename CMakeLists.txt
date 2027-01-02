cmake_minimum_required(VERSION 3.24)
project(ds2_sotfs_port LANGUAGES C CXX ASM)
set(DCP_PORT_VERSION "0.3.0")

if (NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "Build with Clang: MSYS2 CLANG64 (tools\\build.ps1) on Windows, tools/build.sh on Linux, tools/build-macos-arm64.sh on macOS.")
endif()
set(DCP_IS_MACOS_ARM64 FALSE)
if (APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")
    set(DCP_IS_MACOS_ARM64 TRUE)
endif()
if (NOT WIN32 AND NOT DCP_IS_MACOS_ARM64 AND NOT (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$"))
    message(FATAL_ERROR "Supported targets: Windows x64, Linux x86_64, and macOS arm64.")
endif()
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
if (WIN32)
    set(CMAKE_C_EXTENSIONS OFF)
else()
    set(CMAKE_C_EXTENSIONS ON) # POSIX interfaces (sigjmp_buf, memfd_create) are hidden in strict ISO mode
endif()
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
# Repository paths in __FILE__ and std::source_location stay out of the binary; debug info keeps them.
add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:-fmacro-prefix-map=${CMAKE_SOURCE_DIR}/=>")
if (APPLE)
    # Xcode 16 / Apple Clang 17 gates std::jthread and std::stop_token behind -fexperimental-library.
    add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:-fexperimental-library>")
    add_link_options(-fexperimental-library)
endif()
if (NOT WIN32 AND NOT APPLE)
    # Non-PIE: the heap handed to the guest (thread handles, TLS) must stay below 1 TiB (loader.c).
    set(CMAKE_POSITION_INDEPENDENT_CODE OFF)
    add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:-fno-pie>")
    add_link_options(-no-pie)
endif()

if (NOT DCP_PORT_VERSION MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)")
    message(FATAL_ERROR "DCP_PORT_VERSION must start with MAJOR.MINOR.PATCH")
endif()
file(CONFIGURE OUTPUT ${CMAKE_BINARY_DIR}/generated/dcp_version.h CONTENT "#define DCP_VERSION_NUMBERS \
${CMAKE_MATCH_1},${CMAKE_MATCH_2},${CMAKE_MATCH_3},0\n#define DCP_FILE_VERSION_STRING \
\"${CMAKE_MATCH_1}.${CMAKE_MATCH_2}.${CMAKE_MATCH_3}.0\"\n#define DCP_VERSION_STRING \"${DCP_PORT_VERSION}\"\n")

find_package(SDL3 CONFIG REQUIRED)
find_package(Freetype REQUIRED)
find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)
# Zydis (also used by the video core): decoding guest code for red-zone protection (src/redzone.c).
find_package(Zycore CONFIG QUIET)
find_package(Zydis REQUIRED)
if (APPLE)
    if (EXISTS "/opt/homebrew/lib")
        link_directories("/opt/homebrew/lib")
    endif()
    if (EXISTS "/usr/local/lib")
        link_directories("/usr/local/lib")
    endif()
endif()

set(ORBIS_COMMON_DIR ${CMAKE_SOURCE_DIR}/third_party/orbis-common)
set(ORBIS_COMMON_INCLUDES
    ${ORBIS_COMMON_DIR}/pal/include ${ORBIS_COMMON_DIR}/pal/include/orbis_pal
    ${ORBIS_COMMON_DIR}/vfs/include ${ORBIS_COMMON_DIR}/vfs/include/orbis_vfs
    ${ORBIS_COMMON_DIR}/pkg/include ${ORBIS_COMMON_DIR}/pkg/include/orbis_pkg
    ${ORBIS_COMMON_DIR}/vonline/include ${ORBIS_COMMON_DIR}/vonline/include/orbis_vonline
)

add_subdirectory(gpu)
add_subdirectory(launcher)
add_subdirectory(recomp)

set(DCP_RUNTIME_SOURCES
    src/runtime.c
    src/runtime_ajm.c
    src/runtime_audio.c
    src/runtime_avplayer.c
    src/runtime_content.c
    src/runtime_dcp.c
    src/runtime_eventflag.c
    src/runtime_fiber.c
    src/runtime_file.c
    src/runtime_font.c
    src/runtime_kernel.c
    src/runtime_memory.c
    src/runtime_mp3_none.c
    src/runtime_mutex.c
    src/runtime_offline.c
    src/runtime_pad.c
    src/runtime_rtc.c
    src/runtime_rwlock.c
    src/runtime_savedata.c
    src/runtime_sema.c
    src/runtime_services.c
    src/runtime_vonline.c
    ${ORBIS_COMMON_DIR}/vonline/src/vonline_crypto.c
    src/vonline_ghosts.c
    src/vonline_invaders.cpp
    src/vonline_messages.c
    src/vonline_server.c
    src/vonline_world.c
    src/runtime_thread.c
    src/runtime_time.c)
# The built-in system font is assembled into runtime_font.c (.incbin): rebuild it when the font changes.
set(DCP_NOTO_SANS ${CMAKE_SOURCE_DIR}/third_party/fonts/NotoSans-Regular.ttf)
set_source_files_properties(src/runtime_font.c PROPERTIES
    COMPILE_DEFINITIONS "DCP_NOTO_SANS_PATH=\"${DCP_NOTO_SANS}\""
    OBJECT_DEPENDS "${DCP_NOTO_SANS}")

if (WIN32)
    enable_language(RC)
    # Relink when the application icon, the manifest or the version changes.
    set_source_files_properties(src/ds2-loader.rc PROPERTIES OBJECT_DEPENDS
        "${CMAKE_SOURCE_DIR}/packaging/icons/app-icon.ico;${CMAKE_SOURCE_DIR}/src/ds2-loader.manifest;${CMAKE_BINARY_DIR}/generated/dcp_version.h")
    set(DCP_PLATFORM_SOURCES ${ORBIS_COMMON_DIR}/pal/src/compat_win.c src/runtime_log.c ${ORBIS_COMMON_DIR}/pal/src/redzone.c src/ds2-loader.rc)
elseif (DCP_IS_MACOS_ARM64)
    set(DCP_PLATFORM_SOURCES ${ORBIS_COMMON_DIR}/pal/src/compat_macos.c src/runtime_log_posix.c)
else()
    set(DCP_PLATFORM_SOURCES src/runtime_log_posix.c)
endif()
if (DCP_IS_MACOS_ARM64)
    add_executable(ds2-loader
        src/loader_aot.c
        recomp/runtime/aot_runtime.c
        recomp/runtime/aot_trampoline.S
        src/runtime_ds2.c
        ${DCP_RUNTIME_SOURCES}
        ${DCP_PLATFORM_SOURCES})
    target_compile_definitions(ds2-loader PRIVATE DCP_AOT_BACKEND=1 DCP_AOT_DYNAMIC=1 DCP_AOT_LAUNCHER=1)
    target_include_directories(ds2-loader PRIVATE recomp/runtime)
else()
    add_executable(ds2-loader src/loader.c src/guest_hook.c src/runtime_ds2.c ${DCP_RUNTIME_SOURCES} ${DCP_PLATFORM_SOURCES})
endif()
set_target_properties(ds2-loader PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
# LibAtrac9 (MIT; fetched by tools/build.ps1, gpu/deps.txt): ATRAC9 decoding for libSceAjm (runtime_ajm.c).
file(GLOB DCP_ATRAC9_SOURCES ${CMAKE_SOURCE_DIR}/third_party/LibAtrac9/C/src/*.c)
add_library(atrac9 STATIC ${DCP_ATRAC9_SOURCES})
target_compile_options(atrac9 PRIVATE -w)
target_link_libraries(ds2-loader PRIVATE atrac9)
target_include_directories(ds2-loader PRIVATE ${CMAKE_SOURCE_DIR})
target_include_directories(ds2-loader PRIVATE src launcher ${CMAKE_BINARY_DIR}/generated ${ORBIS_COMMON_INCLUDES})
target_compile_options(ds2-loader PRIVATE $<$<COMPILE_LANGUAGE:C>:-Wall -Wextra -Werror -fno-omit-frame-pointer>)
target_compile_options(ds2-loader PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra>)
if (WIN32)
    # Windows 10 1903+ APIs (VirtualAlloc2, MapViewOfFile3).
    target_compile_definitions(ds2-loader PRIVATE _WIN32_WINNT=0x0A00 NTDDI_VERSION=0x0A000007)
    # The PS4 user range (64 GiB - 1 TiB) must stay free of host allocations: no high-entropy ASLR.
    # The guest main thread runs on the process stack: 16 MiB, committed (guest code has no stack probes).
    target_link_options(ds2-loader PRIVATE -Wl,--disable-high-entropy-va "SHELL:-Xlinker --stack -Xlinker 16777216,16777216")
    target_link_libraries(ds2-loader PRIVATE dcp_launcher dcpgpu SDL3::SDL3 Freetype::Freetype Zydis::Zydis ZLIB::ZLIB onecore bcrypt ws2_32 -pthread)
elseif (APPLE)
    target_link_libraries(ds2-loader PRIVATE dcp_launcher dcpgpu SDL3::SDL3 Freetype::Freetype ZLIB::ZLIB Threads::Threads ${CMAKE_DL_LIBS} m)
else()
    # -rdynamic: fault reports name host symbols (dladdr).
    target_link_options(ds2-loader PRIVATE -rdynamic)
    target_link_libraries(ds2-loader PRIVATE dcp_launcher dcpgpu SDL3::SDL3 Freetype::Freetype ZLIB::ZLIB Threads::Threads ${CMAKE_DL_LIBS} m)
endif()

# Optional FFmpeg backend for native libSceAvPlayer MP4 decoding (H.264/HEVC NV12 + AAC PCM16) on Linux/Windows.
find_package(PkgConfig QUIET)
if (PkgConfig_FOUND)
    pkg_check_modules(DCP_FFMPEG QUIET IMPORTED_TARGET libavformat libavcodec libavutil libswscale libswresample)
endif()
if (DCP_FFMPEG_FOUND)
    message(STATUS "AvPlayer: FFmpeg native decoding enabled")
    target_compile_definitions(ds2-loader PRIVATE DCP_AVPLAYER_FFMPEG=1)
    target_link_libraries(ds2-loader PRIVATE PkgConfig::DCP_FFMPEG)
endif()

# Optional read-only audit against a local prepared CUSA01589 1.02 directory.
add_executable(ds2-invader-tests EXCLUDE_FROM_ALL tests/invader_tests.cpp tests/sentinel_tests.c src/vonline_invaders.cpp src/vonline_world.c)
target_include_directories(ds2-invader-tests PRIVATE src)
target_compile_features(ds2-invader-tests PRIVATE cxx_std_20)
target_link_libraries(ds2-invader-tests PRIVATE ZLIB::ZLIB Threads::Threads)

# Focused tests of the text dialog and the system font set through the import resolver (tools/test.ps1,
# tools/build.sh --test); not part of the default build.
add_executable(dcp-text-tests EXCLUDE_FROM_ALL tests/text_tests.c ${DCP_RUNTIME_SOURCES}
    $<$<BOOL:${WIN32}>:${ORBIS_COMMON_DIR}/pal/src/compat_win.c src/runtime_log.c>
    $<$<BOOL:${APPLE}>:${ORBIS_COMMON_DIR}/pal/src/compat_macos.c src/runtime_log_posix.c>
    $<$<AND:$<NOT:$<BOOL:${WIN32}>>,$<NOT:$<BOOL:${APPLE}>>>:src/runtime_log_posix.c>)
if (DCP_IS_MACOS_ARM64)
    target_sources(dcp-text-tests PRIVATE recomp/runtime/aot_runtime.c recomp/runtime/aot_trampoline.S)
    target_compile_definitions(dcp-text-tests PRIVATE DCP_AOT_BACKEND=1 DCP_AOT_LAUNCHER=1)
    target_include_directories(dcp-text-tests PRIVATE recomp/runtime)
endif()
set_target_properties(dcp-text-tests PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_include_directories(dcp-text-tests PRIVATE ${CMAKE_SOURCE_DIR} src launcher ${CMAKE_BINARY_DIR}/generated ${ORBIS_COMMON_INCLUDES})
target_compile_definitions(dcp-text-tests PRIVATE DCP_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_compile_options(dcp-text-tests PRIVATE $<$<COMPILE_LANGUAGE:C>:-Wall -Wextra -Werror -fno-omit-frame-pointer>)
if (WIN32)
    target_compile_definitions(dcp-text-tests PRIVATE _WIN32_WINNT=0x0A00 NTDDI_VERSION=0x0A000007)
    target_link_libraries(dcp-text-tests PRIVATE dcp_launcher dcpgpu atrac9 SDL3::SDL3 Freetype::Freetype ZLIB::ZLIB onecore bcrypt ws2_32 -pthread)
else()
    target_link_libraries(dcp-text-tests PRIVATE dcp_launcher dcpgpu atrac9 SDL3::SDL3 Freetype::Freetype ZLIB::ZLIB Threads::Threads ${CMAKE_DL_LIBS} m)
endif()

# Focused tests of the GPU tiling parameters and macro-tiled addresses against the game's own tiler (tools/test.ps1);
# not part of the default build.
add_executable(dcp-tiling-tests EXCLUDE_FROM_ALL tests/tiling_tests.cpp)
set_target_properties(dcp-tiling-tests PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_include_directories(dcp-tiling-tests PRIVATE gpu/shim gpu/shadps4 tests src ${CMAKE_BINARY_DIR}/gpu/include
    gpu/third_party/gcn/include gpu/third_party/half/include gpu/third_party/xbyak)
target_compile_options(dcp-tiling-tests PRIVATE -Wall -Wextra -Werror)
target_link_libraries(dcp-tiling-tests PRIVATE dcpgpu)

# Focused tests of the game window's cursor auto-hide timer (tools/test.ps1); not part of the default build.
add_executable(dcp-cursor-tests EXCLUDE_FROM_ALL tests/cursor_tests.cpp)
set_target_properties(dcp-cursor-tests PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_include_directories(dcp-cursor-tests PRIVATE gpu/shim)
target_compile_options(dcp-cursor-tests PRIVATE -Wall -Wextra -Werror)

# Focused tests of the windowed-mode size and centring arithmetic; not part of the default build.
add_executable(dcp-window-tests EXCLUDE_FROM_ALL tests/window_fit_tests.cpp)
set_target_properties(dcp-window-tests PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_include_directories(dcp-window-tests PRIVATE src)
target_compile_options(dcp-window-tests PRIVATE -Wall -Wextra -Werror)

# Focused tests of the save-data mounts (tools/test.ps1); not part of the default build.
add_executable(dcp-savedata-tests EXCLUDE_FROM_ALL tests/savedata_tests.c)
target_include_directories(dcp-savedata-tests PRIVATE src ${ORBIS_COMMON_INCLUDES})
target_compile_definitions(dcp-savedata-tests PRIVATE DCP_SAVEDATA_TEST_ROOT="${CMAKE_BINARY_DIR}/savedata-tests")
target_compile_options(dcp-savedata-tests PRIVATE $<$<COMPILE_LANGUAGE:C>:-Wall -Wextra -Werror -fno-omit-frame-pointer>)
if (WIN32)
    target_link_libraries(dcp-savedata-tests PRIVATE -pthread)
else()
    target_link_libraries(dcp-savedata-tests PRIVATE Threads::Threads ${CMAKE_DL_LIBS} m)
endif()

if (WIN32)
    # Focused tests of the guest memory layer on Windows (tools/test.ps1); not part of the default build.
    add_executable(dcp-memory-tests EXCLUDE_FROM_ALL tests/memory_tests.c)
    target_include_directories(dcp-memory-tests PRIVATE src ${ORBIS_COMMON_INCLUDES})
    target_compile_definitions(dcp-memory-tests PRIVATE _WIN32_WINNT=0x0A00 NTDDI_VERSION=0x0A000007)
    target_compile_options(dcp-memory-tests PRIVATE -Wall -Wextra -Werror)
    target_link_libraries(dcp-memory-tests PRIVATE onecore -pthread)
    target_link_options(dcp-memory-tests PRIVATE -Wl,--disable-high-entropy-va)
endif()

if (NOT WIN32 AND NOT APPLE)
    # Focused tests of the memory and fiber layers (tools/build.sh --test); not part of the default build.
    add_executable(dcp-runtime-tests EXCLUDE_FROM_ALL tests/runtime_tests.c src/runtime_memory.c src/runtime_fiber.c src/runtime_thread.c)
    target_include_directories(dcp-runtime-tests PRIVATE src ${ORBIS_COMMON_INCLUDES})
    target_compile_options(dcp-runtime-tests PRIVATE -Wall -Wextra -Werror -fno-omit-frame-pointer)
    target_link_libraries(dcp-runtime-tests PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
endif()
