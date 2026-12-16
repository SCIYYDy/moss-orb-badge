cmake_minimum_required(VERSION 3.20)
project(orb_sim C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Allow Homebrew prefix discovery on Apple Silicon macOS
list(APPEND CMAKE_PREFIX_PATH
    "/opt/homebrew"
    "/opt/homebrew/opt/libwebsockets"
    "/opt/homebrew/opt/cjson"
    "/opt/homebrew/opt/jpeg-turbo"
)

find_package(SDL2 REQUIRED)
find_package(PNG REQUIRED)
find_package(CURL REQUIRED)
find_package(JPEG REQUIRED)
find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(LWS REQUIRED libwebsockets)
pkg_check_modules(CJSON REQUIRED libcjson)
set(CJSON_INCLUDE_DIRS "${CJSON_INCLUDE_DIRS}" "/opt/homebrew/opt/cjson/include/cjson")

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
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../svc" "${CMAKE_BINARY_DIR}/svc_build")

add_executable(orb_sim
    src/main.c
    src/sim_platform.c
    src/sim_png.c
    src/sim_fs.c
    src/sim_audio.c
    src/sim_net.c
    src/sim_net_cli.c
    src/sim_web.c
    src/sim_live_cli.c
    src/sim_fonts.c
    src/sim_power_cli.c
    src/sim_ota.c
)

target_include_directories(orb_sim PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    ${LWS_INCLUDE_DIRS}
    ${CJSON_INCLUDE_DIRS}
    ${JPEG_INCLUDE_DIRS}
)

target_link_directories(orb_sim PRIVATE
    ${LWS_LIBRARY_DIRS}
    ${CJSON_LIBRARY_DIRS}
)

target_link_libraries(orb_sim PRIVATE
    orb_ui
    orb_svc
    lvgl
    SDL2::SDL2
    PNG::PNG
    CURL::libcurl
    JPEG::JPEG
    ${LWS_LIBRARIES}
    ${CJSON_LIBRARIES}
    Threads::Threads
    m
)

add_executable(svc_smoke
    tools/svc_smoke.c
    src/sim_net.c
    src/sim_platform.c
    src/sim_audio.c
    src/sim_fs.c
)

target_include_directories(svc_smoke PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/../ui"
    "${CMAKE_CURRENT_SOURCE_DIR}/../svc"
    ${LWS_INCLUDE_DIRS}
    ${CJSON_INCLUDE_DIRS}
    ${JPEG_INCLUDE_DIRS}
)

target_link_directories(svc_smoke PRIVATE
    ${LWS_LIBRARY_DIRS}
    ${CJSON_LIBRARY_DIRS}
)

target_link_libraries(svc_smoke PRIVATE
    orb_svc
    SDL2::SDL2
    PNG::PNG
    CURL::libcurl
    JPEG::JPEG
    ${LWS_LIBRARIES}
    ${CJSON_LIBRARIES}
    Threads::Threads
    m
)

if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(orb_sim PRIVATE -Wall -Wextra -Wno-unused-parameter)
    target_compile_options(orb_ui PRIVATE -Wall -Wextra -Wno-unused-parameter)
    target_compile_options(svc_smoke PRIVATE -Wall -Wextra -Wno-unused-parameter)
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

# Unit tests for MOSS emotion fallback rules & 600ms live state machine (Task D)
add_executable(test_moss_emotion_rules
    tests/test_moss_emotion_rules.c
    ../ui/apps/moss/orb_moss_emotion_rules.c
    ../ui/apps/moss/orb_moss_live.c
)
target_compile_definitions(test_moss_emotion_rules PRIVATE ORB_MOSS_LIVE_TESTING)
target_include_directories(test_moss_emotion_rules PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../ui"
    "${CMAKE_CURRENT_SOURCE_DIR}/../svc"
)
target_link_libraries(test_moss_emotion_rules PRIVATE lvgl Threads::Threads m)
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(test_moss_emotion_rules PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
# Offline C unit tests & CTest registration (P2 Task A)
enable_testing()
add_test(NAME orb_media COMMAND test_orb_media WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")

add_executable(test_svc_live
    tests/test_svc_live.c
    tests/mock_orb_net.c
    ../svc/svc_live.c
)
target_include_directories(test_svc_live PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/tests"
    "${CMAKE_CURRENT_SOURCE_DIR}/../svc"
    "${CMAKE_CURRENT_SOURCE_DIR}/../ui"
    ${CJSON_INCLUDE_DIRS}
)
target_link_directories(test_svc_live PRIVATE ${CJSON_LIBRARY_DIRS})
target_link_libraries(test_svc_live PRIVATE ${CJSON_LIBRARIES} Threads::Threads m)
target_compile_definitions(test_svc_live PRIVATE ORB_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}/..")
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(test_svc_live PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
add_test(NAME svc_live COMMAND test_svc_live WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")

add_executable(test_svc_asr_rt
    tests/test_svc_asr_rt.c
    tests/mock_orb_net.c
    ../svc/svc_asr_rt.c
    ../svc/svc_base64.c
)
target_include_directories(test_svc_asr_rt PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/tests"
    "${CMAKE_CURRENT_SOURCE_DIR}/../svc"
    "${CMAKE_CURRENT_SOURCE_DIR}/../ui"
    ${CJSON_INCLUDE_DIRS}
)
target_link_directories(test_svc_asr_rt PRIVATE ${CJSON_LIBRARY_DIRS})
target_link_libraries(test_svc_asr_rt PRIVATE ${CJSON_LIBRARIES} m)
target_compile_definitions(test_svc_asr_rt PRIVATE ORB_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}/..")
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(test_svc_asr_rt PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
add_test(NAME svc_asr_rt COMMAND test_svc_asr_rt WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")

# Register Task D emotion-rule tests with CTest (must follow enable_testing)
add_test(NAME moss_emotion_rules COMMAND test_moss_emotion_rules WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")
# Firmware version string from `git describe` (matches ESP-IDF esp_app_desc_t.version)
find_package(Git QUIET)
set(ORB_GIT_VERSION "dev-sim")
if(Git_FOUND)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" describe --tags --always --dirty
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/.."
        OUTPUT_VARIABLE _orb_git_desc
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    if(_orb_git_desc)
        set(ORB_GIT_VERSION "${_orb_git_desc}")
    endif()
endif()
target_compile_definitions(orb_sim PRIVATE ORB_APP_VERSION="${ORB_GIT_VERSION}")

# Unit & loopback integration tests for OTA, Setup (/setup, /api/setup/*, /api/ota*), and Notes Retention
add_executable(test_orb_ota_setup
    tests/test_orb_ota_setup.c
    src/sim_ota.c
    src/sim_web.c
    src/sim_net.c
    src/sim_platform.c
    src/sim_audio.c
    src/sim_fs.c
    src/sim_fonts.c
)
target_compile_definitions(test_orb_ota_setup PRIVATE ORB_APP_VERSION="${ORB_GIT_VERSION}")
target_include_directories(test_orb_ota_setup PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/../ui"
    "${CMAKE_CURRENT_SOURCE_DIR}/../svc"
    ${LWS_INCLUDE_DIRS}
    ${CJSON_INCLUDE_DIRS}
    ${JPEG_INCLUDE_DIRS}
)
target_link_directories(test_orb_ota_setup PRIVATE
    ${LWS_LIBRARY_DIRS}
    ${CJSON_LIBRARY_DIRS}
)
target_link_libraries(test_orb_ota_setup PRIVATE
    orb_ui
    orb_svc
    lvgl
    SDL2::SDL2
    PNG::PNG
    CURL::libcurl
    JPEG::JPEG
    ${LWS_LIBRARIES}
    ${CJSON_LIBRARIES}
    Threads::Threads
    m
)
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(test_orb_ota_setup PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

# Register Settings/OTA onboarding tests with CTest
add_test(NAME orb_ota_setup COMMAND test_orb_ota_setup WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")

# Task F (MOSS full-duplex): macOS VoiceProcessingIO AEC backend
target_sources(orb_sim PRIVATE src/sim_audio_vpio.c)
target_sources(svc_smoke PRIVATE src/sim_audio_vpio.c)
target_sources(test_orb_ota_setup PRIVATE src/sim_audio_vpio.c)
if(APPLE)
    target_link_libraries(orb_sim PRIVATE "-framework AudioToolbox" "-framework CoreAudio" "-framework CoreFoundation")
    target_link_libraries(svc_smoke PRIVATE "-framework AudioToolbox" "-framework CoreAudio" "-framework CoreFoundation")
    target_link_libraries(test_orb_ota_setup PRIVATE "-framework AudioToolbox" "-framework CoreAudio" "-framework CoreFoundation")
endif()

# Task F (MOSS full-duplex): server-only-stop state machine unit test
add_executable(test_moss_duplex
    tests/test_moss_duplex.c
    ../ui/apps/moss/orb_moss_emotion_rules.c
    ../ui/apps/moss/orb_moss_live.c
)
target_compile_definitions(test_moss_duplex PRIVATE ORB_MOSS_LIVE_TESTING)
target_include_directories(test_moss_duplex PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests"
    "${CMAKE_CURRENT_SOURCE_DIR}/../ui"
    "${CMAKE_CURRENT_SOURCE_DIR}/../svc"
)
target_link_libraries(test_moss_duplex PRIVATE lvgl Threads::Threads m)
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(test_moss_duplex PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
add_test(NAME moss_duplex COMMAND test_moss_duplex WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")

# Task R3 (Power & Wake): sleep/wake race, forced wake brightness, touch wake & PWR gesture tests
add_executable(test_orb_power
    tests/test_orb_power.c
    ../ui/orb_power.c
    ../ui/orb_theme.c
)
target_include_directories(test_orb_power PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests"
    "${CMAKE_CURRENT_SOURCE_DIR}/../ui"
)
target_link_libraries(test_orb_power PRIVATE lvgl m)
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(test_orb_power PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
add_test(NAME orb_power COMMAND test_orb_power WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")

# Isolate all CTest suites from host ~/.config/orb-badge/secrets.env and MOSS_API_KEY
set(_orb_ctest_empty_home "${CMAKE_BINARY_DIR}/ctest_empty_home")
file(MAKE_DIRECTORY "${_orb_ctest_empty_home}")
set_tests_properties(
    orb_media
    svc_live
    svc_asr_rt
    moss_emotion_rules
    orb_ota_setup
    moss_duplex
    orb_power
    PROPERTIES ENVIRONMENT
        "ORB_DISABLE_HOST_SECRETS=1;HOME=${_orb_ctest_empty_home};ORB_SECRETS_PATH=${_orb_ctest_empty_home}/nonexistent_secrets.env;MOSS_API_KEY="
)

# R2: link display-layer subtitle emoji filter into MOSS emotion/subtitle unit test
target_sources(test_moss_emotion_rules PRIVATE ../ui/apps/moss/orb_moss_subtitle.c)

# R9: link pthreads into test_svc_asr_rt for mutex-protected ASR state & firmware WS host tests
target_link_libraries(test_svc_asr_rt PRIVATE Threads::Threads)

# R9: Meeting Live uplink backpressure, overflow drop/summary gap & session.stop retry tests
add_executable(test_meeting_live
    tests/test_meeting_live.c
    tests/mock_orb_net.c
    ../ui/apps/meeting/orb_meeting_live.c
    ../svc/svc_asr_rt.c
    ../svc/svc_base64.c
)
target_compile_definitions(test_meeting_live PRIVATE ORB_MEETING_LIVE_TESTING)
target_include_directories(test_meeting_live PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests"
    "${CMAKE_CURRENT_SOURCE_DIR}/../ui"
    "${CMAKE_CURRENT_SOURCE_DIR}/../svc"
    ${CJSON_INCLUDE_DIRS}
)
target_link_directories(test_meeting_live PRIVATE ${CJSON_LIBRARY_DIRS})
target_link_libraries(test_meeting_live PRIVATE lvgl ${CJSON_LIBRARIES} Threads::Threads m)
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(test_meeting_live PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
add_test(NAME meeting_live COMMAND test_meeting_live WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")

# R9: Simulator sim_net.c WS send return-0/short-write & incomplete-close loopback test
add_executable(test_sim_net_ws
    tests/test_meeting_live.c
    src/sim_net.c
)
target_compile_definitions(test_sim_net_ws PRIVATE ORB_TEST_SIM_NET_WS ORB_SIM_WS_TEST_HOOKS)
target_include_directories(test_sim_net_ws PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests"
    "${CMAKE_CURRENT_SOURCE_DIR}/../ui"
    ${LWS_INCLUDE_DIRS}
    ${JPEG_INCLUDE_DIRS}
)
target_link_directories(test_sim_net_ws PRIVATE ${LWS_LIBRARY_DIRS})
target_link_libraries(test_sim_net_ws PRIVATE
    PNG::PNG
    CURL::libcurl
    JPEG::JPEG
    ${LWS_LIBRARIES}
    Threads::Threads
    m
)
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(test_sim_net_ws PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
add_test(NAME sim_net_ws COMMAND test_sim_net_ws WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")

set_tests_properties(
    meeting_live
    sim_net_ws
    PROPERTIES ENVIRONMENT
        "ORB_DISABLE_HOST_SECRETS=1;HOME=${_orb_ctest_empty_home};ORB_SECRETS_PATH=${_orb_ctest_empty_home}/nonexistent_secrets.env;MOSS_API_KEY="
)

# P3: MOSS subtitle speech-alignment unit tests (replays live_probe.jsonl + edge cases)
add_executable(test_moss_align
    tests/test_moss_align.c
    ../ui/apps/moss/orb_moss_align.c
)
target_include_directories(test_moss_align PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/tests"
    "${CMAKE_CURRENT_SOURCE_DIR}/../ui"
    ${CJSON_INCLUDE_DIRS}
)
target_link_directories(test_moss_align PRIVATE ${CJSON_LIBRARY_DIRS})
target_link_libraries(test_moss_align PRIVATE ${CJSON_LIBRARIES} m)
target_compile_definitions(test_moss_align PRIVATE ORB_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}/..")
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(test_moss_align PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
add_test(NAME moss_align COMMAND test_moss_align WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")
set_tests_properties(
    moss_align
    PROPERTIES ENVIRONMENT
        "ORB_DISABLE_HOST_SECRETS=1;HOME=${_orb_ctest_empty_home};ORB_SECRETS_PATH=${_orb_ctest_empty_home}/nonexistent_secrets.env;MOSS_API_KEY="
)

# P3: link align & subtitle helpers into existing MOSS Live unit tests (which compile orb_moss_live.c)
target_sources(test_moss_emotion_rules PRIVATE ../ui/apps/moss/orb_moss_align.c)
target_sources(test_moss_duplex PRIVATE
    ../ui/apps/moss/orb_moss_align.c
    ../ui/apps/moss/orb_moss_subtitle.c
)

# P3 review fixes: link subtitle sanitizer into test_moss_align for B4 UTF-8 boundary tests
target_sources(test_moss_align PRIVATE ../ui/apps/moss/orb_moss_subtitle.c)

# P3 review fixes: real LVGL UI + Ticker + Align regression tests (B1-UI, B3, B4, scroll/fade)
add_executable(test_moss_subtitle_ui
    tests/test_moss_subtitle_ui.c
    ../ui/apps/orb_app_moss.c
    ../ui/apps/moss/orb_moss_ticker.c
    ../ui/apps/moss/orb_moss_subtitle.c
    ../ui/apps/moss/orb_moss_align.c
    ../ui/fonts/orb_fonts.c
    ../ui/orb_theme.c
)
target_include_directories(test_moss_subtitle_ui PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/tests"
    "${CMAKE_CURRENT_SOURCE_DIR}/../ui"
)
target_link_libraries(test_moss_subtitle_ui PRIVATE lvgl m)
target_compile_definitions(test_moss_subtitle_ui PRIVATE ORB_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}/..")
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(test_moss_subtitle_ui PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
add_test(NAME moss_subtitle_ui COMMAND test_moss_subtitle_ui WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")
set_tests_properties(
    moss_subtitle_ui
    PROPERTIES ENVIRONMENT
        "ORB_DISABLE_HOST_SECRETS=1;HOME=${_orb_ctest_empty_home};ORB_SECRETS_PATH=${_orb_ctest_empty_home}/nonexistent_secrets.env;MOSS_API_KEY="
)

# P4: Calibrated IMU filter unit tests (6 poses, hysteresis/duration face-down, dual-path shake)
add_executable(test_imu_filter
    tests/test_imu_filter.c
    ../ui/orb_imu_filter.c
)
target_include_directories(test_imu_filter PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../ui"
)
target_link_libraries(test_imu_filter PRIVATE lvgl m)
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(test_imu_filter PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
add_test(NAME imu_filter COMMAND test_imu_filter WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")
set_tests_properties(
    imu_filter
    PROPERTIES ENVIRONMENT
        "ORB_DISABLE_HOST_SECRETS=1;HOME=${_orb_ctest_empty_home};ORB_SECRETS_PATH=${_orb_ctest_empty_home}/nonexistent_secrets.env;MOSS_API_KEY="
)

# P4: Persistent volume settings unit tests
add_executable(test_volume
    tests/test_volume.c
    ../ui/orb_volume.c
)
target_include_directories(test_volume PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../ui"
)
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(test_volume PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
add_test(NAME volume COMMAND test_volume WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")
set_tests_properties(
    volume
    PROPERTIES ENVIRONMENT
        "ORB_DISABLE_HOST_SECRETS=1;HOME=${_orb_ctest_empty_home};ORB_SECRETS_PATH=${_orb_ctest_empty_home}/nonexistent_secrets.env;MOSS_API_KEY="
)

# P4: 1.75C full-duplex barge-in DSP & Hammerstein desk digital-twin verification (G1-G6)
add_executable(test_bargein_dsp
    tests/test_bargein_dsp.c
    ../ui/orb_res.c
    ../ui/orb_volume.c
)
target_include_directories(test_bargein_dsp PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../ui"
)
target_link_libraries(test_bargein_dsp PRIVATE m)
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(test_bargein_dsp PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
add_test(NAME bargein_dsp COMMAND test_bargein_dsp WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")
set_tests_properties(
    bargein_dsp
    PROPERTIES ENVIRONMENT
        "ORB_DISABLE_HOST_SECRETS=1;HOME=${_orb_ctest_empty_home};ORB_SECRETS_PATH=${_orb_ctest_empty_home}/nonexistent_secrets.env;MOSS_API_KEY="
)

# P4: 22-band frequency-domain Wiener RES regression & exact echo/speech decomposition (G3)
add_executable(test_res
    tests/test_res.c
    ../ui/orb_res.c
    ../ui/orb_volume.c
)
target_include_directories(test_res PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../ui"
)
target_link_libraries(test_res PRIVATE m)
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(test_res PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
add_test(NAME res COMMAND test_res WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")
set_tests_properties(
    res
    PROPERTIES ENVIRONMENT
        "ORB_DISABLE_HOST_SECRETS=1;HOME=${_orb_ctest_empty_home};ORB_SECRETS_PATH=${_orb_ctest_empty_home}/nonexistent_secrets.env;MOSS_API_KEY="
)

# P4: One-step flat IMU calibration & KV persistence unit tests
add_executable(test_imu_cal
    tests/test_imu_cal.c
    ../ui/orb_imu_cal.c
    ../ui/orb_imu_filter.c
)
target_include_directories(test_imu_cal PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../ui"
)
target_link_libraries(test_imu_cal PRIVATE lvgl m)
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(test_imu_cal PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
add_test(NAME imu_cal COMMAND test_imu_cal WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")
set_tests_properties(
    imu_cal
    PROPERTIES ENVIRONMENT
        "ORB_DISABLE_HOST_SECRETS=1;HOME=${_orb_ctest_empty_home};ORB_SECRETS_PATH=${_orb_ctest_empty_home}/nonexistent_secrets.env;MOSS_API_KEY="
)

# P4: Electronic Frame lifecycle, corrupt-media resilience, ORBM compat & leak regression tests
add_executable(test_frame_lifecycle
    tests/test_frame_lifecycle.c
    ../ui/apps/orb_app_frame.c
    ../ui/apps/frame/orb_frame_player.c
    ../ui/apps/frame/orb_frame_ribbon.c
    ../ui/apps/frame/orb_frame_jpeg.c
    ../ui/apps/frame/orb_frame_fake.c
    ../ui/media/orb_media.c
    ../ui/orb_power.c
    ../ui/orb_theme.c
    ../ui/orb_orb_art.c
    ../ui/fonts/orb_fonts.c
    src/sim_fs.c
)
target_include_directories(test_frame_lifecycle PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests"
    "${CMAKE_CURRENT_SOURCE_DIR}/../ui"
)
target_link_libraries(test_frame_lifecycle PRIVATE lvgl m)
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(test_frame_lifecycle PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
add_test(NAME frame_lifecycle COMMAND test_frame_lifecycle WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")
set_tests_properties(
    frame_lifecycle
    PROPERTIES ENVIRONMENT
        "ORB_DISABLE_HOST_SECRETS=1;HOME=${_orb_ctest_empty_home};ORB_SECRETS_PATH=${_orb_ctest_empty_home}/nonexistent_secrets.env;MOSS_API_KEY="
)

# P4: Pure sparse ribbon dual-phase flow-map advection, dirty-rect coverage & OOM budget tests
add_executable(test_frame_ribbon
    tests/test_frame_ribbon.c
    ../ui/apps/frame/orb_frame_ribbon.c
    ../ui/apps/frame/orb_frame_player.c
    ../ui/apps/frame/orb_frame_jpeg.c
    ../ui/media/orb_media.c
    ../ui/orb_orb_art.c
    src/sim_fs.c
)
target_include_directories(test_frame_ribbon PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests"
    "${CMAKE_CURRENT_SOURCE_DIR}/../ui"
)
target_link_libraries(test_frame_ribbon PRIVATE lvgl m)
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(test_frame_ribbon PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
add_test(NAME frame_ribbon COMMAND test_frame_ribbon WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")
set_tests_properties(
    frame_ribbon
    PROPERTIES ENVIRONMENT
        "ORB_DISABLE_HOST_SECRETS=1;HOME=${_orb_ctest_empty_home};ORB_SECRETS_PATH=${_orb_ctest_empty_home}/nonexistent_secrets.env;MOSS_API_KEY="
)

# P4: Electronic Frame HTTP transport, ImageGen, ASR file, error mapping & JPEG decoder tests
add_executable(test_frame_imagegen
    tests/test_frame_imagegen.c
    ../firmware/components/orb_net/orb_net_http.c
    ../svc/svc_imagegen.c
    ../svc/svc_asr_file.c
    ../svc/svc_base64.c
    ../ui/apps/frame/orb_frame_live.c
    ../ui/apps/frame/orb_frame_jpeg.c
)
target_compile_definitions(test_frame_imagegen PRIVATE ORB_NET_HTTP_HOST_TEST)
target_include_directories(test_frame_imagegen PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests"
    "${CMAKE_CURRENT_SOURCE_DIR}/../firmware/components/orb_net"
    "${CMAKE_CURRENT_SOURCE_DIR}/../svc"
    "${CMAKE_CURRENT_SOURCE_DIR}/../ui"
    ${CJSON_INCLUDE_DIRS}
)
target_link_directories(test_frame_imagegen PRIVATE ${CJSON_LIBRARY_DIRS})
target_link_libraries(test_frame_imagegen PRIVATE lvgl ${CJSON_LIBRARIES} Threads::Threads m)
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(test_frame_imagegen PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
add_test(NAME frame_imagegen COMMAND test_frame_imagegen WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")
set_tests_properties(
    frame_imagegen
    PROPERTIES ENVIRONMENT
        "ORB_DISABLE_HOST_SECRETS=1;HOME=${_orb_ctest_empty_home};ORB_SECRETS_PATH=${_orb_ctest_empty_home}/nonexistent_secrets.env;MOSS_API_KEY="
)

# P4: Circular 360-deg Nokia monochrome pixel Snake engine, dirty-rect diff & app lifecycle tests
add_executable(test_snake_engine
    tests/test_snake_engine.c
    ../ui/apps/orb_app_snake.c
    ../ui/apps/snake/snake_engine.c
    ../ui/orb_power.c
    ../ui/orb_theme.c
    ../ui/fonts/orb_fonts.c
)
target_include_directories(test_snake_engine PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests"
    "${CMAKE_CURRENT_SOURCE_DIR}/../ui"
)
target_link_libraries(test_snake_engine PRIVATE lvgl m)
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(test_snake_engine PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
add_test(NAME snake_engine COMMAND test_snake_engine WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")
set_tests_properties(
    snake_engine
    PROPERTIES ENVIRONMENT
        "ORB_DISABLE_HOST_SECRETS=1;HOME=${_orb_ctest_empty_home};ORB_SECRETS_PATH=${_orb_ctest_empty_home}/nonexistent_secrets.env;MOSS_API_KEY="
)

# P4: Meeting Notes UI lifecycle, power-hold release, error/KV preservation & svc_llm SSE bounds tests
add_executable(test_meeting_ui
    tests/test_meeting_ui.c
    ../ui/apps/orb_app_meeting.c
    ../ui/apps/meeting/orb_meeting_fake.c
    ../svc/svc_llm.c
    ../ui/orb_power.c
    ../ui/orb_theme.c
    ../ui/fonts/orb_fonts.c
)
target_include_directories(test_meeting_ui PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests"
    "${CMAKE_CURRENT_SOURCE_DIR}/../ui"
    "${CMAKE_CURRENT_SOURCE_DIR}/../svc"
    ${CJSON_INCLUDE_DIRS}
)
target_link_directories(test_meeting_ui PRIVATE ${CJSON_LIBRARY_DIRS})
target_link_libraries(test_meeting_ui PRIVATE lvgl ${CJSON_LIBRARIES} m)
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(test_meeting_ui PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
add_test(NAME meeting_ui COMMAND test_meeting_ui WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")
set_tests_properties(
    meeting_ui
    PROPERTIES ENVIRONMENT
        "ORB_DISABLE_HOST_SECRETS=1;HOME=${_orb_ctest_empty_home};ORB_SECRETS_PATH=${_orb_ctest_empty_home}/nonexistent_secrets.env;MOSS_API_KEY="
)
