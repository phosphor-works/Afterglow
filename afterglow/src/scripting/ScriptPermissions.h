// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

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

/// The permissions that @p package declares and that @p approved, those that
/// the user approved in Scripts.packages, does not have: a package of the
/// library loads only when there are none (workspace#121, D4 and D13).
QStringList unapprovedPermissions(const ScriptPackage& package, const QStringList& approved);

/// The permission map of the host API: what each effect, generic action and
/// handler needs. Every kind of effect, every action and every handler is in
/// it, also those that need nothing: a test fails for one that is not, so a
/// new API cannot skip the check.
namespace ScriptPermissions {

/// The permissions that @p effect needs, as ScriptHost checked and rebuilt
/// it: some kinds need more with some fields (a launch with a command). Empty
/// when it needs none. An unknown kind needs every permission.
QStringList ofEffect(const QVariantMap& effect);
/// The kinds of effects that the map has.
QStringList effects();
/// The permissions that the generic action @p token needs. An unknown token
/// needs every permission: Control refuses it anyway.
QStringList ofAction(const QString& token);
/// The action tokens that the map has.
QStringList actions();
/// The permission without which a script does not get @p handler called, or
/// empty for none.
QString ofHandler(const QString& handler);
/// Whether the map has @p handler.
bool hasHandler(const QString& handler);
/// The arguments of a call of @p function for a script without
/// terminal.read: with the command lines that shell integration reports
/// blanked, in each pane record (its command) and in on_command_started and
/// on_command_finished, and the value of on_user_var blanked.
QVariantList withoutCommandLines(const QString& function, QVariantList args);

} // namespace ScriptPermissions

} // namespace Afterglow
