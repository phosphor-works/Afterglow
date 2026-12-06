# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later

find_package(Qt6 ${AFTERGLOW_QT_MIN} REQUIRED COMPONENTS Core Concurrent Gui Widgets Qml Quick QuickControls2 DBus Network)
find_package(KF6WindowSystem REQUIRED) # KWin blur behind
find_package(Qt6QuickPrivate CONFIG REQUIRED) # native chrome accessibility bridge
find_package(Qt6GuiPrivate CONFIG REQUIRED) # rhi/qrhi.h for the chrome render target
find_package(Qt6CorePrivate CONFIG REQUIRED) # QMetaObjectBuilder: the schema entries of script commands
qt_policy(SET QTP0001 NEW)
qt_policy(SET QTP0004 NEW)

qt_add_library(afterglow_app STATIC
    src/desktop/Accessibility.cpp
    src/DockArea.cpp
    src/DockArea.h
    src/NestedLoop.h
    src/Pane.cpp
    src/ProgramImages.cpp
    src/ProgramImages.h
    src/mux/MuxClient.cpp
    src/mux/MuxClient.h
    src/mux/MuxCommands.cpp
    src/mux/MuxCommands.h
    src/mux/MuxSessions.cpp
    src/mux/MuxSessions.h
    src/mux/MuxRoute.cpp
    src/mux/MuxRoute.h
    src/PaneDialog.cpp
    src/PaneDialog.h
    src/PaneLaunch.cpp
    src/PaneLaunch.h
    src/PaneText.cpp
    src/ProcessUmask.h
    src/Pane.h
    src/PaneOverlay.cpp
    src/PaneOverlay.h
    src/ProjectStore.cpp
    src/ProjectStore.h
    src/ShownText.h
    src/OverviewNavigation.cpp
    src/OverviewNavigation.h
    src/SplitTree.cpp
    src/SplitTree.h
    src/TerminalWindowProject.cpp
    src/TerminalWindowLayout.cpp
    src/TerminalWindowOverview.cpp
    src/TerminalWindowScript.cpp
    src/TerminalWindowOverlay.cpp
    src/TerminalWindowDock.cpp
    src/TerminalWindowControl.cpp
    src/TerminalWindowTransfer.cpp
    src/TerminalWindow.cpp
    src/TerminalWindow.h
    src/KeyMapping.cpp
    src/KeyMapping.h
    src/chrome/ChromeController.cpp
    src/chrome/ChromeController.h
    src/chrome/ChromeLayer.cpp
    src/chrome/ChromeLayer.h
    src/animation/FrameClock.cpp
    src/animation/FrameClock.h
    src/animation/MomentumScroll.cpp
    src/animation/MomentumScroll.h
    src/animation/PaneMotion.h
    src/app/Application.cpp
    src/app/InstanceSocket.cpp
    src/app/InstanceSocket.h
    src/app/QuitSignals.cpp
    src/app/QuitSignals.h
    src/app/RestoreStore.cpp
    src/app/RestoreStore.h
    src/app/SessionEnd.cpp
    src/app/SessionEnd.h
    src/app/NotificationCenter.cpp
    src/desktop/FileTransfer.cpp
    src/desktop/FileTransfer.h
    src/desktop/DragDrop.cpp
    src/desktop/DragDrop.h
    src/desktop/ProtoBytes.h
    src/desktop/UploadArchive.cpp
    src/desktop/UploadArchive.h
    src/desktop/Download.cpp
    src/desktop/Download.h
    src/control/Capture.h
    src/control/ControlCapture.cpp
    src/control/ControlLaunch.cpp
    src/control/ControlMux.cpp
    src/control/ControlPane.cpp
    src/control/ControlProject.cpp
    src/control/Control.cpp
    src/control/Control.h
    src/control/CommandSocket.cpp
    src/control/CommandSocket.h
    src/control/ControlSocket.cpp
    src/control/ControlSocket.h
    src/control/OverlayInputs.cpp
    src/control/OverlayInputs.h
    src/control/PaneRuns.cpp
    src/control/CtlRuns.cpp
    src/control/CtlRuns.h
    src/control/PaneRuns.h
    src/control/RemoteSockets.cpp
    src/control/RemoteSockets.h
    src/control/SessionControl.cpp
    src/control/SessionControl.h
    src/control/SessionLaunch.cpp
    src/control/SessionLaunch.h
    # Here, not with Mcp.cpp: the tests check the tool definitions.
    src/mcp/DaemonLink.cpp
    src/mcp/DaemonLink.h
    src/mcp/McpToolParts.h
    src/mcp/McpTools.cpp
    src/mcp/McpTools.h
    src/mcp/McpWorkflows.cpp
    # Here, not with Ctl: the socket tests drive it too.
    src/control/IpcClient.cpp
    src/control/IpcClient.h
    src/scripting/ScriptControl.cpp
    src/scripting/ScriptControl.h
    src/app/NotificationCenter.h
    src/app/Application.h
    src/app/Services.h
)

