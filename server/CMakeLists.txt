cmake_minimum_required(VERSION 3.16)
project(server)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Only needed for windows development
set(LIBCAMERA_SOURCE_DIR
        "/mnt/d/git_stuff/libcamera")


# Find libcamera headers, or no tool, set found to false
find_package(PkgConfig)
if(PkgConfig_FOUND)
    pkg_check_modules(LIBCAMERA libcamera)
else()
    set(LIBCAMERA_FOUND FALSE)
endif()

if(NOT LIBCAMERA_FOUND)

    if(EXISTS "/proc/device-tree/model")
        file(READ "/proc/device-tree/model" RPI_MODEL)

        if(RPI_MODEL MATCHES "Raspberry Pi")
            message(FATAL_ERROR "This is trying to build on Raspberry Pi, but has fallen back the windows version")
        endif()
    endif()

    set(LIBCAMERA_INCLUDE_DIRS
            "${LIBCAMERA_SOURCE_DIR}/build/include"
            "${LIBCAMERA_SOURCE_DIR}/include"
            "${LIBCAMERA_SOURCE_DIR}/src"
    )

    # If you're not actually linking on Windows, this can be empty
    set(LIBCAMERA_LIBRARIES "")
endif()

# libjpeg-turbo, for the preview's JPEG encoding: libturbojpeg0-dev on Raspberry Pi OS and Debian.
if(PkgConfig_FOUND)
    pkg_check_modules(TURBOJPEG libturbojpeg)

    if(NOT TURBOJPEG_FOUND)
        message(FATAL_ERROR "libjpeg-turbo wasn't found: install it with sudo apt install libturbojpeg0-dev")
    endif()
endif()

add_executable(server
        main.cpp
        jpeg_encoder.cpp
        jpeg_encoder.h
        libcamera_backend.cpp
        libcamera_backend.h
        camera_backend.h
        rc_utils.cpp
        rc_utils.h
        constants.h
        servers.h
        pending_frames.h
        preview_server.h
        protocol.h
)


add_executable(test_capture
        capture_example.cpp
)

# Extra stuff for server

target_include_directories(server PRIVATE
        ${LIBCAMERA_INCLUDE_DIRS}
        ${TURBOJPEG_INCLUDE_DIRS}
)

target_link_directories(server PRIVATE
        ${LIBCAMERA_LIBRARY_DIRS}
        ${TURBOJPEG_LIBRARY_DIRS}
)

target_link_libraries(server PRIVATE
        ${LIBCAMERA_LIBRARIES}
        ${TURBOJPEG_LIBRARIES}
)

target_compile_options(server PRIVATE
        ${LIBCAMERA_CFLAGS_OTHER}
)


# Extra stuff for test_capture

target_include_directories(test_capture PRIVATE
        ${LIBCAMERA_INCLUDE_DIRS}
)

target_link_directories(test_capture PRIVATE
        ${LIBCAMERA_LIBRARY_DIRS}
)

target_link_libraries(test_capture PRIVATE
        ${LIBCAMERA_LIBRARIES}
)

target_compile_options(test_capture PRIVATE
        ${LIBCAMERA_CFLAGS_OTHER}
)

# Compile check: compiles the server sources without linking, so it also works on the PC
# with the fallback libcamera headers. Only built when asked for.

add_library(server_compile_check OBJECT
        main.cpp
        libcamera_backend.cpp
        jpeg_encoder.cpp
        rc_utils.cpp
        tests/camera_cycle_check.cpp
)

set_target_properties(server_compile_check PROPERTIES EXCLUDE_FROM_ALL TRUE)

target_include_directories(server_compile_check PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${LIBCAMERA_INCLUDE_DIRS}
        ${TURBOJPEG_INCLUDE_DIRS}
)

target_compile_options(server_compile_check PRIVATE
        ${LIBCAMERA_CFLAGS_OTHER}
)


