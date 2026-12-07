# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later

find_package(GTest REQUIRED)

qt_add_executable(afterglow_app_tests
    ProjectStoreTest.cpp
    ../src/ProjectStore.cpp
    SplitTreeTest.cpp
    ../src/SplitTree.cpp
    OverviewNavigationTest.cpp
    ../src/OverviewNavigation.cpp
    DockAreaTest.cpp
    ../src/DockArea.cpp
    MomentumScrollTest.cpp
    ../src/animation/MomentumScroll.cpp
    ShownTextTest.cpp
    RestoreStoreTest.cpp
    ../src/app/RestoreStore.cpp
    AgentFleetHookTest.cpp
)
# TestUtil.h of the terminal core: its host for the terminals of the tests.
target_include_directories(afterglow_app_tests PRIVATE ../src ${PROJECT_SOURCE_DIR}/libs/afterglow-vt/tests)
# The hook of the bundled Agent Fleet package, which AgentFleetHookTest runs.
# The hooks as installed programs, and where they find the package.
target_compile_definitions(afterglow_app_tests PRIVATE AFTERGLOW_DATA_PACKAGES="${PROJECT_SOURCE_DIR}/data/packages"
    AFTERGLOW_HOOK_PROGRAMS="${CMAKE_CURRENT_BINARY_DIR}/../hook-programs"
    AFTERGLOW_BIN_TO_HOOKS="${AFTERGLOW_BIN_TO_HOOKS}")
target_link_libraries(afterglow_app_tests PRIVATE Qt6::Core Afterglow::Vt Afterglow::Proto Afterglow::Render
                                                  GTest::gtest_main)
set_target_properties(afterglow_app_tests PROPERTIES AUTOMOC OFF)

include(GoogleTest)
phosphor_gtest_discover_tests(afterglow_app_tests)

# The session monitor of the restore after a logout, against an Inhibit
# portal that the test plays on the private session bus of dbus-run-session:
# no call reaches the user's desktop. Without dbus-run-session, it skips.
qt_add_executable(afterglow_session_end_tests SessionEndTest.cpp ../src/app/SessionEnd.cpp ../src/app/SessionEnd.h)
target_include_directories(afterglow_session_end_tests PRIVATE ../src)
target_link_libraries(afterglow_session_end_tests PRIVATE Qt6::Core Qt6::DBus GTest::gtest)
set_target_properties(afterglow_session_end_tests PROPERTIES AUTOMOC ON)
find_program(AFTERGLOW_DBUS_RUN_SESSION dbus-run-session)
if(AFTERGLOW_DBUS_RUN_SESSION)
    add_test(NAME afterglow_session_end
             COMMAND ${AFTERGLOW_DBUS_RUN_SESSION} --config-file=${CMAKE_CURRENT_SOURCE_DIR}/session-bus.conf --
                     $<TARGET_FILE:afterglow_session_end_tests>)
else()
    add_test(NAME afterglow_session_end COMMAND $<TARGET_FILE:afterglow_session_end_tests>)
endif()
set_tests_properties(afterglow_session_end PROPERTIES TIMEOUT 60)
# Its command is dbus-run-session with a bus of its own, not the target.
phosphor_apply_command_test_isolation(afterglow_session_end)

# TestIsolationTest.cpp: the test mode of ScriptHostTest.cpp's main() writes to
# the HOME of the test, never to the user's real ~/.qttest.
qt_add_executable(afterglow_scripting_tests ScriptHostTest.cpp ScriptPackageTest.cpp TestIsolationTest.cpp)
# afterglow_config: the generic actions, which the permission map must cover.
target_link_libraries(afterglow_scripting_tests PRIVATE afterglow_scripting afterglow_config Afterglow::Proto GTest::gtest)
target_compile_definitions(afterglow_scripting_tests PRIVATE
    AFTERGLOW_SCRIPT_DECLARATIONS="${PROJECT_SOURCE_DIR}/afterglow/src/scripting/afterglow.d.luau"
    AFTERGLOW_DATA_PACKAGES="${PROJECT_SOURCE_DIR}/data/packages"
    AFTERGLOW_EXAMPLE_PACKAGES="${PROJECT_SOURCE_DIR}/examples/packages"
    AFTERGLOW_EXAMPLE_SCRIPTS="${PROJECT_SOURCE_DIR}/examples/scripts"
    AFTERGLOW_PHOSPHOR_SCRIPTS="${PROJECT_SOURCE_DIR}/examples/phosphor/scripts"
    AFTERGLOW_GLASSHOUSE_SCRIPTS="${PROJECT_SOURCE_DIR}/examples/glasshouse/scripts")
