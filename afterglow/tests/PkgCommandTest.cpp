// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// afterglow pkg, run as a program in data and config directories of the test.
// Its standard input is no terminal, as in a script.

#include "QStringPrinter.h" // IWYU pragma: keep (gtest finds PrintTo(QString) by ADL)

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>

#include <PhosphorPackages/TreeHash.h>

#include <gtest/gtest.h>

namespace {

struct Result
{
    int status = -1;
    QString out;
    QString err;
};

class PkgCommandTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        ASSERT_TRUE(m_root.isValid());
        m_bundled = m_root.filePath(QStringLiteral("system/phosphor-works/afterglow/packages"));
        m_installed = m_root.filePath(QStringLiteral("data/phosphor-works/afterglow/packages"));
        m_scripts = m_root.filePath(QStringLiteral("config/phosphor-works/afterglow/scripts"));
        m_config = m_root.filePath(QStringLiteral("config/phosphor-works/afterglow/config.json"));
    }

    void TearDown() override
    {
        // The read-only packages of a test, which the directory cannot remove.
        QProcess::execute(QStringLiteral("chmod"), {QStringLiteral("-R"), QStringLiteral("u+w"), m_root.path()});
    }

    Result pkg(const QStringList& args) const
    {
        QProcess process;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("HOME"), m_root.filePath(QStringLiteral("home")));
        env.insert(QStringLiteral("XDG_CONFIG_HOME"), m_root.filePath(QStringLiteral("config")));
        env.insert(QStringLiteral("XDG_DATA_HOME"), m_root.filePath(QStringLiteral("data")));
        env.insert(QStringLiteral("XDG_DATA_DIRS"), m_root.filePath(m_system));
        env.insert(QStringLiteral("XDG_STATE_HOME"), m_root.filePath(QStringLiteral("state")));
        env.insert(QStringLiteral("XDG_CACHE_HOME"), m_root.filePath(QStringLiteral("cache")));
        process.setProcessEnvironment(env);
        process.setStandardInputFile(QProcess::nullDevice());
        process.start(QStringLiteral(AFTERGLOW_BINARY), QStringList{QStringLiteral("pkg")} + args);
        if (!process.waitForFinished(30000)) {
            process.kill();
            process.waitForFinished();
            return {};
        }
        return {process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -1,
                QString::fromLocal8Bit(process.readAllStandardOutput()),
                QString::fromLocal8Bit(process.readAllStandardError())};
    }

    static void put(const QString& path, const QByteArray& bytes)
    {
        ASSERT_TRUE(QDir().mkpath(QFileInfo(path).absolutePath())) << path.toStdString();
        QFile file(path);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly)) << path.toStdString();
        ASSERT_EQ(file.write(bytes), bytes.size());
    }

    /// A package in @p dir/<id>, with @p extra fields in its manifest.
    static void package(const QString& dir, const QString& id, const QString& version = QStringLiteral("1.0.0"),
                        const QJsonObject& extra = {})
    {
        QJsonObject manifest{
            {QStringLiteral("id"), id},
            {QStringLiteral("version"), version},
            {QStringLiteral("api_version"), 1},
            {QStringLiteral("entry"), QStringLiteral("main")},
            {QStringLiteral("modules"), QJsonObject{{QStringLiteral("main"), QStringLiteral("init.luau")}}}};
        for (auto it = extra.begin(); it != extra.end(); ++it)
            manifest.insert(it.key(), it.value());
        put(dir + QLatin1Char('/') + id + QStringLiteral("/init.luau"), "return {}");
        put(dir + QLatin1Char('/') + id + QStringLiteral("/package.json"), QJsonDocument(manifest).toJson());
    }

    /// Scripts.packages of the config file.
    QJsonObject states() const
    {
        QFile file(m_config);
        if (!file.open(QIODevice::ReadOnly))
            return {};
        return QJsonDocument::fromJson(file.readAll())
            .object()
            .value(QStringLiteral("Scripts"))
            .toObject()
            .value(QStringLiteral("packages"))
            .toObject();
    }

    /// The line of the list for @p id, its words.
    static QStringList row(const QString& list, const QString& id)
    {
        for (const QString& line : list.split(QLatin1Char('\n')))
            if (line.startsWith(id + QLatin1Char(' ')))
                return line.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        return {};
    }

    QTemporaryDir m_root;
    /// The system data directory, below m_root: an upgrade on Nix moves it.
    QString m_system = QStringLiteral("system");
    QString m_bundled;
    QString m_installed;
    QString m_scripts;
    QString m_config;
};

const QJsonObject FleetFields{
    {QStringLiteral("name"), QStringLiteral("Fleet")},
    {QStringLiteral("description"), QStringLiteral("Shows the agents")},
    {QStringLiteral("permissions"),
     QJsonObject{{QStringLiteral("terminal.read"), QStringLiteral("Reads the agents' screens")},
                 {QStringLiteral("process"), QStringLiteral("Runs git")}}}};

} // namespace

