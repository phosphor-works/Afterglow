# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later

# aglow, as one static binary: the Kitty file transfer, drag and drop,
# graphics and clipboard protocols from the command line, and the client of
# the commands of Afterglow's scripts (aglow run). It uses only
# libs/afterglow-proto (with its bundled zlib-ng and xxHash) and
# libs/afterglow-image (with its bundled libpng, libjpeg-turbo, libwebp and
# Little CMS), and the inline AfterglowPty/CloseFrom.h: no Qt and no
# Phosphor, so that the protocols run alone on a remote host.
# aglow run talks to an Afterglow on the same host, from a remote host to the
# Afterglow that afterglow ssh came from, and in a pane of a mux session to
# aglow-mux, which passes it to the window that shows the session.

# Writes a file only when its text changes, so that a configure does not make
# the install copy it again.
function(aglow_write_file path content)
    if(EXISTS "${path}")
        file(READ "${path}" old)
        if(old STREQUAL content)
            return()
        endif()
    endif()
    file(WRITE "${path}" "${content}")
endfunction()

# A sanitizer build (the asan preset) cannot link statically: aglow is then
# a dynamic binary, and the test of a static one is left out.
afterglow_sanitized(AGLOW_SANITIZED)
if(NOT AGLOW_SANITIZED)
    set(AGLOW_STATIC ON)
    # glibc and libstdc++ come as static libraries in their own packages on
    # some distributions. Without them, say what to install, before a long build.
    include(CheckCXXSourceCompiles)
    # Where a system keeps them apart from the shared ones, out of the
    # compiler's search (Nix's glibc.static): only the static link of aglow
    # searches these, as a search of every link breaks the dynamic ones.
    set(AFTERGLOW_STATIC_RUNTIME_DIRS "" CACHE STRING
        "Directories with the static C and C++ runtime libraries (libc.a, libstdc++.a) that the compiler does not search, for the static aglow")
    set(AGLOW_STATIC_DIRS)
    foreach(dir IN LISTS AFTERGLOW_STATIC_RUNTIME_DIRS)
        list(APPEND AGLOW_STATIC_DIRS "-L${dir}")
    endforeach()
    set(CMAKE_REQUIRED_LINK_OPTIONS -static ${AGLOW_STATIC_DIRS})
    check_cxx_source_compiles("#include <string>\nint main(int argc, char**) { return int(std::string(std::size_t(argc), 'x').size()); }"
                              AGLOW_STATIC_LINK_WORKS)
    # A static program that loads at a random address, as a dynamic one does,
    # where the C library has its start file for that (rcrt1.o): aglow reads
    # untrusted images. Else a static program at a fixed address. Clang for
    # a target without static PIE (FreeBSD) only warns that the option is
    # unused: that fails the check too.
    set(CMAKE_REQUIRED_LINK_OPTIONS -static-pie ${AGLOW_STATIC_DIRS})
    set(CMAKE_REQUIRED_FLAGS -fPIE)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        string(APPEND CMAKE_REQUIRED_FLAGS " -Werror=unused-command-line-argument")
    endif()
    check_cxx_source_compiles("#include <string>\nint main(int argc, char**) { return int(std::string(std::size_t(argc), 'x').size()); }"
                              AGLOW_STATIC_PIE_WORKS)
    unset(CMAKE_REQUIRED_FLAGS)
    unset(CMAKE_REQUIRED_LINK_OPTIONS)
    # The notices of the runtime that a static aglow holds: glibc and
    # libstdc++ here, another C library or libc++ elsewhere. The headers
    # tell, so these checks link as a plain program does: with -static-pie,
    # which links only where the C library has rcrt1.o, they would fail where
    # aglow links -static. The names are not those of the checks that ran
    # under -static-pie, so that a build directory runs them again.
    check_cxx_source_compiles("#include <string>\n#ifndef __GLIBC__\n#error\n#endif\nint main() { return 0; }"
                              AGLOW_RUNTIME_GLIBC)
    check_cxx_source_compiles("#include <string>\n#ifndef __GLIBCXX__\n#error\n#endif\nint main() { return 0; }"
                              AGLOW_RUNTIME_LIBSTDCXX)
    if(NOT AGLOW_STATIC_LINK_WORKS)
        # The cached result would fail the next configure too, after the
        # libraries are installed.
        unset(AGLOW_STATIC_LINK_WORKS CACHE)
        string(CONCAT AGLOW_STATIC_PACKAGES "Install the static C and C++ runtime libraries (the packages "
                      "glibc-static and libstdc++-static, as Fedora names them). Name their directories in "
                      "AFTERGLOW_STATIC_RUNTIME_DIRS when the compiler does not search them")
        if(AFTERGLOW_AGLOW_ONLY)
            # A build of aglow alone builds aglow: turning it off is no way out.
            message(FATAL_ERROR "aglow links statically, and a static C++ program does not link here. "
                                "${AGLOW_STATIC_PACKAGES}, and configure again.")
        endif()
        message(FATAL_ERROR "aglow links statically, and a static C++ program does not link here. "
                            "${AGLOW_STATIC_PACKAGES}, or configure with -DAFTERGLOW_BUILD_AGLOW=OFF. "
                            "That build has no aglow, and so no afterglow run, transfer, dnd, icat or clipboard.")
    endif()