phosphor_gtest_discover_tests(afterglow_scripting_tests PROPERTIES TIMEOUT 60)

qt_add_executable(afterglow_config_tests ConfigTest.cpp DesktopTest.cpp PathLinksTest.cpp)
# afterglow_mux_protocol: the bounds of the Mux settings are the daemon's.
target_link_libraries(afterglow_config_tests PRIVATE afterglow_config afterglow_mux_protocol GTest::gtest_main)
target_compile_definitions(afterglow_config_tests PRIVATE AFTERGLOW_THEME_DIR="${PROJECT_SOURCE_DIR}/data/themes"
    AFTERGLOW_BUNDLED_SHADERS="${PROJECT_SOURCE_DIR}/data/shaders")
phosphor_gtest_discover_tests(afterglow_config_tests)

qt_add_executable(afterglow_upload_tests UploadArchiveTest.cpp ../src/desktop/UploadArchive.cpp ../src/desktop/UploadArchive.h)
target_include_directories(afterglow_upload_tests PRIVATE ../src)
# afterglow_config and AfterglowPty: a test checks the largest
# Terminal.uploadLimit against the input queue of a PTY.
target_link_libraries(afterglow_upload_tests PRIVATE Qt6::Core afterglow_config Afterglow::Proto Afterglow::Pty GTest::gtest_main)
phosphor_gtest_discover_tests(afterglow_upload_tests PROPERTIES TIMEOUT 60)

# A download's file: its writer thread, its queue and its rename.
qt_add_executable(afterglow_download_tests DownloadFileTest.cpp ../src/desktop/Download.cpp ../src/desktop/Download.h)
target_include_directories(afterglow_download_tests PRIVATE ../src)
target_link_libraries(afterglow_download_tests PRIVATE Qt6::Core GTest::gtest_main)
set_target_properties(afterglow_download_tests PROPERTIES AUTOMOC OFF)
phosphor_gtest_discover_tests(afterglow_download_tests PROPERTIES TIMEOUT 60)

qt_add_executable(afterglow_control_tests ControlSocketTest.cpp)
target_link_libraries(afterglow_control_tests PRIVATE afterglow_app GTest::gtest)
phosphor_gtest_discover_tests(afterglow_control_tests PROPERTIES TIMEOUT 60)

qt_add_executable(afterglow_command_tests CommandSocketTest.cpp)
target_link_libraries(afterglow_command_tests PRIVATE afterglow_app Afterglow::Proto GTest::gtest)
# The tests run `aglow run` itself against their own socket, and through
# `afterglow run`, which runs the aglow next to it. Without aglow they skip,
# and one test checks what `afterglow run` says then: it needs the afterglow
# of every build.
afterglow_test_runs(afterglow_command_tests AFTERGLOW_BINARY afterglow)
if(AFTERGLOW_BUILD_AGLOW)
    afterglow_test_runs(afterglow_command_tests AFTERGLOW_AGLOW aglow)
endif()
phosphor_gtest_discover_tests(afterglow_command_tests PROPERTIES TIMEOUT 60)

