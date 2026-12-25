cmake_minimum_required(VERSION 3.21)
project(numkit_ide_worker VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

include(FetchContent)

if(NOT TARGET numkit)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../engine/CMakeLists.txt")
        set(NUMKIT_BUILD_CLI OFF CACHE BOOL "" FORCE)
        set(NUMKIT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../engine" _deps/engine)
    else()
        FetchContent_Declare(
            numkit_engine
            GIT_REPOSITORY https://github.com/numkit/engine.git
            GIT_TAG main
        )
        FetchContent_MakeAvailable(numkit_engine)
    endif()
endif()

if(NOT TARGET numkit_graphics)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../graphics/CMakeLists.txt")
        add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../graphics" _deps/engine_graphics)
    else()
        FetchContent_Declare(
            numkit_graphics
            GIT_REPOSITORY https://github.com/numkit/graphics.git
            GIT_TAG main
        )
        FetchContent_MakeAvailable(numkit_graphics)
    endif()
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../ide/include/numkit/ide/ide_protocol.hpp")
    set(_NUMKIT_IDE_PROTOCOL_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/../ide/include")
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../../ide/include/numkit/ide/ide_protocol.hpp")
    set(_NUMKIT_IDE_PROTOCOL_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/../../../ide/include")
else()
    FetchContent_Declare(
        numkit_ide_headers
        GIT_REPOSITORY https://github.com/numkit/ide.git
        GIT_TAG main
        SOURCE_SUBDIR _header_only_no_subdir_
    )
    FetchContent_MakeAvailable(numkit_ide_headers)
    set(_NUMKIT_IDE_PROTOCOL_INCLUDE "${numkit_ide_headers_SOURCE_DIR}/include")
endif()

if(NOT TARGET keel::ipc)
    find_package(keel_ipc QUIET CONFIG)
    if(TARGET keel::keel_ipc AND NOT TARGET keel::ipc)
        add_library(keel::ipc ALIAS keel::keel_ipc)
    endif()
endif()
if(NOT TARGET keel::ipc)
    if(NOT DEFINED FETCHCONTENT_SOURCE_DIR_KEEL_IPC)
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../../keelcpp/ipc/CMakeLists.txt")
            set(FETCHCONTENT_SOURCE_DIR_KEEL_IPC "${CMAKE_CURRENT_SOURCE_DIR}/../../../keelcpp/ipc" CACHE PATH "")
        elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../keelcpp/ipc/CMakeLists.txt")
            set(FETCHCONTENT_SOURCE_DIR_KEEL_IPC "${CMAKE_CURRENT_SOURCE_DIR}/../../keelcpp/ipc" CACHE PATH "")
        endif()
    endif()
    set(KEEL_IPC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        keel_ipc
        GIT_REPOSITORY https://github.com/keelcpp/ipc.git
        GIT_TAG        ce9cdc8b7196b876b23e6cdb056ecf454462f252
    )
    FetchContent_MakeAvailable(keel_ipc)
endif()

if(NOT TARGET keel::imagefile)
    find_package(keel_imagefile QUIET CONFIG)
    if(TARGET keel::keel_imagefile AND NOT TARGET keel::imagefile)
        add_library(keel::imagefile ALIAS keel::keel_imagefile)
    endif()
endif()
if(NOT TARGET keel::imagefile)
    if(NOT DEFINED FETCHCONTENT_SOURCE_DIR_KEEL_IMAGEFILE)
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../../keelcpp/imagefile/CMakeLists.txt")
            set(FETCHCONTENT_SOURCE_DIR_KEEL_IMAGEFILE "${CMAKE_CURRENT_SOURCE_DIR}/../../../keelcpp/imagefile" CACHE PATH "")
        elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../keelcpp/imagefile/CMakeLists.txt")
            set(FETCHCONTENT_SOURCE_DIR_KEEL_IMAGEFILE "${CMAKE_CURRENT_SOURCE_DIR}/../../keelcpp/imagefile" CACHE PATH "")
        endif()
    endif()
    set(KEEL_IMAGEFILE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        keel_imagefile
        GIT_REPOSITORY https://github.com/keelcpp/imagefile.git
        GIT_TAG        50cc68bb790aba973f76ee252686eafb17b3e8a4
    )
    FetchContent_MakeAvailable(keel_imagefile)
endif()

add_library(numkit_ide_worker STATIC
    src/session/ide_session.cpp
    src/session/nk_ui_worker_host.cpp
    src/session/session_debug.cpp
    src/session/session_eval_debug.cpp
    src/session/session_hub_runner.cpp
    src/session/session_live_figures.cpp
    src/session/session_telemetry_push.cpp
    src/format/value_preview.cpp
    src/format/value_stats.cpp
    src/workspace/symbol_ast_bindings.cpp
    src/workspace/symbol_class_landing.cpp
    src/workspace/symbol_definition.cpp
    src/workspace/symbol_genpath_snapshot.cpp
    src/workspace/symbol_static_paths.cpp
    src/workspace/hdf5_inspect_cache.cpp
    src/workspace/hdf5_inspect_service.cpp
    src/workspace/hdf5_inspect_tile.cpp
    src/workspace/var_mutation.cpp
    src/workspace/var_inspect_tile.cpp
    src/figure/figure_decimate_1d.cpp
    src/figure/figure_decimate_2d.cpp
    src/figure/figure_hit_test.cpp
    src/figure/figure_interact_export.cpp
    src/figure/figure_project_axes.cpp
    src/figure/figure_project_scene.cpp
    src/figure/figure_project_series.cpp
    src/figure/figure_style_baseline.cpp
    src/figure/figure_style_patch.cpp
    src/figure/figure_style_registry.cpp
)
add_library(numkit::ide_worker ALIAS numkit_ide_worker)

target_include_directories(numkit_ide_worker
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${_NUMKIT_IDE_PROTOCOL_INCLUDE}>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(numkit_ide_worker
    PUBLIC numkit numkit_graphics keel::ipc
    PRIVATE keel::imagefile
)

if(MSVC)
    target_compile_options(numkit_ide_worker PRIVATE /W4 /MP /bigobj)
else()
    target_compile_options(numkit_ide_worker PRIVATE -Wall -Wextra -fPIC)
endif()

option(NUMKIT_IDE_WORKER_BUILD_TESTS "Build numkit_ide_worker C++ unit tests" ON)
if(NUMKIT_IDE_WORKER_BUILD_TESTS AND NUMKIT_BUILD_TESTS)
    enable_testing()
    if(NOT TARGET GTest::gtest_main)
        set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
        set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
        set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(
            googletest
            GIT_REPOSITORY https://github.com/google/googletest.git
            GIT_TAG v1.14.0
            GIT_SHALLOW TRUE
        )
        FetchContent_MakeAvailable(googletest)
    endif()

    add_executable(numkit_ide_worker_test
        tests/cpp_api_test.cpp
        tests/ide_session_test.cpp
        tests/nk_ui_ipc_test.cpp
    )
    target_link_libraries(numkit_ide_worker_test PRIVATE numkit_ide_worker numkit_graphics numkit GTest::gtest_main)
    if(MSVC)
        target_compile_options(numkit_ide_worker_test PRIVATE /W4 /MP /bigobj)
    endif()
    add_test(NAME numkit_ide_worker_test COMMAND numkit_ide_worker_test)
endif()