else()
    set(AGLOW_STATIC OFF)
    message(STATUS "aglow: sanitizers are on, so aglow links dynamically and the aglow_static test is left out")
endif()

# A static aglow holds parts of glibc (LGPL-2.1-or-later) and of libstdc++
# and libgcc (GPL-3.0-or-later with the GCC Runtime Library Exception). Their
# notices go with it. The glibc one says how to link aglow again with another
# C library, as section 6 of the LGPL asks. A dynamic aglow uses the system's
# runtime libraries, which come with their own notices. With another C
# library or C++ library, its notice is the packager's to add.
set(AGLOW_NOTICES)
if(AGLOW_STATIC AND NOT AGLOW_RUNTIME_GLIBC)
    message(WARNING "aglow: the static C library is not glibc: install its notice with aglow, as LICENSE.glibc is for glibc")
endif()
if(AGLOW_STATIC AND NOT AGLOW_RUNTIME_LIBSTDCXX)
    message(WARNING "aglow: the static C++ library is not libstdc++: install its notice with aglow, as LICENSE.libstdc++ is for libstdc++")
endif()
if(AGLOW_STATIC AND AGLOW_RUNTIME_LIBSTDCXX)
    set(AGLOW_GCC_EXCEPTION "${CMAKE_CURRENT_SOURCE_DIR}/notices/COPYING.RUNTIME")
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/notices/libstdc++.txt" AGLOW_LIBSTDCXX_TEXT)
    file(READ "${AGLOW_GCC_EXCEPTION}" AGLOW_GCC_EXCEPTION_TEXT)
    aglow_write_file("${CMAKE_CURRENT_BINARY_DIR}/LICENSE.libstdc++" "${AGLOW_LIBSTDCXX_TEXT}${AGLOW_GCC_EXCEPTION_TEXT}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                 "${CMAKE_CURRENT_SOURCE_DIR}/notices/libstdc++.txt" "${AGLOW_GCC_EXCEPTION}")
    list(APPEND AGLOW_NOTICES "${CMAKE_CURRENT_BINARY_DIR}/LICENSE.libstdc++")
endif()
if(AFTERGLOW_AGLOW_ONLY)
    # Alone, aglow installs the notices that the application installs in a
    # whole build: its own license (GPL-3.0-or-later), the LGPL of the
    # libraries it links (libs/afterglow-proto, libs/afterglow-image), and
    # those of the code and data built into the programs
    # (afterglow_install_bundled_notices). The GPL text is also the one the
    # libstdc++ notice names. They go in a directory named for aglow, as a
    # package of its own has.
    set(AGLOW_LICENSE_DIR "${CMAKE_INSTALL_DATADIR}/licenses/aglow")
    install(FILES "${PROJECT_SOURCE_DIR}/LICENSES/GPL-3.0-or-later.txt" "${PROJECT_SOURCE_DIR}/LICENSES/LGPL-2.1-or-later.txt"
            DESTINATION ${AGLOW_LICENSE_DIR})
    afterglow_install_bundled_notices(${AGLOW_LICENSE_DIR})
else()
    set(AGLOW_LICENSE_DIR "${CMAKE_INSTALL_DATADIR}/licenses/afterglow")
endif()
if(AGLOW_STATIC AND AGLOW_RUNTIME_GLIBC)
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/notices/glibc.txt" DESTINATION ${AGLOW_LICENSE_DIR} RENAME LICENSE.glibc)
endif()
if(AGLOW_NOTICES)
    install(FILES ${AGLOW_NOTICES} DESTINATION ${AGLOW_LICENSE_DIR})
endif()

add_executable(aglow
    main.cpp
    Cli.cpp
    Cli.h
    Clipboard.cpp
    Commands.h
    Dnd.cpp
    External.cpp
    External.h
    Icat.cpp
    Image.cpp
    Image.h
    Mime.h
    Run.cpp
    Transfer.cpp
    Tty.cpp
    Tty.h
)
target_link_libraries(aglow PRIVATE Afterglow::Proto Afterglow::Image)
# The children that aglow forks close aglow's descriptors with the inline
# AfterglowPty/CloseFrom.h: its include directory, not a link, which a build
# of aglow alone has before libs/afterglow-pty is added, or without it.
target_include_directories(aglow PRIVATE "${PROJECT_SOURCE_DIR}/libs/afterglow-pty/include")
target_compile_definitions(aglow PRIVATE AGLOW_VERSION="${PROJECT_VERSION}")
# With a sanitizer, the decoder child keeps aglow's standard error for its
# reports. Otherwise it has none.
if(AGLOW_SANITIZED)
    target_compile_definitions(aglow PRIVATE AGLOW_SANITIZER_BUILD=1)
endif()
# shm_open (icat's shared memory) moved from librt into libc in glibc 2.34.
include(CheckSymbolExists)
check_symbol_exists(shm_open "sys/mman.h" AGLOW_SHM_OPEN_IN_LIBC)
if(NOT AGLOW_SHM_OPEN_IN_LIBC)
    target_link_libraries(aglow PRIVATE rt)
endif()
# Static: the binary needs no shared library to match on the host that runs
# it. It still needs the kernel and the processor level that the static C
# library of the build host asks for: the build prints both. It makes no NSS
# call (getpwnam, getaddrinfo), which glibc cannot link statically.
if(AGLOW_STATIC AND AGLOW_STATIC_PIE_WORKS)
    # Every library that it links is position-independent too.
    set_target_properties(aglow PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_link_options(aglow PRIVATE -static-pie ${AGLOW_STATIC_DIRS})
elseif(AGLOW_STATIC)
    target_link_options(aglow PRIVATE -static ${AGLOW_STATIC_DIRS})
endif()
if(AGLOW_STATIC)
    # aglow links C archives (zlib-ng, the image codecs), so CMake adds the
    # implicit libraries of the C compiler that the C++ list lacks. With GCC
    # 16 one of them is gcc_s_asneeded, the shared libgcc, which a static link
    # cannot find (Fedora 44 with CMake 4.3). The compiler driver adds the
    # static libgcc itself. CMake reads this list of the directory of aglow
    # when it generates the build.
    list(REMOVE_ITEM CMAKE_C_IMPLICIT_LINK_LIBRARIES gcc_s gcc_s_asneeded)
    if(CMAKE_READELF)
        add_custom_command(TARGET aglow POST_BUILD
                           COMMAND ${CMAKE_COMMAND} -DREADELF=${CMAKE_READELF} -DBINARY=$<TARGET_FILE:aglow> -DNOTES_ONLY=ON
                                   -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckStatic.cmake"
                           VERBATIM)
    endif()
endif()
# aglow has no library to find, so it gets no run path from
# CMAKE_INSTALL_RPATH.
set_target_properties(aglow PROPERTIES AUTOMOC OFF AUTOUIC OFF INSTALL_RPATH "")
# Next to the afterglow executable in the build tree, as after install, so
# that afterglow run, transfer, dnd, icat and clipboard find it in both.
# Building afterglow builds aglow too.
if(TARGET afterglow)
    set_target_properties(aglow PROPERTIES RUNTIME_OUTPUT_DIRECTORY "$<TARGET_FILE_DIR:afterglow>")
    add_dependencies(afterglow aglow)
endif()
install(TARGETS aglow RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
# The completions, also alone (AFTERGLOW_AGLOW_ONLY): the commands and
# options of aglow complete on a remote host too.
install(FILES "${PROJECT_SOURCE_DIR}/data/completions/aglow.bash"
        DESTINATION ${CMAKE_INSTALL_DATADIR}/bash-completion/completions RENAME aglow)
install(FILES "${PROJECT_SOURCE_DIR}/data/completions/_aglow" DESTINATION ${AFTERGLOW_ZSH_COMPLETION_INSTALL_DIR})
install(FILES "${PROJECT_SOURCE_DIR}/data/completions/aglow.fish"
        DESTINATION ${CMAKE_INSTALL_DATADIR}/fish/vendor_completions.d)

if(BUILD_TESTING)
    # A command, its exit status and a pattern of what it prints.
    function(aglow_add_run_test name result regex)
        add_test(NAME ${name}
                 COMMAND ${CMAKE_COMMAND} -DRESULT=${result} "-DREGEX=${regex}" ${AGLOW_RUN_OPTIONS}
                         -P "${CMAKE_CURRENT_SOURCE_DIR}/RunCheck.cmake" -- ${ARGN})
        set_tests_properties(${name} PROPERTIES TIMEOUT 60)
        phosphor_apply_command_test_isolation(${name})
    endfunction()
    string(REPLACE "." "\\." AGLOW_VERSION_REGEX "${PROJECT_VERSION}")
    aglow_add_run_test(aglow_version 0 "^aglow ${AGLOW_VERSION_REGEX} \\(protocol [0-9]+\\)" $<TARGET_FILE:aglow> --version)
    # The usage of run names the program: aglow run, or afterglow run when afterglow runs aglow. It connects to nothing.
    aglow_add_run_test(aglow_run_usage 0 "^Usage: aglow run " $<TARGET_FILE:aglow> run --help)
    # No command and an unknown command are usage errors.
    aglow_add_run_test(aglow_no_command 2 "^Usage: aglow COMMAND " $<TARGET_FILE:aglow>)
    aglow_add_run_test(aglow_unknown_command 2 "^aglow: unknown command: nothing" $<TARGET_FILE:aglow> nothing)
    aglow_add_run_test(aglow_help_unknown_command 2 "^aglow: unknown command: nothing" $<TARGET_FILE:aglow> help nothing)
    # The command that the probe of afterglow ssh runs on a remote host:
    # its help, its usage error and a directory that is not there.
    # run_pty.py checks what it removes.
    aglow_add_run_test(aglow_remote_prune_help 0 "^Usage: aglow remote-prune DIR" $<TARGET_FILE:aglow> remote-prune --help)
    aglow_add_run_test(aglow_remote_prune_usage 2 "^Usage: aglow remote-prune DIR" $<TARGET_FILE:aglow> remote-prune)
    aglow_add_run_test(aglow_remote_prune_missing 1 "aglow remote-prune: .*/no-such-directory: No such file or directory"
                       $<TARGET_FILE:aglow> remote-prune "${CMAKE_CURRENT_BINARY_DIR}/no-such-directory")
    # readelf -d of a static binary lists no NEEDED library.
    if(CMAKE_READELF AND AGLOW_STATIC)
        add_test(NAME aglow_static
                 COMMAND ${CMAKE_COMMAND} -DREADELF=${CMAKE_READELF} -DBINARY=$<TARGET_FILE:aglow>
                         -P "${CMAKE_CURRENT_SOURCE_DIR}/CheckStatic.cmake")
        set_tests_properties(aglow_static PROPERTIES TIMEOUT 60)
        phosphor_apply_command_test_isolation(aglow_static)
    elseif(AGLOW_STATIC)
        message(STATUS "aglow: readelf was not found, so the aglow_static test is left out (install binutils to add it)")
    endif()
endif()
if(BUILD_TESTING AND TARGET afterglow)
    # afterglow COMMAND runs the aglow next to it, which then names itself
    # afterglow COMMAND, and returns its status.
    aglow_add_run_test(afterglow_runs_aglow 0 "Usage: afterglow icat " $<TARGET_FILE:afterglow> icat --help)
    aglow_add_run_test(afterglow_passes_aglow_arguments 0 "Usage: afterglow transfer "
                       $<TARGET_FILE:afterglow> transfer --help)
    aglow_add_run_test(afterglow_passes_aglow_status 1 "Unknown option: --no-such-option"
                       $<TARGET_FILE:afterglow> icat --no-such-option)
    aglow_add_run_test(afterglow_runs_aglow_run 0 "^Usage: afterglow run " $<TARGET_FILE:afterglow> run --help)
    # A copy of afterglow alone in a directory has no aglow next to it.
    set(AGLOW_RUN_OPTIONS "-DCOPY_TO=${CMAKE_CURRENT_BINARY_DIR}/without-aglow")
    aglow_add_run_test(afterglow_without_aglow 127 "afterglow icat: cannot run .*/without-aglow/aglow: "
                       $<TARGET_FILE:afterglow> icat --help)
    unset(AGLOW_RUN_OPTIONS)
    # An aglow next to it that cannot run: 126, as a shell answers.
    set(AGLOW_RUN_OPTIONS "-DCOPY_TO=${CMAKE_CURRENT_BINARY_DIR}/aglow-not-executable" -DNOT_EXECUTABLE=ON)
    aglow_add_run_test(afterglow_aglow_not_executable 126
                       "afterglow icat: cannot run .*/aglow-not-executable/aglow: Permission denied"
                       $<TARGET_FILE:afterglow> icat --help)
    unset(AGLOW_RUN_OPTIONS)

    # aglow and aglow-mux alone (AFTERGLOW_AGLOW_ONLY), as a remote host
    # builds them: where find_package finds no Qt, with only phosphor-channel
    # of the Phosphor checkout of this build, and with no checkout for aglow
    # without aglow-mux, installed into a directory of the build tree. It
    # compiles zlib-ng, the image codecs, Little CMS, afterglow-proto,
    # afterglow-vt, afterglow-pty, phosphor-channel and mux/ again, so it has
    # the label slow, and ctest -LE slow leaves it out. It takes the tools and
    # the flags of this build: with the sanitizers of the asan preset, aglow
    # alone links dynamically too, and needs no static runtime libraries. It
    # also takes the places where this build found PCRE2 and its other packages:
    # CMAKE_PREFIX_PATH, pkg-config, the toolchain file and the sysroot.
    # PROCESSORS tells ctest -j the jobs of its build, which its build of
    # libjpeg-turbo takes too (AFTERGLOW_CODEC_BUILD_JOBS). The check turns off
    # the link time optimization of afterglow-vt, whose -flto=auto would run
    # more jobs (libs/afterglow-vt/CMakeLists.txt).
    set(AGLOW_ONLY_JOBS 2)
    # A list as one argument with no semicolon: a colon separates the
    # directories, as in the environment variable CMAKE_PREFIX_PATH.
    string(JOIN ":" AGLOW_ONLY_PREFIX_PATH ${CMAKE_PREFIX_PATH})
    string(JOIN ":" AGLOW_ONLY_STATIC_RUNTIME_DIRS ${AFTERGLOW_STATIC_RUNTIME_DIRS})
    string(JOIN "," AGLOW_ONLY_MUX_LIBS ${AFTERGLOW_MUX_PRIVATE_LIBS} PhosphorChannel)
    # The private directory under the library directory, which the build alone
    # has too (phosphor-works/afterglow).
    file(RELATIVE_PATH AGLOW_ONLY_PRIVATE_SUBDIR "${CMAKE_INSTALL_FULL_LIBDIR}" "${AFTERGLOW_PRIVATE_LIBDIR_FULL}")
    # The phosphor-libs tree in use, the pinned one or a local checkout. With
    # an installed phosphor-libs, the pinned tree (cmake/AfterglowDependencies.cmake).
    set(AGLOW_ONLY_PHOSPHOR_LIBS "${AFTERGLOW_PHOSPHOR_LIBS_SOURCE_DIR}")
    # The flags of each build type too, as the check of a static link at the
    # top of this file reads them: CONFIGS names the types, and each has its
    # three flags. CONFIG is the type that ctest runs, for a generator with
    # many configurations.
    set(AGLOW_ONLY_CONFIGS)
    set(AGLOW_ONLY_CONFIG_FLAGS)
    foreach(config IN LISTS CMAKE_BUILD_TYPE CMAKE_CONFIGURATION_TYPES)
        string(TOUPPER "${config}" config)
        if(config IN_LIST AGLOW_ONLY_CONFIGS)
            continue()
        endif()
        list(APPEND AGLOW_ONLY_CONFIGS ${config})
        list(APPEND AGLOW_ONLY_CONFIG_FLAGS "-DC_FLAGS_${config}=${CMAKE_C_FLAGS_${config}}"
             "-DCXX_FLAGS_${config}=${CMAKE_CXX_FLAGS_${config}}"
             "-DLINKER_FLAGS_${config}=${CMAKE_EXE_LINKER_FLAGS_${config}}")
    endforeach()
    string(JOIN "," AGLOW_ONLY_CONFIGS ${AGLOW_ONLY_CONFIGS})
    add_test(NAME aglow_only_build
             COMMAND ${CMAKE_COMMAND} "-DSOURCE=${PROJECT_SOURCE_DIR}" "-DBINARY=${CMAKE_CURRENT_BINARY_DIR}/aglow-only"
                     "-DGENERATOR=${CMAKE_GENERATOR}" "-DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
                     "-DPHOSPHOR_LIBS=${AGLOW_ONLY_PHOSPHOR_LIBS}"
                     "-DBUILD_TYPE=${CMAKE_BUILD_TYPE}"
                     "-DC_COMPILER=${CMAKE_C_COMPILER}" "-DCXX_COMPILER=${CMAKE_CXX_COMPILER}"
                     "-DC_FLAGS=${CMAKE_C_FLAGS}" "-DCXX_FLAGS=${CMAKE_CXX_FLAGS}"
                     "-DLINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
                     "-DCONFIGS=${AGLOW_ONLY_CONFIGS}" ${AGLOW_ONLY_CONFIG_FLAGS}
                     "-DCPM_CACHE=${CPM_SOURCE_CACHE}" "-DDEPS_ARCHIVES=${PHOSPHOR_DEPS_ARCHIVES}"
                     "-DSTATIC_RUNTIME_DIRS=${AGLOW_ONLY_STATIC_RUNTIME_DIRS}"
                     "-DPREFIX_PATH=${AGLOW_ONLY_PREFIX_PATH}" "-DPKG_CONFIG=${PKG_CONFIG_EXECUTABLE}"
                     "-DTOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}" "-DSYSROOT=${CMAKE_SYSROOT}"
                     "-DMUX_LIBS=${AGLOW_ONLY_MUX_LIBS}" "-DPRIVATE_SUBDIR=${AGLOW_ONLY_PRIVATE_SUBDIR}"
                     "-DCONFIG=$<CONFIG>" "-DJOBS=${AGLOW_ONLY_JOBS}" -P "${CMAKE_CURRENT_SOURCE_DIR}/AglowOnlyCheck.cmake")
    set_tests_properties(aglow_only_build PROPERTIES LABELS slow TIMEOUT 1800 PROCESSORS ${AGLOW_ONLY_JOBS})
    phosphor_apply_command_test_isolation(aglow_only_build)
endif()
if(BUILD_TESTING)
    find_package(Python3 3.9 COMPONENTS Interpreter)
    if(NOT Python3_Interpreter_FOUND)
        message(STATUS "aglow: Python 3.9 or later was not found, so the tests aglow_clipboard_pty, aglow_run_pty, aglow_tmux_pty, "
                       "aglow_icat_decode, aglow_icat_external, aglow_clipboard_cases and aglow_icat_render are left out")
    else()
        # aglow clipboard against a terminal that the test plays in a pseudo-terminal.
        add_test(NAME aglow_clipboard_pty
                 COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/clipboard_pty.py $<TARGET_FILE:aglow>)
        set_tests_properties(aglow_clipboard_pty PROPERTIES TIMEOUT 120)
        # aglow run's query for the socket of an ssh session (OSC 24569), with a
        # terminal and a terminal socket that the test plays, and aglow
        # remote-prune. aglow_tmux_pty checks the query inside tmux.
        add_test(NAME aglow_run_pty
                 COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_pty.py $<TARGET_FILE:aglow>)
        set_tests_properties(aglow_run_pty PROPERTIES TIMEOUT 120)
        # aglow icat and aglow run inside a private tmux server, with
        # allow-passthrough on and off. It skips (77) without tmux 3.3 or later.
        add_test(NAME aglow_tmux_pty
                 COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/tmux_pty.py $<TARGET_FILE:aglow>)
        set_tests_properties(aglow_tmux_pty PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
        # Crafted images (GIF, WebP, BMP, PNG and APNG, JPEG, TIFF, netPBM,
        # ICC profiles), file URIs, and how aglow icat handles them:
        # icat_decode.py lists the cases.
        add_test(NAME aglow_icat_decode
                 COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/icat_decode.py $<TARGET_FILE:aglow>)
        # A TMUX that names no server: the test must keep it from aglow, or aglow
        # wraps its commands for tmux and runs tmux set on the pane of a developer.
        set(AGLOW_FOREIGN_TMUX "TMUX=${CMAKE_CURRENT_BINARY_DIR}/no-tmux-server,0,0")
        # It skips (77) after the other cases when the user reads a directory of mode 0 (root).
        set_tests_properties(aglow_icat_decode PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 ENVIRONMENT "${AGLOW_FOREIGN_TMUX}")
        # aglow icat with the programs that it runs: ImageMagick for the
        # formats that it does not read, and curl for URLs, against a local
        # HTTP server. It skips (77) after the other cases without magick or
        # curl, or a format that magick cannot write.
        add_test(NAME aglow_icat_external
                 COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/icat_external.py $<TARGET_FILE:aglow>)
        set_tests_properties(aglow_icat_external PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77 ENVIRONMENT "${AGLOW_FOREIGN_TMUX}")
        add_test(NAME aglow_clipboard_cases
                 COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/clipboard_cases.py $<TARGET_FILE:aglow>)
        # It skips (77) on a kernel that does not show a process that waits in
        # open(), after the other cases ran.
        set_tests_properties(aglow_clipboard_cases PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
        phosphor_apply_command_test_isolation(aglow_clipboard_pty aglow_run_pty aglow_tmux_pty aglow_icat_decode
                                              aglow_icat_external aglow_clipboard_cases)
        # What icat writes, drawn by the terminal's own renderer. It needs a
        # Vulkan driver, and it skips (77) without one.
        if(AFTERGLOW_BUILD_TOOLS)
            add_test(NAME aglow_icat_render
                     COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/icat_render.py
                             $<TARGET_FILE:aglow> $<TARGET_FILE:afterglow_renderpng>)
            # It takes its turn on the GPU with the renderer's tests (RESOURCE_LOCK gpu).
            set_tests_properties(aglow_icat_render PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77 RESOURCE_LOCK gpu
                                 ENVIRONMENT "${AGLOW_FOREIGN_TMUX}")
            phosphor_apply_command_test_isolation(aglow_icat_render)
        endif()
    endif()
    # The input parser and the command line, without a terminal.
    find_package(GTest REQUIRED)
    include(GoogleTest)
    add_executable(aglow_tests tests/AglowInputTest.cpp Cli.cpp Tty.cpp)
    target_link_libraries(aglow_tests PRIVATE Afterglow::Proto GTest::gtest_main)
    # forkpty() is in libutil on FreeBSD.
    if(CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
        target_link_libraries(aglow_tests PRIVATE util)
    endif()
    set_target_properties(aglow_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF)
    phosphor_gtest_discover_tests(aglow_tests TEST_PREFIX "Aglow.")
endif()