qt_add_executable(afterglow src/main.cpp src/control/Ctl.cpp src/control/Ctl.h src/control/Mux.cpp src/control/Mux.h
    src/control/Pkg.cpp src/control/Pkg.h src/mcp/Mcp.cpp src/mcp/Mcp.h src/shell/Aglow.cpp src/shell/Aglow.h)
# afterglow_app brings afterglow_mux_protocol, which Mux.cpp uses too.
# PhosphorIpcCli gives afterglow ctl the generic call, list, schema and
# subscribe of the suite's clients.
target_link_libraries(afterglow PRIVATE afterglow_app PhosphorIpc::PhosphorIpcCli)
# afterglow mux runs the aglow-mux of its own directory, and so do the panes,
# which decode the images that programs send with it (ProgramImages.cpp).
add_dependencies(afterglow aglow-mux)
# Without aglow, afterglow run, transfer, dnd, icat and clipboard say that it is not built.
if(AFTERGLOW_BUILD_AGLOW)
    target_compile_definitions(afterglow PRIVATE AFTERGLOW_HAS_AGLOW)
endif()

# Where Afterglow's files are: its folder in the suite folder and the tree of
# the terminal shader packs (cmake/AfterglowInstallDirs.cmake), through
# PhosphorPaths. Every part of the application that reads a path links it.
qt_add_library(afterglow_paths STATIC src/config/AppPaths.cpp src/config/AppPaths.h)
target_include_directories(afterglow_paths PUBLIC src)
target_compile_definitions(afterglow_paths PRIVATE AFTERGLOW_APP_DIRECTORY_NAME="${AFTERGLOW_APP_DIRECTORY_NAME}"
    AFTERGLOW_SHADER_TREE="${AFTERGLOW_SHADER_TREE}")
target_link_libraries(afterglow_paths PUBLIC PhosphorPaths::PhosphorPaths Qt6::Core)

# Shader pack loading, shared with the developer render tool.
# A binary under the build directory reads the packs and themes of the source
# tree; an installed one reads those of its own prefix.
qt_add_library(afterglow_shaders STATIC src/shaders/ShaderLibrary.cpp src/shaders/ShaderLibrary.h
    src/shaders/ShaderControls.cpp src/shaders/ShaderControls.h src/shaders/ShaderRefs.h)
target_include_directories(afterglow_shaders PUBLIC src)
target_compile_definitions(afterglow_shaders PRIVATE AFTERGLOW_BUILD_DIR="${CMAKE_BINARY_DIR}"
    AFTERGLOW_SOURCE_SHADER_DIR="${PROJECT_SOURCE_DIR}/data/shaders"
    AFTERGLOW_INSTALLED_SHADER_DIR="${CMAKE_INSTALL_FULL_DATADIR}/${AFTERGLOW_SHADER_SUBDIR}")
target_link_libraries(afterglow_shaders PUBLIC afterglow_paths Afterglow::Render PhosphorShaders::PhosphorShaders PhosphorAnimation::PhosphorAnimation
    PhosphorFsLoader::PhosphorFsLoader Qt6::Core)

find_package(PkgConfig REQUIRED)
pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)
pkg_check_modules(XKBCOMMON REQUIRED IMPORTED_TARGET xkbcommon)

