# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The test isolation of phosphor-libs (cmake/PhosphorTestIsolation.cmake in
# the tree): each test gets its own XDG folders, its own HOME and a private
# session bus. QStandardPaths::setTestModeEnabled(true) writes to
# $HOME/.qttest, so a test without its own HOME writes to the real ~/.qttest.
# The tests register through phosphor_gtest_discover_tests(),
# phosphor_apply_test_isolation() and phosphor_apply_command_test_isolation().
# The root CMakeLists.txt calls phosphor_check_test_isolation() last.
#
# Include it after cmake/AfterglowPhosphor.cmake, when BUILD_TESTING is on.
# A build of aglow without aglow-mux adds no Phosphor library, so its tests
# take the module from the pinned phosphor-libs archive.
if(NOT AFTERGLOW_PHOSPHOR_LIBS_SOURCE_DIR)
    afterglow_fetch_dependency(phosphor-libs)
    set(AFTERGLOW_PHOSPHOR_LIBS_SOURCE_DIR "${phosphor-libs_SOURCE_DIR}")
endif()
include("${AFTERGLOW_PHOSPHOR_LIBS_SOURCE_DIR}/cmake/PhosphorTestIsolation.cmake")
if(NOT COMMAND phosphor_gtest_discover_tests)
    message(FATAL_ERROR "The phosphor-libs tree in ${AFTERGLOW_PHOSPHOR_LIBS_SOURCE_DIR} has no "
                        "phosphor_gtest_discover_tests(): it is older than the commit that "
                        "cmake/AfterglowDependencies.cmake pins.")
endif()