# Remote commands: the forwarded sockets, the probe of `afterglow ssh` with a
# fake ssh, and an acceptance test with sshd run as the user, which skips
# without sshd. A pane runs in it, offscreen.
qt_add_executable(afterglow_remote_tests RemoteCommandsTest.cpp)
target_link_libraries(afterglow_remote_tests PRIVATE afterglow_app Afterglow::Proto GTest::gtest)
afterglow_test_runs(afterglow_remote_tests AFTERGLOW_BINARY afterglow)
target_compile_definitions(afterglow_remote_tests PRIVATE AFTERGLOW_FAKE_SSH="${CMAKE_CURRENT_SOURCE_DIR}/fake-ssh.sh")
if(AFTERGLOW_BUILD_AGLOW)
    afterglow_test_runs(afterglow_remote_tests AFTERGLOW_AGLOW aglow)
endif()
phosphor_gtest_discover_tests(afterglow_remote_tests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 120)

# afterglow mux, afterglow ctl on sessions, and afterglow mux --ssh through
# a fake ssh, against daemons of their own, in directories of the test.
# afterglow_config: a test checks that the protocol takes every value of the
# Mux settings (SettingsStore). It attaches to a session as a window does,
# through phosphor-channel.
qt_add_executable(afterglow_mux_command_tests MuxCommandTest.cpp)
target_link_libraries(afterglow_mux_command_tests PRIVATE afterglow_config afterglow_mux_protocol
                      PhosphorChannel::PhosphorChannel GTest::gtest_main)
# afterglow mux runs the aglow-mux next to afterglow.
afterglow_test_runs(afterglow_mux_command_tests AFTERGLOW_BINARY afterglow)
add_dependencies(afterglow_mux_command_tests aglow-mux)
phosphor_gtest_discover_tests(afterglow_mux_command_tests PROPERTIES TIMEOUT 120)

# afterglow pkg, in data and config directories of its own.
qt_add_executable(afterglow_pkg_command_tests PkgCommandTest.cpp)
target_link_libraries(afterglow_pkg_command_tests PRIVATE Qt6::Core GTest::gtest
    # The tree hash of a package, for the pins of a test index.
    PhosphorPackages::PhosphorPackages)
set_target_properties(afterglow_pkg_command_tests PROPERTIES AUTOMOC OFF)
afterglow_test_runs(afterglow_pkg_command_tests AFTERGLOW_BINARY afterglow)
phosphor_gtest_discover_tests(afterglow_pkg_command_tests PROPERTIES TIMEOUT 60)

qt_add_executable(afterglow_pane_tests PaneProtocolTest.cpp PaneSelectionTest.cpp NestedLoopTest.cpp PaneLaunchTest.cpp)
target_link_libraries(afterglow_pane_tests PRIVATE afterglow_app afterglow_image_test_files GTest::gtest)
# The panes decode the images that programs send with the aglow-mux next to
# afterglow (ProgramImages.cpp). These tests set the aglow-mux of this build
# instead, and send it the image files of the tests of the decoders
# (libs/afterglow-image). The decoders have their own tests in
# libs/afterglow-image/tests and mux/tests.
afterglow_test_runs(afterglow_pane_tests AFTERGLOW_MUX aglow-mux)
phosphor_gtest_discover_tests(afterglow_pane_tests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 60)

# A window's link to a session (MuxClient), with panes and no window, and the
# mux_* effects of scripts and their watch of the sessions through a Control
# with no window (ScriptMuxTest.cpp), against a daemon of their own
# (mux/tests/TestDaemon.h).
qt_add_executable(afterglow_mux_client_tests MuxClientTest.cpp ScriptMuxTest.cpp)
target_link_libraries(afterglow_mux_client_tests PRIVATE afterglow_app GTest::gtest)
target_include_directories(afterglow_mux_client_tests PRIVATE ${PROJECT_SOURCE_DIR}/mux/tests)
afterglow_test_runs(afterglow_mux_client_tests AFTERGLOW_MUX aglow-mux)
phosphor_gtest_discover_tests(afterglow_mux_client_tests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 120)

