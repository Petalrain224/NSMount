# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.18)
project(nsmount LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(ANDROID)
    add_executable(nsmount-daemon
        src/main.cpp
        src/daemon_server.cpp
        src/mount_engine.cpp
        src/namespace_manager.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/../shared/nsmount_config.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/../shared/nsmount_ipc.cpp
    )
    target_include_directories(nsmount-daemon PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/../shared
    )
    target_compile_definitions(nsmount-daemon PRIVATE _GNU_SOURCE)
    target_link_libraries(nsmount-daemon PRIVATE log)
else()
    option(NSMOUNT_BUILD_TESTS "Build host-side parser tests" ON)
    if(NSMOUNT_BUILD_TESTS)
        enable_testing()
        add_executable(nsmount_config_test
            tests/config_test.cpp
            ${CMAKE_CURRENT_SOURCE_DIR}/../shared/nsmount_config.cpp
            ${CMAKE_CURRENT_SOURCE_DIR}/../shared/nsmount_ipc.cpp
        )
        target_include_directories(nsmount_config_test PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../shared
        )
        target_compile_definitions(nsmount_config_test PRIVATE _GNU_SOURCE)
        add_test(NAME nsmount_config_test COMMAND nsmount_config_test)
    endif()
endif()