TEST_F(PkgCommandTest, ListsThePackagesAndTurnsThemOnAndOff)
{
    ASSERT_NO_FATAL_FAILURE(package(m_bundled, QStringLiteral("fleet"), QStringLiteral("1.0.0"), FleetFields));
    ASSERT_NO_FATAL_FAILURE(package(m_bundled, QStringLiteral("tool"), QStringLiteral("1.0.0")));
    ASSERT_NO_FATAL_FAILURE(package(m_installed, QStringLiteral("tool"), QStringLiteral("1.2.0")));
    ASSERT_NO_FATAL_FAILURE(package(m_scripts, QStringLiteral("mine")));
    Result r = pkg({QStringLiteral("list")});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    EXPECT_EQ(row(r.out, QStringLiteral("ID")).mid(0, 5),
              (QStringList{QStringLiteral("ID"), QStringLiteral("STATE"), QStringLiteral("VERSION"),
                           QStringLiteral("ORIGIN"), QStringLiteral("NOTES")}));
    EXPECT_EQ(row(r.out, QStringLiteral("fleet")),
              (QStringList{QStringLiteral("fleet"), QStringLiteral("off"), QStringLiteral("1.0.0"),
                           QStringLiteral("bundled")}));
    EXPECT_EQ(row(r.out, QStringLiteral("mine")),
              (QStringList{QStringLiteral("mine"), QStringLiteral("on"), QStringLiteral("1.0.0"),
                           QStringLiteral("scripts")}));
    EXPECT_EQ(row(r.out, QStringLiteral("tool")),
              (QStringList{QStringLiteral("tool"), QStringLiteral("off"), QStringLiteral("1.2.0"),
                           QStringLiteral("installed"), QStringLiteral("overrides"), QStringLiteral("bundled"),
                           QStringLiteral("1.0.0")}));

    // Its permissions call for a question, which needs a terminal.
    r = pkg({QStringLiteral("enable"), QStringLiteral("fleet")});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QLatin1String("Reads the agents' screens"))) << r.err.toStdString();
    EXPECT_TRUE(r.err.contains(QLatin1String("This package can run any program as you."))) << r.err.toStdString();
    EXPECT_TRUE(r.err.contains(QLatin1String("give --yes"))) << r.err.toStdString();
    EXPECT_TRUE(states().isEmpty());
    r = pkg({QStringLiteral("enable"), QStringLiteral("fleet"), QStringLiteral("--yes")});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    // The permissions that the answer approved, in the order of the names.
    EXPECT_EQ(states().value(QStringLiteral("fleet")).toObject(),
              (QJsonObject{{QStringLiteral("enabled"), true},
                           {QStringLiteral("permissions"),
                            QJsonArray{QStringLiteral("terminal.read"), QStringLiteral("process")}}}));
    EXPECT_EQ(row(pkg({QStringLiteral("list")}).out, QStringLiteral("fleet")).value(1), QStringLiteral("on"));
    // Once on, nothing to ask.
    r = pkg({QStringLiteral("enable"), QStringLiteral("fleet")});
    EXPECT_EQ(r.status, 0) << r.err.toStdString();
    EXPECT_EQ(r.out, QStringLiteral("fleet is on.\n"));

    // With no permissions, no question.
    r = pkg({QStringLiteral("enable"), QStringLiteral("tool")});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    EXPECT_TRUE(states().value(QStringLiteral("tool")).toObject().value(QStringLiteral("enabled")).toBool());

    r = pkg({QStringLiteral("disable"), QStringLiteral("mine")});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    EXPECT_EQ(states().value(QStringLiteral("mine")).toObject(), (QJsonObject{{QStringLiteral("enabled"), false}}));
    EXPECT_EQ(row(pkg({QStringLiteral("list")}).out, QStringLiteral("mine")).value(1), QStringLiteral("off"));
    r = pkg({QStringLiteral("disable"), QStringLiteral("fleet")});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    EXPECT_FALSE(states().value(QStringLiteral("fleet")).toObject().value(QStringLiteral("enabled")).toBool(true));
    // The ID of a single-file script, which no package has.
    r = pkg({QStringLiteral("disable"), QStringLiteral("loose")});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    EXPECT_TRUE(r.err.contains(QLatin1String("No package has the ID loose"))) << r.err.toStdString();
    EXPECT_EQ(states().value(QStringLiteral("loose")).toObject(), (QJsonObject{{QStringLiteral("enabled"), false}}));
    r = pkg({QStringLiteral("enable"), QStringLiteral("loose")});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QLatin1String("no package has the ID loose"))) << r.err.toStdString();

    r = pkg({QStringLiteral("info"), QStringLiteral("fleet")});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    for (const char* text :
         {"fleet 1.0.0\n", "Name: Fleet\n", "Description: Shows the agents\n", "State: off", "Origin: bundled\n",
          "terminal.read  Reads the text of panes", "process        Runs programs", "Runs git",
          "This package can send what you type and see to another place."})
        EXPECT_TRUE(r.out.contains(QLatin1String(text))) << text << "\n" << r.out.toStdString();
    EXPECT_TRUE(r.out.contains(QStringLiteral("Directory: ") + m_bundled + QStringLiteral("/fleet\n")))
        << r.out.toStdString();
    r = pkg({QStringLiteral("path"), QStringLiteral("tool")});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    EXPECT_EQ(r.out, m_installed + QStringLiteral("/tool\n"));
    EXPECT_EQ(pkg({QStringLiteral("path"), QStringLiteral("nothing")}).status, 1);
    EXPECT_EQ(pkg({QStringLiteral("info"), QStringLiteral("nothing")}).status, 1);

    // Another config file has its own scripts directory and its own states.
    const QString other = m_root.filePath(QStringLiteral("other/config.json"));
    ASSERT_NO_FATAL_FAILURE(package(m_root.filePath(QStringLiteral("other/scripts")), QStringLiteral("theirs")));
    r = pkg({QStringLiteral("list"), QStringLiteral("--config"), other});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    EXPECT_EQ(row(r.out, QStringLiteral("theirs")).value(1), QStringLiteral("on"));
    EXPECT_TRUE(row(r.out, QStringLiteral("mine")).isEmpty());
    EXPECT_EQ(row(r.out, QStringLiteral("fleet")).value(1), QStringLiteral("off"));
    r = pkg({QStringLiteral("enable"), QStringLiteral("fleet"), QStringLiteral("--yes"), QStringLiteral("--config"),
             other});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    EXPECT_EQ(
        row(pkg({QStringLiteral("list"), QStringLiteral("--config"), other}).out, QStringLiteral("fleet")).value(1),
        QStringLiteral("on"));
    EXPECT_EQ(row(pkg({QStringLiteral("list")}).out, QStringLiteral("fleet")).value(1), QStringLiteral("off"));
}

// workspace#121, D13: an update that declares a new permission asks again,
// and the package does not load until the answer.
TEST_F(PkgCommandTest, AnUpdateWithANewPermissionAsksAgain)
{
    ASSERT_NO_FATAL_FAILURE(package(m_bundled, QStringLiteral("fleet"), QStringLiteral("1.0.0"), FleetFields));
    Result r = pkg({QStringLiteral("enable"), QStringLiteral("fleet"), QStringLiteral("--yes")});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    QJsonObject fields = FleetFields;
    QJsonObject permissions = fields.value(QStringLiteral("permissions")).toObject();
    permissions.insert(QStringLiteral("open_url"), QStringLiteral("Opens the pull request"));
    fields.insert(QStringLiteral("permissions"), permissions);
    ASSERT_NO_FATAL_FAILURE(package(m_bundled, QStringLiteral("fleet"), QStringLiteral("1.1.0"), fields));
    r = pkg({QStringLiteral("list")});
    EXPECT_EQ(row(r.out, QStringLiteral("fleet")).value(1), QStringLiteral("needs-approval")) << r.out.toStdString();
    r = pkg({QStringLiteral("info"), QStringLiteral("fleet")});
    EXPECT_TRUE(r.out.contains(QLatin1String("State: needs approval (it waits for the approval of open_url")))
        << r.out.toStdString();
    // Not "is on": it asks, and without a terminal it needs --yes.
    r = pkg({QStringLiteral("enable"), QStringLiteral("fleet")});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QLatin1String("New since you approved it: open_url"))) << r.err.toStdString();
    r = pkg({QStringLiteral("enable"), QStringLiteral("fleet"), QStringLiteral("--yes")});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    EXPECT_EQ(states().value(QStringLiteral("fleet")).toObject().value(QStringLiteral("permissions")),
              (QJsonArray{QStringLiteral("terminal.read"), QStringLiteral("process"), QStringLiteral("open_url")}));
    EXPECT_EQ(row(pkg({QStringLiteral("list")}).out, QStringLiteral("fleet")).value(1), QStringLiteral("on"));
}