# afterglow mcp with no daemon: the tool definitions, the helpers, DaemonLink
# and the handlers against a fake daemon. The tools run against a daemon of
# their own in mcp_session.py.
qt_add_executable(afterglow_mcp_tests McpToolsTest.cpp)
target_link_libraries(afterglow_mcp_tests PRIVATE afterglow_app GTest::gtest_main)
phosphor_gtest_discover_tests(afterglow_mcp_tests PROPERTIES TIMEOUT 60)

# A popup as the window's settings make it look, rendered offscreen.
qt_add_executable(afterglow_popup_tests PopupLookTest.cpp)
# The device of the renderer's tests (GpuTestDevice.h).
target_include_directories(afterglow_popup_tests PRIVATE ${PROJECT_SOURCE_DIR}/libs/afterglow-render/tests)
target_link_libraries(afterglow_popup_tests PRIVATE afterglow_app GTest::gtest)
phosphor_gtest_discover_tests(afterglow_popup_tests PROPERTIES RESOURCE_LOCK gpu LABELS gpu TIMEOUT 60)

# The pointer maps of the bundled and example packs against their pictures, offscreen.
qt_add_executable(afterglow_pointer_map_tests PointerMapTest.cpp)
target_include_directories(afterglow_pointer_map_tests PRIVATE ${PROJECT_SOURCE_DIR}/libs/afterglow-render/tests)
# The pack registry and the renderer: no window, no application.
target_link_libraries(afterglow_pointer_map_tests PRIVATE afterglow_shaders GTest::gtest)
target_compile_definitions(afterglow_pointer_map_tests PRIVATE AFTERGLOW_SOURCE_SHADERS="${PROJECT_SOURCE_DIR}/data/shaders"
    AFTERGLOW_EXAMPLE_SHADERS="${PROJECT_SOURCE_DIR}/examples/shaders")
phosphor_gtest_discover_tests(afterglow_pointer_map_tests PROPERTIES RESOURCE_LOCK gpu LABELS gpu TIMEOUT 60)

qt_add_executable(afterglow_signal_tests QuitSignalsTest.cpp)
target_link_libraries(afterglow_signal_tests PRIVATE afterglow_app GTest::gtest)
phosphor_gtest_discover_tests(afterglow_signal_tests)

qt_add_executable(afterglow_audio_tests AudioControllerTest.cpp)
target_link_libraries(afterglow_audio_tests PRIVATE afterglow_audio GTest::gtest)
phosphor_gtest_discover_tests(afterglow_audio_tests)

qt_add_executable(afterglow_shell_tests ShellIntegrationTest.cpp)
target_link_libraries(afterglow_shell_tests PRIVATE afterglow_shell afterglow_mux_protocol Afterglow::Vt GTest::gtest_main)
afterglow_test_runs(afterglow_shell_tests AFTERGLOW_BINARY afterglow)
target_compile_definitions(afterglow_shell_tests PRIVATE AFTERGLOW_TEST_SHELL_DIR="${PROJECT_SOURCE_DIR}/data/shell-integration"
    AFTERGLOW_TEST_TERMINFO_SOURCE="${PROJECT_SOURCE_DIR}/data/terminfo/afterglow.terminfo"
    AFTERGLOW_TEST_TERMINFO_DIR="${CMAKE_BINARY_DIR}/share/terminfo")
phosphor_gtest_discover_tests(afterglow_shell_tests)

qt_add_executable(afterglow_shader_tests ShaderControlsTest.cpp)
target_link_libraries(afterglow_shader_tests PRIVATE afterglow_shaders GTest::gtest)
target_compile_definitions(afterglow_shader_tests PRIVATE AFTERGLOW_SHADER_DATA_DIR="${PROJECT_SOURCE_DIR}/data"
    AFTERGLOW_EXAMPLES_DIR="${PROJECT_SOURCE_DIR}/examples")
phosphor_gtest_discover_tests(afterglow_shader_tests)

