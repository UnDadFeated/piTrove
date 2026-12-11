cmake_minimum_required(VERSION 3.16)
project(piTrove VERSION 18.4.15 LANGUAGES CXX)
add_compile_definitions(VERSION="${PROJECT_VERSION}")

option(ENABLE_ASAN "Enable AddressSanitizer for memory safety testing" OFF)
if(ENABLE_ASAN)
    message(STATUS "AddressSanitizer (ASan) enabled")
    add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address)
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# ARM64 optimization
if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
    # -mtune (cortex-a72) removed: it is a Pi 4 core and was applied to every aarch64
    # build, so Pi 5 (cortex-a76) binaries were tuned for the wrong CPU. -march is
    # unchanged, so the instruction set is identical.
    set(CMAKE_CXX_FLAGS_RELEASE "-O2 -DNDEBUG -march=armv8-a+crc+simd -fno-omit-frame-pointer -pipe")
    # LTO removed in v15.6.9 to prevent FFmpeg SIMD miscompilation
endif()

# ============================================================
# Dependencies
# ============================================================

find_package(PkgConfig REQUIRED)

# SDL3 + image + ttf
pkg_check_modules(SDL3 REQUIRED sdl3)
pkg_check_modules(SDL3_IMAGE REQUIRED sdl3-image)
pkg_check_modules(SDL3_TTF REQUIRED sdl3-ttf)

# DRM/GLES/EGL/GBM (system libraries on Pi)
find_library(DRM_LIBRARY NAMES drm REQUIRED)
find_library(GBM_LIBRARY NAMES gbm REQUIRED)
find_library(EGL_LIBRARY NAMES EGL REQUIRED)
find_library(GLES2_LIBRARY NAMES GLESv2 REQUIRED)

# SQLite3
pkg_check_modules(SQLITE3 REQUIRED sqlite3)
pkg_check_modules(CURL REQUIRED libcurl)

# EXIF
find_library(EXIF_LIBRARY NAMES exif REQUIRED)

# FFmpeg (for in-process video decoding)
pkg_check_modules(AVCODEC REQUIRED libavcodec)
pkg_check_modules(AVFORMAT REQUIRED libavformat)
pkg_check_modules(SWSCALE REQUIRED libswscale)
pkg_check_modules(AVUTIL REQUIRED libavutil)
# SWResample
pkg_check_modules(SWRESAMPLE REQUIRED libswresample)

# ============================================================
# Source files
# ============================================================

set(PISTROVE_SOURCES
    main.cpp
    auth.cpp
    file_ops.cpp
    http_protocol.cpp
    http_transfer.cpp
    health.cpp
    safe_mode.cpp
    display_power.cpp
    thermal.cpp
    config.cpp
    config_editor.cpp
    tui.cpp
    scanner.cpp
    cache.cpp
    renderer.cpp
    image_loader.cpp
    font_render.cpp
    transition.cpp
    overlay.cpp
    preload.cpp
    blur.cpp
    util.cpp
    http_server.cpp
    mqtt.cpp
    google_photos.cpp
    error_db.cpp
    organizer.cpp
    preprocess.cpp
    news_ticker.cpp
    calendar.cpp
    stock_streamer.cpp
    chores.cpp
    chores_http.cpp
    chores_panel.cpp
)

# Video decoder (FFmpeg)
list(APPEND PISTROVE_SOURCES video_decoder.cpp nv12_converter.cpp)

# ============================================================
# Executable
# ============================================================

add_executable(piTrove ${PISTROVE_SOURCES})

target_include_directories(piTrove PRIVATE
    ${SDL3_INCLUDE_DIRS}
    ${SDL3_IMAGE_INCLUDE_DIRS}
    ${SDL3_TTF_INCLUDE_DIRS}
    ${SQLITE3_INCLUDE_DIRS}
    ${AVCODEC_INCLUDE_DIRS}
    ${AVFORMAT_INCLUDE_DIRS}
    ${SWSCALE_INCLUDE_DIRS}
    ${AVUTIL_INCLUDE_DIRS}
    ${SWRESAMPLE_INCLUDE_DIRS}
    ${CURL_INCLUDE_DIRS}
    /usr/include/libdrm
)