# Settings, keybinds, key modes, the modifier remap, themes, the compositor's
# xkb keymap and the terminal text capture, shared with their tests.
qt_add_library(afterglow_config STATIC
    src/desktop/TerminalText.cpp
    src/desktop/TerminalText.h
    src/desktop/PathLinks.cpp
    src/desktop/PathLinks.h
    src/config/Keybinds.cpp
    src/config/Keybinds.h
    src/config/KeyModes.cpp
    src/config/KeyModes.h
    src/config/ModifierRemap.cpp
    src/config/ModifierRemap.h
    src/config/NotificationFilter.cpp
    src/config/NotificationFilter.h
    src/config/Settings.cpp
    src/config/Settings.h
    src/config/Theme.cpp
    src/config/Theme.h
    src/XkbKeyboard.cpp
    src/XkbKeyboard.h)
# Settings.h bounds Terminal.uploadLimit by the input queue of a PTY.
target_include_directories(afterglow_config PUBLIC src $<TARGET_PROPERTY:AfterglowPty,INTERFACE_INCLUDE_DIRECTORIES>)
target_compile_definitions(afterglow_config PRIVATE AFTERGLOW_BUILD_DIR="${CMAKE_BINARY_DIR}"
    AFTERGLOW_SOURCE_THEME_DIR="${PROJECT_SOURCE_DIR}/data/themes"
    AFTERGLOW_INSTALLED_THEME_DIR="${CMAKE_INSTALL_FULL_DATADIR}/${AFTERGLOW_DATA_SUBDIR}/themes")
target_link_libraries(afterglow_config PUBLIC afterglow_paths afterglow_shaders Afterglow::Render Afterglow::Vt
    PhosphorConfig::PhosphorConfig PhosphorFsLoader::PhosphorFsLoader Qt6::Core Qt6::Gui PkgConfig::WAYLAND_CLIENT PkgConfig::XKBCOMMON)
# The bounds of the Mux settings are the daemon's (MuxProtocol.h). Colour
# names are read as the escape codes read them (AfterglowProto/Color.h).
target_link_libraries(afterglow_config PRIVATE afterglow_mux_protocol Afterglow::Proto)
# The defaults of the Audio settings are the analyzer's (AudioDefaults.h).
target_link_libraries(afterglow_config PRIVATE PhosphorAudio::PhosphorAudio)

qt_add_library(afterglow_shell STATIC src/shell/Sibling.cpp src/shell/Sibling.h src/shell/ShellIntegration.cpp
    src/shell/ShellIntegration.h src/shell/Ssh.cpp src/shell/Ssh.h)
target_include_directories(afterglow_shell PUBLIC src)
# The environment of a spawn off the GUI thread, and the PATH search in it,
# are the mux client's (MuxConnect.h).
target_link_libraries(afterglow_shell PUBLIC afterglow_paths Afterglow::Pty Qt6::Core PRIVATE Afterglow::Proto afterglow_mux_protocol)
target_compile_definitions(afterglow_shell PRIVATE AFTERGLOW_BUILD_DIR="${CMAKE_BINARY_DIR}"
    AFTERGLOW_SOURCE_SHELL_DIR="${PROJECT_SOURCE_DIR}/data/shell-integration"
    AFTERGLOW_INSTALLED_SHELL_DIR="${CMAKE_INSTALL_FULL_DATADIR}/${AFTERGLOW_DATA_SUBDIR}/shell-integration")
install(DIRECTORY ${PROJECT_SOURCE_DIR}/data/shell-integration/
        DESTINATION ${CMAKE_INSTALL_DATADIR}/${AFTERGLOW_DATA_SUBDIR}/shell-integration)

# A single lazy system-playback analyzer, shared with its lifecycle tests.
qt_add_library(afterglow_audio STATIC
    src/audio/AudioController.cpp src/audio/AudioController.h src/audio/AudioSettings.h)
target_include_directories(afterglow_audio PUBLIC src)
target_link_libraries(afterglow_audio PUBLIC PhosphorAudio::PhosphorAudio Qt6::Core)

