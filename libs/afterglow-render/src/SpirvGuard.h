// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <AfterglowRender/afterglowrender_export.h>

#include <QByteArray>
#include <QString>

#include <cstdint>
#include <optional>

namespace AfterglowRender {

/// What guardSpirv() changed, for the tests.
struct SpirvGuardStats
{
    int loops = 0; ///< loop headers that got the counter check
    int clamps = 0; ///< access chain indices that got a clamp
};

/// The guard pass of script graph stages (render graph RFC, 9.4 and 9.5).
///
/// Loops: each invocation has one counter for all the loops of the stage, a
/// Private variable that starts at zero. Each loop header adds one to it, and
/// the loop ends at its merge block once the counter reaches @p loopLimit.
/// So an invocation runs at most @p loopLimit loop iterations in all, in any
/// nesting and across function calls, and every loop is finite.
///
/// Indices: each index of an access chain into an array, a vector or a
/// matrix is clamped to the last element, unless it is a constant inside a
/// fixed size. A runtime array takes its length from OpArrayLength. An index
/// out of range, negative ones too, then reads or writes the last element,
/// which is defined, where the device gives no robust buffer access.
///
/// @p spirv is a SPIR-V module in the byte order of this host, as
/// QShaderBaker makes it. Returns the guarded module, or nullopt with
/// @p error for a module that the pass cannot guard: such a stage must not
/// run.
AFTERGLOWRENDER_EXPORT std::optional<QByteArray> guardSpirv(const QByteArray& spirv, std::uint32_t loopLimit,
                                                            QString* error, SpirvGuardStats* stats = nullptr);

} // namespace AfterglowRender
