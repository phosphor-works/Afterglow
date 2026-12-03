// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#include "PackageCatalog.h"
#include <QDir>
#include <QFileInfo>
#include <QMap>
#include <QSet>
#include <algorithm>

namespace Afterglow {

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
                                 const QHash<QString, bool>& states)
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
            entry.error = ScriptPackage::read(manifest, entry.package);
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
        const bool fromLibrary = winner.origin != PackageEntry::Origin::Scripts;
        winner.on = winner.error.isEmpty() && states.value(winner.id, !fromLibrary);
        result.append(winner);
    }
    return result;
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
