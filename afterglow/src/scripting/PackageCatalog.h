// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "ScriptPackage.h"
#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>

namespace Afterglow {

/// The packages that Afterglow finds in the scripts directories and in the
/// package library, with the rules of ScriptHost: which copy of an ID wins,
/// and whether Scripts.packages turns it on. It reads the manifests only and
/// runs no script, for `afterglow pkg` and the Packages dialog.
struct PackageEntry
{
    enum class Origin {
        Bundled, ///< the package library in a system data directory
        Installed, ///< the package library in the user's data directory
        Scripts, ///< a scripts directory
    };
    QString id; ///< the name of its directory
    QString directory;
    Origin origin = Origin::Scripts;
    /// Whether it loads with the Scripts.packages that the catalog got. Only
    /// the copy that wins its ID loads.
    bool on = false;
    /// Why its manifest does not load, else empty. The other fields of
    /// package are empty then.
    QString error;
    ScriptPackage package;
    /// The other copies of the ID, which this one overrides, highest first.
    QList<PackageEntry> overrides;
};

/// The word for @p origin in lists: "bundled", "installed" or "scripts".
QString originName(PackageEntry::Origin origin);

/// The packages of @p scripts and @p library, the directories of ScriptHost's
/// setSearchPaths and setLibraryPaths (lowest priority first), one entry for
/// each ID: the copy that wins it. @p states is Scripts.packages. A library
/// directory in the user's data directory (@p installed) holds installed
/// packages, the others bundled ones. Sorted by ID.
QList<PackageEntry> scanPackages(const QStringList& scripts, const QStringList& library, const QString& installed,
                                 const QHash<QString, bool>& states);

/// What a permission lets a package do, in a few words for a list.
QString permissionSummary(const QString& permission);
/// The warnings for a set of permissions, one sentence each: full trust, and
/// reading together with a way to send data out. Empty when none applies.
QStringList permissionWarnings(const QStringList& permissions);

} // namespace Afterglow