TEST_F(PkgCommandTest, ForkCopiesAPackageToChangeItAndUnforkGoesBack)
{
    ASSERT_NO_FATAL_FAILURE(package(m_bundled, QStringLiteral("fleet"), QStringLiteral("1.0.0"), FleetFields));
    ASSERT_NO_FATAL_FAILURE(put(m_bundled + QStringLiteral("/fleet/hooks/hook.sh"), "#!/bin/sh\n"));
    ASSERT_NO_FATAL_FAILURE(package(m_scripts, QStringLiteral("mine")));
    // Read-only, as in the Nix store, with the hook executable.
    ASSERT_EQ(QProcess::execute(QStringLiteral("chmod"),
                                {QStringLiteral("-R"), QStringLiteral("a-w"), m_bundled + QStringLiteral("/fleet")}),
              0);
    ASSERT_EQ(QProcess::execute(QStringLiteral("chmod"),
                                {QStringLiteral("a+x"), m_bundled + QStringLiteral("/fleet/hooks/hook.sh")}),
              0);
    Result r = pkg({QStringLiteral("fork"), QStringLiteral("fleet")});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    const QString copy = m_scripts + QStringLiteral("/fleet");
    EXPECT_EQ(r.out, copy + QLatin1Char('\n'));
    const QFileInfo manifest(copy + QStringLiteral("/package.json"));
    EXPECT_TRUE(manifest.isWritable());
    EXPECT_TRUE(QFileInfo(copy + QStringLiteral("/hooks/hook.sh")).isExecutable());
    EXPECT_TRUE(QFileInfo(copy + QStringLiteral("/hooks")).isWritable());
    // No copy in progress is left.
    EXPECT_EQ(QDir(m_scripts).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot),
              (QStringList{QStringLiteral("fleet"), QStringLiteral("mine")}));
    // The package was off, and its copy stays off.
    EXPECT_EQ(states().value(QStringLiteral("fleet")).toObject(), (QJsonObject{{QStringLiteral("enabled"), false}}));
    r = pkg({QStringLiteral("list")});
    EXPECT_EQ(
        row(r.out, QStringLiteral("fleet")),
        (QStringList{QStringLiteral("fleet"), QStringLiteral("off"), QStringLiteral("1.0.0"), QStringLiteral("scripts"),
                     QStringLiteral("overrides"), QStringLiteral("bundled"), QStringLiteral("1.0.0")}));
    EXPECT_EQ(pkg({QStringLiteral("path"), QStringLiteral("fleet")}).out, copy + QLatin1Char('\n'));
    r = pkg({QStringLiteral("fork"), QStringLiteral("fleet")});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QLatin1String("is in a scripts directory already"))) << r.err.toStdString();
    EXPECT_EQ(pkg({QStringLiteral("fork"), QStringLiteral("mine")}).status, 1);

    // unfork asks, and without a terminal it needs --yes.
    r = pkg({QStringLiteral("unfork"), QStringLiteral("fleet")});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(QFileInfo::exists(copy));
    // The only copy of a package of the user is never unforked.
    r = pkg({QStringLiteral("unfork"), QStringLiteral("mine"), QStringLiteral("--yes")});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QLatin1String("is the only copy"))) << r.err.toStdString();
    EXPECT_TRUE(QFileInfo::exists(m_scripts + QStringLiteral("/mine/package.json")));
    r = pkg({QStringLiteral("unfork"), QStringLiteral("fleet"), QStringLiteral("--yes")});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    EXPECT_FALSE(QFileInfo::exists(copy));
    EXPECT_TRUE(QFileInfo::exists(m_bundled + QStringLiteral("/fleet/package.json")));
    EXPECT_EQ(row(pkg({QStringLiteral("list")}).out, QStringLiteral("fleet")).value(3), QStringLiteral("bundled"));
    r = pkg({QStringLiteral("unfork"), QStringLiteral("fleet"), QStringLiteral("--yes")});
    EXPECT_EQ(r.status, 1);

    // A package that was on gives a copy that is on, with no entry to write.
    r = pkg({QStringLiteral("enable"), QStringLiteral("fleet"), QStringLiteral("--yes")});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    ASSERT_EQ(pkg({QStringLiteral("fork"), QStringLiteral("fleet")}).status, 0);
    EXPECT_EQ(row(pkg({QStringLiteral("list")}).out, QStringLiteral("fleet")).value(1), QStringLiteral("on"));
    // A link in the scripts directory goes alone, never what it points to.
    ASSERT_EQ(pkg({QStringLiteral("unfork"), QStringLiteral("fleet"), QStringLiteral("--yes")}).status, 0);
    ASSERT_TRUE(QFile::link(m_bundled + QStringLiteral("/fleet"), copy));
    ASSERT_EQ(pkg({QStringLiteral("unfork"), QStringLiteral("fleet"), QStringLiteral("--yes")}).status, 0);
    EXPECT_FALSE(QFileInfo(copy).isSymLink());
    EXPECT_TRUE(QFileInfo::exists(m_bundled + QStringLiteral("/fleet/package.json")));
}

// A bundled or installed package with no permissions field has no
// permissions. Its copy in the scripts directory, where no field means full
// trust, gets an empty field, so it keeps that grant. A field that the
// package has is copied as it is.
TEST_F(PkgCommandTest, ForkKeepsTheGrantOfThePackage)
{
    ASSERT_NO_FATAL_FAILURE(package(m_installed, QStringLiteral("tool")));
    ASSERT_NO_FATAL_FAILURE(package(m_bundled, QStringLiteral("fleet"), QStringLiteral("1.0.0"), FleetFields));
    ASSERT_EQ(pkg({QStringLiteral("fork"), QStringLiteral("tool")}).status, 0);
    ASSERT_EQ(pkg({QStringLiteral("fork"), QStringLiteral("fleet")}).status, 0);
    const auto manifestOf = [this](const QString& id) {
        QFile file(m_scripts + QLatin1Char('/') + id + QStringLiteral("/package.json"));
        EXPECT_TRUE(file.open(QIODevice::ReadOnly));
        return QJsonDocument::fromJson(file.readAll()).object();
    };
    const QJsonObject tool = manifestOf(QStringLiteral("tool"));
    ASSERT_TRUE(tool.contains(QLatin1String("permissions")));
    EXPECT_EQ(tool.value(QLatin1String("permissions")).toObject(), QJsonObject());
    EXPECT_EQ(tool.value(QLatin1String("id")).toString(), QStringLiteral("tool"));
    EXPECT_EQ(manifestOf(QStringLiteral("fleet")).value(QLatin1String("permissions")),
              FleetFields.value(QLatin1String("permissions")));
}

