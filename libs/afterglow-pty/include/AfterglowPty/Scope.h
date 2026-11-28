// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <AfterglowPty/afterglowpty_export.h>

#include <cstdint>
#include <string>

#include <sys/types.h>

namespace AfterglowPty {

/// Whether this build can put programs in systemd scopes: Linux, built with
/// libsystemd. Another build starts each program as before.
AFTERGLOWPTY_EXPORT bool scopesBuiltIn();

/// A new scope name of this process: @p prefix, the process ID and a number
/// that no earlier name of this process has, with ".scope". A pane that
/// starts again does not take the name of a scope that may still end.
AFTERGLOWPTY_EXPORT std::string newScopeName(const std::string& prefix);

/// Puts process @p pid in a new transient scope @p unit (a name that ends in
/// ".scope") of the systemd user manager, in the slice of this process, or
/// app.slice when this process is in none. With @p memoryMax not 0, the
/// scope has that MemoryMax in bytes, and a MemorySwapMax of 0. Its
/// OOMPolicy is continue, where the manager takes it (systemd 253 and later). Waits for the manager's job, at most
/// @p timeoutMs in all. Empty when the job is done, else why the process is
/// not in the scope: no user manager, a refused call, a job that failed or
/// did not end in time.
AFTERGLOWPTY_EXPORT std::string startScope(pid_t pid, const std::string& unit, std::uint64_t memoryMax, int timeoutMs);

} // namespace AfterglowPty