# An overlay's options and a popup's place: the script host and the control
# socket read them, and afterglow_renderpng places its popups by them.
qt_add_library(afterglow_overlayspec STATIC src/scripting/OverlaySpec.cpp src/scripting/OverlaySpec.h)
target_include_directories(afterglow_overlayspec PUBLIC src)
target_link_libraries(afterglow_overlayspec PUBLIC Qt6::Core)

# The script host, shared with its tests. The Control binding lives in the app.
qt_add_library(afterglow_scripting STATIC src/scripting/ScriptHost.cpp src/scripting/ScriptHost.h
    src/scripting/ScriptTasks.cpp src/scripting/ScriptTasks.h
    src/scripting/ScriptPackage.cpp src/scripting/ScriptPackage.h
    src/scripting/PackageCatalog.cpp src/scripting/PackageCatalog.h
    src/scripting/PackageInstall.cpp src/scripting/PackageInstall.h
    src/scripting/ScriptPermissions.cpp src/scripting/ScriptPermissions.h
    src/scripting/ScriptState.cpp src/scripting/ScriptState.h
    src/scripting/GraphStrikes.cpp src/scripting/GraphStrikes.h
    src/scripting/ScriptGraphSpec.cpp src/scripting/ScriptGraphSpec.h)
target_include_directories(afterglow_scripting PUBLIC src)
target_link_libraries(afterglow_scripting PUBLIC afterglow_paths afterglow_overlayspec PhosphorScripting::PhosphorScripting PhosphorFsLoader::PhosphorFsLoader
    # The installer of packages, and the lock file that each load checks.
    PhosphorPackages::PhosphorPackages
    # The render graphs of scripts: their specs, and the worker that compiles them.
    Afterglow::Render
    Qt6::Core Qt6::Concurrent
    # The rule of a session name, which mux_* effects are checked against.
    PRIVATE afterglow_mux_protocol
    # The zlib inflate of read_bytes.
    Afterglow::Proto)
qt_add_resources(afterglow_scripting afterglow_scripting_prelude
    PREFIX /afterglow/scripting
    BASE src/scripting
    FILES src/scripting/afterglow.luau)

function(afterglow_add_chrome target)
qt_add_qml_module(${target}
    URI Afterglow.Chrome
    VERSION 1.0
    OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/${target}-qml/Afterglow/Chrome"
    QML_FILES
        qml/Chrome.qml
        qml/ClipboardPrompt.qml
        qml/CommandPalette.qml
        qml/ConfirmPrompt.qml
        qml/ContextMenu.qml
        qml/PasteConfirm.qml
        qml/ScriptDialog.qml
        qml/Scrim.qml
        qml/SearchBar.qml
        qml/StatusIndicator.qml
        qml/TitlePrompt.qml
        qml/TabBar.qml
)
endfunction()
afterglow_add_chrome(afterglow)

if(AFTERGLOW_BUILD_TOOLS)
    qt_add_executable(afterglow_native_bench ../tools/bench/nativebench.cpp)
    target_link_libraries(afterglow_native_bench PRIVATE afterglow_app)
    afterglow_add_chrome(afterglow_native_bench)
endif()

if(BUILD_TESTING)
    find_package(GTest REQUIRED)
    qt_add_executable(afterglow_native_tests tests/NativeWindowTest.cpp)
    target_link_libraries(afterglow_native_tests PRIVATE afterglow_app GTest::gtest)
    # The mux tests run a daemon of their own (mux/tests/TestDaemon.h).
    target_include_directories(afterglow_native_tests PRIVATE ${PROJECT_SOURCE_DIR}/mux/tests)
    afterglow_test_runs(afterglow_native_tests AFTERGLOW_MUX aglow-mux)
    afterglow_test_runs(afterglow_native_tests AFTERGLOW_BINARY afterglow)
    target_compile_definitions(afterglow_native_tests PRIVATE AFTERGLOW_FAKE_SSH="${CMAKE_CURRENT_SOURCE_DIR}/tests/fake-ssh.sh"
        AFTERGLOW_EXAMPLE_SHADERS="${PROJECT_SOURCE_DIR}/examples/shaders")
    # The aglow dnd twins of the kitten dnd tests and the aglow run tests of
    # session panes run the aglow of this build.
    if(AFTERGLOW_BUILD_AGLOW)
        afterglow_test_runs(afterglow_native_tests AFTERGLOW_AGLOW aglow)
    endif()
    afterglow_add_chrome(afterglow_native_tests)
