# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: LGPL-2.1-or-later

find_package(GTest REQUIRED)

# The Render, FontRendering and PopupRender tests draw through the real
# Vulkan pipeline into offscreen images. They skip without a Wayland display
# or without a Vulkan 1.2 device (a software driver such as lavapipe is
# one). On a machine with Vulkan, a device that cannot be made fails them.
# The Snapshot, SnapshotCursor, SnapshotImages, Bidi, Fonts, GlyphCache,
# ShaderGeometry, Readback, the Graph tests of the spec, the GLSL and the
# compile, the guard pass tests, the compile worker tests and the GPU time
# policy tests run everywhere.
add_executable(afterglow_render_tests RenderTest.cpp BidiTest.cpp GraphTest.cpp GuardTest.cpp CompileTest.cpp
    GraphTimeTest.cpp
    GpuTestDevice.h)
# The guard tests bake their corpus with QShaderBaker.
target_link_libraries(afterglow_render_tests PRIVATE Afterglow::Render Qt6::Gui Qt6::ShaderToolsPrivate GTest::gtest)
set_target_properties(afterglow_render_tests PROPERTIES AUTOMOC OFF)
# The readback object of graphs is private: a test drops its owner inside a
# frame, which a whole frame of the renderer never does. The guard pass is
# private too: its tests run it on SPIR-V of their own.
target_include_directories(afterglow_render_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src)
# Strings as the renderer builds them: no QString from a bare const char*.
# The overlay transition pack and a pane effects pack, as they ship.
target_compile_definitions(afterglow_render_tests PRIVATE
    AFTERGLOW_OVERLAY_FADE_PACK="${PROJECT_SOURCE_DIR}/data/shaders/overlay-fade/effect.frag"
    AFTERGLOW_PLAIN_PANES_PACK="${PROJECT_SOURCE_DIR}/data/shaders/plain-panes/effect.frag"
    AFTERGLOW_SHARED_SHADERS="${PROJECT_SOURCE_DIR}/data/shaders/shared")

include(GoogleTest)
# Each test process makes its own Vulkan device, with buffers of up to the
# 256 MiB budget of a pack. Several at once ran out of device memory under
# ctest -j, beside the desktop's own use of the GPU: the GPU tests take turns.
# The lock covers every test of the binary, the few that draw nothing too:
# they take milliseconds. A test that hangs on the GPU gives the lock back
# at its timeout; one takes about a second.
gtest_discover_tests(afterglow_render_tests PROPERTIES RESOURCE_LOCK gpu LABELS gpu TIMEOUT 60)
