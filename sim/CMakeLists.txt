cmake_minimum_required(VERSION 3.20)
project(orb_sim C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Allow Homebrew prefix discovery on Apple Silicon macOS
list(APPEND CMAKE_PREFIX_PATH "/opt/homebrew")

find_package(SDL2 REQUIRED)
find_package(PNG REQUIRED)

# Pin LVGL version strictly to 9.5.0 (matches firmware/main/idf_component.yml).
# Reuse firmware's managed component if already fetched; otherwise FetchContent v9.5.0.
set(ORB_LVGL_DIR "" CACHE PATH "Optional path to local LVGL 9.5.0 source tree")
set(_FW_LVGL "${CMAKE_CURRENT_SOURCE_DIR}/../firmware/managed_components/lvgl__lvgl")

set(LV_CONF_PATH "${CMAKE_CURRENT_SOURCE_DIR}/lv_conf.h" CACHE PATH "" FORCE)
set(CONFIG_LV_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(CONFIG_LV_BUILD_DEMOS OFF CACHE BOOL "" FORCE)
set(LV_BUILD_SET_CONFIG_OPTS OFF CACHE BOOL "" FORCE)

if(ORB_LVGL_DIR AND EXISTS "${ORB_LVGL_DIR}/CMakeLists.txt")
    message(STATUS "Using ORB_LVGL_DIR: ${ORB_LVGL_DIR}")
    add_subdirectory("${ORB_LVGL_DIR}" "${CMAKE_BINARY_DIR}/lvgl_build")
elseif(EXISTS "${_FW_LVGL}/CMakeLists.txt")
    message(STATUS "Reusing firmware LVGL 9.5.0: ${_FW_LVGL}")
    add_subdirectory("${_FW_LVGL}" "${CMAKE_BINARY_DIR}/lvgl_build")
else()
    include(FetchContent)
    message(STATUS "Fetching LVGL v9.5.0 via FetchContent...")
    FetchContent_Declare(
        lvgl
        URL https://github.com/lvgl/lvgl/archive/refs/tags/v9.5.0.tar.gz
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_MakeAvailable(lvgl)
endif()

# Shared platform-independent UI library (no code duplication!)
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../ui" "${CMAKE_BINARY_DIR}/ui_build")

add_executable(orb_sim
    src/main.c
    src/sim_platform.c
    src/sim_png.c
    src/sim_audio.c
)

target_include_directories(orb_sim PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_link_libraries(orb_sim PRIVATE
    orb_ui
    lvgl
    SDL2::SDL2
    PNG::PNG
    m
)

if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(orb_sim PRIVATE -Wall -Wextra -Wno-unused-parameter)
    target_compile_options(orb_ui PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

# Unit tests for ORBM media format & platform FS (Task C)
add_executable(test_orb_media
    tests/test_orb_media.c
    src/sim_fs.c
    ../ui/media/orb_media.c
)
target_include_directories(test_orb_media PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../ui"
)
target_link_libraries(test_orb_media PRIVATE m)
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(test_orb_media PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