target_compile_options(piTrove PRIVATE -fstack-protector-strong -Wformat=2 -Werror=format-security)
target_compile_definitions(piTrove PRIVATE $<$<CONFIG:Release>:_FORTIFY_SOURCE=3>)
target_link_options(piTrove PRIVATE -Wl,-z,relro,-z,now)

target_link_libraries(piTrove PRIVATE
    sodium
    ${SDL3_LIBRARIES}
    ${SDL3_IMAGE_LIBRARIES}
    ${SDL3_TTF_LIBRARIES}
    ${AVCODEC_LIBRARIES}
    ${AVFORMAT_LIBRARIES}
    ${SWSCALE_LIBRARIES}
    ${AVUTIL_LIBRARIES}
    ${SWRESAMPLE_LIBRARIES}
    ${DRM_LIBRARY}
    ${GBM_LIBRARY}
    ${EGL_LIBRARY}
    ${GLES2_LIBRARY}
    ${SQLITE3_LIBRARIES}
    ${CURL_LIBRARIES}
    ${EXIF_LIBRARY}
    png16
    jpeg
    webp
    tiff
    heif
    lcms2
    ical
    mosquitto
    z
    dl
    pthread
    atomic
)

# Compiler flags
target_compile_options(piTrove PRIVATE -Wall -Wextra -Wno-unused-parameter)

