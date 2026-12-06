// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "Pkg.h"

#include "config/Settings.h"
#include "scripting/PackageCatalog.h"
#include "scripting/PackageInstall.h"
#include "scripting/ScriptHost.h"
#include "scripting/ScriptNames.h"

#include <PhosphorPackages/Installer.h>
#include <PhosphorPackages/Source.h>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <system_error>
#include <unistd.h>

namespace Afterglow {

namespace {

const char* const Usage = R"(Usage: afterglow pkg <command> [options]

Lists the packages that Afterglow finds, and turns them on and off. A package
of the package library loads only when it is on: Afterglow bundles some, and
you install others in ~/.local/share/phosphor-works/afterglow/packages. A
package in a scripts directory loads unless it is off. The commands write
Scripts.packages in config.json, and a running Afterglow follows at once.

Commands:
  list                List the packages: the state, the version and the
                      origin of each, and the copies that one overrides.
                      An ID that Scripts.packages turns on, but that no
                      package or script has, shows as missing.
  info ID             Show a package: its description, its permissions, its
                      commands and options, and its directory.
  enable ID [--yes]   Turn a package on. When it declares permissions, show
                      them and ask first. --yes does not ask.
  disable ID          Turn a package off. An ID that no package has turns
                      off the single-file script with that ID.
  path ID             Print the directory of the copy of ID that loads.
  fork ID             Copy a bundled or installed package into the scripts
                      directory beside config.json, to change it, and print
                      the directory of the copy. The copy overrides the
                      package and keeps its state, on or off.
  unfork ID [--yes]   Remove the copy that fork made, and your changes in
                      it, after a question. --yes does not ask. The package
                      of the library is used again.

Install packages by their source or by their ID in a package index:
  add SOURCE [--version RANGE] [--replace] [--yes]
                      Install the package at SOURCE, with the libraries
                      that it requires, and turn it on. SOURCE is the ID
                      of a package of a package index, NAME/ID for the
                      index NAME, gh:OWNER/REPOSITORY, git+https://HOST/PATH,
                      git+file:///PATH, or an https or file URL of a .tar.gz,
                      .tgz, .tar.xz, .tar.zst, .tar.bz2, .tar or .zip
                      archive. A Git source installs its highest tag vX.Y.Z
                      in RANGE (by default any version). When a package
                      declares permissions that you have not approved, it
                      shows them and asks first. --yes does not ask. A
                      package with the ID of an installed package from
                      another source needs --replace, and asks again about
                      each permission.
  update [ID] [--yes] Update ID, or each package that add installed, to the
                      highest version in its range. A new permission asks
                      again.
  remove ID           Remove a package that add installed, and the libraries
                      that nothing else requires.
  rollback            Go back to the packages before the last add, update,
                      remove or rollback.
  sync                Install what packages.lock.json names, at the commits
                      and hashes that it pins. With every version in the
                      store already, it uses no network.
  verify              Check the files of each installed package against the
                      tree hash that packages.lock.json pins.
  search [WORDS]      List the packages of the package indexes whose ID,
                      name or description holds each word, with the index
                      of each. add ID installs a package of an index by its
                      ID, and add NAME/ID chooses the index NAME.
  index list          Show the package indexes of Scripts.packageIndexes.
  index add NAME URL [--first]
                      Add a package index: a short name and the https or
                      file URL of its index.json. --first puts it first.
  index remove NAME   Remove a package index.

Each command takes --config FILE: the config file to read and write, as
afterglow --config takes it. Its scripts directory is beside it. By default,
~/.config/phosphor-works/afterglow/config.json. The installed packages, their
store and packages.lock.json in ~/.config/phosphor-works/afterglow are the
same for every config file.
)";

/// @p text with each control character as '?': a directory name can hold any.
QByteArray shown(QString text)
{
    for (QChar& c : text)
        if (unprintable(c))
            c = QLatin1Char('?');
    return text.toLocal8Bit();
}

int usage(const QString& message = {})
{
    if (!message.isEmpty())
        std::fprintf(stderr, "afterglow pkg: %s\n\n", shown(message).constData());
    std::fputs(Usage, stderr);
    return 2;
}

void print(const QString& line)
{
    std::fputs(shown(line).constData(), stdout);
    std::fputc('\n', stdout);
}

int fail(const QString& command, const QString& message)
{
    std::fprintf(stderr, "afterglow pkg %s: %s\n", qPrintable(command), shown(message).constData());
    return 1;
}

/// The question on stderr. False when the answer is not yes, or when stdin
/// is not a terminal to ask on.
bool ask(const QString& question)
{
    std::fprintf(stderr, "%s [y/N] ", shown(question).constData());
    std::fflush(stderr);
    std::string answer;
    return std::getline(std::cin, answer) && (answer == "y" || answer == "Y" || answer == "yes");
}

struct Args
{
    QString command;
    QString id;
    QString config;
    QString range;
    /// The words of a command that takes words, one for each argument.
    QStringList words;
    bool yes = false;
    bool replace = false;
    bool first = false;
};

/// The settings, the directories of ScriptHost for that config file, and
/// what they hold.
class Packages
{
public:
    explicit Packages(const QString& config)
        : m_store(std::make_unique<SettingsStore>(config))
        , m_scriptsDirectory(QFileInfo(config).absolutePath() + QStringLiteral("/scripts"))
    {
    }