endif()

# The app id matches QGuiApplication::desktopFileName, which Wayland uses to
# find the icon and group windows, and names the desktop files below.
set(AFTERGLOW_APP_ID org.phosphor_works.Afterglow)
target_compile_definitions(afterglow_app PUBLIC AFTERGLOW_VERSION="${PROJECT_VERSION}"
    AFTERGLOW_APP_ID="${AFTERGLOW_APP_ID}"
    AFTERGLOW_BUILD_DIR="${CMAKE_BINARY_DIR}"
    AFTERGLOW_BUILD_TERMINFO_DIR="${CMAKE_BINARY_DIR}/share/terminfo"
    AFTERGLOW_INSTALLED_TERMINFO_DIR="${CMAKE_INSTALL_FULL_DATADIR}/terminfo")
# The layer-shell QPA plugin is part of the phosphor build; make sure it
# exists. The native tests and the native benchmark start windows as
# afterglow does (app/Startup.h), and a build of one of them alone needs it
# too. An installed phosphor-libs (PHOSPHOR_LIBS_INSTALLED) has it installed.
if(TARGET phosphorwayland-qpa)
    add_dependencies(afterglow phosphorwayland-qpa)
    foreach(windows afterglow_native_tests afterglow_native_bench)
        if(TARGET ${windows})
            add_dependencies(${windows} phosphorwayland-qpa)
        endif()
    endforeach()
endif()
target_include_directories(afterglow_app PUBLIC src)
target_link_libraries(afterglow_app PUBLIC afterglow_shell afterglow_config afterglow_shaders afterglow_scripting afterglow_audio Afterglow::Render Afterglow::Pty Afterglow::Vt Qt6::Core Qt6::Gui
    Qt6::Concurrent Qt6::Widgets Qt6::Qml Qt6::Quick Qt6::QuickControls2 Qt6::CorePrivate Qt6::GuiPrivate Qt6::QuickPrivate
    PkgConfig::WAYLAND_CLIENT PkgConfig::XKBCOMMON PhosphorConfig::PhosphorConfig PhosphorShaders::PhosphorShaders
    PhosphorDBus::PhosphorDBus PhosphorIpc::PhosphorIpc PhosphorMcp::PhosphorMcp PhosphorScripting::PhosphorScripting
    PhosphorAnimation::PhosphorAnimation PhosphorShortcuts::PhosphorShortcuts PhosphorWayland::PhosphorWayland
    Qt6::DBus Qt6::Network KF6::WindowSystem
    # Headers of src/control/ and src/mux/ include its headers.
    Afterglow::Proto
    # The headers of src/mux/, which a window and its tests include, include
    # its headers: a pane can show a pane of a mux session. MuxClient.h also
    # includes the stream of phosphor-channel, which carries that pane.
    afterglow_mux_protocol PhosphorChannel::PhosphorChannel)
# The client of the image decoder of aglow-mux, which the panes use. Only
# Pane.cpp and ProgramImages.cpp include its header.
target_link_libraries(afterglow_app PRIVATE afterglow_mux_image)

