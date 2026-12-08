cmake_minimum_required(VERSION 3.16)
project(ctdozlite_media_helper LANGUAGES CXX)

if(APPLE)
    enable_language(OBJCXX)
    set(CMAKE_OBJCXX_STANDARD 17)
    set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
    set(CMAKE_OBJCXX_EXTENSIONS OFF)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(COMMON_SOURCES
    src/main.cpp
    src/pixel_ops.cpp
)

if(WIN32)
    add_executable(ctdozlite-media-helper
        ${COMMON_SOURCES}
        src/backend_windows.cpp
    )
    target_link_libraries(ctdozlite-media-helper PRIVATE
        mf
        mfplat
        mfreadwrite
        mfuuid
        ole32
    )
elseif(APPLE)
    add_executable(ctdozlite-media-helper
        ${COMMON_SOURCES}
        src/backend_macos.mm
    )
    target_link_libraries(ctdozlite-media-helper PRIVATE
        "-framework AVFoundation"
        "-framework CoreMedia"
        "-framework CoreVideo"
        "-framework VideoToolbox"
        "-framework Foundation"
    )
else()
    add_executable(ctdozlite-media-helper
        ${COMMON_SOURCES}
        src/capture_linux.cpp
        src/codec_linux.cpp
    )
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(PIPEWIRE QUIET libpipewire-0.3)
        if(PIPEWIRE_FOUND)
            target_compile_definitions(ctdozlite-media-helper PRIVATE HAVE_PIPEWIRE=1)
            target_include_directories(ctdozlite-media-helper PRIVATE ${PIPEWIRE_INCLUDE_DIRS})
            target_link_libraries(ctdozlite-media-helper PRIVATE ${PIPEWIRE_LIBRARIES})
        endif()
    endif()
    target_link_libraries(ctdozlite-media-helper PRIVATE
        v4l2
        v4lconvert
        dl
        pthread
    )
endif()

target_include_directories(ctdozlite-media-helper PRIVATE src)
if(MSVC)
    target_compile_options(ctdozlite-media-helper PRIVATE /W4)
else()
    target_compile_options(ctdozlite-media-helper PRIVATE -Wall -Wextra -Wpedantic)
endif()

enable_testing()
add_executable(test_core
    tests/test_core.cpp
    src/pixel_ops.cpp
)
target_include_directories(test_core PRIVATE src)
if(MSVC)
    target_compile_options(test_core PRIVATE /W4)
else()
    target_compile_options(test_core PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME test_core COMMAND test_core)
