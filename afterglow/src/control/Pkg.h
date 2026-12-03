// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace Afterglow {

/// afterglow pkg ...: lists the packages and turns them on and off in the
/// config file, no GUI. @p argv[0] is "pkg".
int runPkg(int argc, char** argv);

} // namespace Afterglow
