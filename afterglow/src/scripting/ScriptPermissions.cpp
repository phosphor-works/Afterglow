// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ScriptPermissions.h"
#include "ScriptPackage.h"

namespace Afterglow {

PermissionGrant fullTrust()
{
    return {true, packagePermissionNames()};
}

PermissionGrant packageGrant(const ScriptPackage& package, bool library)
{
    if (!library && !package.declaresPermissions)
        return fullTrust();
    PermissionGrant grant{false, {}};
    for (const QString& permission : packagePermissionNames())
        if (package.permissions.contains(permission))
            grant.permissions << permission;
    return grant;
}

} // namespace Afterglow