    const QList<PackageEntry>& all() const
    {
        scan();
        return m_packages;
    }
    /// The IDs that Scripts.packages turns on, which nothing has.
    const QStringList& missing() const
    {
        scan();
        return m_missing;
    }
    const PackageEntry* find(const QString& id) const
    {
        for (const PackageEntry& entry : all())
            if (entry.id == id)
                return &entry;
        return nullptr;
    }
    /// Reads the packages again, after a command changed them.
    void rescan()
    {
        m_scanned = false;
    }
    bool scriptsOn() const
    {
        return m_store->settings().scripts;
    }
    QString scriptsDirectory() const
    {
        return m_scriptsDirectory;
    }
    QString configPath() const
    {
        return m_store->path();
    }
    /// Writes Scripts.packages.<id>.enabled, and keeps the other fields of
    /// the entry. With @p approved, also the permissions that the user approved.
    bool setOn(const QString& id, bool on, const std::optional<QStringList>& approved = {})
    {
        return m_store->setPackageEnabled(id, on, approved);
    }
    bool isOn(const QString& id) const
    {
        return m_store->settings().scriptPackages.value(id, false);
    }
    QStringList approved(const QString& id) const
    {
        return m_store->settings().scriptPackagePermissions.value(id);
    }
    /// The installer profile, with the package indexes of
    /// Scripts.packageIndexes.
    PhosphorPackages::AppProfile profile() const
    {
        QList<QPair<QString, QString>> list;
        for (const Settings::PackageIndex& index : m_store->settings().scriptPackageIndexes)
            list.append({index.name, index.url});
        return packageProfile(list);
    }
    /// The valid indexes, as read() keeps them.
    QList<Settings::PackageIndex> indexes() const
    {
        return m_store->settings().scriptPackageIndexes;
    }
    /// Scripts.packageIndexes as the file holds it, with the entries that
    /// read() leaves out.
    QVariantList indexEntries() const
    {
        return m_store->persisted(QStringLiteral("Scripts"), QStringLiteral("packageIndexes")).toList();
    }
    bool setIndexEntries(const QVariantList& entries)
    {
        return m_store->setPackageIndexes(entries);
    }

private:
    /// The scan, on the first use: it hashes each installed package, which
    /// the commands of the installer do not need.
    void scan() const
    {
        if (m_scanned)
            return;
        m_scanned = true;
        // As Application sets them: the scripts directory beside the config
        // file has the highest priority.
        QStringList scripts = ScriptHost::defaultSearchPaths();
        scripts.last() = m_scriptsDirectory;
        m_packages = scanPackages(scripts, ScriptHost::defaultLibraryPaths(), installedLibraryPath(),
                                  m_store->settings().scriptPackages, m_store->settings().scriptPackagePermissions);
        m_missing =
            missingPackages(m_packages, scripts, ScriptHost::defaultLibraryPaths(), m_store->settings().scriptPackages);
    }