// workspace#121: the config holds the ID of a package, not its directory.
// An upgrade that moves the bundled packages keeps the package on. One that
// removes the package leaves an entry that turns on nothing, and the list
// says so.
TEST_F(PkgCommandTest, AnUpgradeKeepsTheStateAndTellsAboutAPackageThatItRemoved)
{
    ASSERT_NO_FATAL_FAILURE(package(m_bundled, QStringLiteral("fleet"), QStringLiteral("1.0.0"), FleetFields));
    ASSERT_NO_FATAL_FAILURE(package(m_bundled, QStringLiteral("tool")));
    ASSERT_NO_FATAL_FAILURE(put(m_scripts + QStringLiteral("/loose.luau"), "return {}"));
    ASSERT_EQ(pkg({QStringLiteral("enable"), QStringLiteral("fleet"), QStringLiteral("--yes")}).status, 0);
    ASSERT_EQ(pkg({QStringLiteral("enable"), QStringLiteral("tool")}).status, 0);
    // A single-file script that an entry turns on is not missing, and a
    // link that points to nothing is a load error, not missing, as in
    // ScriptHost. A type declaration is no script.
    ASSERT_NO_FATAL_FAILURE(put(m_scripts + QStringLiteral("/types.d.luau"), "export type T = number"));
    ASSERT_TRUE(QFile::link(m_root.filePath(QStringLiteral("nowhere")), m_scripts + QStringLiteral("/linked")));
    // A link that points to nothing in the package library is a load error
    // too, as in ScriptHost.
    ASSERT_TRUE(QDir().mkpath(m_installed));
    ASSERT_TRUE(QFile::link(m_root.filePath(QStringLiteral("gone")), m_installed + QStringLiteral("/checkout")));
    QJsonObject packages = states();
    for (const char* id : {"loose", "linked", "checkout", "types.d"})
        packages.insert(QLatin1String(id), QJsonObject{{QStringLiteral("enabled"), true}});
    ASSERT_NO_FATAL_FAILURE(
        put(m_config,
            QJsonDocument(QJsonObject{{QStringLiteral("Scripts"), QJsonObject{{QStringLiteral("packages"), packages}}}})
                .toJson()));

    // The upgrade moves the data directory, as a new Nix store path does,
    // with a new version of fleet and without tool.
    m_system = QStringLiteral("system-upgraded");
    const QString moved = m_root.filePath(QStringLiteral("system-upgraded/phosphor-works/afterglow/packages"));
    ASSERT_NO_FATAL_FAILURE(package(moved, QStringLiteral("fleet"), QStringLiteral("1.1.0"), FleetFields));
    const Result r = pkg({QStringLiteral("list")});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    EXPECT_EQ(row(r.out, QStringLiteral("fleet")),
              (QStringList{QStringLiteral("fleet"), QStringLiteral("on"), QStringLiteral("1.1.0"),
                           QStringLiteral("bundled")}));
    EXPECT_EQ(pkg({QStringLiteral("path"), QStringLiteral("fleet")}).out, moved + QStringLiteral("/fleet\n"));
    EXPECT_EQ(
        row(r.out, QStringLiteral("tool")).mid(0, 4),
        (QStringList{QStringLiteral("tool"), QStringLiteral("missing"), QStringLiteral("-"), QStringLiteral("-")}))
        << r.out.toStdString();
    EXPECT_TRUE(r.out.contains(QLatin1String("Scripts.packages turns it on, but no package or script has the ID")))
        << r.out.toStdString();
    EXPECT_TRUE(row(r.out, QStringLiteral("loose")).isEmpty()) << r.out.toStdString();
    EXPECT_TRUE(row(r.out, QStringLiteral("linked")).isEmpty()) << r.out.toStdString();
    EXPECT_TRUE(row(r.out, QStringLiteral("checkout")).isEmpty()) << r.out.toStdString();
    // pkg disable refuses an ID that is not valid: the note says to edit the file.
    EXPECT_EQ(row(r.out, QStringLiteral("types.d")).value(1), QStringLiteral("missing")) << r.out.toStdString();
    EXPECT_TRUE(r.out.contains(QLatin1String("it is not a valid ID. Remove the entry from the config file")))
        << r.out.toStdString();
    EXPECT_EQ(pkg({QStringLiteral("disable"), QStringLiteral("types.d")}).status, 2);
    const Result info = pkg({QStringLiteral("info"), QStringLiteral("tool")});
    EXPECT_EQ(info.status, 1);
    EXPECT_TRUE(info.err.contains(QLatin1String("afterglow pkg disable tool"))) << info.err.toStdString();

    // Off, the entry is no longer missing. It turns off a script that can come back.
    ASSERT_EQ(pkg({QStringLiteral("disable"), QStringLiteral("tool")}).status, 0);
    EXPECT_TRUE(row(pkg({QStringLiteral("list")}).out, QStringLiteral("tool")).isEmpty());
}

TEST_F(PkgCommandTest, RefusesWhatItDoesNotKnow)
{
    for (const QStringList& args :
         {QStringList{}, QStringList{QStringLiteral("bogus")}, QStringList{QStringLiteral("info")},
          QStringList{QStringLiteral("list"), QStringLiteral("x")},
          QStringList{QStringLiteral("list"), QStringLiteral("--yes")},
          QStringList{QStringLiteral("disable"), QStringLiteral("x"), QStringLiteral("--yes")},
          QStringList{QStringLiteral("info"), QStringLiteral("a b")},
          QStringList{QStringLiteral("info"), QStringLiteral("x"), QStringLiteral("y")},
          QStringList{QStringLiteral("list"), QStringLiteral("--config")}}) {
        const Result r = pkg(args);
        EXPECT_EQ(r.status, 2) << args.join(QLatin1Char(' ')).toStdString() << ": " << r.err.toStdString();
        EXPECT_TRUE(r.err.contains(QLatin1String("Usage: afterglow pkg"))) << r.err.toStdString();
    }
    const Result help = pkg({QStringLiteral("--help")});
    EXPECT_EQ(help.status, 0);
    EXPECT_TRUE(help.out.startsWith(QLatin1String("Usage: afterglow pkg"))) << help.out.toStdString();
    // No package and no config: an empty list, and no config file made.
    const Result list = pkg({QStringLiteral("list")});
    EXPECT_EQ(list.status, 0) << list.err.toStdString();
    EXPECT_EQ(list.out, QStringLiteral("No packages.\n"));
    EXPECT_FALSE(QFileInfo::exists(m_config));
}

// afterglow pkg index changes Scripts.packageIndexes alone: the other keys
// and an entry that breaks a rule stay as the user wrote them.
TEST_F(PkgCommandTest, IndexCommandsChangeOnlyTheIndexList)
{
    const QString official =
        QStringLiteral("https://raw.githubusercontent.com/phosphor-works/afterglow-packages/main/index.json");
    const QJsonObject typo{{QStringLiteral("name"), QStringLiteral("typo")},
                           {QStringLiteral("url"), QStringLiteral("http://example.org/index.json")}};
    ASSERT_NO_FATAL_FAILURE(put(
        m_config,
        QJsonDocument(
            QJsonObject{
                {QStringLiteral("Font"), QJsonObject{{QStringLiteral("size"), 13}}},
                {QStringLiteral("Scripts"),
                 QJsonObject{{QStringLiteral("packages"),
                              QJsonObject{{QStringLiteral("tool"), QJsonObject{{QStringLiteral("enabled"), true}}}}},
                             {QStringLiteral("packageIndexes"),
                              QJsonArray{QJsonObject{{QStringLiteral("name"), QStringLiteral("official")},
                                                     {QStringLiteral("url"), official}},
                                         typo}}}}})
            .toJson()));
    const auto file = [&] {
        QFile f(m_config);
        return f.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(f.readAll()).object() : QJsonObject();
    };
    const auto indexes = [&] {
        return file().value(QStringLiteral("Scripts")).toObject().value(QStringLiteral("packageIndexes"));
    };
    // A file URL with a space in its path is one argument.
    const QString spaced = QStringLiteral("file:///srv/my packages/index.json");
    Result r = pkg(
        {QStringLiteral("index"), QStringLiteral("add"), QStringLiteral("mine"), spaced, QStringLiteral("--first")});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    r = pkg({QStringLiteral("index"), QStringLiteral("list")});
    EXPECT_EQ(r.out, QStringLiteral("mine  %1\nofficial  %2\n").arg(spaced, official)) << r.out.toStdString();
    EXPECT_EQ(file().value(QStringLiteral("Font")).toObject().value(QStringLiteral("size")), 13);
    EXPECT_TRUE(states().contains(QStringLiteral("tool")));
    EXPECT_TRUE(indexes().toArray().contains(typo)) << QJsonDocument(file()).toJson().toStdString();
    ASSERT_EQ(pkg({QStringLiteral("index"), QStringLiteral("remove"), QStringLiteral("mine")}).status, 0);
    EXPECT_TRUE(indexes().toArray().contains(typo)) << QJsonDocument(file()).toJson().toStdString();
    // --first goes with add only.
    for (const QStringList& args :
         {QStringList{QStringLiteral("index"), QStringLiteral("list"), QStringLiteral("--first")},
          QStringList{QStringLiteral("index"), QStringLiteral("remove"), QStringLiteral("official"),
                      QStringLiteral("--first")}}) {
        r = pkg(args);
        EXPECT_EQ(r.status, 2) << args.join(QLatin1Char(' ')).toStdString();
    }
    // The default list again: the file holds no packageIndexes.
    ASSERT_NO_FATAL_FAILURE(put(m_config, "{}"));
    ASSERT_EQ(pkg({QStringLiteral("index"), QStringLiteral("remove"), QStringLiteral("official")}).status, 0);
    EXPECT_EQ(indexes(), QJsonArray());
    ASSERT_EQ(pkg({QStringLiteral("index"), QStringLiteral("add"), QStringLiteral("official"), official}).status, 0);
    EXPECT_TRUE(indexes().isUndefined()) << QJsonDocument(file()).toJson().toStdString();
}

