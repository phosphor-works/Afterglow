// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "app/RestoreStore.h"

#include "TestUtil.h"

#include <AfterglowProto/Lock.h>
#include <AfterglowVt/StateSync.h>
#include <AfterglowVt/Terminal.h>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>

#include <gtest/gtest.h>

#include <functional>
#include <string>

#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace Afterglow;

namespace {

/// A snapshot of one window with a pane of text, as this version writes it.
RestoreSnapshot snapshotWith(const QByteArray& pane = QByteArrayLiteral("text"))
{
    RestoreSnapshot s;
    s.document = QJsonObject{
        {QStringLiteral("version"), RestoreStore::Version},
        {QStringLiteral("codec"),
         QString::fromLatin1(AfterglowVt::StateCodec.data(), qsizetype(AfterglowVt::StateCodec.size()))},
        {QStringLiteral("saved"), QStringLiteral("2026-11-28T12:00:00Z")},
        {QStringLiteral("windows"), QJsonArray{QJsonObject{{QStringLiteral("width"), 800}}}},
    };
    s.panes.insert(QStringLiteral("pane-0.state"), pane);
    return s;
}

mode_t modeOf(const QString& path)
{
    struct stat st{};
    ::lstat(QFile::encodeName(path).constData(), &st);
    return st.st_mode & 0777;
}

/// The ID of a process that ended: no process has it now.
qint64 endedProcess()
{
    const pid_t pid = ::fork();
    if (pid == 0)
        ::_exit(0);
    int status = 0;
    ::waitpid(pid, &status, 0);
    return pid;
}

} // namespace

TEST(RestoreStore, AClaimGetsTheSnapshotThatAWriteLeftWithOwnerOnlyModes)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString root = dir.filePath(QStringLiteral("restore"));
    RestoreStore store(root);
    EXPECT_EQ(modeOf(root), 0700u);
    const QString key = RestoreStore::instanceKey(QStringLiteral("wayland-0"), {});
    ASSERT_EQ(store.write(key, snapshotWith()), QString());
    const QString folder = QDir(root).filePath(key);
    EXPECT_EQ(modeOf(folder), 0700u);
    EXPECT_EQ(modeOf(QDir(folder).filePath(QStringLiteral("windows.json"))), 0600u);
    EXPECT_EQ(modeOf(QDir(folder).filePath(QStringLiteral("pane-0.state"))), 0600u);
    QString error;
    const auto claimed = store.claim(key, &error);
    ASSERT_TRUE(claimed) << error.toStdString();
    EXPECT_EQ(claimed->document, snapshotWith().document);
    EXPECT_EQ(claimed->panes, snapshotWith().panes);
    // Taken: a second claim finds none, and finish() removes the files.
    EXPECT_FALSE(QFileInfo::exists(folder));
    EXPECT_FALSE(store.claim(key, &error));
    EXPECT_EQ(QDir(root).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size(), 1);
    store.finish(key);
    EXPECT_TRUE(QDir(root).entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
}

TEST(RestoreStore, EachInstanceHasASnapshotOfItsOwn)
{
    const QString display = RestoreStore::instanceKey(QStringLiteral("wayland-0"), {});
    EXPECT_EQ(display, RestoreStore::instanceKey(QStringLiteral("wayland-0"), {}));
    EXPECT_NE(display, RestoreStore::instanceKey(QStringLiteral("wayland-1"), {}));
    EXPECT_NE(display, RestoreStore::instanceKey(QStringLiteral("wayland-0"), QStringLiteral("/tmp/other.json")));
    // A file name, whatever the path holds.
    const QString odd = RestoreStore::instanceKey(QStringLiteral("a/b"), QStringLiteral("/x/../y\n"));
    EXPECT_EQ(odd.size(), 16);
    EXPECT_FALSE(odd.contains(QLatin1Char('/')));
}

