// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QStringList>

namespace Afterglow {

struct ScriptPackage;

/// What a script may do with the host API: all of it (full trust), or only
/// what its permissions cover.
struct PermissionGrant
{
    bool fullTrust = true;
    /// The permissions that it has, in the order of packagePermissionNames():
    /// all of them for full trust.
    QStringList permissions;
    bool allows(const QString& permission) const
    {
        return fullTrust || permissions.contains(permission);
    }
    bool operator==(const PermissionGrant&) const = default;
};

/// The grant of a single-file script: full trust. A single file declares no
/// permissions.
PermissionGrant fullTrust();

/// The grant of @p package. A package of the library (@p library: bundled or
/// installed) has the permissions that its manifest declares, and no other.
/// A package of a scripts directory has them too when its manifest has a
/// permissions field, else full trust.
PermissionGrant packageGrant(const ScriptPackage& package, bool library);

} // namespace Afterglow