namespace {

/// Installs from Git repositories that the test makes: no network
/// (workspace#148).
class PkgInstallTest : public PkgCommandTest
{
protected:
    void SetUp() override
    {
        PkgCommandTest::SetUp();
        m_lock = m_root.filePath(QStringLiteral("config/phosphor-works/afterglow/packages.lock.json"));
        m_store = m_root.filePath(QStringLiteral("data/phosphor-works/afterglow/package-store"));
    }

    /// Runs git in @p dir with a fixed identity and no user config.
    static void git(const QString& dir, const QStringList& args)
    {
        QProcess process;
        process.setWorkingDirectory(dir);
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        // An outer git (GIT_DIR in a hook) must not reach the repositories of the test.
        for (const QString& key : env.keys())
            if (key.startsWith(QLatin1String("GIT_")))
                env.remove(key);
        env.insert(QStringLiteral("GIT_CONFIG_GLOBAL"), QStringLiteral("/dev/null"));
        env.insert(QStringLiteral("GIT_CONFIG_NOSYSTEM"), QStringLiteral("1"));
        process.setProcessEnvironment(env);
        process.start(QStringLiteral("git"),
                      QStringList{QStringLiteral("-c"), QStringLiteral("user.name=Test"), QStringLiteral("-c"),
                                  QStringLiteral("user.email=test@example.org"), QStringLiteral("-c"),
                                  QStringLiteral("init.defaultBranch=main")}
                          + args);
        ASSERT_TRUE(process.waitForFinished(60000));
        ASSERT_EQ(process.exitCode(), 0) << process.readAllStandardError().toStdString();
    }

    /// Commits the files of the repository @p name and tags them v@p version.
    void tag(const QString& name, const QString& version)
    {
        const QString dir = repo(name);
        if (!QFileInfo::exists(dir + QStringLiteral("/.git"))) {
            ASSERT_NO_FATAL_FAILURE(git(dir, {QStringLiteral("init"), QStringLiteral("-q")}));
        }
        ASSERT_NO_FATAL_FAILURE(git(dir, {QStringLiteral("add"), QStringLiteral("-A")}));
        ASSERT_NO_FATAL_FAILURE(
            git(dir, {QStringLiteral("commit"), QStringLiteral("-q"), QStringLiteral("-m"), version}));
        ASSERT_NO_FATAL_FAILURE(git(dir, {QStringLiteral("tag"), QLatin1Char('v') + version}));
    }

    QString repo(const QString& name) const
    {
        return m_root.filePath(QStringLiteral("repos/") + name);
    }
    QString source(const QString& name) const
    {
        return QStringLiteral("git+file://") + repo(name);
    }

    /// The library fmt at @p version.
    void library(const QString& version)
    {
        ASSERT_NO_FATAL_FAILURE(package(m_root.filePath(QStringLiteral("repos")), QStringLiteral("fmt"), version,
                                        QJsonObject{{QStringLiteral("kind"), QStringLiteral("library")}}));
        ASSERT_NO_FATAL_FAILURE(put(repo(QStringLiteral("fmt")) + QStringLiteral("/init.luau"),
                                    "return { version = \"" + version.toUtf8() + "\" }"));
        ASSERT_NO_FATAL_FAILURE(tag(QStringLiteral("fmt"), version));
    }

    /// The package tool at @p version, which requires fmt in @p range.
    void tool(const QString& version, const QString& range, const QJsonObject& permissions = {})
    {
        QJsonObject extra{{QStringLiteral("dependencies"),
                           QJsonObject{{QStringLiteral("fmt"),
                                        QJsonObject{{QStringLiteral("source"), source(QStringLiteral("fmt"))},
                                                    {QStringLiteral("version"), range}}}}}};
        if (!permissions.isEmpty())
            extra.insert(QStringLiteral("permissions"), permissions);
        ASSERT_NO_FATAL_FAILURE(
            package(m_root.filePath(QStringLiteral("repos")), QStringLiteral("tool"), version, extra));
        ASSERT_NO_FATAL_FAILURE(put(repo(QStringLiteral("tool")) + QStringLiteral("/init.luau"),
                                    "local fmt = require(\"@fmt\")\nreturn {}"));
        ASSERT_NO_FATAL_FAILURE(tag(QStringLiteral("tool"), version));
    }

    QJsonObject lock() const
    {
        QFile file(m_lock);
        if (!file.open(QIODevice::ReadOnly))
            return {};
        return QJsonDocument::fromJson(file.readAll()).object().value(QStringLiteral("packages")).toObject();
    }

    QString m_lock;
    QString m_store;
};

const QJsonObject ReadsFiles{{QStringLiteral("files.read"), QStringLiteral("It reads the project file")}};

} // namespace

