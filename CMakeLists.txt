cmake_minimum_required(VERSION 3.22)
project(Sonic_VD LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ============================================================================
# 1. Host Executable (sonic_host)
# ============================================================================
add_executable(sonic_host
    src/host/main_host.cpp
)

target_include_directories(sonic_host PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/common
    ${CMAKE_CURRENT_SOURCE_DIR}/src/host
    ${CMAKE_CURRENT_SOURCE_DIR}/parsec-vdd-main/parsec-vdd/core
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nvenc
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/vigem
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nvenc
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/vigem
)

target_link_libraries(sonic_host PRIVATE
    d3d11
    dxgi
    user32
    setupapi
    cfgmgr32
    ws2_32
    ole32
    ws2_32
    ole32
)

# ============================================================================
# 2. Client Executable (sonic_client)
# ============================================================================
set(SDL3_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sdl3/cmake")
find_package(SDL3 REQUIRED CONFIG PATHS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sdl3/cmake" NO_DEFAULT_PATH)

add_executable(sonic_client
    src/client/main_client.cpp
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
)

if(MSVC)
    target_compile_options(sonic_host PRIVATE /W4 /MP /EHsc /wd4459)
    target_compile_options(sonic_client PRIVATE /W4 /MP /EHsc /wd4459)
endif()

# Copy SDL3.dll next to sonic_client.exe after build
add_custom_command(TARGET sonic_client POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sdl3/lib/x64/SDL3.dll"
        "$<TARGET_FILE_DIR:sonic_client>/SDL3.dll"
    COMMENT "Copying SDL3.dll to output directory"
)
