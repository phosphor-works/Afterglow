// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <PhosphorShaders/ShaderBindings.h>

namespace AfterglowRender::Bindings {

// Afterglow's bindings above Phosphor's table (PhosphorShaders::Bindings),
// as the contract headers in data/shaders/shared declare them. Every pass
// that runs a pack's program binds them all. A pointer map binds what its
// stage declares (PointerMaps::program).

/// uPreviousText in terminal_history.glsl.
inline constexpr int PreviousText = PhosphorShaders::Bindings::kExtraBase;
/// TerminalScene in terminal_scene.glsl: object matrices for mesh passes.
inline constexpr int Scene = PreviousText + 1;
/// TerminalPanes in terminal_panes.glsl: the panes and the overview.
inline constexpr int Panes = Scene + 1;
inline constexpr int TabImage = Panes + 1;
inline constexpr int TabAtlas = TabImage + 1;
/// TerminalPaneCards in terminal_panes.glsl: a storage buffer of the cards.
inline constexpr int PaneCards = TabAtlas + 1;
/// The storage buffers of a graph pass, from here up: GraphProgram::stage()
/// declares them, one for each buffer that the pass reads
/// (GraphLimits::StoragePerPass).
inline constexpr int GraphBuffers = PaneCards + 1;
/// The GraphPass block of every stage of a graph (GraphPassUniforms), after
/// the storage buffers.
inline constexpr int GraphPass = GraphBuffers + 4;

// The headers write these numbers out: a change to Phosphor's table must
// not move them away from the GLSL.
static_assert(PreviousText == 17 && Scene == 18 && Panes == 19 && TabImage == 20 && TabAtlas == 21 && PaneCards == 22
                  && PaneCards <= PhosphorShaders::Bindings::kMaxBinding,
              "the bindings of terminal_history.glsl, terminal_scene.glsl and terminal_panes.glsl");
static_assert(GraphBuffers == 23 && GraphBuffers + 3 <= PhosphorShaders::Bindings::kMaxBinding,
              "the storage buffers of a graph: bindings 23 to 26");
static_assert(GraphPass == 27 && GraphPass <= PhosphorShaders::Bindings::kMaxBinding,
              "the GraphPass block of a graph: binding 27");

} // namespace AfterglowRender::Bindings