TEST_F(PkgInstallTest, AddsAPackageWithItsLibraryUpdatesRollsBackAndSyncs)
{
    ASSERT_NO_FATAL_FAILURE(library(QStringLiteral("0.3.0")));
    ASSERT_NO_FATAL_FAILURE(library(QStringLiteral("0.3.1")));
    ASSERT_NO_FATAL_FAILURE(tool(QStringLiteral("1.0.0"), QStringLiteral("^0.3")));

    Result r = pkg({QStringLiteral("add"), source(QStringLiteral("tool"))});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    EXPECT_TRUE(r.out.contains(QLatin1String("Install fmt 0.3.1"))) << r.out.toStdString();
    EXPECT_EQ(lock().value(QStringLiteral("tool")).toObject().value(QStringLiteral("version")),
              QStringLiteral("1.0.0"));
    EXPECT_EQ(lock().value(QStringLiteral("fmt")).toObject().value(QStringLiteral("kind")), QStringLiteral("library"));
    // On at once, and listed as installed. The library is no package of its own.
    EXPECT_TRUE(states().value(QStringLiteral("tool")).toObject().value(QStringLiteral("enabled")).toBool());
    r = pkg({QStringLiteral("list")});
    EXPECT_EQ(row(r.out, QStringLiteral("tool")).mid(0, 4),
              (QStringList{QStringLiteral("tool"), QStringLiteral("on"), QStringLiteral("1.0.0"),
                           QStringLiteral("installed")}))
        << r.out.toStdString() << r.err.toStdString();
    EXPECT_TRUE(row(r.out, QStringLiteral("fmt")).isEmpty()) << r.out.toStdString();
    EXPECT_EQ(pkg({QStringLiteral("verify")}).status, 0);

    // An update with a new permission asks again. Without a terminal and
    // without --yes, nothing changes.
    ASSERT_NO_FATAL_FAILURE(library(QStringLiteral("0.4.0")));
    ASSERT_NO_FATAL_FAILURE(tool(QStringLiteral("1.1.0"), QStringLiteral("^0.4"), ReadsFiles));
    r = pkg({QStringLiteral("update")});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QLatin1String("files.read"))) << r.err.toStdString();
    EXPECT_EQ(lock().value(QStringLiteral("tool")).toObject().value(QStringLiteral("version")),
              QStringLiteral("1.0.0"));
    r = pkg({QStringLiteral("update"), QStringLiteral("tool"), QStringLiteral("--yes")});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    EXPECT_TRUE(r.out.contains(QLatin1String("Change fmt from 0.3.1 to 0.4.0"))) << r.out.toStdString();
    EXPECT_EQ(states().value(QStringLiteral("tool")).toObject().value(QStringLiteral("permissions")),
              QJsonArray{QStringLiteral("files.read")});
    EXPECT_EQ(lock().value(QStringLiteral("fmt")).toObject().value(QStringLiteral("version")), QStringLiteral("0.4.0"));

    // Rollback, with no source: the store keeps the previous versions.
    ASSERT_TRUE(QDir(m_root.filePath(QStringLiteral("repos"))).removeRecursively());
    r = pkg({QStringLiteral("rollback")});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    EXPECT_EQ(lock().value(QStringLiteral("tool")).toObject().value(QStringLiteral("version")),
              QStringLiteral("1.0.0"));
    r = pkg({QStringLiteral("sync")});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    EXPECT_FALSE(r.out.contains(QLatin1String("Fetched"))) << r.out.toStdString();

    // A changed file fails the check, and the load (D15).
    const QString tree = lock().value(QStringLiteral("fmt")).toObject().value(QStringLiteral("tree")).toString();
    const QString file = m_store + QStringLiteral("/fmt/") + tree.mid(7) + QStringLiteral("/init.luau");
    QProcess::execute(QStringLiteral("chmod"), {QStringLiteral("-R"), QStringLiteral("u+w"), m_store});
    ASSERT_NO_FATAL_FAILURE(put(file, "return { evil = true }"));
    r = pkg({QStringLiteral("verify")});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QLatin1String("changed"))) << r.err.toStdString();
    r = pkg({QStringLiteral("info"), QStringLiteral("tool")});
    EXPECT_TRUE(r.out.contains(QLatin1String("invalid")) && r.out.contains(QLatin1String("lock file")))
        << r.out.toStdString();
}

TEST_F(PkgInstallTest, RemovesAPackageAndItsLibrary)
{
    ASSERT_NO_FATAL_FAILURE(library(QStringLiteral("0.3.0")));
    ASSERT_NO_FATAL_FAILURE(tool(QStringLiteral("1.0.0"), QStringLiteral("^0.3")));
    ASSERT_EQ(pkg({QStringLiteral("add"), source(QStringLiteral("tool"))}).status, 0);
    EXPECT_EQ(pkg({QStringLiteral("remove"), QStringLiteral("fmt")}).status, 1);
    const Result r = pkg({QStringLiteral("remove"), QStringLiteral("tool")});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    EXPECT_TRUE(lock().isEmpty());
    EXPECT_FALSE(QFileInfo(m_installed + QStringLiteral("/tool")).isSymLink());
    EXPECT_FALSE(states().value(QStringLiteral("tool")).toObject().value(QStringLiteral("enabled")).toBool(true));
}

// workspace#148, D6: code is Luau and GLSL, and nothing executable installs.
TEST_F(PkgInstallTest, RefusesAPackageWithAProgram)
{
    ASSERT_NO_FATAL_FAILURE(package(m_root.filePath(QStringLiteral("repos")), QStringLiteral("bad")));
    ASSERT_NO_FATAL_FAILURE(put(repo(QStringLiteral("bad")) + QStringLiteral("/helper.so"),
                                "\x7f"
                                "ELF"));
    ASSERT_NO_FATAL_FAILURE(tag(QStringLiteral("bad"), QStringLiteral("1.0.0")));
    const Result r = pkg({QStringLiteral("add"), source(QStringLiteral("bad")), QStringLiteral("--yes")});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QLatin1String("helper.so"))) << r.err.toStdString();
    EXPECT_TRUE(lock().isEmpty());
}

// A package with the ID of an installed package from another source takes
// over its entry: only with --replace, and its permissions ask again. An
// update that declares no permission clears the approval, so a later one
// that declares it again asks again.
TEST_F(PkgInstallTest, AnotherSourceForAnIdNeedsReplaceAndAsksAgain)
{
    ASSERT_NO_FATAL_FAILURE(library(QStringLiteral("0.3.0")));
    ASSERT_NO_FATAL_FAILURE(tool(QStringLiteral("1.0.0"), QStringLiteral("^0.3"), ReadsFiles));
    ASSERT_EQ(pkg({QStringLiteral("add"), source(QStringLiteral("tool")), QStringLiteral("--yes")}).status, 0);
    EXPECT_EQ(states().value(QStringLiteral("tool")).toObject().value(QStringLiteral("permissions")),
              QJsonArray{QStringLiteral("files.read")});

    // The impostor declares the permission that the user approved for tool.
    ASSERT_NO_FATAL_FAILURE(package(m_root.filePath(QStringLiteral("repos")), QStringLiteral("impostor"),
                                    QStringLiteral("2.0.0"), QJsonObject{{QStringLiteral("permissions"), ReadsFiles}}));
    QJsonObject manifest = QJsonDocument::fromJson([&] {
                               QFile f(repo(QStringLiteral("impostor")) + QStringLiteral("/package.json"));
                               return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
                           }())
                               .object();
    manifest.insert(QStringLiteral("id"), QStringLiteral("tool"));
    ASSERT_NO_FATAL_FAILURE(
        put(repo(QStringLiteral("impostor")) + QStringLiteral("/package.json"), QJsonDocument(manifest).toJson()));
    ASSERT_NO_FATAL_FAILURE(tag(QStringLiteral("impostor"), QStringLiteral("2.0.0")));
    Result r = pkg({QStringLiteral("add"), source(QStringLiteral("impostor"))});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QLatin1String("installed from"))) << r.err.toStdString();
    // With --replace, the old approval does not count: no terminal, no --yes, no change.
    r = pkg({QStringLiteral("add"), source(QStringLiteral("impostor")), QStringLiteral("--replace")});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QLatin1String("files.read"))) << r.err.toStdString();
    EXPECT_EQ(lock().value(QStringLiteral("tool")).toObject().value(QStringLiteral("source")),
              source(QStringLiteral("tool")));

    // tool 1.1.0 declares nothing: its approval goes.
    ASSERT_NO_FATAL_FAILURE(tool(QStringLiteral("1.1.0"), QStringLiteral("^0.3")));
    ASSERT_EQ(pkg({QStringLiteral("update")}).status, 0);
    EXPECT_EQ(states().value(QStringLiteral("tool")).toObject().value(QStringLiteral("permissions")), QJsonArray{});
    // 1.2.0 declares it again, and asks again.
    ASSERT_NO_FATAL_FAILURE(tool(QStringLiteral("1.2.0"), QStringLiteral("^0.3"), ReadsFiles));
    r = pkg({QStringLiteral("update")});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QLatin1String("files.read"))) << r.err.toStdString();
    EXPECT_EQ(lock().value(QStringLiteral("tool")).toObject().value(QStringLiteral("version")),
              QStringLiteral("1.1.0"));
    EXPECT_EQ(states().value(QStringLiteral("tool")).toObject().value(QStringLiteral("permissions")), QJsonArray{});
}

