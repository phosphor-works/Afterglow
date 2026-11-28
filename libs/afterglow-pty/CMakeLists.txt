# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: LGPL-2.1-or-later

add_library(AfterglowPty SHARED src/Pty.cpp src/Scope.cpp)
add_library(Afterglow::Pty ALIAS AfterglowPty)

include(GenerateExportHeader)
generate_export_header(AfterglowPty
    BASE_NAME AfterglowPty
    EXPORT_FILE_NAME ${CMAKE_CURRENT_BINARY_DIR}/include/AfterglowPty/afterglowpty_export.h)

find_package(Threads REQUIRED)
target_link_libraries(AfterglowPty PRIVATE Threads::Threads)

# The systemd scopes of the panes (AfterglowPty/Scope.h): only on Linux, only
# with libsystemd, and only with AFTERGLOW_PANE_SCOPES. A build without them
# starts each program as before.
if(AFTERGLOW_PANE_SCOPES AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(AFTERGLOW_LIBSYSTEMD QUIET IMPORTED_TARGET libsystemd)
    endif()
endif()
if(AFTERGLOW_LIBSYSTEMD_FOUND)
    target_link_libraries(AfterglowPty PRIVATE PkgConfig::AFTERGLOW_LIBSYSTEMD)
    target_compile_definitions(AfterglowPty PRIVATE AFTERGLOW_PTY_SYSTEMD)
    message(STATUS "Afterglow: the panes get systemd scopes (libsystemd ${AFTERGLOW_LIBSYSTEMD_VERSION})")
else()
    message(STATUS "Afterglow: no libsystemd, so the panes get no systemd scopes")
endif()
target_include_directories(AfterglowPty PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>)
set_target_properties(AfterglowPty PROPERTIES
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
    AUTOMOC OFF
    AUTOUIC OFF)

if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
