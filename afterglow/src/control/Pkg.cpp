// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "Pkg.h"

#include "config/Settings.h"
#include "scripting/PackageCatalog.h"
#include "scripting/ScriptHost.h"
#include "scripting/ScriptNames.h"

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

Each command takes --config FILE: the config file to read and write, as
afterglow --config takes it. Its scripts directory is beside it. By default,
~/.config/phosphor-works/afterglow/config.json.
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
    bool yes = false;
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
        // As Application sets them: the scripts directory beside the config
        // file has the highest priority.
        QStringList scripts = ScriptHost::defaultSearchPaths();
        scripts.last() = m_scriptsDirectory;
        m_packages = scanPackages(scripts, ScriptHost::defaultLibraryPaths(), installedLibraryPath(),
                                  m_store->settings().scriptPackages, m_store->settings().scriptPackagePermissions);
        m_missing =
            missingPackages(m_packages, scripts, ScriptHost::defaultLibraryPaths(), m_store->settings().scriptPackages);
    }

    const QList<PackageEntry>& all() const
    {
        return m_packages;
    }
    /// The IDs that Scripts.packages turns on, which nothing has.
    const QStringList& missing() const
    {
        return m_missing;
    }
    const PackageEntry* find(const QString& id) const
    {
        for (const PackageEntry& entry : m_packages)
            if (entry.id == id)
                return &entry;
        return nullptr;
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

private:
    std::unique_ptr<SettingsStore> m_store;
    QString m_scriptsDirectory;
    QList<PackageEntry> m_packages;
    QStringList m_missing;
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
void printPermissions(const ScriptPackage& package, FILE* to)
{
    if (package.permissions.isEmpty()) {
        std::fputs("Permissions: none declared\n", to);
        return;
    }
    std::fputs("Permissions:\n", to);
    qsizetype width = 0;
    for (auto it = package.permissions.cbegin(); it != package.permissions.cend(); ++it)
        width = std::max(width, it.key().size());
    // In the order of packagePermissionNames, which goes from reading to
    // running programs.
    for (const QString& name : packagePermissionNames()) {
        if (!package.permissions.contains(name))
            continue;
        std::fprintf(to, "  %s  %s\n  %s  %s\n", shown(name.leftJustified(width)).constData(),
                     shown(permissionSummary(name)).constData(), QByteArray(width, ' ').constData(),
                     shown(package.permissions.value(name)).constData());
    }
    for (const QString& warning : permissionWarnings(package.permissions.keys()))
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
    printPermissions(package, stdout);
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
        printPermissions(entry->package, stderr);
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

/// The commands: whether each takes an ID and --yes.
struct Command
{
    const char* name;
    int (*run)(const Args&, Packages&);
    bool takesId;
    bool takesYes;
};
const Command Commands[] = {
    {"list", list, false, false},      {"info", info, true, false}, {"enable", enable, true, true},
    {"disable", disable, true, false}, {"path", path, true, false}, {"fork", fork, true, false},
    {"unfork", unfork, true, true},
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
        } else if (command->takesId && args.id.isNull() && !arg.startsWith(QLatin1Char('-'))) {
            args.id = arg;
        } else {
            return usage(QStringLiteral("unknown argument of %1: %2").arg(args.command, arg));
        }
    }
    if (command->takesId && args.id.isNull())
        return usage(QStringLiteral("%1 takes the ID of a package").arg(args.command));
    if (command->takesId && !validScriptId(args.id))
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
