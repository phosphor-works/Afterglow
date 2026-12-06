// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#include "PackageInstall.h"
#include "PackageCatalog.h"
#include "ScriptPackage.h"
#include <PhosphorPaths/SuiteDirectories.h>
#include <QCryptographicHash>

namespace Afterglow {

PhosphorPackages::AppProfile packageProfile(const QString& indexUrl)
{
    PhosphorPackages::AppProfile profile;
    profile.appName = QStringLiteral("afterglow");
    profile.apiVersion = ScriptApiVersion;
    profile.permissionNames = packagePermissionNames();
    // workspace#148, D6: the code of a package is Luau and GLSL. A data file
    // of any other type installs, and a script reads it only through the host
    // API, in its own package directory.
    profile.codeSuffixes = {QStringLiteral(".luau"), QStringLiteral(".glsl"), QStringLiteral(".frag"),
                            QStringLiteral(".vert")};
    profile.storeDir = PhosphorPaths::appDataDir() + QStringLiteral("/package-store");
    profile.linkDir = installedLibraryPath();
    profile.lockFile = PhosphorPaths::appPackagesLockFile();
    // Scripts.packageIndex, and the copy of its last read for offline use.
    profile.indexUrl = indexUrl;
    // One copy for each index URL: the copy of one index never stands in
    // for another.
    if (!indexUrl.isEmpty())
        profile.indexCache = PhosphorPaths::appCacheDir()
            + QStringLiteral("/package-index-%1.json")
                  .arg(QString::fromLatin1(
                      QCryptographicHash::hash(indexUrl.toUtf8(), QCryptographicHash::Sha256).toHex().left(16)));
    return profile;
}

InstalledPackages InstalledPackages::load(const PhosphorPackages::AppProfile& profile)
{
    InstalledPackages installed;
    installed.profile = profile;
    installed.error = PhosphorPackages::Lock::read(installed.profile.lockFile, installed.lock);
    installed.store = QFileInfo(installed.profile.storeDir).canonicalFilePath();
    return installed;
}

} // namespace Afterglow