# Output binary in parent of src/ (repo root)
set_target_properties(piTrove PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/..")

# ============================================================
# Install
# ============================================================

install(TARGETS piTrove DESTINATION ..)

option(BUILD_TESTING "Build isolated regression tests" OFF)
if(BUILD_TESTING)
    enable_testing()
    # Compile identical dependencies once. Each test still links its own mocks and wrap flags.
    add_library(regression_common OBJECT
        config.cpp auth.cpp util.cpp http_transfer.cpp error_db.cpp file_ops.cpp)
    target_include_directories(regression_common PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${SDL3_INCLUDE_DIRS} ${CURL_INCLUDE_DIRS} ${SQLITE3_INCLUDE_DIRS})
    target_compile_options(regression_common PRIVATE -Wall -Wextra -ffunction-sections -fdata-sections)

    add_executable(audit_regression tests/regression.cpp tests/support.cpp font_render.cpp scanner.cpp cache.cpp mqtt.cpp error_db.cpp)
    target_include_directories(audit_regression PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${SDL3_INCLUDE_DIRS} ${SDL3_TTF_INCLUDE_DIRS} ${SQLITE3_INCLUDE_DIRS})
    target_compile_options(audit_regression PRIVATE -Wall -Wextra -ffunction-sections -fdata-sections)
    target_link_options(audit_regression PRIVATE -Wl,--gc-sections -Wl,--wrap=stat -Wl,--wrap=TTF_RenderText_Blended)
    target_link_libraries(audit_regression PRIVATE ${SDL3_LIBRARIES} ${SDL3_TTF_LIBRARIES} ${SQLITE3_LIBRARIES} mosquitto pthread atomic)
    add_executable(nv12_regression tests/nv12.cpp nv12_converter.cpp)
    target_include_directories(nv12_regression PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${SDL3_INCLUDE_DIRS} ${AVUTIL_INCLUDE_DIRS} ${AVCODEC_INCLUDE_DIRS} ${SWSCALE_INCLUDE_DIRS})
    target_compile_options(nv12_regression PRIVATE -Wall -Wextra)
    target_link_libraries(nv12_regression PRIVATE ${AVUTIL_LIBRARIES} ${SWSCALE_LIBRARIES})
    add_executable(deep_regression tests/deep.cpp tests/deep_support.cpp organizer.cpp http_protocol.cpp news_ticker.cpp calendar.cpp stock_streamer.cpp google_photos.cpp $<TARGET_OBJECTS:regression_common>)
    target_include_directories(deep_regression PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${SDL3_INCLUDE_DIRS} ${SQLITE3_INCLUDE_DIRS} ${CURL_INCLUDE_DIRS})
    target_compile_options(deep_regression PRIVATE -Wall -Wextra -ffunction-sections -fdata-sections)
    target_link_options(deep_regression PRIVATE -Wl,--gc-sections -Wl,--wrap=curl_easy_perform -Wl,--wrap=curl_multi_perform)
    target_link_libraries(deep_regression PRIVATE ${SQLITE3_LIBRARIES} ${CURL_LIBRARIES} ical sodium pthread atomic)
    add_executable(chores_regression tests/chores.cpp chores.cpp chores_http.cpp http_protocol.cpp)
    target_include_directories(chores_regression PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${SDL3_INCLUDE_DIRS} ${SQLITE3_INCLUDE_DIRS})
    target_compile_options(chores_regression PRIVATE -Wall -Wextra)
    target_link_libraries(chores_regression PRIVATE ${SQLITE3_LIBRARIES} pthread)
    add_test(NAME chores_regression COMMAND chores_regression)
    add_executable(chores_web_fixture tests/chores_web_fixture.cpp chores.cpp chores_http.cpp http_protocol.cpp)
    target_include_directories(chores_web_fixture PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_options(chores_web_fixture PRIVATE -Wall -Wextra)
    target_link_libraries(chores_web_fixture PRIVATE ${SQLITE3_LIBRARIES} pthread)
    add_executable(logger_shutdown_regression tests/logger_shutdown.cpp tests/deep_support.cpp $<TARGET_OBJECTS:regression_common>)
    target_include_directories(logger_shutdown_regression PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${SDL3_INCLUDE_DIRS} ${CURL_INCLUDE_DIRS})
    target_compile_options(logger_shutdown_regression PRIVATE -Wall -Wextra -ffunction-sections -fdata-sections)
    target_link_options(logger_shutdown_regression PRIVATE -Wl,--gc-sections)
    target_link_libraries(logger_shutdown_regression PRIVATE ${SDL3_LIBRARIES} ${CURL_LIBRARIES} sodium pthread atomic)
    add_test(NAME logger_shutdown_regression COMMAND logger_shutdown_regression)
    set_tests_properties(logger_shutdown_regression PROPERTIES TIMEOUT 15)
    add_executable(config_editor_regression tests/config_editor.cpp config_editor.cpp tests/deep_support.cpp http_protocol.cpp $<TARGET_OBJECTS:regression_common>)
    target_include_directories(config_editor_regression PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${SDL3_INCLUDE_DIRS} ${CURL_INCLUDE_DIRS})
    target_compile_options(config_editor_regression PRIVATE -Wall -Wextra -ffunction-sections -fdata-sections)
    target_link_options(config_editor_regression PRIVATE -Wl,--gc-sections)
    target_link_libraries(config_editor_regression PRIVATE ${SDL3_LIBRARIES} ${CURL_LIBRARIES} sodium pthread atomic)
    add_test(NAME config_editor_regression COMMAND config_editor_regression)
    set_tests_properties(config_editor_regression PROPERTIES TIMEOUT 30)
    add_executable(webui_fixture tests/webui_fixture.cpp config_editor.cpp tests/deep_support.cpp chores.cpp chores_http.cpp http_protocol.cpp $<TARGET_OBJECTS:regression_common>)
    target_include_directories(webui_fixture PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${SDL3_INCLUDE_DIRS} ${SQLITE3_INCLUDE_DIRS} ${CURL_INCLUDE_DIRS})
    target_compile_options(webui_fixture PRIVATE -Wall -Wextra -ffunction-sections -fdata-sections)
    target_link_options(webui_fixture PRIVATE -Wl,--gc-sections)
    target_link_libraries(webui_fixture PRIVATE ${SDL3_LIBRARIES} ${SQLITE3_LIBRARIES} ${CURL_LIBRARIES} sodium pthread atomic)
    add_executable(playback_regression tests/playback.cpp tests/deep_support.cpp video_decoder.cpp nv12_converter.cpp $<TARGET_OBJECTS:regression_common>)
    target_include_directories(playback_regression PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${SDL3_INCLUDE_DIRS} ${AVCODEC_INCLUDE_DIRS} ${AVFORMAT_INCLUDE_DIRS} ${AVUTIL_INCLUDE_DIRS} ${SWSCALE_INCLUDE_DIRS} ${SWRESAMPLE_INCLUDE_DIRS} ${CURL_INCLUDE_DIRS})
    target_compile_options(playback_regression PRIVATE -Wall -Wextra -ffunction-sections -fdata-sections)
    target_link_options(playback_regression PRIVATE -Wl,--gc-sections -Wl,--wrap=avformat_open_input -Wl,--wrap=avcodec_alloc_context3 -Wl,--wrap=SDL_OpenAudioDevice -Wl,--wrap=SDL_CloseAudioDevice -Wl,--wrap=SDL_CreateAudioStream -Wl,--wrap=SDL_DestroyAudioStream -Wl,--wrap=SDL_BindAudioStream -Wl,--wrap=SDL_PauseAudioStreamDevice -Wl,--wrap=SDL_ResumeAudioStreamDevice -Wl,--wrap=SDL_GetAudioStreamQueued -Wl,--wrap=SDL_PutAudioStreamData)
    target_link_libraries(playback_regression PRIVATE ${SDL3_LIBRARIES} ${AVCODEC_LIBRARIES} ${AVFORMAT_LIBRARIES} ${AVUTIL_LIBRARIES} ${SWSCALE_LIBRARIES} ${SWRESAMPLE_LIBRARIES} ${CURL_LIBRARIES} sodium pthread atomic)
    add_executable(media_security_regression tests/media_security.cpp image_loader.cpp blur.cpp $<TARGET_OBJECTS:regression_common>)
    target_include_directories(media_security_regression PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${SDL3_INCLUDE_DIRS} ${SDL3_IMAGE_INCLUDE_DIRS} ${CURL_INCLUDE_DIRS})
    target_compile_options(media_security_regression PRIVATE -Wall -Wextra -ffunction-sections -fdata-sections)
    target_link_options(media_security_regression PRIVATE -Wl,--gc-sections)
    target_link_libraries(media_security_regression PRIVATE ${SDL3_LIBRARIES} ${SDL3_IMAGE_LIBRARIES} ${CURL_LIBRARIES} ${EXIF_LIBRARY} png16 jpeg webp tiff heif lcms2 z sodium pthread atomic)
    add_test(NAME media_security_regression COMMAND media_security_regression)
    set_tests_properties(media_security_regression PROPERTIES TIMEOUT 30)
    add_test(NAME playback_regression COMMAND playback_regression)
    add_test(NAME deep_regression COMMAND deep_regression)
    add_test(NAME nv12_regression COMMAND nv12_regression)
    add_test(NAME audit_regression COMMAND audit_regression ${CMAKE_CURRENT_SOURCE_DIR}/fonts/DejaVuSansMono-Bold.ttf)
    add_test(NAME watchdog_regression COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/watchdog.sh ${CMAKE_CURRENT_SOURCE_DIR}/watchdog/pitrove-watchdog.sh)
    add_test(NAME deployment_regression COMMAND bash
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/deployment.sh
        ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/update.sh
        ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/healthcheck.sh)
    set_tests_properties(deployment_regression PROPERTIES TIMEOUT 30)
    add_test(NAME config_merge_regression
        COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/tests/config_merge.py
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/..)
    set_tests_properties(config_merge_regression PROPERTIES TIMEOUT 30)
    set_tests_properties(audit_regression watchdog_regression nv12_regression deep_regression playback_regression chores_regression PROPERTIES TIMEOUT 30)
endif()
