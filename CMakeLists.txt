cmake_minimum_required(VERSION 3.22)
project(Omni_RD LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Statically link the MSVC C/C++ Runtime (/MT and /MTd) into all executables
# so they run out-of-the-box on fresh Windows VMs without needing VCRUNTIME140_1.dll
# or MSVCP140.dll installed.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# ============================================================================
# 1. Host Executable (omni_host)
# ============================================================================
add_executable(omni_host
    src/host/main_host.cpp
    third_party/vigem/ViGEmClient.cpp
    assets/app_icon.rc
)

set_source_files_properties(assets/app_icon.rc PROPERTIES
    COMPILE_FLAGS "/I\"${CMAKE_CURRENT_SOURCE_DIR}/assets\""
)

target_include_directories(omni_host PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/common
    ${CMAKE_CURRENT_SOURCE_DIR}/src/host
    ${CMAKE_CURRENT_SOURCE_DIR}/parsec-vdd-main/parsec-vdd/core
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nvenc
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/vigem
)

target_link_libraries(omni_host PRIVATE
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
    bcrypt
    mfplat
    mf
    mfuuid
    windowscodecs
    wtsapi32
    shell32
    advapi32
)

# ============================================================================
# 1B. Windows Media Foundation Virtual Webcam COM Source DLL (omni_vcam)
# ============================================================================
add_library(omni_vcam SHARED
    src/vcam/omni_vcam.cpp
    src/vcam/omni_vcam.def
)

target_include_directories(omni_vcam PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/common
)

target_link_libraries(omni_vcam PRIVATE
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
# 1C. Windows Auto-Unlock Credential Provider COM DLL (omni_credprov)
# ============================================================================
add_library(omni_credprov SHARED
    src/credprov/omni_credprov.cpp
    src/credprov/omni_credprov.def
)

target_include_directories(omni_credprov PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/common
)

target_link_libraries(omni_credprov PRIVATE
    ole32
    advapi32
    secur32
    shlwapi
)

# ============================================================================
# 2. Client Executable (omni_client)
# ============================================================================
set(SDL3_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sdl3/cmake")
find_package(SDL3 REQUIRED CONFIG PATHS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sdl3/cmake" NO_DEFAULT_PATH)

add_executable(omni_client
    src/client/main_client.cpp
    assets/app_icon.rc
)

target_include_directories(omni_client PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/common
    ${CMAKE_CURRENT_SOURCE_DIR}/src/client
)

target_link_libraries(omni_client PRIVATE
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
    bcrypt
    windowscodecs
    shell32
    advapi32
)

# ============================================================================
# 3. All-In-One GUI Installer Executable (Omni_RD_Setup.exe)
# Embeds omni_host.exe, omni_client.exe, omni_vcam.dll, SDL3.dll, and README.md
# directly inside a single standalone executable!
# ============================================================================
add_executable(Omni_RD_Setup WIN32
    src/installer/main_installer.cpp
    src/installer/installer_resources.rc
)

add_dependencies(Omni_RD_Setup omni_host omni_client omni_vcam omni_credprov)

set_source_files_properties(src/installer/installer_resources.rc PROPERTIES
    COMPILE_FLAGS "/I\"${CMAKE_CURRENT_BINARY_DIR}/Release\" /I\"${CMAKE_CURRENT_SOURCE_DIR}/src/installer\" /I\"${CMAKE_CURRENT_SOURCE_DIR}/assets\" /I\"${CMAKE_CURRENT_SOURCE_DIR}/third_party\""
)

target_include_directories(Omni_RD_Setup PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/installer
    ${CMAKE_CURRENT_SOURCE_DIR}/src/common
)

target_link_libraries(Omni_RD_Setup PRIVATE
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
# 4. Unit Test Executable (omni_rd_tests)
# ============================================================================
add_executable(omni_rd_tests
    tests/test_rdp_lock_policy.cpp
    third_party/vigem/ViGEmClient.cpp
)

target_include_directories(omni_rd_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/common
    ${CMAKE_CURRENT_SOURCE_DIR}/src/host
    ${CMAKE_CURRENT_SOURCE_DIR}/src/client
    ${CMAKE_CURRENT_SOURCE_DIR}/parsec-vdd-main/parsec-vdd/core
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/vigem
)

target_link_libraries(omni_rd_tests PRIVATE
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
    bcrypt
    mfplat
    mf
    mfuuid
    windowscodecs
    wtsapi32
    shell32
    advapi32
)

if(MSVC)
    target_compile_options(omni_host PRIVATE /W4 /MP /EHsc /wd4459 /wd4312 $<$<CONFIG:Release>:/MT> $<$<CONFIG:Debug>:/MTd>)
    target_compile_options(omni_vcam PRIVATE /W4 /MP /EHsc /wd4459 /wd4312 $<$<CONFIG:Release>:/MT> $<$<CONFIG:Debug>:/MTd>)
    target_compile_options(omni_credprov PRIVATE /W4 /MP /EHsc /wd4459 /wd4312 $<$<CONFIG:Release>:/MT> $<$<CONFIG:Debug>:/MTd>)
    target_compile_options(omni_client PRIVATE /W4 /MP /EHsc /wd4459 /wd4312 $<$<CONFIG:Release>:/MT> $<$<CONFIG:Debug>:/MTd>)
    target_compile_options(Omni_RD_Setup PRIVATE /W4 /MP /EHsc /wd4312 $<$<CONFIG:Release>:/MT> $<$<CONFIG:Debug>:/MTd>)
    target_compile_options(omni_rd_tests PRIVATE /W4 /MP /EHsc /wd4459 /wd4312 $<$<CONFIG:Release>:/MT> $<$<CONFIG:Debug>:/MTd>)

    # Build Host and Client as Windows GUI Subsystem (/SUBSYSTEM:WINDOWS) so Windows
    # does not automatically spawn a CMD / Windows Terminal window or taskbar icon on launch.
    # omni_host is marked with requireAdministrator so it can capture UAC Secure Desktop prompts
    # and inject input seamlessly into elevated windows (Computer Management, Task Manager, etc.)
    target_link_options(omni_host PRIVATE /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup "/MANIFESTUAC:level='asInvoker' uiAccess='false'")
    target_link_options(omni_client PRIVATE /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup)
endif()

# Copy SDL3.dll, README.md, and omni_rd.ico next to executables after build
add_custom_command(TARGET omni_client POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sdl3/lib/x64/SDL3.dll"
        "$<TARGET_FILE_DIR:omni_client>/SDL3.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/README.md"
        "$<TARGET_FILE_DIR:omni_client>/README.md"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/omni_rd.ico"
        "$<TARGET_FILE_DIR:omni_client>/omni_rd.ico"
    COMMENT "Copying SDL3.dll, README.md, and omni_rd.ico to output directory"
)
