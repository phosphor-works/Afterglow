// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// CTest gives each test a HOME and XDG folders of its own
// (cmake/AfterglowTestIsolation.cmake). The main() of these tests turns on
// QStandardPaths::setTestModeEnabled(true), which ignores XDG_*_HOME and
// writes to $HOME/.qttest: with the real HOME, the tests write into the
// user's own ~/.qttest. These tests fail when a test runs with the real HOME.

#include <QDir>
#include <QStandardPaths>
#include <gtest/gtest.h>

#include <pwd.h>
#include <unistd.h>

#include <utility>

namespace {

/// The home folder of the user in the password database, which the
/// environment does not change. Empty when the database has none.
QString realHome()
{
    const passwd* entry = getpwuid(getuid());
    if (!entry || !entry->pw_dir)
        return QString();
    return QDir(QString::fromLocal8Bit(entry->pw_dir)).canonicalPath();
}

} // namespace

TEST(TestIsolation, HomeIsNotTheRealHome)
{
    const QString real = realHome();
    if (real.isEmpty())
        GTEST_SKIP() << "The password database has no home folder for this user";
    const QString home = QDir(QDir::homePath()).canonicalPath();
    ASSERT_FALSE(home.isEmpty()) << "HOME does not exist";
    EXPECT_NE(home, real) << "HOME is the real home folder";
}

TEST(TestIsolation, TestModeWritesOutsideTheRealQtTest)
{
    const QString real = realHome();
    if (real.isEmpty())
        GTEST_SKIP() << "The password database has no home folder for this user";
    ASSERT_TRUE(QStandardPaths::isTestModeEnabled());
    const QString qttest = real + QStringLiteral("/.qttest");
    for (const auto location : {QStandardPaths::GenericDataLocation, QStandardPaths::GenericConfigLocation,
                                QStandardPaths::GenericStateLocation, QStandardPaths::GenericCacheLocation}) {
        const QString path = QStandardPaths::writableLocation(location);
        EXPECT_FALSE(path == qttest || path.startsWith(qttest + QStringLiteral("/"))) << path.toStdString();
    }
}

// The build tree, and the folders of the isolation in it, can be under the
// real home folder: only the default XDG folders of the user are wrong.
TEST(TestIsolation, XdgFoldersAreNotTheUsersOwn)
{
    const QString real = realHome();
    if (real.isEmpty())
        GTEST_SKIP() << "The password database has no home folder for this user";
    const std::pair<const char*, const char*> folders[] = {{"XDG_CONFIG_HOME", "/.config"},
                                                           {"XDG_DATA_HOME", "/.local/share"},
                                                           {"XDG_STATE_HOME", "/.local/state"},
                                                           {"XDG_CACHE_HOME", "/.cache"}};
    for (const auto& [name, defaultFolder] : folders) {
        const QString path = qEnvironmentVariable(name);
        ASSERT_FALSE(path.isEmpty()) << name << " is not set";
        ASSERT_TRUE(QDir(path).exists()) << name << "=" << path.toStdString() << " does not exist";
        const QString users = real + QLatin1String(defaultFolder);
        const QString canonical = QDir(path).canonicalPath();
        EXPECT_FALSE(canonical == users || canonical.startsWith(users + QStringLiteral("/")))
            << name << "=" << path.toStdString();
    }
}