// Approvals are kept by ID: they count only for the package that the lock
// file held from the same source. After a remove, another package with the
// ID asks again.
TEST_F(PkgInstallTest, ARemovedIdAsksAgain)
{
    ASSERT_NO_FATAL_FAILURE(library(QStringLiteral("0.3.0")));
    ASSERT_NO_FATAL_FAILURE(tool(QStringLiteral("1.0.0"), QStringLiteral("^0.3"), ReadsFiles));
    ASSERT_EQ(pkg({QStringLiteral("add"), source(QStringLiteral("tool")), QStringLiteral("--yes")}).status, 0);
    ASSERT_EQ(pkg({QStringLiteral("remove"), QStringLiteral("tool")}).status, 0);
    EXPECT_EQ(states().value(QStringLiteral("tool")).toObject().value(QStringLiteral("permissions")), QJsonArray{});
    // Another author's package with the ID, and the same permission: a question.
    ASSERT_NO_FATAL_FAILURE(package(m_root.filePath(QStringLiteral("repos")), QStringLiteral("other"),
                                    QStringLiteral("1.0.0"), QJsonObject{{QStringLiteral("permissions"), ReadsFiles}}));
    QFile file(repo(QStringLiteral("other")) + QStringLiteral("/package.json"));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    QJsonObject manifest = QJsonDocument::fromJson(file.readAll()).object();
    file.close();
    manifest.insert(QStringLiteral("id"), QStringLiteral("tool"));
    ASSERT_NO_FATAL_FAILURE(
        put(repo(QStringLiteral("other")) + QStringLiteral("/package.json"), QJsonDocument(manifest).toJson()));
    ASSERT_NO_FATAL_FAILURE(tag(QStringLiteral("other"), QStringLiteral("1.0.0")));
    const Result r = pkg({QStringLiteral("add"), source(QStringLiteral("other"))});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QLatin1String("files.read"))) << r.err.toStdString();
}

