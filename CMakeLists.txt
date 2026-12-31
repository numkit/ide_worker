cmake_minimum_required(VERSION 3.21)
project(numkit_ide_worker VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    foreach(_ig_env "$ENV{USERPROFILE}" "$ENV{HOME}")
        if(NOT "${_ig_env}" STREQUAL "")
            file(TO_CMAKE_PATH "${_ig_env}/.numkit" _ig_pfx)
            list(APPEND CMAKE_IGNORE_PREFIX_PATH "${_ig_pfx}")
        endif()
    endforeach()
endif()

option(NUMKIT_IDE_WORKER_WITH_NK_LANG "Include nk_lang and nk_ui support in numkit_ide_worker" ON)

include(FetchContent)

set(_IW_NUMKIT_DEPS engine m_lang io hdf5 table graphics m_ui pkg)
if(NUMKIT_IDE_WORKER_WITH_NK_LANG)
    list(APPEND _IW_NUMKIT_DEPS nk_lang)
endif()

foreach(_iw_dep IN LISTS _IW_NUMKIT_DEPS)
    if(NOT TARGET numkit_${_iw_dep})
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../${_iw_dep}/CMakeLists.txt")
            set(NUMKIT_BUILD_CLI OFF CACHE BOOL "" FORCE)
            set(NUMKIT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
            add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../${_iw_dep}" _deps/numkit_${_iw_dep})
        else()
            FetchContent_Declare(
                numkit_${_iw_dep}
                GIT_REPOSITORY https://github.com/numkit/${_iw_dep}.git
                GIT_TAG main
            )
            FetchContent_MakeAvailable(numkit_${_iw_dep})
        endif()
    endif()
endforeach()

if(NUMKIT_IDE_WORKER_WITH_NK_LANG AND NOT TARGET numkit_nk_ui_core)
    set(_iw_saved_ui_gk ${NUMKIT_NK_UI_WITH_GUIKIT})
    set(_iw_saved_ui_aot ${NUMKIT_NK_UI_WITH_AOT})
    set(NUMKIT_NK_UI_WITH_GUIKIT OFF CACHE BOOL "" FORCE)
    set(NUMKIT_NK_UI_WITH_AOT OFF CACHE BOOL "" FORCE)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../nk_ui/CMakeLists.txt")
        set(NUMKIT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../nk_ui" _deps/numkit_nk_ui EXCLUDE_FROM_ALL)
    else()
        FetchContent_Declare(
            numkit_nk_ui
            GIT_REPOSITORY https://github.com/numkit/nk_ui.git
            GIT_TAG main
        )
        FetchContent_MakeAvailable(numkit_nk_ui)
    endif()
    set(NUMKIT_NK_UI_WITH_GUIKIT ${_iw_saved_ui_gk} CACHE BOOL "" FORCE)
    set(NUMKIT_NK_UI_WITH_AOT ${_iw_saved_ui_aot} CACHE BOOL "" FORCE)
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

if(NOT TARGET keel::matfile)
    find_package(keel_matfile QUIET CONFIG)
    if(TARGET keel::keel_matfile AND NOT TARGET keel::matfile)
        add_library(keel::matfile ALIAS keel::keel_matfile)
    endif()
endif()
if(NOT TARGET keel::matfile)
    if(NOT DEFINED FETCHCONTENT_SOURCE_DIR_KEEL_MATFILE)
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../../keelcpp/matfile/CMakeLists.txt")
            set(FETCHCONTENT_SOURCE_DIR_KEEL_MATFILE "${CMAKE_CURRENT_SOURCE_DIR}/../../../keelcpp/matfile" CACHE PATH "")
        elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../keelcpp/matfile/CMakeLists.txt")
            set(FETCHCONTENT_SOURCE_DIR_KEEL_MATFILE "${CMAKE_CURRENT_SOURCE_DIR}/../../keelcpp/matfile" CACHE PATH "")
        endif()
    endif()
    set(KEEL_MATFILE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        keel_matfile
        GIT_REPOSITORY https://github.com/keelcpp/matfile.git
        GIT_TAG        785c2a90e49e862d38d165e777c489186ca4b581
    )
    FetchContent_MakeAvailable(keel_matfile)
endif()

if(NOT TARGET keel::audiofile)
    find_package(keel_audiofile QUIET CONFIG)
    if(TARGET keel::keel_audiofile AND NOT TARGET keel::audiofile)
        add_library(keel::audiofile ALIAS keel::keel_audiofile)
    endif()
endif()
if(NOT TARGET keel::audiofile)
    if(NOT DEFINED FETCHCONTENT_SOURCE_DIR_KEEL_AUDIOFILE)
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../../keelcpp/audiofile/CMakeLists.txt")
            set(FETCHCONTENT_SOURCE_DIR_KEEL_AUDIOFILE "${CMAKE_CURRENT_SOURCE_DIR}/../../../keelcpp/audiofile" CACHE PATH "")
        elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../keelcpp/audiofile/CMakeLists.txt")
            set(FETCHCONTENT_SOURCE_DIR_KEEL_AUDIOFILE "${CMAKE_CURRENT_SOURCE_DIR}/../../keelcpp/audiofile" CACHE PATH "")
        endif()
    endif()
    set(KEEL_AUDIOFILE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        keel_audiofile
        GIT_REPOSITORY https://github.com/keelcpp/audiofile.git
        GIT_TAG        main
    )
    FetchContent_MakeAvailable(keel_audiofile)
endif()

set(_NUMKIT_IDE_WORKER_SOURCES
    src/session/ide_session.cpp
    src/session/session_debug.cpp
    src/session/session_eval_debug.cpp
    src/session/session_hub_runner.cpp
    src/session/session_live_figures.cpp
    src/session/session_packages.cpp
    src/session/session_telemetry_push.cpp
    src/format/value_preview.cpp
    src/format/value_stats.cpp
    src/workspace/symbol_ast_bindings.cpp
    src/workspace/symbol_class_landing.cpp
    src/workspace/symbol_definition.cpp
    src/workspace/symbol_genpath_snapshot.cpp
    src/workspace/symbol_static_paths.cpp
    src/workspace/datafile/datafile_inspector.cpp
    src/workspace/datafile/mat_inspect_driver.cpp
    src/workspace/datafile/hdf5_inspect_driver.cpp
    src/workspace/datafile/hdf5_inspect_tile.cpp
    src/workspace/datafile/audio_inspect_driver.cpp
    src/workspace/var_mutation.cpp
    src/workspace/var_inspect_tile.cpp
    src/figure/figure_decimate_1d.cpp
    src/figure/figure_decimate_2d.cpp
    src/figure/figure_hit_test.cpp
    src/figure/figure_interact_export.cpp
    src/figure/figure_project_3d.cpp
    src/figure/figure_project_axes.cpp
    src/figure/figure_project_scene.cpp
    src/figure/figure_project_series.cpp
    src/figure/figure_project_ui.cpp
    src/figure/figure_style_baseline.cpp
    src/figure/figure_style_patch.cpp
    src/figure/figure_style_registry.cpp
)
if(NUMKIT_IDE_WORKER_WITH_NK_LANG)
    list(APPEND _NUMKIT_IDE_WORKER_SOURCES src/session/nk_ui_worker_host.cpp)
endif()

add_library(numkit_ide_worker STATIC ${_NUMKIT_IDE_WORKER_SOURCES})
add_library(numkit::ide_worker ALIAS numkit_ide_worker)

if(NUMKIT_IDE_WORKER_WITH_NK_LANG)
    target_compile_definitions(numkit_ide_worker PRIVATE NUMKIT_IDE_WORKER_WITH_NK_LANG=1)
else()
    target_compile_definitions(numkit_ide_worker PRIVATE NUMKIT_IDE_WORKER_WITH_NK_LANG=0)
endif()

target_include_directories(numkit_ide_worker
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${_NUMKIT_IDE_PROTOCOL_INCLUDE}>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

set(_IW_PRIVATE_LIBS numkit_m_lang numkit_io numkit_hdf5 numkit_table numkit_pkg keel::imagefile keel::matfile keel::audiofile)
if(NUMKIT_IDE_WORKER_WITH_NK_LANG)
    list(APPEND _IW_PRIVATE_LIBS numkit_nk_lang numkit_nk_ui_core)
endif()

target_link_libraries(numkit_ide_worker
    PUBLIC numkit_engine numkit_graphics numkit_m_ui keel::ipc
    PRIVATE ${_IW_PRIVATE_LIBS}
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

    set(_iw_saved_bt ${NUMKIT_BUILD_TESTS})
    set(NUMKIT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    foreach(_iw_tdep math linalg dsp ode optim str time table crypto pkg)
        if(NOT TARGET numkit_${_iw_tdep})
            if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../${_iw_tdep}/CMakeLists.txt")
                add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../${_iw_tdep}" _deps/numkit_${_iw_tdep})
            else()
                FetchContent_Declare(
                    numkit_${_iw_tdep}
                    GIT_REPOSITORY https://github.com/numkit/${_iw_tdep}.git
                    GIT_TAG main
                )
                FetchContent_MakeAvailable(numkit_${_iw_tdep})
            endif()
        endif()
    endforeach()
    set(NUMKIT_BUILD_TESTS ${_iw_saved_bt} CACHE BOOL "" FORCE)

    add_executable(numkit_ide_worker_test
        tests/cpp_api_test.cpp
        tests/ide_session_test.cpp
        tests/nk_ui_ipc_test.cpp
    )
    target_link_libraries(numkit_ide_worker_test PRIVATE
        numkit_ide_worker
        numkit_graphics
        numkit_m_lang
        numkit_nk_lang
        numkit_nk_ui_core
        numkit_io
        numkit_hdf5
        numkit_math
        numkit_linalg
        numkit_dsp
        numkit_ode
        numkit_optim
        numkit_str
        numkit_time
        numkit_table
        numkit_crypto
        numkit_pkg
        GTest::gtest_main
    )
    if(MSVC)
        target_compile_options(numkit_ide_worker_test PRIVATE /W4 /MP /bigobj)
    endif()
    add_test(NAME numkit_ide_worker_test COMMAND numkit_ide_worker_test)
endif()
