// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "PackageInstall.h"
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
    /// For a package of the library that Scripts.packages turns on: the
    /// permissions that it declares and that the user has not approved. It
    /// does not load (on is false) until the user approves them.
    QStringList unapproved;
    /// Why its manifest does not load, else empty. The other fields of
    /// package are empty then.
    QString error;
    ScriptPackage package;
    /// The other copies of the ID, which this one overrides, highest first.
    QList<PackageEntry> overrides;
};

/// The directory of the package library in the user's data directory, where
/// the user installs packages: ~/.local/share/phosphor-works/afterglow/packages.
QString installedLibraryPath();

/// The word for @p origin in lists: "bundled", "installed" or "scripts".
QString originName(PackageEntry::Origin origin);

/// The packages of @p scripts and @p library, the directories of ScriptHost's
/// setSearchPaths and setLibraryPaths (lowest priority first), one entry for
/// each ID: the copy that wins it. @p states and @p approved are the enabled
/// and permissions fields of Scripts.packages. A library directory in the
/// user's data directory (@p installed) holds installed packages, the others
/// bundled ones. Sorted by ID.
/// @p profile names the store and the lock file of the installed packages,
/// as ScriptHost::packageProfile() does.
QList<PackageEntry> scanPackages(const QStringList& scripts, const QStringList& library, const QString& installed,
                                 const QHash<QString, bool>& states, const QHash<QString, QStringList>& approved,
                                 const PhosphorPackages::AppProfile& profile = packageProfile());

/// The IDs that @p states turns on, which no entry of @p packages, no
/// single-file script of the directories @p scripts, and no link that points
/// to nothing in @p scripts or @p library has. A misspelled ID or a package
/// that an upgrade removed causes one. A single-file script counts by its file
/// name only: the catalog runs no script to read its metadata.id. Sorted.
QStringList missingPackages(const QList<PackageEntry>& packages, const QStringList& scripts, const QStringList& library,
                            const QHash<QString, bool>& states);

/// The bundled packages of @p packages that are off and that @p stateFile
/// does not name yet: those that the user has not been told about. The file
/// then names every bundled package, so each one is told once, after the
/// install or the upgrade that brings it. Empty when the file cannot be
/// written: a notice that would come at each start is worse than none.
QList<PackageEntry> newBundledPackages(const QList<PackageEntry>& packages, const QString& stateFile);

/// What a permission lets a package do, in a few words for a list.
QString permissionSummary(const QString& permission);
/// The warnings for a set of permissions, one sentence each: full trust, and
/// reading together with a way to send data out. Empty when none applies.
QStringList permissionWarnings(const QStringList& permissions);

} // namespace Afterglow
