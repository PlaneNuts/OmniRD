cmake_minimum_required(VERSION 3.22)
project(Sonic_VD LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Statically link the MSVC C/C++ Runtime (/MT and /MTd) into all executables
# so they run out-of-the-box on fresh Windows VMs without needing VCRUNTIME140_1.dll
# or MSVCP140.dll installed.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# ============================================================================
# 1. Host Executable (sonic_host)
# ============================================================================
add_executable(sonic_host
    src/host/main_host.cpp
    third_party/vigem/ViGEmClient.cpp
    assets/app_icon.rc
)

set_source_files_properties(assets/app_icon.rc PROPERTIES
    COMPILE_FLAGS "/I\"${CMAKE_CURRENT_SOURCE_DIR}/assets\""
)

target_include_directories(sonic_host PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/common
    ${CMAKE_CURRENT_SOURCE_DIR}/src/host
    ${CMAKE_CURRENT_SOURCE_DIR}/parsec-vdd-main/parsec-vdd/core
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nvenc
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/vigem
)

target_link_libraries(sonic_host PRIVATE
    d3d11
    dxgi
    user32
    gdi32
    dwmapi
    uxtheme
    setupapi
    cfgmgr32
    ws2_32
    ole32
    crypt32
    mfplat
    mf
    mfuuid
    windowscodecs
    wtsapi32
    shell32
    advapi32
)

# ============================================================================
# 1B. Windows Media Foundation Virtual Webcam COM Source DLL (sonic_vcam)
# ============================================================================
add_library(sonic_vcam SHARED
    src/vcam/sonic_vcam.cpp
    src/vcam/sonic_vcam.def
)

target_include_directories(sonic_vcam PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/common
)

target_link_libraries(sonic_vcam PRIVATE
    mfplat
    mf
    mfuuid
    strmiids
    ole32
    oleaut32
    advapi32
    user32
)

# ============================================================================
# 1C. Windows Auto-Unlock Credential Provider COM DLL (sonic_credprov)
# ============================================================================
add_library(sonic_credprov SHARED
    src/credprov/sonic_credprov.cpp
    src/credprov/sonic_credprov.def
)

target_include_directories(sonic_credprov PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/common
)

target_link_libraries(sonic_credprov PRIVATE
    ole32
    advapi32
    secur32
    shlwapi
)

# ============================================================================
# 2. Client Executable (sonic_client)
# ============================================================================
set(SDL3_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sdl3/cmake")
find_package(SDL3 REQUIRED CONFIG PATHS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sdl3/cmake" NO_DEFAULT_PATH)

add_executable(sonic_client
    src/client/main_client.cpp
    assets/app_icon.rc
)

target_include_directories(sonic_client PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/common
    ${CMAKE_CURRENT_SOURCE_DIR}/src/client
)

target_link_libraries(sonic_client PRIVATE
    SDL3::SDL3
    d3d11
    dxgi
    mfplat
    mfuuid
    strmiids
    ws2_32
    user32
    gdi32
    dwmapi
    uxtheme
    comctl32
    ole32
    crypt32
    windowscodecs
    shell32
    advapi32
)

# ============================================================================
# 3. All-In-One GUI Installer Executable (Sonic_VD_Setup.exe)
# Embeds sonic_host.exe, sonic_client.exe, sonic_vcam.dll, SDL3.dll, and README.md
# directly inside a single standalone executable!
# ============================================================================
add_executable(Sonic_VD_Setup WIN32
    src/installer/main_installer.cpp
    src/installer/installer_resources.rc
)

add_dependencies(Sonic_VD_Setup sonic_host sonic_client sonic_vcam sonic_credprov)

set_source_files_properties(src/installer/installer_resources.rc PROPERTIES
    COMPILE_FLAGS "/I\"${CMAKE_CURRENT_BINARY_DIR}/Release\" /I\"${CMAKE_CURRENT_SOURCE_DIR}/src/installer\" /I\"${CMAKE_CURRENT_SOURCE_DIR}/assets\" /I\"${CMAKE_CURRENT_SOURCE_DIR}/third_party\""
)

target_include_directories(Sonic_VD_Setup PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/installer
    ${CMAKE_CURRENT_SOURCE_DIR}/src/common
)

target_link_libraries(Sonic_VD_Setup PRIVATE
    comctl32
    urlmon
    shell32
    ole32
    advapi32
    gdi32
    dwmapi
    uxtheme
)

# ============================================================================
# 4. Unit Test Executable (sonic_vd_tests)
# ============================================================================
add_executable(sonic_vd_tests
    tests/test_rdp_lock_policy.cpp
    third_party/vigem/ViGEmClient.cpp
)

target_include_directories(sonic_vd_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/common
    ${CMAKE_CURRENT_SOURCE_DIR}/src/host
    ${CMAKE_CURRENT_SOURCE_DIR}/src/client
    ${CMAKE_CURRENT_SOURCE_DIR}/parsec-vdd-main/parsec-vdd/core
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/vigem
)

target_link_libraries(sonic_vd_tests PRIVATE
    d3d11
    dxgi
    user32
    gdi32
    dwmapi
    uxtheme
    comctl32
    setupapi
    cfgmgr32
    ws2_32
    ole32
    crypt32
    mfplat
    mf
    mfuuid
    windowscodecs
    wtsapi32
    shell32
    advapi32
)

if(MSVC)
    target_compile_options(sonic_host PRIVATE /W4 /MP /EHsc /wd4459 /wd4312 $<$<CONFIG:Release>:/MT> $<$<CONFIG:Debug>:/MTd>)
    target_compile_options(sonic_vcam PRIVATE /W4 /MP /EHsc /wd4459 /wd4312 $<$<CONFIG:Release>:/MT> $<$<CONFIG:Debug>:/MTd>)
    target_compile_options(sonic_credprov PRIVATE /W4 /MP /EHsc /wd4459 /wd4312 $<$<CONFIG:Release>:/MT> $<$<CONFIG:Debug>:/MTd>)
    target_compile_options(sonic_client PRIVATE /W4 /MP /EHsc /wd4459 /wd4312 $<$<CONFIG:Release>:/MT> $<$<CONFIG:Debug>:/MTd>)
    target_compile_options(Sonic_VD_Setup PRIVATE /W4 /MP /EHsc /wd4312 $<$<CONFIG:Release>:/MT> $<$<CONFIG:Debug>:/MTd>)
    target_compile_options(sonic_vd_tests PRIVATE /W4 /MP /EHsc /wd4459 /wd4312 $<$<CONFIG:Release>:/MT> $<$<CONFIG:Debug>:/MTd>)

    # Build Host and Client as Windows GUI Subsystem (/SUBSYSTEM:WINDOWS) so Windows
    # does not automatically spawn a CMD / Windows Terminal window or taskbar icon on launch.
    # sonic_host is marked with requireAdministrator so it can capture UAC Secure Desktop prompts
    # and inject input seamlessly into elevated windows (Computer Management, Task Manager, etc.)
    target_link_options(sonic_host PRIVATE /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup "/MANIFESTUAC:level='asInvoker' uiAccess='false'")
    target_link_options(sonic_client PRIVATE /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup)
endif()

# Copy SDL3.dll, README.md, and sonic_vd.ico next to executables after build
add_custom_command(TARGET sonic_client POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sdl3/lib/x64/SDL3.dll"
        "$<TARGET_FILE_DIR:sonic_client>/SDL3.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/README.md"
        "$<TARGET_FILE_DIR:sonic_client>/README.md"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/sonic_vd.ico"
        "$<TARGET_FILE_DIR:sonic_client>/sonic_vd.ico"
    COMMENT "Copying SDL3.dll, README.md, and sonic_vd.ico to output directory"
)