    std::unique_ptr<SettingsStore> m_store;
    QString m_scriptsDirectory;
    mutable bool m_scanned = false;
    mutable QList<PackageEntry> m_packages;
    mutable QStringList m_missing;
};

/// The note for a command that changes a state while no script loads.
void noteScriptsOff(const Packages& packages)
{
    if (!packages.scriptsOn())
        std::fputs("Scripts are off (Scripts.enabled is false): no package loads until you turn them on.\n", stderr);
}

QString describe(const PackageEntry& copy)
{
    return QStringLiteral("%1 %2").arg(originName(copy.origin),
                                       copy.error.isEmpty() ? copy.package.version : QStringLiteral("(invalid)"));
}

int list(const Args&, Packages& packages)
{
    noteScriptsOff(packages);
    if (packages.all().isEmpty() && packages.missing().isEmpty()) {
        print(QStringLiteral("No packages."));
        return 0;
    }
    struct Row
    {
        QString id, state, version, origin, notes;
    };
    QList<Row> rows{{QStringLiteral("ID"), QStringLiteral("STATE"), QStringLiteral("VERSION"), QStringLiteral("ORIGIN"),
                     QStringLiteral("NOTES")}};
    for (const PackageEntry& entry : packages.all()) {
        QStringList notes;
        for (const PackageEntry& copy : entry.overrides)
            notes << QStringLiteral("overrides %1").arg(describe(copy));
        if (!entry.error.isEmpty())
            notes << entry.error;
        rows.append({entry.id,
                     !entry.error.isEmpty()            ? QStringLiteral("invalid")
                         : entry.on                    ? QStringLiteral("on")
                         : !entry.unapproved.isEmpty() ? QStringLiteral("needs-approval")
                                                       : QStringLiteral("off"),
                     entry.error.isEmpty() ? entry.package.version : QStringLiteral("-"), originName(entry.origin),
                     notes.join(QStringLiteral("; "))});
    }
    // After an upgrade that removed a package that was on, the entry stays
    // in the config file and turns on nothing. In the order of the IDs.
    for (const QString& id : packages.missing())
        // afterglow pkg disable takes only a valid ID: another one needs an
        // edit of the config file.
        rows.append({id, QStringLiteral("missing"), QStringLiteral("-"), QStringLiteral("-"),
                     validScriptId(id)
                         ? QStringLiteral("Scripts.packages turns it on, but no package or script has the ID")
                         : QStringLiteral("Scripts.packages turns it on, but it is not a valid ID. Remove "
                                          "the entry from the config file")});
    std::sort(rows.begin() + 1, rows.end(), [](const Row& a, const Row& b) {
        return a.id < b.id;
    });
    qsizetype widths[4] = {};
    for (const Row& row : rows) {
        widths[0] = std::max(widths[0], row.id.size());
        widths[1] = std::max(widths[1], row.state.size());
        widths[2] = std::max(widths[2], row.version.size());
        widths[3] = std::max(widths[3], row.origin.size());
    }
    for (const Row& row : rows)
        print((row.id.leftJustified(widths[0]) + QStringLiteral("  ") + row.state.leftJustified(widths[1])
               + QStringLiteral("  ") + row.version.leftJustified(widths[2]) + QStringLiteral("  ")
               + row.origin.leftJustified(widths[3]) + QStringLiteral("  ") + row.notes)
                  .trimmed());
    return 0;
}

/// The permissions of @p package, each with its summary and the reason of
/// its author, and the warnings that they call for.
void printPermissions(const QMap<QString, QString>& permissions, FILE* to)
{
    if (permissions.isEmpty()) {
        std::fputs("Permissions: none declared\n", to);
        return;
    }
    std::fputs("Permissions:\n", to);
    qsizetype width = 0;
    for (auto it = permissions.cbegin(); it != permissions.cend(); ++it)
        width = std::max(width, it.key().size());
    // In the order of packagePermissionNames, which goes from reading to
    // running programs.
    for (const QString& name : packagePermissionNames()) {
        if (!permissions.contains(name))
            continue;
        std::fprintf(to, "  %s  %s\n  %s  %s\n", shown(name.leftJustified(width)).constData(),
                     shown(permissionSummary(name)).constData(), QByteArray(width, ' ').constData(),
                     shown(permissions.value(name)).constData());
    }
    for (const QString& warning : permissionWarnings(permissions.keys()))
        std::fprintf(to, "%s\n", shown(warning).constData());
}

/// The error for an ID that no package has.
int notFound(const Args& args, const Packages& packages)
{
    if (packages.missing().contains(args.id))
        return fail(args.command,
                    QStringLiteral("no package or script has the ID %1, but Scripts.packages turns it on. The ID "
                                   "may be misspelled, or an upgrade may have removed the package. "
                                   "afterglow pkg disable %1 turns the entry off")
                        .arg(args.id));
    return fail(args.command, QStringLiteral("no package has the ID %1. afterglow pkg list shows them").arg(args.id));
}

int info(const Args& args, Packages& packages)
{
    const PackageEntry* entry = packages.find(args.id);
    if (!entry)
        return notFound(args, packages);
    const ScriptPackage& package = entry->package;
    print(entry->error.isEmpty() ? QStringLiteral("%1 %2").arg(entry->id, package.version) : entry->id);
    if (!package.name.isEmpty())
        print(QStringLiteral("Name: ") + package.name);
    if (!package.description.isEmpty())
        print(QStringLiteral("Description: ") + package.description);
    const bool fromLibrary = entry->origin != PackageEntry::Origin::Scripts;
    print(QStringLiteral("State: ")
          + (!entry->error.isEmpty() ? QStringLiteral("invalid: ") + entry->error
                 : entry->on         ? QStringLiteral("on")
                 : !entry->unapproved.isEmpty()
                 ? QStringLiteral("needs approval (it waits for the approval of %1: afterglow pkg enable asks for it)")
                       .arg(entry->unapproved.join(QStringLiteral(", ")))
                 : fromLibrary ? QStringLiteral("off (a package of the library loads only when it is on)")
                               : QStringLiteral("off (Scripts.packages turns it off)")));
    print(QStringLiteral("Origin: ") + originName(entry->origin));
    print(QStringLiteral("Directory: ") + entry->directory);
    for (const PackageEntry& copy : entry->overrides)
        print(QStringLiteral("Overrides: %1 in %2").arg(describe(copy), copy.directory));
    if (!entry->error.isEmpty())
        return 0;
    std::fflush(stdout);
    printPermissions(package.permissions, stdout);
    QStringList commands;
    for (const ScriptCommand& command : package.commands)
        commands << command.name;
    if (!commands.isEmpty())
        print(QStringLiteral("Commands: ") + commands.join(QStringLiteral(", ")));
    if (!package.config.isEmpty())
        print(QStringLiteral("Options: ") + package.config.keys().join(QStringLiteral(", ")));
    QStringList packs;
    for (const QString& pack : package.shaderPacks)
        packs << package.id + QLatin1Char('.') + pack;
    if (!packs.isEmpty())
        print(QStringLiteral("Shader packs: ") + packs.join(QStringLiteral(", ")));
    return 0;
}

int enable(const Args& args, Packages& packages)
{
    const PackageEntry* entry = packages.find(args.id);
    if (!entry)
        return notFound(args, packages);
    if (!entry->error.isEmpty())
        return fail(args.command, QStringLiteral("%1 does not load: %2").arg(args.id, entry->error));
    if (entry->on) {
        print(QStringLiteral("%1 is on.").arg(args.id));
        noteScriptsOff(packages);
        return 0;
    }
    // A bundled package is trusted as Afterglow is: one question, with
    // what it declares (workspace#121, D4). An update that declares a new
    // permission asks again (D13).
    if (!entry->package.permissions.isEmpty() && !args.yes) {
        printPermissions(entry->package.permissions, stderr);
        if (!entry->unapproved.isEmpty() && entry->unapproved.size() < entry->package.permissions.size())
            std::fprintf(stderr, "New since you approved it: %s\n",
                         shown(entry->unapproved.join(QStringLiteral(", "))).constData());
        if (!::isatty(STDIN_FILENO))
            return fail(args.command,
                        QStringLiteral("%1 declares permissions: run the command in a terminal to "
                                       "answer the question, or give --yes")
                            .arg(args.id));
        if (!ask(QStringLiteral("Turn on %1?").arg(args.id)))
            return 1;
    }
    // The permissions that the user approved, which a package of the
    // library needs to load: all that it declares.
    std::optional<QStringList> approved;
    if (!entry->package.permissions.isEmpty()) {
        approved.emplace();
        for (const QString& name : packagePermissionNames())
            if (entry->package.permissions.contains(name))
                *approved << name;
    }
    if (!packages.setOn(args.id, true, approved))
        return fail(args.command, QStringLiteral("cannot write %1").arg(packages.configPath()));
    noteScriptsOff(packages);
    return 0;
}

int disable(const Args& args, Packages& packages)
{
    const PackageEntry* entry = packages.find(args.id);
    if (entry && !entry->on) {
        print(QStringLiteral("%1 is off.").arg(args.id));
        return 0;
    }
    if (!entry)
        std::fprintf(stderr, "No package has the ID %s. The entry turns off the script with that ID.\n",
                     shown(args.id).constData());
    if (!packages.setOn(args.id, false))
        return fail(args.command, QStringLiteral("cannot write %1").arg(packages.configPath()));
    return 0;
}

int path(const Args& args, Packages& packages)
{
    const PackageEntry* entry = packages.find(args.id);
    if (!entry)
        return notFound(args, packages);
    print(entry->directory);
    return 0;
}

namespace fs = std::filesystem;

fs::path native(const QString& path)
{
    return fs::path(QFile::encodeName(path).toStdString());
}

/// Copies the package @p from to the new directory @p to, links as links.
/// Each directory and file of the copy is writable by the owner: a copy of a
/// package from a read-only store (Nix) is there to be changed, and a copy
/// of a read-only directory would refuse its own files.
void copyPackage(const fs::path& from, const fs::path& to, std::error_code& error)
{
    fs::create_directory(to, error);
    for (auto it = fs::recursive_directory_iterator(from, error); !error && it != fs::recursive_directory_iterator();
         it.increment(error)) {
        const fs::path target = to / fs::relative(it->path(), from, error);
        if (error)
            return;
        if (it->is_symlink(error))
            fs::copy_symlink(it->path(), target, error);
        else if (it->is_directory(error))
            fs::create_directory(target, error);
        else if (!error)
            fs::copy_file(it->path(), target, error);
        if (!error && !fs::is_symlink(target, error))
            fs::permissions(target, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::add, error);
    }
}

/// Gives the manifest in @p directory an empty `permissions` field when it
/// has none. A bundled or installed package with no field has no
/// permissions, but in a scripts directory the same manifest gets full
/// trust: the copy keeps the grant of the package it copies.
bool keepGrant(const QString& directory)
{
    QFile file(directory + QStringLiteral("/package.json"));
    if (!file.open(QIODevice::ReadOnly))
        return true;
    QJsonObject manifest = QJsonDocument::fromJson(file.readAll()).object();
    file.close();
    // A manifest that does not parse fails to load in the copy too.
    if (manifest.isEmpty() || manifest.contains(QLatin1String("permissions")))
        return true;
    manifest.insert(QStringLiteral("permissions"), QJsonObject());
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    return file.write(QJsonDocument(manifest).toJson()) > 0;
}

int fork(const Args& args, Packages& packages)
{
    const PackageEntry* entry = packages.find(args.id);
    if (!entry)
        return notFound(args, packages);
    if (entry->origin == PackageEntry::Origin::Scripts)
        return fail(args.command,
                    QStringLiteral("%1 is in a scripts directory already: %2").arg(args.id, entry->directory));
    const QString target = packages.scriptsDirectory() + QLatin1Char('/') + args.id;
    std::error_code error;
    if (fs::symlink_status(native(target), error).type() != fs::file_type::not_found)
        return fail(args.command, QStringLiteral("%1 exists").arg(target));
    if (!QDir().mkpath(packages.scriptsDirectory()))
        return fail(args.command, QStringLiteral("cannot make %1").arg(packages.scriptsDirectory()));
    // Into a hidden directory first, which Afterglow does not load, so that
    // a running Afterglow never reads half a copy.
    const QString partial = packages.scriptsDirectory()
        + QStringLiteral("/.%1.fork-%2").arg(args.id).arg(QCoreApplication::applicationPid());
    fs::remove_all(native(partial), error);
    error.clear();
    copyPackage(native(entry->directory), native(partial), error);
    if (!error && !keepGrant(partial))
        error = std::make_error_code(std::errc::io_error);
    if (!error)
        fs::rename(native(partial), native(target), error);
    if (error) {
        std::error_code ignored;
        fs::remove_all(native(partial), ignored);
        return fail(args.command,
                    QStringLiteral("cannot copy %1 to %2: %3")
                        .arg(entry->directory, target, QString::fromLocal8Bit(error.message())));
    }
    // A package of a scripts directory loads unless it is off: the copy of
    // a package that was off stays off.
    if (!entry->on && !packages.setOn(args.id, false))
        return fail(args.command,
                    QStringLiteral("cannot write %1. The copy in %2 loads").arg(packages.configPath(), target));
    print(target);
    return 0;
}

int unfork(const Args& args, Packages& packages)
{
    const QString target = packages.scriptsDirectory() + QLatin1Char('/') + args.id;
    std::error_code error;
    const fs::file_status status = fs::symlink_status(native(target), error);
    if (status.type() == fs::file_type::not_found)
        return fail(args.command, QStringLiteral("%1 has no copy in %2").arg(args.id, packages.scriptsDirectory()));
    // Only a copy that has a package of the library to go back to: anything
    // else would be the only copy of the user's own package.
    const PackageEntry* entry = packages.find(args.id);
    bool library = false;
    if (entry) {
        library = entry->origin != PackageEntry::Origin::Scripts;
        for (const PackageEntry& copy : entry->overrides)
            library = library || copy.origin != PackageEntry::Origin::Scripts;
    }
    if (!library)
        return fail(args.command,
                    QStringLiteral("no bundled or installed package has the ID %1, so %2 is the only copy. "
                                   "Remove it yourself to delete it")
                        .arg(args.id, target));
    const bool link = status.type() == fs::file_type::symlink;
    if (!args.yes) {
        if (!::isatty(STDIN_FILENO))
            return fail(args.command,
                        QStringLiteral("run the command in a terminal to answer the question, or give --yes"));
        if (!ask(link ? QStringLiteral("Remove the link %1?").arg(target)
                      : QStringLiteral("Remove %1 and your changes in it?").arg(target)))
            return 1;
    }
    // A link goes alone, never what it points to.
    if (link)
        fs::remove(native(target), error);
    else
        fs::remove_all(native(target), error);
    if (error)
        return fail(args.command,
                    QStringLiteral("cannot remove %1: %2").arg(target, QString::fromLocal8Bit(error.message())));
    return 0;
}

/// What @p plan does, one line for each change, on stdout.
void printPlan(const PhosphorPackages::Plan& plan)
{
    const auto describe = [](const PhosphorPackages::LockEntry& e) {
        return QStringLiteral("%1 %2").arg(e.id, e.version.toString());
    };
    for (const PhosphorPackages::Change& change : plan.changes) {
        const QString kind =
            (change.after ? change.after : change.before)->kind == PhosphorPackages::Manifest::Kind::Library
            ? QStringLiteral(" (library)")
            : QString();
        if (!change.before)
            print(QStringLiteral("Install %1 from %2%3").arg(describe(*change.after), change.after->source, kind));
        else if (!change.after)
            print(QStringLiteral("Remove %1%2").arg(describe(*change.before), kind));
        else if (change.before->version != change.after->version)
            print(QStringLiteral("Change %1 from %2 to %3%4")
                      .arg(change.id, change.before->version.toString(), change.after->version.toString(), kind));
        else
            print(
                QStringLiteral("Install %1 again from %2%3").arg(describe(*change.after), change.after->source, kind));
    }
}

/// The permissions that the user approved for @p change. They count only
/// for a package that the lock file held from the same source: approvals are
/// kept by ID, and a new package or another source with that ID is another
/// author's code (a bundled package, or one that was removed).
QStringList approvedFor(const PhosphorPackages::Change& change, const Packages& packages)
{
    if (!change.before || !change.after)
        return {};
    const auto before = PhosphorPackages::Source::parse(change.before->source);
    const auto after = PhosphorPackages::Source::parse(change.after->source);
    if (!before || !after || !before->sameAs(*after))
        return {};
    return packages.approved(change.id);
}

/// The packages of @p plan that declare a permission that the user has not
/// approved: a library has none, it runs with the permissions of the
/// package that requires it.
QList<const PhosphorPackages::Change*> asking(const PhosphorPackages::Plan& plan, const Packages& packages)
{
    QList<const PhosphorPackages::Change*> out;
    for (const PhosphorPackages::Change& change : plan.changes) {
        if (!change.after || change.after->kind != PhosphorPackages::Manifest::Kind::Package)
            continue;
        const QStringList approved = approvedFor(change, packages);
        for (auto it = change.manifest.permissions.cbegin(); it != change.manifest.permissions.cend(); ++it) {
            if (!approved.contains(it.key())) {
                out << &change;
                break;
            }
        }
    }
    return out;
}

/// Shows the plan and asks about the permissions that are new. False when
/// the user does not approve, or cannot be asked.
bool approve(const Args& args, const PhosphorPackages::Plan& plan, const Packages& packages)
{
    printPlan(plan);
    std::fflush(stdout);
    const auto changes = asking(plan, packages);
    if (changes.isEmpty() || args.yes)
        return true;
    for (const PhosphorPackages::Change* change : changes) {
        std::fprintf(stderr, "%s %s declares these permissions:\n", shown(change->id).constData(),
                     shown(change->after->version.toString()).constData());
        printPermissions(change->manifest.permissions, stderr);
        QStringList fresh;
        for (const QString& name : change->manifest.permissions.keys())
            if (!approvedFor(*change, packages).contains(name))
                fresh << name;
        if (change->before && fresh.size() < change->manifest.permissions.size())
            std::fprintf(stderr, "New since you approved it: %s\n",
                         shown(fresh.join(QStringLiteral(", "))).constData());
    }
    if (!::isatty(STDIN_FILENO)) {
        fail(args.command,
             QStringLiteral("the packages declare permissions: run the command in a terminal to answer "
                            "the question, or give --yes"));
        return false;
    }
    return ask(QStringLiteral("Approve the permissions and %1?").arg(args.command));
}

/// The permissions that @p manifest declares, in the order of the list.
QStringList declared(const PhosphorPackages::Manifest& manifest)
{
    QStringList out;
    for (const QString& name : packagePermissionNames())
        if (manifest.permissions.contains(name))
            out << name;
    return out;
}

/// Writes the approval of each package of @p plan, whose permissions the
/// user approved, and turns on @p turnOn.
bool writeApprovals(const PhosphorPackages::Plan& plan, Packages& packages, const QString& turnOn = {})
{
    bool ok = true;
    for (const PhosphorPackages::Change& change : plan.changes) {
        if (!change.after || change.after->kind != PhosphorPackages::Manifest::Kind::Package)
            continue;
        const bool on = change.id == turnOn || packages.isOn(change.id);
        const QStringList permissions = declared(change.manifest);
        // Also an empty list: a later version that declares a permission
        // again must ask again.
        ok = packages.setOn(change.id, on, permissions) && ok;
    }
    return ok;
}

/// Approves and applies @p plan, then writes the approvals.
int applyPlan(const Args& args, Packages& packages, PhosphorPackages::Installer& installer,
              const PhosphorPackages::Plan& plan, const QString& turnOn = {})
{
    for (const QString& index : plan.offlineIndexes)
        std::fprintf(stderr, "%s\n",
                     shown(QStringLiteral("Afterglow cannot reach the package index %1. The plan comes from the copy "
                                          "of its last read.")
                               .arg(index))
                         .constData());
    if (plan.changes.isEmpty()) {
        print(QStringLiteral("Nothing changes."));
        if (!turnOn.isEmpty() && !packages.isOn(turnOn))
            std::fprintf(stderr, "%s is installed and off. afterglow pkg enable %s turns it on.\n",
                         shown(turnOn).constData(), shown(turnOn).constData());
        return 0;
    }
    if (!approve(args, plan, packages))
        return 1;
    const QString why = installer.apply(plan);
    // The lock file is written before the links: a link that fails leaves
    // the packages installed, and their approvals are written all the same.
    const bool installed = installer.lock().packages == plan.next.packages;
    if (installed && !writeApprovals(plan, packages, turnOn))
        return fail(args.command,
                    QStringLiteral("the packages are installed, but %1 cannot be written. afterglow pkg "
                                   "enable ID turns a package on")
                        .arg(packages.configPath()));
    if (!why.isEmpty())
        return fail(args.command, why);
    noteScriptsOff(packages);
    return 0;
}

int addPackage(const Args& args, Packages& packages)
{
    PhosphorPackages::Installer installer(packages.profile());
    PhosphorPackages::Plan plan;
    QString why = installer.open();
    if (why.isEmpty())
        why = installer.planAdd(args.id, args.range, args.replace, plan);
    if (!why.isEmpty())
        return fail(args.command, why);
    // The package that the source holds: the one that the user asked for.
    QString added;
    for (const PhosphorPackages::LockEntry& entry : plan.next.packages)
        // By its source, or by its ID in a package index.
        if (entry.direct() && (entry.source == args.id || entry.id == args.id))
            added = entry.id;
    if (const PackageEntry* other = packages.find(added); other && other->origin == PackageEntry::Origin::Scripts)
        std::fprintf(stderr, "A copy of %s in %s overrides the installed package.\n", shown(added).constData(),
                     shown(other->directory).constData());
    return applyPlan(args, packages, installer, plan, added);
}

int updatePackages(const Args& args, Packages& packages)
{
    PhosphorPackages::Installer installer(packages.profile());
    PhosphorPackages::Plan plan;
    QString why = installer.open();
    if (why.isEmpty())
        why = installer.planUpdate(args.id.isEmpty() ? QStringList() : QStringList{args.id}, plan);
    if (!why.isEmpty())
        return fail(args.command, why);
    return applyPlan(args, packages, installer, plan);
}

int removePackage(const Args& args, Packages& packages)
{
    PhosphorPackages::Installer installer(packages.profile());
    PhosphorPackages::Plan plan;
    QString why = installer.open();
    if (why.isEmpty())
        why = installer.planRemove(args.id, plan);
    if (!why.isEmpty())
        return fail(args.command, why);
    if (const int status = applyPlan(args, packages, installer, plan); status != 0)
        return status;
    // The entry is by ID: another copy of the ID (a bundled package, a copy
    // in a scripts directory) keeps it. Else it stays, off and with no
    // approval, so a later package with the ID asks again.
    packages.rescan();
    if (packages.find(args.id))
        return 0;
    if (!packages.setOn(args.id, false, QStringList()))
        return fail(args.command, QStringLiteral("cannot write %1").arg(packages.configPath()));
    return 0;
}

int rollbackPackages(const Args& args, Packages& packages)
{
    PhosphorPackages::Installer installer(packages.profile());
    PhosphorPackages::Plan plan;
    QString why = installer.open();
    if (why.isEmpty())
        why = installer.planRollback(plan);
    if (!why.isEmpty())
        return fail(args.command, why);
    return applyPlan(args, packages, installer, plan);
}

int syncPackages(const Args& args, Packages& packages)
{
    PhosphorPackages::Installer installer(packages.profile());
    QStringList fetched;
    QString why = installer.open();
    if (why.isEmpty())
        why = installer.sync(fetched);
    for (const QString& id : std::as_const(fetched))
        print(QStringLiteral("Fetched %1").arg(id));
    if (!why.isEmpty())
        return fail(args.command, why);
    print(QStringLiteral("The store holds each package that packages.lock.json names (%1).")
              .arg(installer.lock().packages.size()));
    noteScriptsOff(packages);
    return 0;
}

int verifyPackages(const Args& args, Packages& packages)
{
    PhosphorPackages::Installer installer(packages.profile());
    if (const QString why = installer.open(); !why.isEmpty())
        return fail(args.command, why);
    const QStringList problems = installer.verify();
    for (const QString& problem : problems)
        std::fprintf(stderr, "%s\n", shown(problem).constData());
    if (!problems.isEmpty())
        return fail(args.command,
                    QStringLiteral("the installed packages do not match packages.lock.json. afterglow pkg sync puts "
                                   "the pinned files back"));
    print(
        QStringLiteral("The installed packages match packages.lock.json (%1).").arg(installer.lock().packages.size()));
    return 0;
}

int searchPackages(const Args& args, Packages& packages)
{
    const PhosphorPackages::AppProfile profile = packages.profile();
    if (profile.indexes.isEmpty())
        return fail(args.command,
                    QStringLiteral("no package index is set up. afterglow pkg index add NAME URL adds one"));
    PhosphorPackages::Installer installer(profile);
    if (const QString why = installer.open(); !why.isEmpty())
        return fail(args.command, why);
    struct Row
    {
        QString id, index, kind, version, state, description;
    };
    QList<Row> rows{{QStringLiteral("ID"), QStringLiteral("INDEX"), QStringLiteral("KIND"), QStringLiteral("VERSION"),
                     QStringLiteral("STATE"), QStringLiteral("DESCRIPTION")}};
    int readable = 0;
    for (const PhosphorPackages::Installer::LoadedIndex& loaded : installer.loadIndexes()) {
        if (!loaded.error.isEmpty()) {
            std::fprintf(stderr, "%s\n",
                         shown(QStringLiteral("The package index %1 cannot be read: %2").arg(loaded.name, loaded.error))
                             .constData());
            continue;
        }
        ++readable;
        if (loaded.offline)
            std::fprintf(stderr, "%s\n",
                         shown(QStringLiteral("Afterglow cannot reach the package index %1. Its list comes from the "
                                              "copy of its last read.")
                                   .arg(loaded.name))
                             .constData());
        for (const PhosphorPackages::IndexEntry& entry : loaded.index.search(args.id)) {
            const auto installed = installer.lock().packages.constFind(entry.id);
            // Installed from this index, from the same source by another
            // index or by its source, or another package with the same ID.
            QString state = QStringLiteral("-");
            if (installed != installer.lock().packages.cend()) {
                const auto have = PhosphorPackages::Source::parse(installed->source);
                const auto listed = PhosphorPackages::Source::parse(entry.source);
                state = !have || !listed || !have->sameAs(*listed) ? QStringLiteral("other-source")
                    : installed->index == loaded.name
                    ? QStringLiteral("installed %1").arg(installed->version.toString())
                    : QStringLiteral("other-index");
            }
            rows.append({entry.id, loaded.name, PhosphorPackages::Manifest::kindName(entry.kind),
                         entry.versions.isEmpty() ? QStringLiteral("-") : entry.versions.lastKey().toString(), state,
                         entry.description});
        }
    }
    if (readable == 0)
        return fail(args.command, QStringLiteral("no package index can be read"));
    if (rows.size() == 1) {
        print(QStringLiteral("No package of the indexes matches."));
        return 0;
    }
    qsizetype widths[5] = {};
    for (const Row& row : rows) {
        widths[0] = std::max(widths[0], row.id.size());
        widths[1] = std::max(widths[1], row.index.size());
        widths[2] = std::max(widths[2], row.kind.size());
        widths[3] = std::max(widths[3], row.version.size());
        widths[4] = std::max(widths[4], row.state.size());
    }
    for (const Row& row : rows)
        print((row.id.leftJustified(widths[0]) + QStringLiteral("  ") + row.index.leftJustified(widths[1])
               + QStringLiteral("  ") + row.kind.leftJustified(widths[2]) + QStringLiteral("  ")
               + row.version.leftJustified(widths[3]) + QStringLiteral("  ") + row.state.leftJustified(widths[4])
               + QStringLiteral("  ") + row.description)
                  .trimmed());
    return 0;
}

/// afterglow pkg index list, add NAME URL [--first] and remove NAME:
/// Scripts.packageIndexes.
int packageIndexes(const Args& args, Packages& packages)
{
    const QStringList& words = args.words;
    const QString action = words.value(0, QStringLiteral("list"));
    if (args.first && action != QLatin1String("add"))
        return usage(QStringLiteral("--first goes with index add"));
    if (action == QLatin1String("list") && words.size() <= 1) {
        const QList<Settings::PackageIndex> indexes = packages.indexes();
        if (indexes.isEmpty())
            print(QStringLiteral("No package index is set up."));
        for (const Settings::PackageIndex& index : indexes)
            print(QStringLiteral("%1  %2").arg(index.name, index.url));
        return 0;
    }
    // The entries as the file holds them: one that read() leaves out stays.
    QVariantList entries = packages.indexEntries();
    const auto field = [](const QVariant& entry, const char* key) {
        return entry.toMap().value(QLatin1String(key)).toString();
    };
    if (action == QLatin1String("add") && words.size() == 3) {
        const QString& name = words[1];
        const QString& url = words[2];
        if (const QString why = Settings::packageIndexProblem(name, url); !why.isEmpty())
            return fail(args.command, why);
        for (const QVariant& entry : std::as_const(entries)) {
            if (field(entry, "name") == name)
                return fail(args.command, QStringLiteral("the package index %1 is set up already").arg(name));
            if (field(entry, "url") == url)
                return fail(args.command,
                            QStringLiteral("the package index %1 has this URL already").arg(field(entry, "name")));
        }
        const QVariantMap entry{{QStringLiteral("name"), name}, {QStringLiteral("url"), url}};
        if (args.first)
            entries.prepend(entry);
        else
            entries.append(entry);
    } else if (action == QLatin1String("remove") && words.size() == 2) {
        const qsizetype before = entries.size();
        entries.removeIf([&](const QVariant& entry) {
            return field(entry, "name") == words[1];
        });
        if (entries.size() == before)
            return fail(args.command, QStringLiteral("no package index has the name %1").arg(words[1]));
    } else {
        return usage(QStringLiteral("index takes list, add NAME URL [--first] or remove NAME"));
    }
    if (!packages.setIndexEntries(entries))
        return fail(args.command, QStringLiteral("cannot write %1").arg(packages.configPath()));
    return 0;
}

/// What each command takes (nothing, an ID, an optional ID, a source or
/// words),
/// and whether it takes --yes.
struct Command
{
    enum class Takes {
        Nothing,
        Id,
        OptionalId,
        Source,
        Words
    };
    const char* name;
    int (*run)(const Args&, Packages&);
    Takes takes;
    bool takesYes;
};
const Command Commands[] = {
    {"list", list, Command::Takes::Nothing, false},
    {"info", info, Command::Takes::Id, false},
    {"enable", enable, Command::Takes::Id, true},
    {"disable", disable, Command::Takes::Id, false},
    {"path", path, Command::Takes::Id, false},
    {"fork", fork, Command::Takes::Id, false},
    {"unfork", unfork, Command::Takes::Id, true},
    {"add", addPackage, Command::Takes::Source, true},
    {"update", updatePackages, Command::Takes::OptionalId, true},
    {"remove", removePackage, Command::Takes::Id, false},
    {"rollback", rollbackPackages, Command::Takes::Nothing, true},
    {"sync", syncPackages, Command::Takes::Nothing, false},
    {"verify", verifyPackages, Command::Takes::Nothing, false},
    {"search", searchPackages, Command::Takes::Words, false},
    {"index", packageIndexes, Command::Takes::Words, false},
};

} // namespace