find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    # The shell completions against a stub afterglow. Exit status 77: no shell to test.
    add_test(NAME afterglow_shell_completion COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/completion_test.py)
    set_tests_properties(afterglow_shell_completion PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
    phosphor_apply_command_test_isolation(afterglow_shell_completion)
    # Unit, integration and PTY tests for the bundled Agent Fleet Python helpers.
    add_test(NAME afterglow_agent_fleet_tools
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/agent_fleet_tools_test.py)
    set_tests_properties(afterglow_agent_fleet_tools PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
    phosphor_apply_command_test_isolation(afterglow_agent_fleet_tools)
    # afterglow mcp as an MCP client drives it, against a daemon of its own in
    # directories under /tmp. Bash is required. Zsh and gdb cases skip without them.
    add_test(NAME afterglow_mcp_session
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/mcp_session.py $<TARGET_FILE:afterglow>)
    set_tests_properties(afterglow_mcp_session PROPERTIES TIMEOUT 600)
    phosphor_apply_command_test_isolation(afterglow_mcp_session)
    # The case that needs a window of the session, in a headless KWin: it draws on the GPU
    # (77: no kwin_wayland, dbus-run-session or Vulkan device).
    add_test(NAME afterglow_mcp_session_window
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/mcp_session.py $<TARGET_FILE:afterglow>
                script_command_through_a_window)
    set_tests_properties(afterglow_mcp_session_window PROPERTIES TIMEOUT 300 RESOURCE_LOCK gpu LABELS gpu
        SKIP_RETURN_CODE 77)
    phosphor_apply_command_test_isolation(afterglow_mcp_session_window)
    # afterglow ctl run, wait and --wait-text, one command for each call as a shell agent runs them, against
    # sessions of a daemon of its own in directories under /tmp. Bash is required.
    add_test(NAME afterglow_ctl_run
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/ctl_run.py $<TARGET_FILE:afterglow>)
    set_tests_properties(afterglow_ctl_run PROPERTIES TIMEOUT 300)
    phosphor_apply_command_test_isolation(afterglow_ctl_run)
    # The case that runs a command in a pane of a window, in a headless KWin: it draws on the GPU
    # (77: no kwin_wayland, dbus-run-session or Vulkan device).
    add_test(NAME afterglow_ctl_run_window
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/ctl_run.py $<TARGET_FILE:afterglow> run_in_a_window)
    set_tests_properties(afterglow_ctl_run_window PROPERTIES TIMEOUT 300 RESOURCE_LOCK gpu LABELS gpu
        SKIP_RETURN_CODE 77)
    phosphor_apply_command_test_isolation(afterglow_ctl_run_window)
    # Fails when docs/CONFIGURATION.md is not what the schema generates.
    add_test(NAME afterglow_configuration_reference
        COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tools/generate-reference.py --check $<TARGET_FILE:afterglow>)
    set_tests_properties(afterglow_configuration_reference PROPERTIES TIMEOUT 60)
    phosphor_apply_command_test_isolation(afterglow_configuration_reference)
    # File transfer between the service (afterglow_transfer_tests --protocol-relay) and a client in a
    # pseudo-terminal: kitten when it is installed (77: skipped), and aglow. kitten 0.49.2 leaves out an
    # empty file that it receives, and the service tests check empty files on their own.
    add_test(NAME afterglow_transfer_kitten_relay
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/kitty_transfer_interop.py
                --relay $<TARGET_FILE:afterglow_transfer_tests> --allow-client-empty-file-bug)
    set_tests_properties(afterglow_transfer_kitten_relay PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
    phosphor_apply_command_test_isolation(afterglow_transfer_kitten_relay)
    if(AFTERGLOW_BUILD_AGLOW)
        add_test(NAME afterglow_transfer_aglow_relay
            COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/kitty_transfer_interop.py
                    --relay $<TARGET_FILE:afterglow_transfer_tests> --aglow $<TARGET_FILE:aglow>)
        set_tests_properties(afterglow_transfer_aglow_relay PROPERTIES TIMEOUT 300)
        phosphor_apply_command_test_isolation(afterglow_transfer_aglow_relay)
    endif()
endif()

option(AFTERGLOW_NATIVE_TESTS "Run integration tests in a headless KWin (kwin_wayland --virtual)" OFF)
if(AFTERGLOW_NATIVE_TESTS)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME afterglow_native_window_acceptance
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/native_window_acceptance.py
                --binary $<TARGET_FILE:afterglow_native_tests>)
    # The window and Kitty draw on the GPU: they take turns with the renderer's tests.
    set_tests_properties(afterglow_native_window_acceptance PROPERTIES LABELS native TIMEOUT 1820 RESOURCE_LOCK gpu)
    phosphor_apply_command_test_isolation(afterglow_native_window_acceptance)
    # aglow transfer against Kitty in a headless KWin (77: no kitty, kwin_wayland or dbus-run-session).
    if(AFTERGLOW_BUILD_AGLOW)
        add_test(NAME afterglow_transfer_kitty
            COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/kitty_transfer_interop.py
                    --kitty --aglow $<TARGET_FILE:aglow>)
        set_tests_properties(afterglow_transfer_kitty PROPERTIES LABELS native SKIP_RETURN_CODE 77 TIMEOUT 660 RESOURCE_LOCK gpu)
        phosphor_apply_command_test_isolation(afterglow_transfer_kitty)
    endif()
endif()

qt_add_executable(afterglow_transfer_tests FileTransferTest.cpp ../src/desktop/FileTransfer.cpp ../src/desktop/FileTransfer.h)
target_include_directories(afterglow_transfer_tests PRIVATE ../src)
# zlib and xxHash directly: the tests check the service against them, not
# against the protocol library it uses.
target_link_libraries(afterglow_transfer_tests PRIVATE Qt6::Core Afterglow::Proto afterglow_zlib afterglow_xxhash GTest::gtest)
phosphor_gtest_discover_tests(afterglow_transfer_tests)
# The TransferLimits tests reach the descriptor limit of transfers, half of
# RLIMIT_NOFILE. They skip unless the soft limit is 64 or less, so in this
# entry a skip, or no test that ran, means that the limit did not apply.
add_test(NAME afterglow_transfer_descriptor_limits
    COMMAND sh -c "ulimit -n 64 && exec \"$0\" --gtest_filter='TransferLimits.*'" $<TARGET_FILE:afterglow_transfer_tests>)
set_tests_properties(afterglow_transfer_descriptor_limits PROPERTIES
    FAIL_REGULAR_EXPRESSION "\\[  SKIPPED \\];\\[  PASSED  \\] 0 tests" TIMEOUT 60)
phosphor_apply_command_test_isolation(afterglow_transfer_descriptor_limits)

qt_add_executable(afterglow_dnd_tests DragDropTest.cpp ../src/desktop/DragDrop.cpp ../src/desktop/DragDrop.h)
target_include_directories(afterglow_dnd_tests PRIVATE ../src)
target_link_libraries(afterglow_dnd_tests PRIVATE Qt6::Gui Qt6::GuiPrivate Afterglow::Proto GTest::gtest)
# The tests of a drop on aglow dnd run the aglow of this build.
if(AFTERGLOW_BUILD_AGLOW)
    afterglow_test_runs(afterglow_dnd_tests AFTERGLOW_AGLOW aglow)
endif()
phosphor_gtest_discover_tests(afterglow_dnd_tests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# Every test executable here names Afterglow's folder before main(), as
# afterglow does (AppDirectory.cpp): PhosphorPaths aborts on a path read before
# the folder has a name, and the tests read their paths as the application does.
add_library(afterglow_test_app_directory OBJECT AppDirectory.cpp)
target_link_libraries(afterglow_test_app_directory PUBLIC afterglow_paths)
get_property(afterglow_test_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(test IN LISTS afterglow_test_targets)
    get_target_property(type ${test} TYPE)
    if(type STREQUAL "EXECUTABLE")
        target_link_libraries(${test} PRIVATE afterglow_test_app_directory)
    endif()
endforeach()