TEST(RestoreStore, AWriteReplacesTheOlderSnapshot)
{
    QTemporaryDir dir;
    RestoreStore store(dir.path());
    const QString key = QStringLiteral("k");
    ASSERT_EQ(store.write(key, snapshotWith(QByteArrayLiteral("old"))), QString());
    ASSERT_EQ(store.write(key, snapshotWith(QByteArrayLiteral("new"))), QString());
    QString error;
    const auto claimed = store.claim(key, &error);
    ASSERT_TRUE(claimed) << error.toStdString();
    EXPECT_EQ(claimed->panes.value(QStringLiteral("pane-0.state")), QByteArrayLiteral("new"));
    store.finish(key);
    EXPECT_TRUE(QDir(dir.path()).entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
}

TEST(RestoreStore, AStartDoesNotTakeTheSnapshotOfAnInstanceThatRuns)
{
    QTemporaryDir dir;
    RestoreStore running(dir.path());
    const QString key = QStringLiteral("k");
    QString error;
    ASSERT_TRUE(running.hold(key, &error)) << error.toStdString();
    ASSERT_EQ(running.write(key, snapshotWith()), QString());
    // Another start of the same instance: the lock is held.
    RestoreStore starting(dir.path());
    EXPECT_FALSE(starting.hold(key, &error));
    EXPECT_FALSE(error.isEmpty());
    error.clear();
    EXPECT_FALSE(starting.claim(key, &error));
    EXPECT_EQ(error, QString());
    EXPECT_TRUE(QFileInfo::exists(QDir(dir.path()).filePath(key)));
    // The instance itself takes it, and the next one once it let go.
    EXPECT_TRUE(running.claim(key, &error)) << error.toStdString();
    running.finish(key);
}

TEST(RestoreStore, ASnapshotThatDoesNotReadIsDeletedAndRestoresNothing)
{
    QTemporaryDir dir;
    RestoreStore store(dir.path());
    struct Case
    {
        const char* what;
        std::function<void(const QString& folder)> spoil;
    };
    const Case cases[] = {
        {"another version",
         [](const QString& folder) {
             QFile file(QDir(folder).filePath(QStringLiteral("windows.json")));
             ASSERT_TRUE(file.open(QIODevice::ReadWrite));
             QJsonObject document = QJsonDocument::fromJson(file.readAll()).object();
             document[QStringLiteral("version")] = RestoreStore::Version + 1;
             file.resize(0);
             file.write(QJsonDocument(document).toJson());
         }},
        {"another codec",
         [](const QString& folder) {
             QFile file(QDir(folder).filePath(QStringLiteral("windows.json")));
             ASSERT_TRUE(file.open(QIODevice::ReadWrite));
             QJsonObject document = QJsonDocument::fromJson(file.readAll()).object();
             document[QStringLiteral("codec")] = QStringLiteral("afterglow.state.v0");
             file.resize(0);
             file.write(QJsonDocument(document).toJson());
         }},
        {"windows that do not read",
         [](const QString& folder) {
             QFile file(QDir(folder).filePath(QStringLiteral("windows.json")));
             ASSERT_TRUE(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
             file.write("{");
         }},
        {"no windows file",
         [](const QString& folder) {
             QFile::remove(QDir(folder).filePath(QStringLiteral("windows.json")));
         }},
        {"a file of another name",
         [](const QString& folder) {
             QFile file(QDir(folder).filePath(QStringLiteral("other")));
             ASSERT_TRUE(file.open(QIODevice::WriteOnly));
         }},
        {"a link",
         [](const QString& folder) {
             const QString pane = QDir(folder).filePath(QStringLiteral("pane-0.state"));
             QFile::remove(pane);
             ASSERT_TRUE(QFile::link(QStringLiteral("/etc/passwd"), pane));
         }},
        {"a pane over the limit",
         [](const QString& folder) {
             QFile file(QDir(folder).filePath(QStringLiteral("pane-0.state")));
             ASSERT_TRUE(file.open(QIODevice::WriteOnly));
             ASSERT_TRUE(file.resize(RestoreStore::MaxPaneBytes + 1));
         }},
    };
    for (const Case& c : cases) {
        const QString key = QStringLiteral("k");
        ASSERT_EQ(store.write(key, snapshotWith()), QString());
        c.spoil(QDir(dir.path()).filePath(key));
        QString error;
        EXPECT_FALSE(store.claim(key, &error)) << c.what;
        EXPECT_TRUE(error.startsWith(QLatin1String("the saved windows do not restore: "))) << c.what;
        EXPECT_TRUE(QDir(dir.path()).entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty()) << c.what;
    }
}

TEST(RestoreStore, AWritePastTheLimitsSavesNothing)
{
    QTemporaryDir dir;
    RestoreStore store(dir.path());
    RestoreSnapshot many = snapshotWith();
    QJsonArray windows;
    for (qsizetype i = 0; i <= RestoreStore::MaxWindows; ++i)
        windows.append(QJsonObject{});
    many.document[QStringLiteral("windows")] = windows;
    EXPECT_NE(store.write(QStringLiteral("k"), many), QString());
    RestoreSnapshot named = snapshotWith();
    named.panes.insert(QStringLiteral("../out"), QByteArrayLiteral("x"));
    EXPECT_NE(store.write(QStringLiteral("k"), named), QString());
    EXPECT_TRUE(QDir(dir.path()).entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
    EXPECT_TRUE(RestoreStore::validPaneFile(QStringLiteral("pane-12.state")));
    EXPECT_FALSE(RestoreStore::validPaneFile(QStringLiteral("pane-.state")));
    EXPECT_FALSE(RestoreStore::validPaneFile(QStringLiteral("pane-1.state/x")));
}

TEST(RestoreStore, TheFoldersOfAProcessThatEndedGoWithTheNextStore)
{
    QTemporaryDir dir;
    const QString ended = QString::number(endedProcess());
    const QString own = QString::number(QCoreApplication::applicationPid());
    for (const QString& name : {QStringLiteral("k.writing-") + ended, QStringLiteral("k.claimed-") + ended,
                                QStringLiteral("k.old-") + ended, QStringLiteral("k.claimed-") + own})
        ASSERT_TRUE(QDir(dir.path()).mkdir(name));
    ASSERT_TRUE(QDir(dir.path()).mkdir(QStringLiteral("k")));
    RestoreStore store(dir.path());
    // The snapshot and the folder of this process stay.
    EXPECT_EQ(QDir(dir.path()).entryList(QDir::Dirs | QDir::NoDotAndDotDot),
              (QStringList{QStringLiteral("k"), QStringLiteral("k.claimed-") + own}));
}

TEST(RestoreStore, APaneKeepsItsTextStylesAndLinksAndItsLastHistoryRows)
{
    AfterglowVt::Test::RecordingHost host;
    AfterglowVt::TerminalOptions options;
    options.maxScrollback = 1000;
    AfterglowVt::Terminal source(40, 5, host, options);
    for (int i = 0; i < 60; ++i)
        source.feed("line " + std::to_string(i) + "\r\n");
    source.feed("\x1b[1;31mred\x1b[0m \x1b]8;;https://example.com/a\x1b\\link\x1b]8;;\x1b\\ end");
    const QByteArray state = encodePaneState(source, 20);
    ASSERT_FALSE(state.isEmpty());

    AfterglowVt::Test::RecordingHost restoredHost;
    AfterglowVt::Terminal restored(40, 5, restoredHost, options);
    QString error;
    ASSERT_TRUE(applyPaneState(restored, state, &error)) << error.toStdString();
    const AfterglowVt::Screen& a = source.screen();
    const AfterglowVt::Screen& b = restored.screen();
    // The screen as it was, and the last 20 rows of the history.
    for (int y = 0; y < a.rows(); ++y)
        EXPECT_EQ(AfterglowVt::Test::rowText(restored, y), AfterglowVt::Test::rowText(source, y)) << y;
    ASSERT_EQ(b.historySize(), 20u);
    EXPECT_EQ(AfterglowVt::Test::rowText(b, b.absoluteRow(0)), "line 36");
    // The style of "red" and the link of "link", by what they are: the
    // tables number them in their own order.
    const int last = a.rows() - 1;
    const auto styleAt = [](const AfterglowVt::Screen& s, int y, int x) {
        return s.styles().get(s.row(y).at(x).styleId());
    };
    const AfterglowVt::Style red = styleAt(b, last, 0);
    EXPECT_EQ(red.fg, styleAt(a, last, 0).fg);
    EXPECT_EQ(red.attrs, styleAt(a, last, 0).attrs);
    EXPECT_EQ(b.styles().linkUri(styleAt(b, last, 4).link), "https://example.com/a");
    EXPECT_EQ(b.styles().linkUri(styleAt(b, last, 9).link), "");

    // A state over its limit is none, and one cut short does not read.
    EXPECT_TRUE(encodePaneState(source, 20, 16).isEmpty());
    AfterglowVt::Terminal cut(40, 5, restoredHost, options);
    EXPECT_FALSE(applyPaneState(cut, QByteArrayView(state).first(state.size() - 3), &error));
    EXPECT_FALSE(error.isEmpty());
}
