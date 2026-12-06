// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QByteArray>
#include <QHash>
#include <QList>
#include <QMap>
#include <QVariantMap>
#include <QStringList>

namespace Afterglow {
struct InstalledPackages;
/// A command of a script: `aglow run ID NAME`, a palette entry, a keybinding.
struct ScriptCommand
{
    QString script; ///< the script's id
    QString name;
    QString summary;
    QString usage; ///< the arguments, for help: "DIR [LAYOUT]"
    QString palette; ///< the palette and menu title, empty when it is in neither
    bool input = false; ///< gets the client's stdin
    bool runtime = false; ///< added by afterglow.set_commands, not the manifest
    bool remote = false; ///< `aglow run` on a remote host can run it (Terminal.sshRemoteCommands)
    QString token() const
    {
        return script + QLatin1Char('.') + name;
    }
    /// The palette title, else "<script> <name>": the title of its notifications.
    QString title() const
    {
        return palette.isEmpty() ? script + QLatin1Char(' ') + name : palette;
    }
    bool operator==(const ScriptCommand&) const = default;
};
/// The limits of the commands field (package.json, metadata) and of set_commands.
inline constexpr int MaxScriptCommands = 64;
inline constexpr int MaxCommandText = 512; ///< UTF-16 units of a summary, usage or palette title
/// Checks a commands table, name to fields. Returns an error, or empty.
QString readCommands(const QVariant& table, QList<ScriptCommand>& out);

/// The permissions that a package can declare in package.json, in the order
/// that lists show them. Afterglow shows them when the user turns a package
/// on, and holds the package to them (ScriptPermissions).
QStringList packagePermissionNames();
/// The version of the script API: api_version of a manifest, and
/// afterglow.host.api.
inline constexpr int ScriptApiVersion = 1;
/// The limits of the text fields of a manifest, in UTF-16 units.
inline constexpr int MaxPackageName = 64;
inline constexpr int MaxPackageText = 512; ///< a description, or the reason of a permission

/// A bounded, local package snapshot. Modules and vendored dependencies run in one sandbox.
struct ScriptPackage
{
    QString id;
    QString version;
    /// The name and the description that the lists of packages show. Empty
    /// when the manifest has none.
    QString name;
    QString description;
    /// The permissions that the manifest declares (packagePermissionNames),
    /// each with the reason that its author gives.
    QMap<QString, QString> permissions;
    /// Whether the manifest has a permissions field, also an empty one.
    bool declaresPermissions = false;
    int stateVersion = 1;
    QVariantMap config;
    QVariantMap assets;
    QByteArray source;
    QStringList watched;
    /// Shader packs the package ships, each declaring the id "<package>.<pack>".
    /// The shader library reads the directory itself, and also checks that id.
    QString shaderDirectory;
    QStringList shaderPacks;
    /// The canonical directories of the package tree: the package, and each
    /// library from the store. The package reads its data files there with
    /// read_file and read_bytes, without files.read (workspace#148, D6).
    QStringList directories;
    /// The directory of each library that the package requires, by ID.
    QVariantMap libraries;
    /// Shader settings it suggests: a Shaders key and one of its pack names.
    QVariantMap suggests;
    /// Pulse effects its packs draw, by name: afterglow.pulse(pane, name).
    QHash<QString, int> pulses;
    /// Its commands (package.json "commands"), without the script id.
    QList<ScriptCommand> commands;
    /// Where each module's source starts in the generated chunk, for error positions.
    struct Module
    {
        int line;
        int lines;
        QString file; ///< relative to the package directory
        qsizetype offset; ///< the bytes of its source in source
        qsizetype size;
    };
    QList<Module> modules;
    /// The files that the read read, each with its stamp from before it read it.
    QList<QPair<QString, QByteArray>> stamps;
    /// Reads the package of @p manifest. With @p installed, a package of the
    /// store loads only while its files hash to the pin of the lock file, and
    /// a dependency with a source loads the library that the lock file pins.
    /// Each file that the read reads must have the hash of the checked tree.
    static QString read(const QString& manifest, ScriptPackage& result, const InstalledPackages* installed = nullptr);
    /// Whether every file that the read read is still the revision that it
    /// read. A checkout that changes the files one by one, during the read,
    /// would load a mix of two revisions.
    bool unchanged() const;
    /// @p message with positions in the generated chunk named by module file and line.
    static QString locate(const QList<Module>& modules, const QString& message);
};
}