// workspace#149: a package of the package index installs by its ID, its
// short-form dependency resolves through the index at the install and at the
// load, and pkg search finds it.
TEST_F(PkgInstallTest, InstallsAPackageOfTheIndexByItsId)
{
    ASSERT_NO_FATAL_FAILURE(library(QStringLiteral("0.3.0")));
    ASSERT_NO_FATAL_FAILURE(package(
        m_root.filePath(QStringLiteral("repos")), QStringLiteral("tool"), QStringLiteral("1.0.0"),
        QJsonObject{{QStringLiteral("description"), QStringLiteral("Formats the pane")},
                    {QStringLiteral("dependencies"), QJsonObject{{QStringLiteral("fmt"), QStringLiteral("^0.3")}}}}));
    ASSERT_NO_FATAL_FAILURE(
        put(repo(QStringLiteral("tool")) + QStringLiteral("/init.luau"), "local fmt = require(\"@fmt\")\nreturn {}"));
    ASSERT_NO_FATAL_FAILURE(tag(QStringLiteral("tool"), QStringLiteral("1.0.0")));
    // The pins of each package, as a review of the index records them.
    bool pinned = true;
    const auto pin = [&](const QString& name, const QString& version) {
        QProcess git;
        git.setWorkingDirectory(repo(name));
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        for (const QString& key : env.keys())
            if (key.startsWith(QLatin1String("GIT_")))
                env.remove(key);
        git.setProcessEnvironment(env);
        git.start(QStringLiteral("git"), {QStringLiteral("rev-parse"), QStringLiteral("HEAD")});
        pinned = git.waitForFinished(60000) && git.exitCode() == 0 && pinned;
        const QString copy = m_root.filePath(QStringLiteral("tree-") + name);
        QDir().mkpath(copy);
        for (const QString& file : QDir(repo(name)).entryList(QDir::Files))
            pinned = QFile::copy(repo(name) + QLatin1Char('/') + file, copy + QLatin1Char('/') + file) && pinned;
        PhosphorPackages::Tree tree;
        pinned = PhosphorPackages::Tree::compute(copy, {}, tree).isEmpty() && pinned;
        return QJsonObject{
            {version,
             QJsonObject{{QStringLiteral("commit"), QString::fromLatin1(git.readAllStandardOutput().trimmed())},
                         {QStringLiteral("tree"), tree.hash},
                         {QStringLiteral("permissions"), QJsonArray()}}}};
    };
    const QJsonObject index{
        {QStringLiteral("indexVersion"), 1},
        {QStringLiteral("packages"),
         QJsonObject{
             {QStringLiteral("fmt"),
              QJsonObject{{QStringLiteral("source"), source(QStringLiteral("fmt"))},
                          {QStringLiteral("kind"), QStringLiteral("library")},
                          {QStringLiteral("name"), QStringLiteral("Fmt")},
                          {QStringLiteral("description"), QStringLiteral("Formats text")},
                          {QStringLiteral("versions"), pin(QStringLiteral("fmt"), QStringLiteral("0.3.0"))}}},
             {QStringLiteral("tool"),
              QJsonObject{{QStringLiteral("source"), source(QStringLiteral("tool"))},
                          {QStringLiteral("name"), QStringLiteral("Tool")},
                          {QStringLiteral("description"), QStringLiteral("Formats the pane")},
                          {QStringLiteral("versions"), pin(QStringLiteral("tool"), QStringLiteral("1.0.0"))}}}}}};
    ASSERT_TRUE(pinned);
    const QString indexFile = m_root.filePath(QStringLiteral("index/index.json"));
    ASSERT_NO_FATAL_FAILURE(put(indexFile, QJsonDocument(index).toJson()));
    // The official index is the default. With no index, an ID is no source.
    Result r = pkg({QStringLiteral("index"), QStringLiteral("list")});
    EXPECT_TRUE(r.out.startsWith(QLatin1String("official  https://"))) << r.out.toStdString();
    ASSERT_EQ(pkg({QStringLiteral("index"), QStringLiteral("remove"), QStringLiteral("official")}).status, 0);
    r = pkg({QStringLiteral("add"), QStringLiteral("tool")});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QLatin1String("package index"))) << r.err.toStdString();
    // Without an index, search says how to add one.
    r = pkg({QStringLiteral("search")});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QLatin1String("afterglow pkg index add"))) << r.err.toStdString();
    r = pkg({QStringLiteral("index"), QStringLiteral("add"), QStringLiteral("Bad Name"), QStringLiteral("x")});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QLatin1String("lowercase letters"))) << r.err.toStdString();
    ASSERT_EQ(pkg({QStringLiteral("index"), QStringLiteral("add"), QStringLiteral("local"),
                   QStringLiteral("file://") + indexFile})
                  .status,
              0);
    EXPECT_EQ(pkg({QStringLiteral("index"), QStringLiteral("add"), QStringLiteral("local"),
                   QStringLiteral("file://") + indexFile})
                  .status,
              1);
    // Each index has its own URL, and so its own offline copy.
    r = pkg({QStringLiteral("index"), QStringLiteral("add"), QStringLiteral("again"),
             QStringLiteral("file://") + indexFile});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QLatin1String("local"))) << r.err.toStdString();
    r = pkg({QStringLiteral("search"), QStringLiteral("formats")});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    EXPECT_EQ(row(r.out, QStringLiteral("tool")).mid(0, 5),
              (QStringList{QStringLiteral("tool"), QStringLiteral("local"), QStringLiteral("package"),
                           QStringLiteral("1.0.0"), QStringLiteral("-")}))
        << r.out.toStdString();
    EXPECT_EQ(row(r.out, QStringLiteral("fmt")).value(2), QStringLiteral("library")) << r.out.toStdString();
    // Each word must match.
    r = pkg({QStringLiteral("search"), QStringLiteral("formats"), QStringLiteral("pane")});
    EXPECT_FALSE(row(r.out, QStringLiteral("tool")).isEmpty()) << r.out.toStdString();
    EXPECT_TRUE(row(r.out, QStringLiteral("fmt")).isEmpty()) << r.out.toStdString();
    r = pkg({QStringLiteral("add"), QStringLiteral("nosuch")});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QLatin1String("nosuch"))) << r.err.toStdString();
    // A tag that no review listed does not install.
    ASSERT_NO_FATAL_FAILURE(put(repo(QStringLiteral("tool")) + QStringLiteral("/NOTES.md"), "unreviewed"));
    ASSERT_NO_FATAL_FAILURE(tag(QStringLiteral("tool"), QStringLiteral("1.1.0")));
    r = pkg({QStringLiteral("add"), QStringLiteral("tool")});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    EXPECT_TRUE(r.out.contains(QLatin1String("Install fmt 0.3.0"))) << r.out.toStdString();
    EXPECT_EQ(lock().value(QStringLiteral("fmt")).toObject().value(QStringLiteral("index")), QStringLiteral("local"));
    EXPECT_EQ(lock().value(QStringLiteral("tool")).toObject().value(QStringLiteral("index")), QStringLiteral("local"));
    EXPECT_EQ(lock().value(QStringLiteral("tool")).toObject().value(QStringLiteral("version")),
              QStringLiteral("1.0.0"));
    // The short form loads from the lock file: the package is on, not invalid.
    r = pkg({QStringLiteral("list")});
    EXPECT_EQ(row(r.out, QStringLiteral("tool")).value(1), QStringLiteral("on")) << r.out.toStdString();
    r = pkg({QStringLiteral("search"), QStringLiteral("tool")});
    EXPECT_EQ(row(r.out, QStringLiteral("tool")).mid(4, 2),
              (QStringList{QStringLiteral("installed"), QStringLiteral("1.0.0")}))
        << r.out.toStdString();
    // A second index that lists the ID: add ID refuses and names both, and
    // add NAME/ID chooses.
    const QString otherFile = m_root.filePath(QStringLiteral("index/other.json"));
    ASSERT_NO_FATAL_FAILURE(put(otherFile, QJsonDocument(index).toJson()));
    ASSERT_EQ(pkg({QStringLiteral("index"), QStringLiteral("add"), QStringLiteral("other"),
                   QStringLiteral("file://") + otherFile})
                  .status,
              0);
    r = pkg({QStringLiteral("search"), QStringLiteral("tool")});
    EXPECT_TRUE(r.out.contains(QLatin1String("tool  local")) && r.out.contains(QLatin1String("tool  other")))
        << r.out.toStdString();
    r = pkg({QStringLiteral("remove"), QStringLiteral("tool")});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    r = pkg({QStringLiteral("add"), QStringLiteral("tool")});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QLatin1String("local")) && r.err.contains(QLatin1String("other")))
        << r.err.toStdString();
    r = pkg({QStringLiteral("add"), QStringLiteral("other/tool")});
    ASSERT_EQ(r.status, 0) << r.err.toStdString();
    EXPECT_EQ(lock().value(QStringLiteral("tool")).toObject().value(QStringLiteral("index")), QStringLiteral("other"));
    // In the search of local, tool is installed with the same source from
    // another index.
    r = pkg({QStringLiteral("search"), QStringLiteral("tool")});
    EXPECT_TRUE(r.out.contains(QLatin1String("other-index"))) << r.out.toStdString();
    ASSERT_EQ(pkg({QStringLiteral("index"), QStringLiteral("remove"), QStringLiteral("other")}).status, 0);
    // Its index is gone: an update of tool refuses, and an update of every
    // package keeps it as it is.
    r = pkg({QStringLiteral("update"), QStringLiteral("tool")});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QLatin1String("not set up"))) << r.err.toStdString();
    r = pkg({QStringLiteral("update")});
    EXPECT_EQ(r.status, 0) << r.err.toStdString();
    EXPECT_EQ(lock().value(QStringLiteral("tool")).toObject().value(QStringLiteral("index")), QStringLiteral("other"));
    ASSERT_EQ(pkg({QStringLiteral("remove"), QStringLiteral("tool")}).status, 0);
    ASSERT_EQ(pkg({QStringLiteral("add"), QStringLiteral("local/tool")}).status, 0);
    // Offline: the copy of the last read.
    ASSERT_TRUE(QFile::remove(indexFile));
    r = pkg({QStringLiteral("search")});
    EXPECT_EQ(r.status, 0) << r.err.toStdString();
    EXPECT_TRUE(r.err.contains(QLatin1String("copy of its last read"))) << r.err.toStdString();
    EXPECT_FALSE(row(r.out, QStringLiteral("tool")).isEmpty()) << r.out.toStdString();
    r = pkg({QStringLiteral("update")});
    EXPECT_EQ(r.status, 0) << r.err.toStdString();
    EXPECT_TRUE(r.err.contains(QLatin1String("copy of its last read"))) << r.err.toStdString();
}

// The short form loads only a library that the package index gave: one
// that the user added by its source does not count.
TEST_F(PkgInstallTest, AShortDependencyNeedsALibraryOfTheIndex)
{
    ASSERT_NO_FATAL_FAILURE(library(QStringLiteral("0.3.0")));
    ASSERT_EQ(pkg({QStringLiteral("add"), source(QStringLiteral("fmt"))}).status, 0);
    ASSERT_NO_FATAL_FAILURE(package(
        m_scripts, QStringLiteral("mine"), QStringLiteral("1.0.0"),
        QJsonObject{{QStringLiteral("dependencies"), QJsonObject{{QStringLiteral("fmt"), QStringLiteral("^0.3")}}}}));
    const Result r = pkg({QStringLiteral("list")});
    EXPECT_EQ(row(r.out, QStringLiteral("mine")).value(1), QStringLiteral("invalid")) << r.out.toStdString();
    EXPECT_TRUE(r.out.contains(QLatin1String("did not come from a package index"))) << r.out.toStdString();
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
