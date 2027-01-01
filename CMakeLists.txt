cmake_minimum_required(VERSION 3.20)

project(diskwhere
    VERSION 1.1.3
    DESCRIPTION "Cross-platform pure C17 visual disk analyzer"
    LANGUAGES C
)

# Default to Release (-O3) on single-configuration generators.
if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type (Release, Debug, RelWithDebInfo)" FORCE)
endif()

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(DISKWHERE_ASAN "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(DISKWHERE_TSAN "Enable ThreadSanitizer" OFF)
option(DISKWHERE_BUILD_GUI "Build SDL3 and FreeType2 GUI into the diskwhere executable" ON)
option(DISKWHERE_BUILD_TESTS "Build test executables when test sources exist" ON)

if(DISKWHERE_ASAN AND DISKWHERE_TSAN)
    message(FATAL_ERROR "DISKWHERE_ASAN and DISKWHERE_TSAN cannot be enabled at the same time.")
endif()

# Help find_package locate Homebrew libraries on macOS Apple Silicon and Intel
# without overriding any caller-supplied CMAKE_PREFIX_PATH entries.
if(APPLE)
    foreach(_diskwhere_prefix
        "/opt/homebrew"
        "/opt/homebrew/opt/sdl3"
        "/opt/homebrew/opt/freetype"
        "/opt/homebrew/opt/sqlite"
        "/usr/local"
        "/usr/local/opt/sdl3"
        "/usr/local/opt/freetype"
        "/usr/local/opt/sqlite"
    )
        if(EXISTS "${_diskwhere_prefix}")
            list(APPEND CMAKE_PREFIX_PATH "${_diskwhere_prefix}")
        endif()
    endforeach()
endif()

find_package(Threads REQUIRED)
find_package(SQLite3 3.24 REQUIRED)

if(TARGET SQLite3::SQLite3)
    set(DISKWHERE_SQLITE_TARGET SQLite3::SQLite3)
else()
    set(DISKWHERE_SQLITE_TARGET SQLite::SQLite3)
endif()

if(DISKWHERE_BUILD_GUI)
    find_package(SDL3 CONFIG REQUIRED)
    find_package(Freetype REQUIRED)
endif()

# Shared compiler and sanitizer configuration for DiskWhere targets only.
add_library(diskwhere_build_flags INTERFACE)

if(MSVC)
    target_compile_options(diskwhere_build_flags INTERFACE
        /W4
        $<$<CONFIG:Release>:/O2>
    )
    if(DISKWHERE_ASAN)
        target_compile_options(diskwhere_build_flags INTERFACE /fsanitize=address /Zi)
    endif()
    if(DISKWHERE_TSAN)
        message(FATAL_ERROR "DISKWHERE_TSAN is not supported on MSVC.")
    endif()
else()
    target_compile_options(diskwhere_build_flags INTERFACE
        -std=c17
        -Wall
        -Wextra
        -Wpedantic
        -Wshadow
        -Wconversion
        -Werror
        $<$<CONFIG:Release>:-O3>
    )
    if(DISKWHERE_ASAN)
        target_compile_options(diskwhere_build_flags INTERFACE
            -fsanitize=address,undefined
            -fno-sanitize-recover=all
            -fno-omit-frame-pointer
            -g
        )
        target_link_options(diskwhere_build_flags INTERFACE
            -fsanitize=address,undefined
            -fno-omit-frame-pointer
            -g
        )
    elseif(DISKWHERE_TSAN)
        target_compile_options(diskwhere_build_flags INTERFACE
            -fsanitize=thread
            -fno-omit-frame-pointer
            -g
        )
        target_link_options(diskwhere_build_flags INTERFACE
            -fsanitize=thread
            -fno-omit-frame-pointer
            -g
        )
    endif()
endif()

if(APPLE)
    target_compile_definitions(diskwhere_build_flags INTERFACE _DARWIN_C_SOURCE)
elseif(WIN32)
    target_compile_definitions(diskwhere_build_flags INTERFACE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _CRT_SECURE_NO_WARNINGS
    )
else()
    target_compile_definitions(diskwhere_build_flags INTERFACE
        _GNU_SOURCE
        _POSIX_C_SOURCE=200809L
    )
endif()

# Platform-specific scanner implementation file.
if(APPLE)
    set(DISKWHERE_SCANNER_BACKEND_SRC src/scanner_darwin.c)
elseif(WIN32)
    set(DISKWHERE_SCANNER_BACKEND_SRC src/scanner_win32.c)
else()
    set(DISKWHERE_SCANNER_BACKEND_SRC src/scanner_posix.c)
endif()

# Lean headless core library with zero SDL3 or FreeType2 dependency.
add_library(diskwhere_core STATIC
    src/arena.c
    src/platform.c
    src/scanner.c
    src/scan_cache.c
    src/rescan.c
    ${DISKWHERE_SCANNER_BACKEND_SRC}
    src/classifier.c
    src/worktree.c
    src/snapshot.c
    src/export_cli.c
    src/treemap.c
    src/cushion.c
    src/platters.c
)

target_include_directories(diskwhere_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(diskwhere_core
    PRIVATE
        diskwhere_build_flags
        ${DISKWHERE_SQLITE_TARGET}
    PUBLIC
        Threads::Threads
)

if(APPLE)
    target_link_libraries(diskwhere_core PRIVATE "-framework CoreServices" compression)
endif()

if(UNIX)
    target_link_libraries(diskwhere_core PRIVATE m)
elseif(WIN32)
    target_link_libraries(diskwhere_core PRIVATE shell32 ole32 user32 psapi)
endif()

# Main executable (GUI + CLI by default, or headless CLI when DISKWHERE_BUILD_GUI=OFF).
set(DISKWHERE_APP_SOURCES
    src/main.c
)

if(DISKWHERE_BUILD_GUI)
    list(APPEND DISKWHERE_APP_SOURCES
        src/ui_font.c
        src/ui_app.c
    )
endif()

add_executable(diskwhere ${DISKWHERE_APP_SOURCES})

target_link_libraries(diskwhere PRIVATE
    diskwhere_core
    diskwhere_build_flags
)

if(DISKWHERE_BUILD_GUI)
    target_compile_definitions(diskwhere PRIVATE DISKWHERE_HAS_GUI=1)
    target_link_libraries(diskwhere PRIVATE
        SDL3::SDL3
        Freetype::Freetype
    )
else()
    target_compile_definitions(diskwhere PRIVATE DISKWHERE_HAS_GUI=0)
endif()

if(APPLE AND DISKWHERE_BUILD_GUI)
    add_custom_target(package_macos_app
        COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/scripts/package_macos_app.sh"
                "${CMAKE_CURRENT_BINARY_DIR}"
        DEPENDS diskwhere
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Packaging self-contained signed DiskWhere.app bundle"
        VERBATIM
    )
endif()

# Optional unit and integration tests (automatically enabled as test files are added).
if(DISKWHERE_BUILD_TESTS)
    include(CTest)
    enable_testing()
    foreach(_diskwhere_test_name
        test_core
        test_scanner
        test_rescan
        test_classifier
        test_worktree
        test_snapshot
        test_treemap
    )
        set(_diskwhere_test_src "${CMAKE_CURRENT_SOURCE_DIR}/tests/${_diskwhere_test_name}.c")
        if(EXISTS "${_diskwhere_test_src}")
            add_executable(${_diskwhere_test_name} "${_diskwhere_test_src}")
            target_link_libraries(${_diskwhere_test_name} PRIVATE
                diskwhere_core
                diskwhere_build_flags
            )
            add_test(NAME ${_diskwhere_test_name} COMMAND ${_diskwhere_test_name})
        endif()
    endforeach()
endif()
