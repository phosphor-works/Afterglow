// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#include "PackageCatalog.h"
#include "PackageInstall.h"
#include "ScriptPermissions.h"
#include <PhosphorPaths/SuiteDirectories.h>

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>
#include <QFileInfo>
#include <QMap>
#include <QSet>
#include <algorithm>

namespace Afterglow {

QString installedLibraryPath()
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + QLatin1Char('/')
        + PhosphorPaths::appPackagesSubdir();
}

QString originName(PackageEntry::Origin origin)
{
    switch (origin) {
    case PackageEntry::Origin::Bundled:
        return QStringLiteral("bundled");
    case PackageEntry::Origin::Installed:
        return QStringLiteral("installed");
    case PackageEntry::Origin::Scripts:
        break;
    }
    return QStringLiteral("scripts");
}

QList<PackageEntry> scanPackages(const QStringList& scripts, const QStringList& library, const QString& installed,
                                 const QHash<QString, bool>& states, const QHash<QString, QStringList>& approved,
                                 const PhosphorPackages::AppProfile& profile)
{
    const auto clean = [](const QString& dir) {
        return QDir::cleanPath(QFileInfo(dir).absoluteFilePath());
    };
    // Lowest priority first, as ScriptHost watches them: the library below
    // the scripts directories. A directory named twice counts where it has
    // the higher priority.
    QList<std::pair<QString, PackageEntry::Origin>> dirs;
    for (const QString& dir : library)
        dirs.append({clean(dir),
                     clean(dir) == clean(installed) ? PackageEntry::Origin::Installed : PackageEntry::Origin::Bundled});
    for (const QString& dir : scripts)
        dirs.append({clean(dir), PackageEntry::Origin::Scripts});
    QSet<QString> seen;
    for (qsizetype i = dirs.size() - 1; i >= 0; --i) {
        if (seen.contains(dirs[i].first))
            dirs.removeAt(i);
        else
            seen.insert(dirs[i].first);
    }
    // Each ID's copies, highest priority first.
    QMap<QString, QList<PackageEntry>> copies;
    const InstalledPackages installedPackages = InstalledPackages::load(profile);
    for (auto dir = dirs.crbegin(); dir != dirs.crend(); ++dir) {
        // Hidden folders are not packages, as for ScriptHost: a copy in
        // progress (afterglow pkg fork) is one.
        for (const QFileInfo& folder : QDir(dir->first).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name)) {
            const QString manifest = folder.absoluteFilePath() + QStringLiteral("/package.json");
            if (!QFileInfo::exists(manifest))
                continue;
            PackageEntry entry;
            entry.id = folder.fileName();
            entry.directory = folder.absoluteFilePath();
            entry.origin = dir->second;
            entry.error = ScriptPackage::read(manifest, entry.package, &installedPackages);
            // The ID is the name of the directory: a manifest that names
            // another does not load.
            if (entry.error.isEmpty() && entry.package.id != entry.id)
                entry.error = QStringLiteral("its id is %1, but its directory is %2").arg(entry.package.id, entry.id);
            if (!entry.error.isEmpty())
                entry.package = {};
            copies[entry.id].append(entry);
        }
    }
    QList<PackageEntry> result;
    for (auto it = copies.begin(); it != copies.end(); ++it) {
        QList<PackageEntry>& all = it.value();
        // A copy that does not load holds no ID: the next one loads.
        const auto loads = std::find_if(all.begin(), all.end(), [](const PackageEntry& entry) {
            return entry.error.isEmpty();
        });
        PackageEntry winner = loads == all.end() ? all.front() : *loads;
        all.erase(loads == all.end() ? all.begin() : loads);
        winner.overrides = all;
        // A package of the store is installed, also through a link from a
        // scripts directory: its grant is enforced, as ScriptHost does.
        const bool fromLibrary = winner.origin != PackageEntry::Origin::Scripts
            || installedPackages.inStore(QFileInfo(winner.directory).canonicalFilePath());
        winner.on = winner.error.isEmpty() && states.value(winner.id, !fromLibrary);
        // As ScriptHost: a package of the library waits for the approval of
        // each permission that it declares.
        if (winner.on && fromLibrary) {
            winner.unapproved = unapprovedPermissions(winner.package, approved.value(winner.id));
            winner.on = winner.unapproved.isEmpty();
        }
        result.append(winner);
    }
    return result;
}