# Tests for the network code. No libcamera, so they build and run on the PC.
# Only built when asked for.

find_package(Threads REQUIRED)

add_executable(server_tests
        tests/main.cpp
        tests/test_control_server.cpp
        tests/test_frame_send_server.cpp
        tests/test_message_server.cpp
        tests/test_pending_frames.cpp
        tests/test_preview.cpp
        tests/test_preview_server.cpp
        tests/test_protocol.cpp
        tests/test_settle_check.cpp
        tests/test_tcp_server.cpp
        jpeg_encoder.cpp
        rc_utils.cpp
)

set_target_properties(server_tests PROPERTIES EXCLUDE_FROM_ALL TRUE)

target_include_directories(server_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${TURBOJPEG_INCLUDE_DIRS}
)

target_link_directories(server_tests PRIVATE
        ${TURBOJPEG_LIBRARY_DIRS}
)

target_link_libraries(server_tests PRIVATE
        Threads::Threads
        ${TURBOJPEG_LIBRARIES}
)


# The whole server with a simulated camera instead of libcamera, so it builds and runs on the PC.
# Only built when asked for.

add_executable(server_sim
        main.cpp
        sim_backend.cpp
        jpeg_encoder.cpp
        rc_utils.cpp
)

set_target_properties(server_sim PROPERTIES EXCLUDE_FROM_ALL TRUE)

target_compile_definitions(server_sim PRIVATE REMOTE_CAMERA_SIM)

target_include_directories(server_sim PRIVATE
        ${TURBOJPEG_INCLUDE_DIRS}
)

target_link_directories(server_sim PRIVATE
        ${TURBOJPEG_LIBRARY_DIRS}
)

target_link_libraries(server_sim PRIVATE
        Threads::Threads
        ${TURBOJPEG_LIBRARIES}
)


# Pi check: opens and closes the real camera repeatedly (tests/camera_cycle_check.cpp). Needs libcamera
# itself, so only on the Pi. Only built when asked for.

if(LIBCAMERA_FOUND)
    add_executable(camera_cycle_check
            tests/camera_cycle_check.cpp
            libcamera_backend.cpp
    )

    set_target_properties(camera_cycle_check PROPERTIES EXCLUDE_FROM_ALL TRUE)

    target_include_directories(camera_cycle_check PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}
            ${LIBCAMERA_INCLUDE_DIRS}
    )

    target_link_directories(camera_cycle_check PRIVATE
            ${LIBCAMERA_LIBRARY_DIRS}
    )

    target_link_libraries(camera_cycle_check PRIVATE
            ${LIBCAMERA_LIBRARIES}
    )

    target_compile_options(camera_cycle_check PRIVATE
            ${LIBCAMERA_CFLAGS_OTHER}
    )
endif()


# Probe for the preview plan (tests/preview_probe.cpp): tries the preview mode on the real camera, with JPEG
# encoding by libjpeg-turbo. Only on the Pi, and only built when asked for.

if(LIBCAMERA_FOUND)
    add_executable(preview_probe
            tests/preview_probe.cpp
    )

    set_target_properties(preview_probe PROPERTIES EXCLUDE_FROM_ALL TRUE)

    target_include_directories(preview_probe PRIVATE
            ${LIBCAMERA_INCLUDE_DIRS}
            ${TURBOJPEG_INCLUDE_DIRS}
    )

    target_link_directories(preview_probe PRIVATE
            ${LIBCAMERA_LIBRARY_DIRS}
            ${TURBOJPEG_LIBRARY_DIRS}
    )

    target_link_libraries(preview_probe PRIVATE
            ${LIBCAMERA_LIBRARIES}
            ${TURBOJPEG_LIBRARIES}
            Threads::Threads
    )

    target_compile_options(preview_probe PRIVATE
            ${LIBCAMERA_CFLAGS_OTHER}
            ${TURBOJPEG_CFLAGS_OTHER}
    )
endif()
