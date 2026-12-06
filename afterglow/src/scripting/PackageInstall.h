// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <PhosphorPackages/AppProfile.h>
#include <PhosphorPackages/LockFile.h>
#include <QFileInfo>
#include <QString>

namespace Afterglow {

/// Afterglow's profile for the package installer (phosphor-packages): the
/// script API version, the permission names, Luau and GLSL as the only code,
/// the store in the data directory, the links in the package library of the
/// user (installedLibraryPath()), and packages.lock.json in the config
/// directory of the app. They belong to the user, not to one config file.
/// @p indexes are the package indexes of Scripts.packageIndexes, each a
/// name and a URL, in order.
PhosphorPackages::AppProfile packageProfile(const QList<QPair<QString, QString>>& indexes = {});

/// The packages that `afterglow pkg add` installed, for the checks of each
/// load (workspace#148, D15): an installed package loads only while its files
/// hash to the pin of the lock file, and a library loads from the store.
struct InstalledPackages
{
    PhosphorPackages::AppProfile profile;
    PhosphorPackages::Lock lock;
    /// Why the lock file cannot be read, else empty. Then no installed
    /// package loads.
    QString error;
    /// The store directory with every link resolved, else empty.
    QString store;

    /// Whether the resolved path @p canonical is in the store: an installed
    /// package or library, also when a link from elsewhere leads to it.
    bool inStore(const QString& canonical) const
    {
        return !store.isEmpty() && canonical.startsWith(store + QLatin1Char('/'));
    }

    /// @p profile, and its lock file as it is now.
    static InstalledPackages load(const PhosphorPackages::AppProfile& profile = packageProfile());
};

} // namespace Afterglow