QStringList missingPackages(const QList<PackageEntry>& packages, const QStringList& scripts, const QStringList& library,
                            const QHash<QString, bool>& states)
{
    // The IDs of the directories, with the filters of ScriptHost's scan: a
    // single-file script of a scripts directory (not a .d.luau), and a link
    // that points to nothing in any directory, which ScriptHost reports as a
    // load error, not as missing.
    QSet<QString> present;
    for (const PackageEntry& entry : packages)
        present.insert(entry.id);
    for (const QString& dir : scripts) {
        for (const QFileInfo& file :
             QDir(dir).entryInfoList({QStringLiteral("*.luau")}, QDir::Files | QDir::System, QDir::Name))
            if (!file.fileName().endsWith(QLatin1String(".d.luau")))
                present.insert(file.completeBaseName());
    }
    for (const QString& dir : scripts + library) {
        for (const QFileInfo& folder :
             QDir(dir).entryInfoList(QDir::Dirs | QDir::System | QDir::NoDotAndDotDot, QDir::Name))
            if (folder.isSymLink() && !folder.exists() && !folder.fileName().endsWith(QLatin1String(".luau")))
                present.insert(folder.fileName());
    }
    QStringList missing;
    for (auto it = states.cbegin(); it != states.cend(); ++it)
        if (it.value() && !present.contains(it.key()))
            missing << it.key();
    missing.sort();
    return missing;
}

QList<PackageEntry> newBundledPackages(const QList<PackageEntry>& packages, const QString& stateFile)
{
    QStringList known;
    if (QFile file(stateFile); file.open(QIODevice::ReadOnly)) {
        const QJsonArray seen =
            QJsonDocument::fromJson(file.read(64 * 1024)).object().value(QStringLiteral("seen")).toArray();
        for (const QJsonValue& id : seen)
            known << id.toString();
    }
    QStringList bundled;
    QList<PackageEntry> fresh;
    for (const PackageEntry& entry : packages) {
        // Overridden or not: the bundled copy is what Afterglow brings.
        bool isBundled = entry.origin == PackageEntry::Origin::Bundled;
        for (const PackageEntry& copy : entry.overrides)
            isBundled = isBundled || copy.origin == PackageEntry::Origin::Bundled;
        if (!isBundled)
            continue;
        bundled << entry.id;
        if (!known.contains(entry.id) && !entry.on)
            fresh << entry;
    }
    // The IDs that an upgrade removed stay: a downgrade and an upgrade
    // again does not tell about a package twice.
    for (const QString& id : std::as_const(known))
        if (!bundled.contains(id))
            bundled << id;
    bundled.sort();
    known.sort();
    if (bundled == known)
        return fresh;
    QDir().mkpath(QFileInfo(stateFile).absolutePath());
    QSaveFile file(stateFile);
    if (!file.open(QIODevice::WriteOnly)
        || file.write(
               QJsonDocument(QJsonObject{{QStringLiteral("seen"), QJsonArray::fromStringList(bundled)}}).toJson())
            < 0
        || !file.commit())
        return {};
    return fresh;
}

QString permissionSummary(const QString& permission)
{
    static const QHash<QString, QString> Summaries{
        {QStringLiteral("terminal.read"), QStringLiteral("Reads the text of panes and the commands that you run")},
        {QStringLiteral("terminal.input"), QStringLiteral("Types into panes")},
        {QStringLiteral("process"), QStringLiteral("Runs programs")},
        {QStringLiteral("files.read"), QStringLiteral("Reads files")},
        {QStringLiteral("open_url"), QStringLiteral("Opens links and writes the clipboard")},
        {QStringLiteral("mux"), QStringLiteral("Starts, shows and ends mux sessions")},
        {QStringLiteral("mux.agent"), QStringLiteral("Starts agent sessions")},
        {QStringLiteral("remote"), QStringLiteral("Has commands that programs on remote hosts can run")},
    };
    return Summaries.value(permission);
}

QStringList permissionWarnings(const QStringList& permissions)
{
    QStringList warnings;
    const bool fullTrust =
        permissions.contains(QStringLiteral("process")) || permissions.contains(QStringLiteral("terminal.input"));
    if (fullTrust)
        warnings << QStringLiteral("This package can run any program as you.");
    if (permissions.contains(QStringLiteral("terminal.read"))
        && (fullTrust || permissions.contains(QStringLiteral("open_url"))))
        warnings << QStringLiteral("This package can send what you type and see to another place.");
    return warnings;
}

} // namespace Afterglow