int runPkg(int argc, char** argv)
{
    if (argc < 2)
        return usage();
    const std::string name = argv[1];
    if (name == "--help" || name == "-h" || name == "help") {
        std::fputs(Usage, stdout);
        return 0;
    }
    const Command* command = nullptr;
    for (const Command& c : Commands)
        if (name == c.name)
            command = &c;
    if (!command)
        return usage(QStringLiteral("unknown command: %1").arg(QString::fromLocal8Bit(argv[1])));
    Args args;
    args.command = QString::fromLatin1(command->name);
    for (int i = 2; i < argc; ++i) {
        const QString arg = QString::fromLocal8Bit(argv[i]);
        if (arg == QLatin1String("--config")) {
            if (++i == argc)
                return usage(QStringLiteral("--config takes a file"));
            args.config = QString::fromLocal8Bit(argv[i]);
        } else if (arg == QLatin1String("--yes") && command->takesYes) {
            args.yes = true;
        } else if (arg == QLatin1String("--first") && name == "index") {
            args.first = true;
        } else if (arg == QLatin1String("--replace") && command->takes == Command::Takes::Source) {
            args.replace = true;
        } else if (arg == QLatin1String("--version") && command->takes == Command::Takes::Source) {
            if (++i == argc)
                return usage(QStringLiteral("--version takes a range of versions"));
            args.range = QString::fromLocal8Bit(argv[i]);
        } else if (command->takes == Command::Takes::Words && !arg.startsWith(QLatin1Char('-'))) {
            args.words << arg;
            args.id = args.id.isNull() ? arg : args.id + QLatin1Char(' ') + arg;
        } else if (command->takes != Command::Takes::Nothing && args.id.isNull() && !arg.startsWith(QLatin1Char('-'))) {
            args.id = arg;
        } else {
            return usage(QStringLiteral("unknown argument of %1: %2").arg(args.command, arg));
        }
    }
    if (command->takes == Command::Takes::Source && args.id.isNull())
        return usage(QStringLiteral("%1 takes the source of a package").arg(args.command));
    if (command->takes == Command::Takes::Id && args.id.isNull())
        return usage(QStringLiteral("%1 takes the ID of a package").arg(args.command));
    if ((command->takes == Command::Takes::Id || command->takes == Command::Takes::OptionalId) && !args.id.isNull()
        && !validScriptId(args.id))
        return usage(QStringLiteral("an ID is %1").arg(ScriptIdRule));
    // The settings and the directories need it. The settings log what they
    // cannot read on stderr, as afterglow mux does.
    int qtArgc = 1;
    char* qtArgv[] = {argv[0], nullptr};
    QCoreApplication app(qtArgc, qtArgv);
    Packages packages(args.config.isEmpty() ? SettingsStore::defaultPath() : QFileInfo(args.config).absoluteFilePath());
    return command->run(args, packages);
}

} // namespace Afterglow