install(TARGETS afterglow RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
# The embedded Phosphor libraries that it links are installed with it.
phosphor_install_embedded(FOR afterglow)
# Afterglow's own private libraries, beside the phosphor libraries and the
# layer-shell plugin that the phosphor-libs tree installs there itself
# (cmake/AfterglowPhosphor.cmake). They find each other in their own
# directory.
set(AFTERGLOW_PRIVATE_LIBS ${AFTERGLOW_MUX_PRIVATE_LIBS} AfterglowRender)
set_target_properties(${AFTERGLOW_PRIVATE_LIBS} PROPERTIES INSTALL_RPATH "$ORIGIN")
install(TARGETS ${AFTERGLOW_PRIVATE_LIBS} LIBRARY DESTINATION ${AFTERGLOW_PRIVATE_LIBDIR} NAMELINK_SKIP)
# License texts of what is installed: the code (GPL and LGPL), the themes
# (MIT) and the desktop files (CC0-1.0). The text of the icon's license
# comes with the icon, below.
set(AFTERGLOW_LICENSE_TEXTS GPL-3.0-or-later LGPL-2.1-or-later MIT CC0-1.0)
list(TRANSFORM AFTERGLOW_LICENSE_TEXTS PREPEND "${PROJECT_SOURCE_DIR}/LICENSES/")
list(TRANSFORM AFTERGLOW_LICENSE_TEXTS APPEND ".txt")
install(FILES ${AFTERGLOW_LICENSE_TEXTS} DESTINATION ${AFTERGLOW_LICENSEDIR})
# The notices of the code and data built into the binaries go with them:
# zlib-ng and xxHash, the image codecs and Little CMS of aglow-mux and aglow,
# and the Unicode tables of the terminal core
# (cmake/AfterglowDependencies.cmake). The phosphor-libs tree installs the
# notices of what it compiles in (Luau and Lua, jsoncons, the Wayland
# protocols) into the same directory.
afterglow_install_bundled_notices(${AFTERGLOW_LICENSEDIR})
install(DIRECTORY ${PROJECT_SOURCE_DIR}/data/shaders/ DESTINATION ${CMAKE_INSTALL_DATADIR}/${AFTERGLOW_SHADER_SUBDIR})
install(DIRECTORY ${PROJECT_SOURCE_DIR}/data/themes/ DESTINATION ${CMAKE_INSTALL_DATADIR}/${AFTERGLOW_DATA_SUBDIR}/themes)
# The bundled packages go beside the scripts directory, not in it, so that
# they do not load for every user. docs/PACKAGES.md tells how to turn one on.
# Their files are not executable, except the hooks, which agents run.
install(DIRECTORY ${PROJECT_SOURCE_DIR}/data/packages/
        DESTINATION ${CMAKE_INSTALL_DATADIR}/${AFTERGLOW_DATA_SUBDIR}/packages
        FILE_PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ
        REGEX "/hooks/[^/]+\\.sh$"
        PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
# The hooks of Agent Fleet as programs in the bindir (workspace#121, D14): the
# hook commands of an agent name them, wherever the package is. Each runs the
# hook of the installed package by a path relative to itself. The tests run
# the ones of the build tree in a prefix of their own (AgentFleetHookTest).
file(RELATIVE_PATH AFTERGLOW_BIN_TO_DATA "${CMAKE_INSTALL_FULL_BINDIR}" "${CMAKE_INSTALL_FULL_DATADIR}")
set(AFTERGLOW_BIN_TO_HOOKS "${AFTERGLOW_BIN_TO_DATA}/${AFTERGLOW_DATA_SUBDIR}/packages/agent-fleet/hooks")
foreach(AFTERGLOW_HOOK_PROGRAM aglow-agent-hook aglow-session-start)
    set(AFTERGLOW_HOOK_SCRIPT "${AFTERGLOW_BIN_TO_HOOKS}/${AFTERGLOW_HOOK_PROGRAM}.sh")
    configure_file(${PROJECT_SOURCE_DIR}/cmake/agent-fleet-program.sh.in
                   ${CMAKE_CURRENT_BINARY_DIR}/hook-programs/${AFTERGLOW_HOOK_PROGRAM} @ONLY)
    install(PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/hook-programs/${AFTERGLOW_HOOK_PROGRAM}
            DESTINATION ${CMAKE_INSTALL_BINDIR})
endforeach()
# tldr pages for the three installed programs and their subcommands. tldr
# clients read a per-user pages directory, so the README tells users to point
# that directory here, or to link these files into it.
install(DIRECTORY ${PROJECT_SOURCE_DIR}/data/tldr/ DESTINATION ${CMAKE_INSTALL_DATADIR}/${AFTERGLOW_DATA_SUBDIR}/tldr)
# Scripting: the types for editors. They do not load on their own.
install(FILES src/scripting/afterglow.d.luau DESTINATION ${CMAKE_INSTALL_DATADIR}/${AFTERGLOW_DATA_SUBDIR}/api)
# Shell completion, where each shell looks for the completions of packages.
install(FILES ${PROJECT_SOURCE_DIR}/data/completions/afterglow.bash
        DESTINATION ${CMAKE_INSTALL_DATADIR}/bash-completion/completions RENAME afterglow)
# Zsh: the directory comes from AFTERGLOW_ZSH_COMPLETION_DIR (CMakeLists.txt).
install(FILES ${PROJECT_SOURCE_DIR}/data/completions/_afterglow DESTINATION ${AFTERGLOW_ZSH_COMPLETION_INSTALL_DIR})
install(FILES ${PROJECT_SOURCE_DIR}/data/completions/afterglow.fish DESTINATION ${CMAKE_INSTALL_DATADIR}/fish/vendor_completions.d)

# Desktop integration.
install(FILES ${PROJECT_SOURCE_DIR}/data/${AFTERGLOW_APP_ID}.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
# The metainfo names the programs that the build installs: aglow only with
# AFTERGLOW_BUILD_AGLOW.
set(AFTERGLOW_METAINFO "${PROJECT_SOURCE_DIR}/data/${AFTERGLOW_APP_ID}.metainfo.xml")
if(NOT AFTERGLOW_BUILD_AGLOW)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${AFTERGLOW_METAINFO}")
    file(READ "${AFTERGLOW_METAINFO}" original)
    string(REPLACE "    <binary>aglow</binary>\n" "" metainfo "${original}")
    if(metainfo STREQUAL original)
        message(FATAL_ERROR "The line <binary>aglow</binary> was not found in ${AFTERGLOW_METAINFO}.")
    endif()
    set(AFTERGLOW_METAINFO "${CMAKE_CURRENT_BINARY_DIR}/${AFTERGLOW_APP_ID}.metainfo.xml")
    file(WRITE "${AFTERGLOW_METAINFO}" "${metainfo}")
endif()
install(FILES "${AFTERGLOW_METAINFO}" DESTINATION ${CMAKE_INSTALL_DATADIR}/metainfo)
# The icon, every size for dark and light themes, from the pinned branding
# release (cmake/AfterglowDependencies.cmake), under the application ID.
afterglow_fetch_dependency(branding)
include(${branding_SOURCE_DIR}/cmake/PhosphorBranding.cmake)
phosphor_install_brand_icons(${AFTERGLOW_APP_ID} afterglow)
# The license of the icon (CC-BY-SA-4.0), from the same release. No file of
# this repository uses it, so LICENSES/ does not hold it (REUSE).
install(FILES ${branding_SOURCE_DIR}/LICENSE DESTINATION ${AFTERGLOW_LICENSEDIR} RENAME CC-BY-SA-4.0.txt)

# The afterglow terminfo entry, compiled into the build tree for development
# runs and installed under share/terminfo.
find_program(TIC_EXECUTABLE tic)
if(TIC_EXECUTABLE)
    set(AFTERGLOW_TERMINFO_BUILD_DIR ${CMAKE_BINARY_DIR}/share/terminfo)
    add_custom_command(
        OUTPUT ${AFTERGLOW_TERMINFO_BUILD_DIR}/a/afterglow
        COMMAND ${CMAKE_COMMAND} -E make_directory ${AFTERGLOW_TERMINFO_BUILD_DIR}
        COMMAND ${TIC_EXECUTABLE} -x -o ${AFTERGLOW_TERMINFO_BUILD_DIR} ${PROJECT_SOURCE_DIR}/data/terminfo/afterglow.terminfo
        DEPENDS ${PROJECT_SOURCE_DIR}/data/terminfo/afterglow.terminfo
        COMMENT "Compiling the afterglow terminfo entry")
    add_custom_target(afterglow_terminfo ALL DEPENDS ${AFTERGLOW_TERMINFO_BUILD_DIR}/a/afterglow)
    add_dependencies(afterglow afterglow_terminfo)
    foreach(windows afterglow_native_tests afterglow_native_bench)
        if(TARGET ${windows})
            add_dependencies(${windows} afterglow_terminfo)
        endif()
    endforeach()
    install(DIRECTORY ${AFTERGLOW_TERMINFO_BUILD_DIR}/ DESTINATION ${CMAKE_INSTALL_DATADIR}/terminfo)
endif()

if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
