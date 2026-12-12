# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.18)
project(nsmount_zygisk LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(nsmount-zygisk SHARED
    src/module.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/nsmount_config.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/nsmount_ipc.cpp
)
target_include_directories(nsmount-zygisk PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared
)
target_compile_definitions(nsmount-zygisk PRIVATE _GNU_SOURCE)
target_link_libraries(nsmount-zygisk PRIVATE log)
set_target_properties(nsmount-zygisk PROPERTIES
    PREFIX ""
    OUTPUT_NAME "nsmount-zygisk"
)
