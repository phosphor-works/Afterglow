// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#include "desktop/DragDrop.h"
#include "desktop/FileDrop.h"
#include <AfterglowProto/DndTree.h>
#include <AfterglowProto/DragDrop.h>
#include <QDir>
#include <QDrag>
#include <QDropEvent>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QFile>
#include <QGuiApplication>
#include <QMimeData>
#include <QProcess>
#include <QScopeGuard>
#include <QSocketNotifier>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <QWindow>
#include <QtGui/private/qguiapplication_p.h>
#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <functional>
#include <optional>
#include <gtest/gtest.h>
#include <pty.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
using namespace Afterglow;
namespace {
bool writeFile(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}
// Whether unshare runs @p script in a user and mount namespace of its own.
// A probe that does not end in 10 s counts as no.
bool unshareRuns(const QString& script)
{
    QProcess probe;
    probe.start(QStringLiteral("unshare"), {QStringLiteral("-rm"), QStringLiteral("sh"), QStringLiteral("-c"), script});
    if (!probe.waitForFinished(10000)) {
        probe.kill();
        probe.waitForFinished();
        return false;
    }
    return probe.exitStatus() == QProcess::NormalExit && probe.exitCode() == 0;
}
// Runs the event loop until @p done or @p ms pass.
bool waitUntil(const std::function<bool()>& done, int ms = 10000)
{
    QElapsedTimer elapsed;
    elapsed.start();
    while (!done() && elapsed.elapsed() < ms)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    return done();
}
struct Dnd : testing::Test
{
    DragDrop service;
    QList<QByteArray> replies;
    void SetUp() override
    {
        QObject::connect(&service, &DragDrop::reply, &service, [this](const QByteArray& b) {
            replies.append(b);
        });
    }
    bool contains(QByteArray text)
    {
        return std::any_of(replies.begin(), replies.end(), [&](auto b) {
            return b.contains(text);
        });
    }
    // With no delivery hook, a drag event takes no answer while it runs: the
    // enter goes out, the program answers, and the next move carries its answer.
    void enter(QMimeData& mime, Qt::DropActions actions = Qt::CopyAction)
    {
        service.handle("t=a:i=42;");
        QDropEvent event(QPointF(4, 4), actions, &mime, Qt::LeftButton, Qt::NoModifier);
        service.drop(&event, false, {1, 1}, {4, 4});
        ASSERT_FALSE(event.isAccepted());
        service.handle("t=m:o=1;text/plain");
        QDropEvent move(QPointF(5, 4), actions, &mime, Qt::LeftButton, Qt::NoModifier);
        service.drop(&move, false, {1, 1}, {5, 4});
        ASSERT_TRUE(move.isAccepted());
    }
    // Drops a drag that offers @p actions, after a hover that the program took
    // as a copy. The program reads nothing and ends the drop with @p finish.
    // Returns the action of the drop, or IgnoreAction when it was refused.
    Qt::DropAction dropFinishing(Qt::DropActions actions, const QByteArray& finish)
    {
        QMimeData mime;
        mime.setText(QStringLiteral("text"));
        enter(mime, actions);
        if (testing::Test::HasFatalFailure())
            return Qt::IgnoreAction;
        const auto connection = QObject::connect(&service, &DragDrop::reply, &service, [&](const QByteArray& b) {
            if (b.contains("t=M"))
                QTimer::singleShot(0, &service, [this, finish] {
                    service.handle(finish);
                });
        });
        QDropEvent event(QPointF(4, 4), actions, &mime, Qt::LeftButton, Qt::NoModifier);
        service.drop(&event, true, {1, 1}, {4, 4});
        QObject::disconnect(connection);
        return event.isAccepted() ? event.dropAction() : Qt::IgnoreAction;
    }
};
TEST_F(Dnd, KittenDropTargetIsAcceptedWithExplicitLastChunks)
{
    // What kitten dnd --drop writes: every message carries m=0, the machine id
    // comes in its own t=a:x=1 message, and the reply to the drop enter names
    // its type.
    service.handle("t=a:m=0;text/uri-list text/plain");
    service.handle("t=a:x=1:m=0;1:8a154d99010298a194728c7014eeaf5999124e99c90f607de9e1dc0cf4e26047");
    ASSERT_TRUE(service.acceptsDrops());
    QMimeData mime;
    mime.setText(QStringLiteral("dropped"));
    QDropEvent event(QPointF(4, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    service.drop(&event, false, {1, 1}, {4, 4});
    service.handle("t=m:o=1:m=0;text/plain");
    QDropEvent move(QPointF(5, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    service.drop(&move, false, {1, 1}, {5, 4});
    EXPECT_TRUE(move.isAccepted());
}
TEST_F(Dnd, DragEventsRunNoEventLoop)
{
    // A drag event that ran the event loop would handle the next drag event
    // inside it, and Qt would take the older answer last.
    service.handle("t=a;");
    bool ran = false;
    QTimer::singleShot(0, &service, [&] {
        ran = true;
    });
    QMimeData mime;
    mime.setText(QStringLiteral("text"));
    QDropEvent event(QPointF(4, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    service.drop(&event, false, {1, 1}, {4, 4});
    EXPECT_FALSE(ran);
    EXPECT_FALSE(event.isAccepted());
    EXPECT_TRUE(contains("t=m"));
}
TEST_F(Dnd, ADragEventTakesTheAnswersThatWaitFirst)
{
    // The pane delivers the program's commands that wait for the GUI thread
    // before a drag event answers.
    QByteArrayList waiting;
    service.setCommandDelivery([&](int) {
        for (const auto& command : std::exchange(waiting, {}))
            service.handle(command);
    });
    service.handle("t=a;");
    QMimeData mime;
    mime.setText(QStringLiteral("text"));
    QDropEvent event(QPointF(4, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    service.drop(&event, false, {1, 1}, {4, 4});
    EXPECT_FALSE(event.isAccepted());
    waiting.append("t=m:o=1;text/plain");
    QDropEvent move(QPointF(5, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    service.drop(&move, false, {1, 1}, {5, 4});
    EXPECT_TRUE(waiting.isEmpty());
    EXPECT_TRUE(move.isAccepted());
}
TEST_F(Dnd, ADragEventWaitsForTheAnswerToNewTypes)
{
    // A still pointer sends no more drag events: the event that gives the
    // program the types waits a short time for its answer, without an event loop.
    int waits = 0;
    bool answered = false;
    service.setCommandDelivery([&](int waitMs) {
        if (waitMs <= 0)
            return;
        ++waits;
        EXPECT_LE(waitMs, 100);
        if (!std::exchange(answered, true))
            service.handle("t=m:o=1;text/plain");
    });
    service.handle("t=a;");
    bool ran = false;
    QTimer::singleShot(0, &service, [&] {
        ran = true;
    });
    QMimeData mime;
    mime.setText(QStringLiteral("text"));
    QDropEvent event(QPointF(4, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    service.drop(&event, false, {1, 1}, {4, 4});
    EXPECT_EQ(waits, 1);
    EXPECT_FALSE(ran);
    EXPECT_TRUE(event.isAccepted());
    EXPECT_TRUE(service.acceptsDrag());
    // The same types again: the program has answered them, so no wait.
    QDropEvent move(QPointF(5, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    service.drop(&move, false, {1, 1}, {5, 4});
    EXPECT_EQ(waits, 1);
    EXPECT_TRUE(move.isAccepted());
}
TEST_F(Dnd, AcceptsDragTellsWhatTheLastEventAnswered)
{
    // The desktop learns an answer only from a drag event. An answer that
    // arrives between events is not yet the desktop's.
    service.handle("t=a;");
    QMimeData mime;
    mime.setText(QStringLiteral("text"));
    QDropEvent event(QPointF(4, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    service.drop(&event, false, {1, 1}, {4, 4});
    EXPECT_FALSE(event.isAccepted());
    service.handle("t=m:o=1;text/plain");
    EXPECT_FALSE(service.acceptsDrag());
    QDropEvent move(QPointF(5, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    service.drop(&move, false, {1, 1}, {5, 4});
    EXPECT_TRUE(service.acceptsDrag());
    service.handle("t=m:o=0;");
    EXPECT_TRUE(service.acceptsDrag());
    QDropEvent refused(QPointF(6, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    service.drop(&refused, false, {1, 1}, {6, 4});
    EXPECT_FALSE(refused.isAccepted());
    EXPECT_FALSE(service.acceptsDrag());
}
TEST_F(Dnd, TheAnswerIsCheckedAgainstEachEventsActions)
{
    // A drag can offer no action at first (a source that sets its actions
    // late). The program's answer must count against later events too.
    service.handle("t=a;");
    QMimeData mime;
    mime.setText(QStringLiteral("text"));
    QDropEvent none(QPointF(4, 4), Qt::IgnoreAction, &mime, Qt::LeftButton, Qt::NoModifier);
    service.drop(&none, false, {1, 1}, {4, 4});
    service.handle("t=m:o=1;text/plain");
    EXPECT_FALSE(service.acceptsDrag());
    QDropEvent copy(QPointF(5, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    service.drop(&copy, false, {1, 1}, {5, 4});
    EXPECT_TRUE(copy.isAccepted());
    EXPECT_TRUE(service.acceptsDrag());
    // A type the drag stops offering is not accepted.
    QMimeData html;
    html.setHtml(QStringLiteral("<b>x</b>"));
    QDropEvent other(QPointF(6, 4), Qt::CopyAction, &html, Qt::LeftButton, Qt::NoModifier);
    service.drop(&other, false, {1, 1}, {6, 4});
    EXPECT_FALSE(other.isAccepted());
}
TEST_F(Dnd, QueryEchoAndUnsolicitedDragDenied)
{
    service.handle("t=q:i=123;");
    EXPECT_TRUE(contains("i=123"));
    EXPECT_TRUE(contains("t=q"));
    service.handle("t=o:o=1;text/plain");
    EXPECT_TRUE(contains("EPERM"));
    service.handle("t=e:y=0;YQ==");
    EXPECT_TRUE(contains("EINVAL"));
}
TEST_F(Dnd, ReadBeforeDropAndAfterLeaveDenied)
{
    service.handle("t=a;");
    service.handle("t=r:x=1;");
    EXPECT_TRUE(contains("EPERM"));
    replies.clear();
    QMimeData mime;
    mime.setText(QStringLiteral("private"));
    ASSERT_NO_FATAL_FAILURE(enter(mime));
    service.leave();
    EXPECT_TRUE(contains("x=-1"));
    service.handle("t=r:x=1;");
    EXPECT_TRUE(contains("EPERM"));
    EXPECT_FALSE(contains("cHJpdmF0ZQ=="));
}
TEST_F(Dnd, DropStreamsMimeAndFinishesWithClientAction)
{
    QMimeData mime;
    mime.setText(QStringLiteral("hello desktop"));
    ASSERT_NO_FATAL_FAILURE(enter(mime));
    QObject::connect(&service, &DragDrop::reply, &service, [this](const QByteArray& b) {
        if (b.contains("t=M"))
            QTimer::singleShot(0, &service, [this] {
                service.handle("t=r:x=1;");
            });
        if (b.contains("t=r") && b.contains(";\x1b\\"))
            QTimer::singleShot(0, &service, [this] {
                service.handle("t=r:o=1;");
            });
    });
    QDropEvent event(QPointF(4, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    service.drop(&event, true, {1, 1}, {4, 4});
    EXPECT_TRUE(event.isAccepted());
    EXPECT_EQ(event.dropAction(), Qt::CopyAction);
    EXPECT_TRUE(contains("aGVsbG8gZGVza3RvcA=="));
    EXPECT_TRUE(contains("i=42"));
}
TEST_F(Dnd, TheDropTakesTheActionThatTheProgramFinishesWith)
{
    // The hover chose a copy. The finish names the action of the drop: 1 is a copy, 2 a move.
    EXPECT_EQ(dropFinishing(Qt::CopyAction | Qt::MoveAction, "t=r:o=2;"), Qt::MoveAction);
    EXPECT_EQ(dropFinishing(Qt::CopyAction | Qt::MoveAction, "t=r:o=1;"), Qt::CopyAction);
}
TEST_F(Dnd, AFinishWithAnActionTheDragDoesNotAllowRefusesTheDrop)
{
    // A move that the source does not allow would make it delete its files.
    EXPECT_EQ(dropFinishing(Qt::CopyAction, "t=r:o=2;"), Qt::IgnoreAction);
    // 3 is both actions, not one, and 0 is none: the program refused the drop.
    EXPECT_EQ(dropFinishing(Qt::CopyAction | Qt::MoveAction, "t=r:o=3;"), Qt::IgnoreAction);
    EXPECT_EQ(dropFinishing(Qt::CopyAction | Qt::MoveAction, "t=r:o=0;"), Qt::IgnoreAction);
    // The drop ended each time: the next one is taken.
    EXPECT_EQ(dropFinishing(Qt::CopyAction, "t=r:o=1;"), Qt::CopyAction);
}
TEST_F(Dnd, ResetFromEndReplyReleasesReadBeforeCallback)
{
    for (int attempt = 0; attempt < 2; ++attempt) {
        QMimeData mime;
        mime.setText(QStringLiteral("reset at end"));
        ASSERT_NO_FATAL_FAILURE(enter(mime));
        bool reset = false;
        const auto connection = QObject::connect(&service, &DragDrop::reply, &service, [&](const QByteArray& b) {
            if (b.contains("t=M"))
                QTimer::singleShot(0, &service, [this] {
                    service.handle("t=r:x=1;");
                });
            if (b.contains("t=r") && b.contains(";\x1b\\")) {
                reset = true;
                service.reset();
            }
        });
        QDropEvent event(QPointF(4, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        service.drop(&event, true, {1, 1}, {4, 4});
        QObject::disconnect(connection);
        EXPECT_TRUE(reset);
        EXPECT_FALSE(event.isAccepted());
        EXPECT_FALSE(service.acceptsDrops());
    }
}

TEST_F(Dnd, RemoteReceiverMustReadUrisBeforeFile)
{
    QMimeData mime;
    mime.setText(QStringLiteral("hello"));
    mime.setUrls({QUrl::fromLocalFile(QStringLiteral("/etc/passwd"))});
    ASSERT_NO_FATAL_FAILURE(enter(mime));
    QObject::connect(&service, &DragDrop::reply, &service, [this](const QByteArray& b) {
        if (b.contains("t=M"))
            QTimer::singleShot(0, &service, [this] {
                service.handle("t=r:x=2:y=1;");
            });
        // The error fails the one read. The program ends the drop.
        if (b.contains("t=R"))
            QTimer::singleShot(0, &service, [this] {
                service.handle("t=r;");
            });
    });
    QDropEvent event(QPointF(4, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    service.drop(&event, true, {1, 1}, {4, 4});
    EXPECT_FALSE(event.isAccepted());
    EXPECT_TRUE(contains("EINVAL"));
}

TEST_F(Dnd, RemoteReceiverReadsDirectoryAndChildWithHandles)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QFile file(dir.filePath(QStringLiteral("child")));
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    file.write("remote child");
    file.close();
    QMimeData mime;
    mime.setText(QStringLiteral("hello"));
    mime.setUrls({QUrl::fromLocalFile(dir.path())});
    ASSERT_NO_FATAL_FAILURE(enter(mime));
    service.handle("t=a:x=1;1:remote-machine");
    int stage = 0;
    QObject::connect(&service, &DragDrop::reply, &service, [&](const QByteArray& b) {
        if (b.contains("t=M"))
            QTimer::singleShot(0, &service, [&] {
                service.handle("t=r:x=2;");
            });
        if (b.contains("t=r") && b.contains(";\x1b\\")) {
            ++stage;
            QTimer::singleShot(0, &service, [&, step = stage] {
                if (step == 1)
                    service.handle("t=r:x=2:y=1;");
                if (step == 2)
                    service.handle("t=r:Y=2:x=1;");
                if (step == 3) {
                    service.handle("t=r:Y=2;");
                    service.handle("t=r:o=1;");
                }
            });
        }
    });
    QDropEvent event(QPointF(4, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    service.drop(&event, true, {1, 1}, {4, 4});
    EXPECT_TRUE(event.isAccepted());
    EXPECT_EQ(stage, 3);
    EXPECT_TRUE(contains("X=1"));
    EXPECT_TRUE(contains("X=2"));
    EXPECT_TRUE(contains("cmVtb3RlIGNoaWxk"));
}
TEST_F(Dnd, QueryReplyCanPrecedeDeviceAttributesWithoutGuiDispatch)
{
    EXPECT_EQ(DragDrop::queryReply("t=q:i=4294967295;"), QByteArray("\x1b]72;t=q:i=4294967295;\x1b\\"));
    EXPECT_TRUE(DragDrop::queryReply("t=q:i=4294967296;").isEmpty());
    EXPECT_TRUE(DragDrop::queryReply("t=o:x=1;").isEmpty());
}
TEST_F(Dnd, UnsignedMimeIndexCannotBecomeFinish)
{
    QMimeData mime;
    mime.setText(QStringLiteral("private"));
    ASSERT_NO_FATAL_FAILURE(enter(mime));
    QObject::connect(&service, &DragDrop::reply, &service, [this](const QByteArray& b) {
        if (b.contains("t=M"))
            QTimer::singleShot(0, &service, [this] {
                service.handle("t=r:x=4294967295;");
            });
        if (b.contains("t=R"))
            QTimer::singleShot(0, &service, [this] {
                service.handle("t=r;");
            });
    });
    QDropEvent event(QPointF(4, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    service.drop(&event, true, {1, 1}, {4, 4});
    EXPECT_FALSE(event.isAccepted());
    EXPECT_TRUE(contains("EINVAL"));
}
TEST_F(Dnd, ChunkedEnableAndReset)
{
    service.handle("t=a:i=2:m=1;text/");
    service.handle("t=q:i=99;");
    EXPECT_TRUE(contains("i=99"));
    service.handle("m=0;plain");
    EXPECT_TRUE(service.acceptsDrops());
    service.reset();
    EXPECT_FALSE(service.acceptsDrops());
    EXPECT_FALSE(service.offersDrags());
}
TEST_F(Dnd, RejectedFinalDropSendsLeave)
{
    service.handle("t=a;");
    QMimeData mime;
    mime.setText(QStringLiteral("unwanted"));
    QDropEvent event(QPointF(4, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    service.drop(&event, true, {1, 1}, {4, 4});
    EXPECT_FALSE(event.isAccepted());
    // Qt sends no leave event after a drop, so the client hears it here.
    EXPECT_TRUE(contains("t=m:x=-1:y=-1"));
}
TEST_F(Dnd, DesktopMimeNamesAreFilteredBeforeTheyReachTheProgram)
{
    QMimeData mime;
    mime.setText(QStringLiteral("hello"));
    mime.setData(QStringLiteral("evil/\x1b\\inject"), "x");
    mime.setData(QStringLiteral("spaced type/x"), "y");
    ASSERT_NO_FATAL_FAILURE(enter(mime));
    EXPECT_TRUE(contains("text/plain"));
    EXPECT_FALSE(contains("inject"));
    EXPECT_FALSE(contains("spaced"));
}
TEST_F(Dnd, ControlPayloadsAreBoundedAndReportedToTheirRole)
{
    service.handle("t=a;");
    service.handle("t=a:x=1;" + QByteArray(200, 'a'));
    EXPECT_TRUE(contains("t=R"));
    EXPECT_TRUE(contains("EINVAL"));
    replies.clear();
    service.handle("t=r:x=1;" + QByteArray(5000, 'a'));
    EXPECT_TRUE(contains("EFBIG"));
    EXPECT_FALSE(contains("t=E"));
    replies.clear();
    service.handle("t=m:m=1;" + QByteArray(4096, 'a'));
    for (int n = 0; n < 40 && !contains("EFBIG"); ++n)
        service.handle("m=1;" + QByteArray(4096, 'a'));
    EXPECT_TRUE(contains("EFBIG"));
    EXPECT_FALSE(contains("t=E"));
}
TEST_F(Dnd, OverlongCommandGetsEfbigAndEndsTheProtocol)
{
    service.handle("t=a;");
    ASSERT_TRUE(service.acceptsDrops());
    // A payload over one packet (4096 bytes) is an error, but the protocol goes on.
    service.handle("t=r:x=1;" + QByteArray(4097, 'a'));
    EXPECT_TRUE(contains("t=R"));
    EXPECT_TRUE(contains("EFBIG"));
    EXPECT_TRUE(service.acceptsDrops());
    replies.clear();
    // The terminal hands on the first 8193 bytes of a command over 8192.
    const QByteArray command = "t=r:x=1:" + QByteArray(8193 - 8, 'z');
    ASSERT_EQ(command.size(), 8193);
    service.handle(command);
    EXPECT_TRUE(contains("t=R"));
    EXPECT_TRUE(contains("EFBIG"));
    EXPECT_FALSE(service.acceptsDrops());
}
TEST_F(Dnd, OversizedCommandsGetNoReplyWithoutTheProtocol)
{
    // A program that uses no role, such as one that prints a binary file.
    service.handle("t=r:x=1;" + QByteArray(4097, 'a'));
    service.handle("t=e:y=0:" + QByteArray(8193 - 8, 'z'));
    service.handle(QByteArray(8193, 'z'));
    EXPECT_TRUE(replies.isEmpty());
    // A message that is being put together is the protocol in use.
    service.handle("t=o:x=0:m=1;text/");
    service.handle("m=0;" + QByteArray(4097, 'a'));
    EXPECT_TRUE(contains("t=E"));
    EXPECT_TRUE(contains("EFBIG"));
    replies.clear();
    // So is a role: a drag source hears of an overlong command, and the protocol ends.
    service.handle("t=o:x=1;");
    ASSERT_TRUE(service.offersDrags());
    service.handle("t=e:y=0:" + QByteArray(8193 - 8, 'z'));
    EXPECT_TRUE(contains("t=E"));
    EXPECT_TRUE(contains("EFBIG"));
    EXPECT_FALSE(service.offersDrags());
}
TEST_F(Dnd, ChunksOfAFailedMessageStartNoNewMessage)
{
    // A MIME list over the 128 KiB limit of control messages.
    service.handle("t=a:m=1;" + QByteArray(4096, 'a'));
    for (int n = 0; n < 40 && !contains("EFBIG"); ++n)
        service.handle("m=1;" + QByteArray(4096, 'a'));
    ASSERT_TRUE(contains("EFBIG"));
    replies.clear();
    // Its tail is dropped: no second error, and its last chunk enables nothing.
    for (int n = 0; n < 40; ++n)
        service.handle("m=1;" + QByteArray(4096, 'a'));
    service.handle("m=0;text/plain");
    EXPECT_TRUE(replies.isEmpty());
    EXPECT_FALSE(service.acceptsDrops());
    // A chunk that names another id ends the protocol, and the rest of its message goes too.
    service.handle("t=a:i=1:m=1;text/");
    service.handle("i=2:m=1;x");
    service.handle("m=0;plain");
    EXPECT_FALSE(service.acceptsDrops());
    // The next message is read again.
    service.handle("t=a;");
    EXPECT_TRUE(service.acceptsDrops());
}
TEST_F(Dnd, MalformedMetadataDecidesFromItsOwnMore)
{
    // A first packet that does not parse, with chunks after it: they start no new message.
    service.handle("t=a:i=bad:m=1;text/");
    service.handle("m=0;plain");
    EXPECT_FALSE(service.acceptsDrops());
    // The last chunk of a message does not parse: the next message is read.
    service.handle("t=a:m=1;text/");
    service.handle("i=bad:m=0;plain");
    service.handle("t=a;");
    EXPECT_TRUE(service.acceptsDrops());
}
TEST_F(Dnd, ARefusedReplyDropsTheRestOfTheMessage)
{
    // The pane ends the protocol when it cannot write a reply.
    const auto connection = QObject::connect(&service, &DragDrop::reply, &service, [this] {
        service.end();
    });
    service.handle("t=a:m=1;text/");
    service.handle("t=q;");
    ASSERT_TRUE(contains("t=q"));
    service.handle("m=0;plain");
    EXPECT_FALSE(service.acceptsDrops());
    service.handle("t=a;");
    EXPECT_TRUE(service.acceptsDrops());
    QObject::disconnect(connection);
    // A terminal reset ends the message too: what follows is a new one, here an untyped t=a.
    service.handle("t=A;");
    service.handle("t=a:m=1;text/");
    service.reset();
    service.handle("m=0;plain");
    EXPECT_TRUE(service.acceptsDrops());
}
TEST_F(Dnd, AnAbortDropsPacketsToTheNextLastChunk)
{
    service.handle("t=a;");
    // Packets were lost in a message: its rest enables nothing.
    service.handle("t=A:m=1;");
    service.abort(DragDrop::Lost::Packets);
    service.handle("m=1;text/");
    service.handle("m=0;plain");
    EXPECT_FALSE(service.acceptsDrops());
    service.handle("t=a;");
    EXPECT_TRUE(service.acceptsDrops());
    // The lost packets held the first one of a message.
    service.abort(DragDrop::Lost::Packets);
    service.handle("m=0;text/plain");
    EXPECT_FALSE(service.acceptsDrops());
    service.handle("t=a;");
    EXPECT_TRUE(service.acceptsDrops());
}
TEST_F(Dnd, AnAbortWithoutLostPacketsKeepsTheNextMessage)
{
    // The pane dropped only file transfer commands: the protocol is whole.
    service.handle("t=a;");
    service.abort(DragDrop::Lost::Nothing);
    EXPECT_TRUE(service.acceptsDrops());
    // A message that was being put together keeps the rest of its chunks: its last one ends it.
    service.handle("t=A:m=1;");
    service.abort(DragDrop::Lost::Nothing);
    service.handle("m=0;");
    EXPECT_FALSE(service.acceptsDrops());
    service.handle("t=a;");
    EXPECT_TRUE(service.acceptsDrops());
}
TEST_F(Dnd, AnAbortAfterALostResetSendsNoError)
{
    // The lost reset ended the drop; the lost packets came after it.
    QMimeData mime;
    mime.setText(QStringLiteral("text"));
    ASSERT_NO_FATAL_FAILURE(enter(mime));
    QDropEvent drop(QPointF(5, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    bool aborted = false;
    QTimer::singleShot(0, &service, [&] {
        aborted = true;
        service.abort(DragDrop::Lost::Packets, true);
    });
    QElapsedTimer elapsed;
    elapsed.start();
    service.drop(&drop, true, {1, 1}, {5, 4});
    // The abort ended the drop: it did not wait out the 30 s for the program.
    EXPECT_TRUE(aborted);
    EXPECT_LT(elapsed.elapsed(), 5000);
    EXPECT_FALSE(service.acceptsDrops());
    EXPECT_FALSE(contains("ENOMEM"));
    EXPECT_FALSE(drop.isAccepted());
}
TEST_F(Dnd, AnAbortThatLostAResetStartsANewMessage)
{
    // The reset ended the message that was being put together, and every
    // dropped OSC 72 packet came before it.
    service.handle("t=a;");
    service.handle("t=A:m=1;");
    service.abort(DragDrop::Lost::Reset);
    EXPECT_FALSE(service.acceptsDrops());
    service.handle("t=a;");
    EXPECT_TRUE(service.acceptsDrops());
}
TEST_F(Dnd, ChunkedStatusIsReadAsOneList)
{
    for (const auto* last : {"plain", "html"}) {
        service.reset();
        service.handle("t=a:i=42;");
        QMimeData mime;
        mime.setText(QStringLiteral("hello"));
        QDropEvent event(QPointF(4, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        service.drop(&event, false, {1, 1}, {4, 4});
        service.handle("t=m:o=1:m=1;text/");
        service.handle(QByteArray("m=0;") + last);
        QDropEvent move(QPointF(5, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        service.drop(&move, false, {1, 1}, {5, 4});
        // The source offers text/plain only.
        EXPECT_EQ(move.isAccepted(), QByteArray(last) == "plain") << last;
        service.leave();
    }
}
TEST_F(Dnd, AResetFromOnePacketStopsTheRestOfItsMessage)
{
    service.handle("t=a;");
    QMimeData mime;
    // About 9 KB of MIME names: three packets.
    for (int n = 0; n < 40; ++n)
        mime.setData(QStringLiteral("application/x-long-%1-").arg(n) + QString(200, QLatin1Char('a')), "x");
    int packets = 0;
    QObject::connect(&service, &DragDrop::reply, &service, [&](const QByteArray& b) {
        if (!b.contains("t=m"))
            return;
        ++packets;
        // The pane ends the protocol when it cannot write a reply.
        service.end();
    });
    QDropEvent event(QPointF(4, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    service.drop(&event, false, {1, 1}, {4, 4});
    EXPECT_EQ(packets, 1);
    EXPECT_FALSE(event.isAccepted());
}
TEST_F(Dnd, FileUrlWithRemoteHostIsNotRead)
{
    QMimeData mime;
    mime.setText(QStringLiteral("hello"));
    mime.setUrls({QUrl(QStringLiteral("file://server/etc/passwd"))});
    ASSERT_NO_FATAL_FAILURE(enter(mime));
    int stage = 0;
    QObject::connect(&service, &DragDrop::reply, &service, [&](const QByteArray& b) {
        if (b.contains("t=M"))
            QTimer::singleShot(0, &service, [&] {
                service.handle("t=r:x=2;");
            });
        if (b.contains("t=r") && b.contains(";\x1b\\") && ++stage == 1)
            QTimer::singleShot(0, &service, [&] {
                service.handle("t=r:x=2:y=1;");
            });
        if (b.contains("t=R"))
            QTimer::singleShot(0, &service, [&] {
                service.handle("t=r;");
            });
    });
    QDropEvent event(QPointF(4, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    service.drop(&event, true, {1, 1}, {4, 4});
    EXPECT_FALSE(event.isAccepted());
    EXPECT_TRUE(contains("EUNKNOWN"));
}
TEST_F(Dnd, AnUnreadableEntryFailsOnlyItsRead)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeFile(dir.filePath(QStringLiteral("present")), "still here"));
    QMimeData mime;
    mime.setText(QStringLiteral("hello"));
    mime.setUrls({QUrl::fromLocalFile(dir.filePath(QStringLiteral("missing"))),
                  QUrl::fromLocalFile(dir.filePath(QStringLiteral("present")))});
    ASSERT_NO_FATAL_FAILURE(enter(mime));
    int ends = 0;
    QObject::connect(&service, &DragDrop::reply, &service, [&](const QByteArray& b) {
        if (b.contains("t=M"))
            QTimer::singleShot(0, &service, [&] {
                service.handle("t=r:x=2;");
            });
        // The missing file fails its read, and the drop goes on to the next one.
        if (b.contains("t=R"))
            QTimer::singleShot(0, &service, [&] {
                service.handle("t=r:x=2:y=2;");
            });
        if (b.contains("t=r") && b.contains(";\x1b\\")) {
            QTimer::singleShot(0, &service, [&, step = ++ends] {
                service.handle(step == 1 ? "t=r:x=2:y=1;" : "t=r:o=1;");
            });
        }
    });
    QDropEvent event(QPointF(4, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    service.drop(&event, true, {1, 1}, {4, 4});
    EXPECT_TRUE(contains("ENOENT"));
    EXPECT_TRUE(contains(QByteArray("still here").toBase64()));
    EXPECT_EQ(ends, 2);
    EXPECT_TRUE(event.isAccepted());
}
TEST_F(Dnd, AListingNamesTheBytesOnDiskAndLeavesOutNamesThatAreNotUtf8)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString tree = dir.filePath(QStringLiteral("tree"));
    ASSERT_TRUE(QDir().mkpath(tree));
    ASSERT_TRUE(writeFile(tree + QStringLiteral("/ok"), "fine"));
    // Two names that are not UTF-8. As QStrings both would read as U+FFFD,
    // the same name twice, and the receiver would refuse the whole listing.
    const QByteArray raw = QFile::encodeName(tree);
    // QTemporaryDir cannot remove a name that is not UTF-8: the test removes
    // its own, before the folder goes.
    QByteArrayList made;
    const auto removeMade = qScopeGuard([&made] {
        for (const QByteArray& path : made)
            ::unlink(path.constData());
    });
    for (const char* name : {"/\xff", "/\xfe"}) {
        const int fd = ::open((raw + name).constData(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0)
            GTEST_SKIP() << "the file system refuses names that are not UTF-8";
        made.append(raw + name);
        ::close(fd);
    }
    QMimeData mime;
    mime.setText(QStringLiteral("hello"));
    mime.setUrls({QUrl::fromLocalFile(tree)});
    ASSERT_NO_FATAL_FAILURE(enter(mime));
    service.handle("t=a:x=1;1:remote-machine");
    QByteArray listing;
    int ends = 0;
    QObject::connect(&service, &DragDrop::reply, &service, [&](const QByteArray& b) {
        if (b.contains("t=M"))
            QTimer::singleShot(0, &service, [&] {
                service.handle("t=r:x=2;");
            });
        if (b.contains("t=r") && b.contains("X=2") && !b.contains(";\x1b\\"))
            listing += b.mid(b.lastIndexOf(';') + 1).chopped(2);
        if (b.contains("t=r") && b.contains(";\x1b\\")) {
            QTimer::singleShot(0, &service, [&, step = ++ends] {
                if (step == 1)
                    service.handle("t=r:x=2:y=1;");
                if (step == 2)
                    service.handle("t=r:Y=2:x=1;");
                if (step == 3) {
                    service.handle("t=r:Y=2;");
                    service.handle("t=r:o=1;");
                }
            });
        }
    });
    QDropEvent event(QPointF(4, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    service.drop(&event, true, {1, 1}, {4, 4});
    EXPECT_EQ(QByteArray::fromBase64(listing), QByteArray("ok"));
    // The child is read by its name on disk.
    EXPECT_TRUE(contains(QByteArray("fine").toBase64()));
    EXPECT_FALSE(contains("ENOENT"));
    EXPECT_TRUE(event.isAccepted());
}
TEST(DragTrees, EachFinishedTreeRemainsForItsOwnLifetime)
{
    auto& trees = DragTrees::instance();
    const auto before = trees.size();
    // The singleton outlives the test: a failed ASSERT puts it back too.
    const auto restore = qScopeGuard([&trees] {
        trees.setLifetime(DragTrees::DefaultLifetime);
    });
    trees.setLifetime(std::chrono::milliseconds(100));
    auto first = trees.create();
    ASSERT_TRUE(first);
    const QString firstPath = first->path();
    trees.finish(first);
    // Only the process holds the tree now, as after the pane that made it closed.
    first.reset();
    // The next drag starts while a drop target may still copy from the first tree.
    trees.setLifetime(std::chrono::seconds(30));
    auto second = trees.create();
    ASSERT_TRUE(second);
    EXPECT_TRUE(QFileInfo::exists(firstPath));
    trees.finish(second);
    EXPECT_TRUE(waitUntil([&] {
        return !QFileInfo::exists(firstPath);
    }));
    EXPECT_TRUE(QFileInfo::exists(second->path()));
    trees.remove(second);
    const QString secondPath = second->path();
    second.reset();
    EXPECT_FALSE(QFileInfo::exists(secondPath));
    EXPECT_EQ(trees.size(), before);
}
TEST(DragTrees, HoldsOnlyFilesInsideATree)
{
    auto& trees = DragTrees::instance();
    auto tree = trees.create();
    ASSERT_TRUE(tree);
    const QByteArray root = QFile::encodeName(tree->path());
    ASSERT_TRUE(QDir().mkpath(tree->filePath(QStringLiteral("1/dir"))));
    ASSERT_TRUE(writeFile(tree->filePath(QStringLiteral("1/dir/file")), "x"));
    ASSERT_EQ(::symlink("/etc", (root + "/1/out").constData()), 0);
    EXPECT_TRUE(trees.holds(root + "/1/dir"));
    EXPECT_TRUE(trees.holds(root + "/1/dir/file"));
    // The link is inside, and a read sends its target. What it points to is not.
    EXPECT_TRUE(trees.holds(root + "/1/out"));
    EXPECT_FALSE(trees.holds(root + "/1/out/passwd"));
    EXPECT_FALSE(trees.holds(root + "/1/.."));
    EXPECT_FALSE(trees.holds(root));
    EXPECT_FALSE(trees.holds("/etc/passwd"));
    trees.remove(tree);
    EXPECT_FALSE(trees.holds(root + "/1/dir/file"));
}
// A drag that the program in the pane starts. The offscreen platform, which
// main() sets, ends each drag at once without a drop, as a drag that the user canceled.
struct DndSource : Dnd
{
    QWindow window;
    QTemporaryDir temp;
    // TMPDIR before SetUp changed it: unset (nullopt) or a value, which can be empty.
    std::optional<QByteArray> oldTemp;
    bool changedTemp = false;
    void SetUp() override
    {
        Dnd::SetUp();
        ASSERT_TRUE(temp.isValid());
        // The trees of remote drags go into the test's own directory.
        if (qEnvironmentVariableIsSet("TMPDIR"))
            oldTemp = qgetenv("TMPDIR");
        changedTemp = true;
        qputenv("TMPDIR", QFile::encodeName(temp.path()));
        QGuiApplicationPrivate::mouse_buttons = Qt::LeftButton;
    }
    void TearDown() override
    {
        QGuiApplicationPrivate::mouse_buttons = Qt::NoButton;
        // TearDown runs also after a SetUp that stopped before it changed TMPDIR.
        if (!changedTemp)
            return;
        if (oldTemp)
            qputenv("TMPDIR", *oldTemp);
        else
            qunsetenv("TMPDIR");
    }
    bool tempEmpty()
    {
        return QDir(temp.path()).isEmpty(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden);
    }
    // The program offers @p types after a press and a move, from a computer with @p machine.
    void offer(const QByteArray& machine, const QByteArray& types)
    {
        service.handle("t=o:x=1;" + machine);
        service.press({0, 0});
        ASSERT_TRUE(service.move(&window, {40, 0}, {1, 1}, {40, 0}));
        service.handle("t=o:o=3;" + types);
        ASSERT_FALSE(contains("t=E"));
    }
    void data(int index, const QByteArray& bytes)
    {
        service.handle("t=p:x=" + QByteArray::number(index) + ";" + bytes.toBase64());
        service.handle("t=p:x=" + QByteArray::number(index) + ";");
    }
    void startDrag()
    {
        service.handle("t=P:x=-1;");
    }
};
TEST_F(DndSource, ACanceledDragNamesNoAction)
{
    ASSERT_NO_FATAL_FAILURE(offer(QByteArray::fromStdString(AfterglowProto::dndMachineId()), "text/plain"));
    data(0, "dragged text");
    startDrag();
    ASSERT_TRUE(waitUntil([&] {
        return contains("x=4");
    }));
    // y=1: no drop. o=0: no action, so a source deletes nothing.
    EXPECT_TRUE(contains("o=0:t=e:x=4:y=1"));
}
TEST_F(DndSource, ADragSaysThatItStarts)
{
    ASSERT_NO_FATAL_FAILURE(offer(QByteArray::fromStdString(AfterglowProto::dndMachineId()), "text/plain"));
    data(0, "dragged text");
    // The window releases the keys that programs hold when it hears this,
    // before QDrag::exec takes the key events. The offscreen platform ends a
    // drag at once, with no event loop: this test sees the signal, once,
    // while the drag runs, but not its order with exec().
    int starts = 0;
    bool madeTheDrag = false, dragging = false;
    QObject::connect(&service, &DragDrop::dragStarting, &service, [&] {
        ++starts;
        madeTheDrag = window.findChild<QDrag*>() != nullptr;
        dragging = service.dragging();
    });
    startDrag();
    ASSERT_TRUE(waitUntil([&] {
        return contains("x=4");
    }));
    EXPECT_EQ(starts, 1);
    EXPECT_TRUE(madeTheDrag);
    EXPECT_TRUE(dragging);
    EXPECT_FALSE(service.dragging());
}
TEST_F(DndSource, ACanceledRemoteDragRemovesItsTreeAtOnce)
{
    ASSERT_NO_FATAL_FAILURE(offer("1:remote-machine", "text/uri-list"));
    data(0, "file:///home/someone/notes.txt\r\n");
    bool made = false;
    QObject::connect(&service, &DragDrop::reply, &service, [&](const QByteArray& b) {
        if (!b.contains("t=k"))
            return;
        made = !tempEmpty();
        QTimer::singleShot(0, &service, [&] {
            service.handle("t=k:x=1:X=0;" + QByteArray("remote notes").toBase64());
            service.handle("t=k:x=1:X=0;");
        });
    });
    startDrag();
    ASSERT_TRUE(waitUntil([&] {
        return contains("x=4");
    }));
    EXPECT_TRUE(made);
    EXPECT_TRUE(contains("o=0:t=e:x=4:y=1"));
    EXPECT_TRUE(tempEmpty());
}
TEST_F(DndSource, AnEntryStoppedInTheMiddleLeavesNoTree)
{
    // kitty 0.49.0 used freed memory when a drag source item was aborted
    // in the middle of its data. Each way to stop: the program cancels,
    // the terminal resets, packets are lost.
    for (int way = 0; way < 3; ++way) {
        SCOPED_TRACE(way);
        replies.clear();
        ASSERT_NO_FATAL_FAILURE(offer("1:remote-machine", "text/uri-list"));
        data(0, "file:///home/someone/notes.txt\r\n");
        bool stopped = false;
        auto connection = QObject::connect(&service, &DragDrop::reply, &service, [&](const QByteArray& b) {
            if (!b.contains("t=k") || stopped)
                return;
            stopped = true;
            QTimer::singleShot(0, &service, [&, way] {
                // The first part of the file, and not its end.
                service.handle("t=k:x=1:X=0;" + QByteArray("first part ").toBase64());
                if (way == 0)
                    service.handle("t=E;");
                else if (way == 1)
                    service.reset();
                else
                    service.abort(DragDrop::Lost::Packets);
                // Data for the entry after the stop goes nowhere.
                service.handle("t=k:x=1:X=0;" + QByteArray("rest").toBase64());
                service.handle("t=k:x=1:X=0;");
            });
        });
        startDrag();
        ASSERT_TRUE(waitUntil([&] {
            return stopped && tempEmpty();
        }));
        QObject::disconnect(connection);
        service.reset();
    }
}
TEST_F(DndSource, ATreeRemainsWhenTheReplyToItsDropCannotBeWritten)
{
    auto& trees = DragTrees::instance();
    const auto restore = qScopeGuard([&trees] {
        trees.setLifetime(DragTrees::DefaultLifetime);
    });
    trees.setLifetime(std::chrono::seconds(2));
    ASSERT_NO_FATAL_FAILURE(offer("1:remote-machine", "text/uri-list"));
    data(0, "file:///home/someone/notes.txt\r\n");
    // An ASSERT in the slot would leave only the slot: what it found is checked after the wait.
    bool made = false, refuse = false, noDrag = false;
    QObject::connect(&service, &DragDrop::reply, &service, [&](const QByteArray& b) {
        if (b.contains("t=k")) {
            made = !tempEmpty();
            QTimer::singleShot(0, &service, [&] {
                service.handle("t=k:x=1:X=0;" + QByteArray("remote notes").toBase64());
                service.handle("t=k:x=1:X=0;");
            });
        } else if (refuse && b.contains("x=3")) {
            // The pane ends the protocol when it cannot write a reply.
            service.end();
        } else if (b.contains("t=E")) {
            // The offscreen platform drops nothing: play the drop that a
            // desktop makes. The pointer is released over a target that
            // takes the copy and reads the paths, which announces the drop.
            auto* drag = window.findChild<QDrag*>();
            if (!drag) {
                noDrag = true;
                return;
            }
            Q_EMIT drag->actionChanged(Qt::CopyAction);
            QGuiApplicationPrivate::mouse_buttons = Qt::NoButton;
            refuse = true;
            drag->mimeData()->data(QStringLiteral("text/uri-list"));
        }
    });
    startDrag();
    ASSERT_TRUE(waitUntil([&] {
        return noDrag || contains("x=3");
    }));
    ASSERT_FALSE(noDrag) << "no QDrag ran when the service sent t=E";
    EXPECT_TRUE(made);
    // The drop target can still copy from the tree.
    EXPECT_FALSE(tempEmpty());
    EXPECT_TRUE(waitUntil([&] {
        return tempEmpty();
    }));
}
TEST_F(DndSource, ATreeWithMoreDirectoriesThanOpenHandlesIsCopied)
{
    ASSERT_NO_FATAL_FAILURE(offer("1:remote-machine", "text/uri-list"));
    data(0, "file:///home/someone/top\r\n");
    // 300 nested directories, over the 256 open handles. Each one closes
    // when its one child is done, so no more than two are open at once.
    constexpr int Depth = 300;
    QByteArrayList packets{"t=k:x=1:X=2;" + QByteArray("d").toBase64(), "t=k:x=1:X=2;"};
    for (int level = 0; level < Depth; ++level) {
        const QByteArray meta =
            "t=k:x=1:Y=" + QByteArray::number(2 + level) + ":y=1:X=" + QByteArray::number(3 + level) + ";";
        if (level + 1 < Depth)
            packets << meta + QByteArray("d").toBase64();
        packets << meta;
    }
    QObject::connect(&service, &DragDrop::reply, &service, [&](const QByteArray& b) {
        if (b.contains("t=k"))
            QTimer::singleShot(0, &service, [&] {
                for (const auto& packet : packets)
                    service.handle(packet);
            });
    });
    startDrag();
    // The drag started: the whole tree arrived.
    ASSERT_TRUE(waitUntil([&] {
        return contains("x=4") || contains("EINVAL") || contains("EMFILE");
    }));
    EXPECT_FALSE(contains("EINVAL"));
    EXPECT_FALSE(contains("EMFILE"));
    EXPECT_TRUE(contains("x=4"));
}
TEST_F(DndSource, ANegativeKindIsNoEntry)
{
    EXPECT_FALSE(AfterglowProto::dndIsDirectoryKind(-1));
    EXPECT_FALSE(AfterglowProto::dndIsDirectoryKind(AfterglowProto::DndLinkKind));
    EXPECT_TRUE(AfterglowProto::dndIsDirectoryKind(AfterglowProto::DndFirstHandle));
    ASSERT_NO_FATAL_FAILURE(offer("1:remote-machine", "text/uri-list"));
    data(0, "file:///home/someone/top\r\n");
    QObject::connect(&service, &DragDrop::reply, &service, [&](const QByteArray& b) {
        if (b.contains("t=k"))
            QTimer::singleShot(0, &service, [&] {
                service.handle("t=k:x=1:X=-1;");
            });
    });
    startDrag();
    ASSERT_TRUE(waitUntil([&] {
        return contains("x=4") || contains("EINVAL");
    }));
    EXPECT_TRUE(contains("EINVAL"));
    EXPECT_FALSE(contains("x=4"));
    EXPECT_TRUE(tempEmpty());
}
TEST_F(DndSource, AProgramThatCancelsTheCopyCanOfferAgainInTheSamePress)
{
    ASSERT_NO_FATAL_FAILURE(offer("1:remote-machine", "text/uri-list"));
    data(0, "file:///home/someone/notes.txt\r\n");
    QObject::connect(&service, &DragDrop::reply, &service, [&](const QByteArray& b) {
        if (b.contains("t=k"))
            QTimer::singleShot(0, &service, [&] {
                service.handle("t=k:x=1:X=0;" + QByteArray("part").toBase64());
                service.handle("t=E;");
            });
    });
    startDrag();
    ASSERT_TRUE(waitUntil([&] {
        return contains("t=k") && tempEmpty();
    }));
    // The press goes on: the next move is a new gesture, and its offer is taken.
    replies.clear();
    ASSERT_TRUE(service.move(&window, {60, 0}, {2, 1}, {60, 0}));
    service.handle("t=o:o=3;text/plain");
    EXPECT_FALSE(contains("EPERM"));
}
TEST_F(DndSource, AStartAfterAResetSendsNothing)
{
    ASSERT_NO_FATAL_FAILURE(offer(QByteArray::fromStdString(AfterglowProto::dndMachineId()), "text/plain"));
    data(0, "dragged text");
    startDrag();
    // The program ended before the queued start ran. The shell reads what comes now.
    service.reset();
    replies.clear();
    QCoreApplication::processEvents();
    QCoreApplication::processEvents();
    EXPECT_TRUE(replies.isEmpty());
}
TEST_F(DndSource, ARefusedRequestForATreeSendsNoOtherRequest)
{
    ASSERT_NO_FATAL_FAILURE(offer("1:remote-machine", "text/uri-list"));
    data(0, "file:///home/someone/a\r\nfile:///home/someone/b\r\n");
    int requests = 0;
    QObject::connect(&service, &DragDrop::reply, &service, [&](const QByteArray& b) {
        if (!b.contains("t=k"))
            return;
        ++requests;
        // The pane ends the protocol when it cannot write a reply.
        service.end();
    });
    startDrag();
    ASSERT_TRUE(waitUntil([&] {
        return requests > 0 && tempEmpty();
    }));
    QCoreApplication::processEvents();
    EXPECT_EQ(requests, 1);
}
TEST(RemoteTreeLinks, LinksCannotLeaveTheTreeThroughOtherLinks)
{
    QTemporaryDir tree;
    ASSERT_TRUE(tree.isValid());
    const QString root = tree.path();
    ASSERT_TRUE(QDir().mkpath(root + QStringLiteral("/1/a/b")));
    EXPECT_TRUE(linkStaysInside(root + QStringLiteral("/1/a/b/s1"), "../..", root));
    ASSERT_EQ(::symlink("../..", QFile::encodeName(root + QStringLiteral("/1/a/b/s1")).constData()), 0);
    // Lexically "s1/../.." stays inside, but on disk it resolves above the tree.
    EXPECT_FALSE(linkStaysInside(root + QStringLiteral("/1/a/b/s2"), "s1/../..", root));
    EXPECT_FALSE(linkStaysInside(root + QStringLiteral("/1/a/b/s3"), "later/../..", root));
    EXPECT_FALSE(linkStaysInside(root + QStringLiteral("/1/s4"), "../..", root));
    EXPECT_TRUE(linkStaysInside(root + QStringLiteral("/1/a/b/s5"), "s1/a", root));
}
// aglow dnd in a pseudo-terminal that the test makes. Each OSC 72 sequence
// that it writes is kept, and goes to the service when relay is set.
struct AglowDrop : Dnd
{
    pid_t child = -1;
    int master = -1;
    bool relay = true;
    std::unique_ptr<QSocketNotifier> notifier;
    QByteArray pending;
    QByteArrayList sent;
    // Everything that the program wrote to the terminal, its screen among it.
    QByteArray output;
    // Runs after each read of what the program wrote, also while a drop waits for the program.
    std::function<void()> onOutput;
    // Whether this computer has a machine id: a drop from a program on it is then local.
    static bool hasMachineId()
    {
        return !AfterglowProto::dndMachineId().empty();
    }
    // A variable of the test's environment that the program does not get:
    // TERM is set again, and the others lead to the terminal that runs the
    // test (the user's Afterglow, or tmux with its passthrough).
    static bool leftOut(const char* variable)
    {
        for (const char* prefix : {"TERM=", "TMUX=", "TMUX_PANE=", "AFTERGLOW_SOCKET=", "AFTERGLOW_PANE_ID="})
            if (std::strncmp(variable, prefix, std::strlen(prefix)) == 0)
                return true;
        return false;
    }
    static QByteArray readFile(const QString& path)
    {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("missing");
    }
    void TearDown() override
    {
        notifier.reset();
        if (child > 0) {
            ::kill(child, SIGKILL);
            ::waitpid(child, nullptr, 0);
        }
        if (master >= 0)
            ::close(master);
    }
    // Runs @p argv in @p cwd with TERM=xterm-256color, in an environment of
    // its own. The program's path, its arguments and its environment are
    // made before fork: the child only changes directory and executes the
    // path, with no search that could allocate.
    bool start(const QString& cwd, const QStringList& argv)
    {
        const QString program =
            argv.front().contains(QLatin1Char('/')) ? argv.front() : QStandardPaths::findExecutable(argv.front());
        if (program.isEmpty())
            return false;
        const QByteArray path = QFile::encodeName(program);
        std::vector<QByteArray> bytes;
        for (const auto& arg : argv)
            bytes.push_back(QFile::encodeName(arg));
        std::vector<char*> args;
        for (auto& arg : bytes)
            args.push_back(arg.data());
        args.push_back(nullptr);
        std::vector<QByteArray> variables;
        for (char** variable = environ; *variable; ++variable)
            if (!leftOut(*variable))
                variables.emplace_back(*variable);
        variables.emplace_back("TERM=xterm-256color");
        std::vector<char*> environment;
        for (auto& variable : variables)
            environment.push_back(variable.data());
        environment.push_back(nullptr);
        const QByteArray directory = QFile::encodeName(cwd);
        winsize size{30, 100, 900, 600};
        child = ::forkpty(&master, nullptr, nullptr, &size);
        if (child == 0) {
            if (::chdir(directory.constData()) == 0)
                ::execve(path.constData(), args.data(), environment.data());
            ::_exit(127);
        }
        if (child < 0)
            return false;
        QObject::connect(&service, &DragDrop::reply, &service, [this](const QByteArray& reply) {
            if (relay)
                write(reply);
        });
        notifier = std::make_unique<QSocketNotifier>(master, QSocketNotifier::Read);
        QObject::connect(notifier.get(), &QSocketNotifier::activated, &service, [this] {
            char buffer[65536];
            const auto n = ::read(master, buffer, sizeof buffer);
            if (n <= 0) {
                notifier->setEnabled(false);
                return;
            }
            pending.append(buffer, n);
            output.append(buffer, n);
            if (onOutput)
                onOutput();
            for (qsizetype at = pending.indexOf("\x1b]72;"); at >= 0; at = pending.indexOf("\x1b]72;")) {
                const auto end = pending.indexOf("\x1b\\", at);
                if (end < 0) {
                    pending.remove(0, at);
                    return;
                }
                const auto command = pending.mid(at + 5, end - at - 5);
                sent.append(command);
                if (relay)
                    service.handle(command);
                pending.remove(0, end + 2);
            }
            // Text and other escape codes of the program: only a partial OSC 72 can matter.
            const auto partial = pending.lastIndexOf('\x1b');
            pending = partial >= 0 ? pending.mid(partial) : QByteArray();
        });
        return true;
    }
    void write(const QByteArray& bytes)
    {
        for (qsizetype at = 0; at < bytes.size();) {
            const auto n = ::write(master, bytes.constData() + at, std::size_t(bytes.size() - at));
            if (n <= 0)
                return;
            at += n;
        }
    }
    // What a terminal says to the program.
    void say(const QByteArray& command)
    {
        write("\x1b]72;" + command + "\x1b\\");
    }
    bool waitFor(const std::function<bool()>& done, int ms = 10000)
    {
        return waitUntil(done, ms);
    }
    void settle(int ms = 300)
    {
        QElapsedTimer elapsed;
        elapsed.start();
        while (elapsed.elapsed() < ms)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    }
    bool saw(const QByteArray& text)
    {
        return std::any_of(sent.begin(), sent.end(), [&](const QByteArray& c) {
            return c.contains(text);
        });
    }
    qsizetype count(const QByteArray& text)
    {
        return std::count_if(sent.begin(), sent.end(), [&](const QByteArray& c) {
            return c.contains(text);
        });
    }
    // Whether the program still runs. One that ended is reaped here.
    bool running()
    {
        if (child > 0 && ::waitpid(child, nullptr, WNOHANG) == 0)
            return true;
        child = -1;
        return false;
    }
    // Moves a drag of @p mime over the pane until the program accepts it.
    // The program answers each move with the action it takes.
    bool hover(QMimeData& mime, Qt::DropActions actions)
    {
        bool accepted = false;
        QElapsedTimer elapsed;
        elapsed.start();
        for (int x = 4; !accepted && elapsed.elapsed() < 10000; ++x) {
            QDropEvent move(QPointF(x, 40), actions, &mime, Qt::LeftButton, Qt::NoModifier);
            service.drop(&move, false, {10, 2}, {x, 40});
            accepted = move.isAccepted();
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        }
        return accepted;
    }
    // Drops @p urls on the program, as a desktop drag that is not from this
    // window, with @p actions, once a move was accepted. Returns the action
    // of the drop, or IgnoreAction when the program refused it.
    Qt::DropAction drop(const QList<QUrl>& urls, Qt::DropActions actions = Qt::CopyAction)
    {
        QMimeData mime;
        mime.setUrls(urls);
        return drop(mime, actions);
    }
    Qt::DropAction drop(QMimeData& mime, Qt::DropActions actions = Qt::CopyAction)
    {
        if (!hover(mime, actions)) {
            ADD_FAILURE() << "the program accepted no move of the drag";
            return Qt::IgnoreAction;
        }
        QDropEvent event(QPointF(4, 40), actions, &mime, Qt::LeftButton, Qt::NoModifier);
        service.drop(&event, true, {10, 2}, {4, 40});
        return event.isAccepted() ? event.dropAction() : Qt::IgnoreAction;
    }
    Qt::DropAction dropTree(const QString& tree)
    {
        return drop({QUrl::fromLocalFile(tree + QStringLiteral("/"))});
    }
};
TEST_F(AglowDrop, ReadsARemoteTreeThroughTheTerminal)
{
#ifndef AFTERGLOW_AGLOW
    GTEST_SKIP() << "aglow is not built (AFTERGLOW_BUILD_AGLOW=OFF)";
#else
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const QString tree = directory.filePath(QStringLiteral("tree"));
    const QString destination = directory.filePath(QStringLiteral("destination"));
    ASSERT_TRUE(QDir().mkpath(tree + QStringLiteral("/sub/deeper")));
    ASSERT_TRUE(QDir().mkpath(tree + QStringLiteral("/empty")));
    ASSERT_TRUE(QDir().mkpath(destination));
    QByteArray large;
    for (int i = 0; i < 20000; ++i)
        large += QByteArray::number(i) + ' ';
    ASSERT_TRUE(writeFile(tree + QStringLiteral("/a.txt"), "first file"));
    ASSERT_TRUE(writeFile(tree + QStringLiteral("/sub/deeper/large"), large));
    ASSERT_TRUE(writeFile(tree + QStringLiteral("/sub/zero"), {}));
    ASSERT_EQ(::symlink("a.txt", QFile::encodeName(tree + QStringLiteral("/link")).constData()), 0);
    ASSERT_TRUE(start(
        destination, {QStringLiteral(AFTERGLOW_AGLOW), QStringLiteral("dnd"), QStringLiteral("--drop-anywhere=copy")}));
    ASSERT_TRUE(waitFor([&] {
        return service.acceptsDrops();
    }));
    // The program sends its machine id right after t=a. Replaced after it,
    // the id puts the program on another computer: the service reports X=1
    // and the program reads the files through it.
    if (hasMachineId()) {
        ASSERT_TRUE(waitFor([&] {
            return saw("t=a:x=1");
        }));
    }
    service.handle("t=a:x=1;1:remote-test-machine");
    EXPECT_EQ(dropTree(tree), Qt::CopyAction);
    // Directory reads went through handles (the first is 2).
    EXPECT_TRUE(contains("X=2:"));
    const QString copy = destination + QStringLiteral("/tree");
    EXPECT_EQ(readFile(copy + QStringLiteral("/a.txt")), "first file");
    EXPECT_EQ(readFile(copy + QStringLiteral("/sub/deeper/large")), large);
    EXPECT_EQ(readFile(copy + QStringLiteral("/sub/zero")), QByteArray());
    EXPECT_TRUE(QFileInfo(copy + QStringLiteral("/empty")).isDir());
    EXPECT_EQ(QFileInfo(copy + QStringLiteral("/link")).symLinkTarget(), copy + QStringLiteral("/a.txt"));
    // Ctrl+C ends the program, which removes its staging directory.
    ASSERT_EQ(::write(master, "\x03", 1), 1);
    int status = 0;
    bool exited = false;
    ASSERT_TRUE(waitFor([&] {
        return exited || (exited = ::waitpid(child, &status, WNOHANG) == child);
    }));
    child = -1;
    EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0) << status;
    EXPECT_EQ(QDir(destination).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden),
              QStringList{QStringLiteral("tree")});
#endif
}

TEST_F(AglowDrop, WithoutAMachineIdTheFilesAreReadThroughTheTerminal)
{
#ifndef AFTERGLOW_AGLOW
    GTEST_SKIP() << "aglow is not built (AFTERGLOW_BUILD_AGLOW=OFF)";
#else
    // /etc/machine-id hidden in a mount namespace of the program's own.
    if (!unshareRuns(QStringLiteral("mount --bind /dev/null /etc/machine-id")))
        GTEST_SKIP() << "unshare cannot make a mount namespace here";
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const QString tree = directory.filePath(QStringLiteral("tree"));
    const QString destination = directory.filePath(QStringLiteral("destination"));
    ASSERT_TRUE(QDir().mkpath(tree + QStringLiteral("/sub")));
    ASSERT_TRUE(QDir().mkpath(destination));
    ASSERT_TRUE(writeFile(tree + QStringLiteral("/sub/f"), "data"));
    ASSERT_TRUE(start(destination,
                      {QStringLiteral("unshare"), QStringLiteral("-rm"), QStringLiteral("sh"), QStringLiteral("-c"),
                       QStringLiteral("mount --bind /dev/null /etc/machine-id && exec \"$0\" dnd --drop-anywhere=copy"),
                       QStringLiteral(AFTERGLOW_AGLOW)}));
    ASSERT_TRUE(waitFor([&] {
        return service.acceptsDrops();
    }));
    settle();
    // No id came, so the service takes the program for one on this computer
    // and sends no X=1. The program cannot know that: it reads the files through the terminal.
    EXPECT_FALSE(saw("t=a:x=1"));
    EXPECT_EQ(dropTree(tree), Qt::CopyAction);
    EXPECT_TRUE(contains("X=2:"));
    EXPECT_EQ(readFile(destination + QStringLiteral("/tree/sub/f")), "data");
#endif
}

TEST_F(AglowDrop, ADirectoryThatHoldsTheDropDirectoryIsRefused)
{
#ifndef AFTERGLOW_AGLOW
    GTEST_SKIP() << "aglow is not built (AFTERGLOW_BUILD_AGLOW=OFF)";
#else
    // A local drop: the program's machine id is this computer's, so it copies the files itself.
    if (!hasMachineId())
        GTEST_SKIP() << "no /etc/machine-id: no drop is local";
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const QString tree = directory.filePath(QStringLiteral("tree"));
    const QString destination = tree + QStringLiteral("/inside");
    ASSERT_TRUE(QDir().mkpath(destination));
    ASSERT_TRUE(start(
        destination, {QStringLiteral(AFTERGLOW_AGLOW), QStringLiteral("dnd"), QStringLiteral("--drop-anywhere=copy")}));
    ASSERT_TRUE(waitFor([&] {
        return service.acceptsDrops();
    }));
    ASSERT_TRUE(waitFor([&] {
        return saw("t=a:x=1");
    }));
    EXPECT_EQ(dropTree(tree), Qt::IgnoreAction);
    // Nothing was copied, and the program leaves no staging directory behind.
    const auto entries = QDir(destination).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden);
    EXPECT_TRUE(entries.isEmpty()) << entries.join(QLatin1Char(' ')).toStdString();
#endif
}

TEST_F(AglowDrop, ALocalMoveIntoTheDirectoryOfTheFileKeepsIt)
{
#ifndef AFTERGLOW_AGLOW
    GTEST_SKIP() << "aglow is not built (AFTERGLOW_BUILD_AGLOW=OFF)";
#else
    if (!hasMachineId())
        GTEST_SKIP() << "no /etc/machine-id: no drop is local";
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const QString file = directory.filePath(QStringLiteral("notes"));
    ASSERT_TRUE(writeFile(file, "the only copy"));
    ASSERT_TRUE(
        start(directory.path(),
              {QStringLiteral(AFTERGLOW_AGLOW), QStringLiteral("dnd"), QStringLiteral("--drop-anywhere=move")}));
    ASSERT_TRUE(waitFor([&] {
        return service.acceptsDrops();
    }));
    ASSERT_TRUE(waitFor([&] {
        return saw("t=a:x=1");
    }));
    // The file moves onto itself: whatever the program answers, the data stays.
    drop({QUrl::fromLocalFile(file)}, Qt::CopyAction | Qt::MoveAction);
    // The program handles its input in order: once it answers the next
    // drag, it has finished the drop.
    QMimeData next;
    next.setUrls({QUrl::fromLocalFile(file)});
    EXPECT_TRUE(hover(next, Qt::CopyAction | Qt::MoveAction));
    service.leave();
    EXPECT_EQ(readFile(file), "the only copy");
#endif
}

TEST_F(AglowDrop, ALocalCopyIsIndependentOfItsSource)
{
#ifndef AFTERGLOW_AGLOW
    GTEST_SKIP() << "aglow is not built (AFTERGLOW_BUILD_AGLOW=OFF)";
#else
    if (!hasMachineId())
        GTEST_SKIP() << "no /etc/machine-id: no drop is local";
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const QString source = directory.filePath(QStringLiteral("source"));
    const QString destination = directory.filePath(QStringLiteral("destination"));
    ASSERT_TRUE(QDir().mkpath(source));
    ASSERT_TRUE(QDir().mkpath(destination));
    ASSERT_TRUE(writeFile(source + QStringLiteral("/file"), "original"));
    // The default copy links where it can, as kitten's does: an independent copy is asked for.
    ASSERT_TRUE(start(destination,
                      {QStringLiteral(AFTERGLOW_AGLOW), QStringLiteral("dnd"), QStringLiteral("--drop-anywhere=copy"),
                       QStringLiteral("--copy-mode=independent")}));
    ASSERT_TRUE(waitFor([&] {
        return service.acceptsDrops();
    }));
    ASSERT_TRUE(waitFor([&] {
        return saw("t=a:x=1");
    }));
    EXPECT_EQ(drop({QUrl::fromLocalFile(source + QStringLiteral("/file"))}), Qt::CopyAction);
    const QString copy = destination + QStringLiteral("/file");
    ASSERT_TRUE(waitFor([&] {
        return readFile(copy) == "original";
    }));
    // A copy that shared the source's inode (a hard link) would change with it.
    struct stat original{}, copied{};
    ASSERT_EQ(::stat(QFile::encodeName(source + QStringLiteral("/file")).constData(), &original), 0);
    ASSERT_EQ(::stat(QFile::encodeName(copy).constData(), &copied), 0);
    EXPECT_NE(original.st_ino, copied.st_ino);
    EXPECT_EQ(original.st_nlink, 1u);
    ASSERT_TRUE(writeFile(copy, "changed"));
    EXPECT_EQ(readFile(source + QStringLiteral("/file")), "original");
#endif
}

// A drop of one file over a file of that name, read through the terminal,
// with --confirm-drop-overwrite: the program asks before it replaces the file.
// The drop event waits for the program to end the drop, so the answer goes
// out while it waits.
struct AglowOverwrite : AglowDrop
{
    QTemporaryDir directory;
    QString source;
    QString destination;
    QString target;
    void SetUp() override
    {
        AglowDrop::SetUp();
        ASSERT_TRUE(directory.isValid());
        source = directory.filePath(QStringLiteral("source/file"));
        destination = directory.filePath(QStringLiteral("destination"));
        target = destination + QStringLiteral("/file");
        ASSERT_TRUE(QDir().mkpath(directory.filePath(QStringLiteral("source"))));
        ASSERT_TRUE(QDir().mkpath(destination));
        ASSERT_TRUE(writeFile(source, "new data"));
        ASSERT_TRUE(writeFile(target, "old data"));
    }
    void startProgram(const QStringList& options = {})
    {
        const QStringList argv{QStringLiteral(AFTERGLOW_AGLOW), QStringLiteral("dnd"),
                               QStringLiteral("--drop-anywhere=copy"), QStringLiteral("--confirm-drop-overwrite")};
        ASSERT_TRUE(start(destination, argv + options));
        ASSERT_TRUE(waitFor([&] {
            return service.acceptsDrops();
        }));
        if (hasMachineId()) {
            ASSERT_TRUE(waitFor([&] {
                return saw("t=a:x=1");
            }));
        }
        // Another computer: the program reads the file through the terminal, as over SSH.
        service.handle("t=a:x=1;1:remote-test-machine");
    }
    // Drops the file and runs @p answer once the question shows. Returns the action of the drop.
    Qt::DropAction dropAnswering(const std::function<void()>& answer)
    {
        bool asked = false;
        // The question of this drop, not of one before it.
        const auto from = output.size();
        onOutput = [&] {
            if (!asked && output.indexOf("will overwrite existing files", from) >= 0) {
                asked = true;
                // The program waits for the answer: nothing was replaced yet.
                EXPECT_EQ(readFile(target), "old data");
                answer();
            }
        };
        const auto action = drop({QUrl::fromLocalFile(source)});
        onOutput = nullptr;
        EXPECT_TRUE(asked);
        return action;
    }
    // Only the file is left in the destination: the program removed its staging directory.
    bool onlyTheFile()
    {
        return waitFor([&] {
            return QDir(destination).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden)
                == QStringList{QStringLiteral("file")};
        });
    }
};
TEST_F(AglowOverwrite, EnterReplacesTheFile)
{
#ifndef AFTERGLOW_AGLOW
    GTEST_SKIP() << "aglow is not built (AFTERGLOW_BUILD_AGLOW=OFF)";
#else
    ASSERT_NO_FATAL_FAILURE(startProgram());
    EXPECT_EQ(dropAnswering([&] {
                  write("\r");
              }),
              Qt::CopyAction);
    EXPECT_TRUE(onlyTheFile());
    EXPECT_EQ(readFile(target), "new data");
    EXPECT_TRUE(running());
#endif
}
TEST_F(AglowOverwrite, EscCancelsTheDropAndNotTheProgram)
{
#ifndef AFTERGLOW_AGLOW
    GTEST_SKIP() << "aglow is not built (AFTERGLOW_BUILD_AGLOW=OFF)";
#else
    ASSERT_NO_FATAL_FAILURE(startProgram());
    // Esc also quits the program (--exit-on has esc-key), but not while it asks.
    EXPECT_EQ(dropAnswering([&] {
                  write("\x1b");
              }),
              Qt::IgnoreAction);
    EXPECT_TRUE(onlyTheFile());
    EXPECT_EQ(readFile(target), "old data");
    // The program still takes drops. One that quit would still be restoring
    // the terminal for a while, so only a drop that it answers tells.
    EXPECT_EQ(dropAnswering([&] {
                  write("\r");
              }),
              Qt::CopyAction);
    EXPECT_EQ(readFile(target), "new data");
#endif
}
TEST_F(AglowOverwrite, TheQuestionExpires)
{
#ifndef AFTERGLOW_AGLOW
    GTEST_SKIP() << "aglow is not built (AFTERGLOW_BUILD_AGLOW=OFF)";
#else
    ASSERT_NO_FATAL_FAILURE(startProgram({QStringLiteral("--confirm-drop-timeout=1")}));
    // Afterglow gives up after 30 seconds without a message: the program cancels the drop before that.
    QElapsedTimer elapsed;
    elapsed.start();
    EXPECT_EQ(dropAnswering([] { }), Qt::IgnoreAction);
    EXPECT_LT(elapsed.elapsed(), 10000);
    EXPECT_TRUE(output.contains("no answer came in time"));
    EXPECT_TRUE(onlyTheFile());
    // A late Enter replaces nothing.
    write("\r");
    settle();
    EXPECT_EQ(readFile(target), "old data");
    EXPECT_TRUE(running());
#endif
}
TEST_F(AglowOverwrite, APasteOrTypedTextIsNoAnswer)
{
#ifndef AFTERGLOW_AGLOW
    GTEST_SKIP() << "aglow is not built (AFTERGLOW_BUILD_AGLOW=OFF)";
#else
    ASSERT_NO_FATAL_FAILURE(startProgram());
    bool answeredEarly = true;
    const auto action = dropAnswering([&] {
        // A pasted line break, in brackets, and a line typed ahead of the question.
        write("\x1b[200~ls -l\r\x1b[201~");
        write("yes\r");
        QTimer::singleShot(500, &service, [&] {
            answeredEarly = saw(":t=r;") || readFile(target) != "old data";
            // Enter alone answers.
            write("\r");
        });
    });
    // The timer has run before the locals that it uses go.
    settle(700);
    EXPECT_FALSE(answeredEarly);
    EXPECT_EQ(action, Qt::CopyAction);
    EXPECT_EQ(readFile(target), "new data");
#endif
}
// A tree whose files replace files deep in the destination: the question
// lists them as the program will write them, as many as the 30 rows hold,
// and counts the rest. Esc leaves every old file.
TEST_F(AglowOverwrite, TheQuestionListsTheReplacedFilesOfATreeAndCountsTheRest)
{
#ifndef AFTERGLOW_AGLOW
    GTEST_SKIP() << "aglow is not built (AFTERGLOW_BUILD_AGLOW=OFF)";
#else
    constexpr int Files = 40;
    const QString tree = directory.filePath(QStringLiteral("source/tree"));
    ASSERT_TRUE(QDir().mkpath(tree + QStringLiteral("/deep")));
    ASSERT_TRUE(QDir().mkpath(destination + QStringLiteral("/tree/deep")));
    for (int i = 0; i < Files; ++i) {
        const QString name = QStringLiteral("deep/f%1").arg(i, 2, 10, QLatin1Char('0'));
        ASSERT_TRUE(writeFile(tree + QLatin1Char('/') + name, "new"));
        ASSERT_TRUE(writeFile(destination + QStringLiteral("/tree/") + name, "old"));
    }
    // A file that replaces nothing is no reason to ask, and is not listed.
    ASSERT_TRUE(writeFile(tree + QStringLiteral("/fresh"), "new"));
    ASSERT_NO_FATAL_FAILURE(startProgram());
    bool asked = false;
    const auto from = output.size();
    onOutput = [&] {
        const qsizetype question = output.indexOf("will overwrite existing files", from);
        if (asked || question < 0 || output.indexOf(" more)", question) < 0)
            return;
        asked = true;
        const QByteArray shown = output.mid(question);
        // Each path, relative to the drop directory, is a line of its own (the
        // terminal's output processing adds a CR to the CR LF on each side).
        const auto line = [](int i) {
            return QStringLiteral("\ntree/deep/f%1\r").arg(i, 2, 10, QLatin1Char('0')).toUtf8();
        };
        EXPECT_TRUE(shown.contains(line(0))) << shown.constData();
        EXPECT_FALSE(shown.contains("tree/fresh"));
        // The rows of the terminal hold some of the 40, and the count says the rest.
        int listed = 0;
        for (int i = 0; i < Files; ++i)
            listed += shown.contains(line(i)) ? 1 : 0;
        EXPECT_GT(listed, 10);
        EXPECT_LT(listed, Files);
        EXPECT_TRUE(shown.contains(QStringLiteral("(%1 more)").arg(Files - listed).toUtf8())) << shown.constData();
        write("\x1b");
    };
    const auto action = drop({QUrl::fromLocalFile(tree)});
    onOutput = nullptr;
    EXPECT_TRUE(asked);
    EXPECT_EQ(action, Qt::IgnoreAction);
    for (int i = 0; i < Files; ++i)
        EXPECT_EQ(readFile(destination + QStringLiteral("/tree/deep/f%1").arg(i, 2, 10, QLatin1Char('0'))), "old");
    EXPECT_FALSE(QFileInfo::exists(destination + QStringLiteral("/tree/fresh")));
#endif
}
// With nothing to replace, the drop asks nothing.
TEST_F(AglowOverwrite, ADropThatReplacesNothingAsksNothing)
{
#ifndef AFTERGLOW_AGLOW
    GTEST_SKIP() << "aglow is not built (AFTERGLOW_BUILD_AGLOW=OFF)";
#else
    ASSERT_TRUE(QFile::remove(target));
    ASSERT_NO_FATAL_FAILURE(startProgram());
    const auto from = output.size();
    EXPECT_EQ(drop({QUrl::fromLocalFile(source)}), Qt::CopyAction);
    EXPECT_TRUE(waitFor([&] {
        return readFile(target) == "new data";
    }));
    EXPECT_LT(output.indexOf("will overwrite existing files", from), 0);
#endif
}
// Dropped text goes to standard output when it is not a terminal, once.
TEST_F(AglowDrop, DroppedTextGoesToStandardOutput)
{
#ifndef AFTERGLOW_AGLOW
    GTEST_SKIP() << "aglow is not built (AFTERGLOW_BUILD_AGLOW=OFF)";
#else
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const QString out = directory.filePath(QStringLiteral("out"));
    ASSERT_TRUE(
        start(directory.path(),
              {QStringLiteral("sh"), QStringLiteral("-c"),
               QStringLiteral("exec \"$0\" dnd --drop-anywhere=copy >\"$1\""), QStringLiteral(AFTERGLOW_AGLOW), out}));
    ASSERT_TRUE(waitFor([&] {
        return service.acceptsDrops();
    }));
    QMimeData first;
    first.setText(QStringLiteral("first text"));
    EXPECT_EQ(drop(first), Qt::CopyAction);
    ASSERT_TRUE(waitFor([&] {
        return count("o=1:t=r;") == 1;
    }));
    EXPECT_EQ(readFile(out), "first text");
    // A late chunk of the read, after the drop ended, belongs to no drop.
    say("t=r:x=1;bGF0ZQ==");
    QMimeData second;
    second.setText(QStringLiteral(" and the second"));
    EXPECT_EQ(drop(second), Qt::CopyAction);
    ASSERT_TRUE(waitFor([&] {
        return count("o=1:t=r;") == 2;
    }));
    EXPECT_EQ(readFile(out), "first text and the second");
    EXPECT_TRUE(running());
#endif
}

// aglow dnd as a drag source of a remote drag (t=k), against a terminal that
// the test plays: its files go only after a drag that ended as a move.
struct AglowDrag : AglowDrop
{
    QTemporaryDir directory;
    QString file;
    void SetUp() override
    {
        AglowDrop::SetUp();
        relay = false;
        ASSERT_TRUE(directory.isValid());
        file = directory.filePath(QStringLiteral("dragged"));
        ASSERT_TRUE(writeFile(file, "payload"));
    }
    // A drag through one remote read, up to the drop, in the order of the
    // service: the tree is copied before the start is confirmed.
    void dragAndDrop()
    {
        sent.clear();
        say("t=o:x=2:y=2:X=20:Y=40");
        ASSERT_TRUE(waitFor([&] {
            return saw("t=P:x=-1");
        }));
        say("t=k:x=1");
        // The entry ends with an empty message.
        ASSERT_TRUE(waitFor([&] {
            return std::any_of(sent.begin(), sent.end(), [](const QByteArray& c) {
                return c.contains("t=k") && c.endsWith(";");
            });
        }));
        say("t=E;OK");
        say("t=e:x=2:o=2");
        say("t=e:x=3");
    }
};
TEST_F(AglowDrag, ACanceledMoveKeepsTheFiles)
{
#ifndef AFTERGLOW_AGLOW
    GTEST_SKIP() << "aglow is not built (AFTERGLOW_BUILD_AGLOW=OFF)";
#else
    ASSERT_TRUE(start(directory.path(), {QStringLiteral(AFTERGLOW_AGLOW), QStringLiteral("dnd"), file}));
    ASSERT_TRUE(waitFor([&] {
        return saw("t=o:x=1");
    }));
    ASSERT_NO_FATAL_FAILURE(dragAndDrop());
    say("t=e:x=4:y=1");
    // The program handles its input in order: once it starts the next drag,
    // it has handled the end of this one.
    ASSERT_NO_FATAL_FAILURE(dragAndDrop());
    EXPECT_TRUE(QFileInfo::exists(file));
    // A drop that ended as a copy, although the target chose a move before.
    say("t=e:o=1:x=4:y=0");
    ASSERT_NO_FATAL_FAILURE(dragAndDrop());
    EXPECT_TRUE(QFileInfo::exists(file));
    // A move: the files go.
    say("t=e:o=2:x=4:y=0");
    EXPECT_TRUE(waitFor([&] {
        return !QFileInfo::exists(file);
    }));
#endif
}
TEST_F(AglowDrag, WithoutTheActionOfTheDropTheLastChosenOneCounts)
{
#ifndef AFTERGLOW_AGLOW
    GTEST_SKIP() << "aglow is not built (AFTERGLOW_BUILD_AGLOW=OFF)";
#else
    ASSERT_TRUE(start(directory.path(), {QStringLiteral(AFTERGLOW_AGLOW), QStringLiteral("dnd"), file}));
    ASSERT_TRUE(waitFor([&] {
        return saw("t=o:x=1");
    }));
    // kitty names no action when the drag ends: the target chose a move (x=2), so the files go.
    ASSERT_NO_FATAL_FAILURE(dragAndDrop());
    say("t=e:x=4:y=0");
    EXPECT_TRUE(waitFor([&] {
        return !QFileInfo::exists(file);
    }));
#endif
}
// --drop MIME:PATH writes in place through a symbolic link and into a file
// with two names, and keeps the mode of the file that it replaces (F671).
TEST_F(AglowDrop, DroppedDataKeepsTheLinksAndTheModeOfItsFile)
{
#ifndef AFTERGLOW_AGLOW
    GTEST_SKIP() << "aglow is not built (AFTERGLOW_BUILD_AGLOW=OFF)";
#else
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const QString real = directory.filePath(QStringLiteral("real"));
    const QString link = directory.filePath(QStringLiteral("link"));
    const QString kept = directory.filePath(QStringLiteral("kept"));
    const QString named = directory.filePath(QStringLiteral("named"));
    const QString other = directory.filePath(QStringLiteral("other"));
    ASSERT_TRUE(writeFile(real, "old"));
    ASSERT_EQ(::symlink("real", QFile::encodeName(link).constData()), 0);
    ASSERT_TRUE(writeFile(kept, "old"));
    ASSERT_EQ(::chmod(QFile::encodeName(kept).constData(), 0600), 0);
    // A rename would give one name new data and leave the other with the old.
    ASSERT_TRUE(writeFile(named, "old"));
    ASSERT_EQ(::link(QFile::encodeName(named).constData(), QFile::encodeName(other).constData()), 0);
    ASSERT_TRUE(
        start(directory.path(),
              {QStringLiteral(AFTERGLOW_AGLOW), QStringLiteral("dnd"), QStringLiteral("--drop-anywhere=copy"),
               QStringLiteral("--drop"), QStringLiteral("text/plain:") + link, QStringLiteral("--drop"),
               QStringLiteral("text/html:") + kept, QStringLiteral("--drop"), QStringLiteral("text/csv:") + named}));
    ASSERT_TRUE(waitFor([&] {
        return service.acceptsDrops();
    }));
    QMimeData mime;
    mime.setText(QStringLiteral("new text"));
    mime.setHtml(QStringLiteral("<p>new</p>"));
    mime.setData(QStringLiteral("text/csv"), "a,b");
    EXPECT_EQ(drop(mime), Qt::CopyAction);
    ASSERT_TRUE(waitFor([&] {
        return count("o=1:t=r;") == 1;
    }));
    EXPECT_TRUE(QFileInfo(link).isSymLink());
    EXPECT_EQ(readFile(real), "new text");
    EXPECT_EQ(readFile(kept), "<p>new</p>");
    struct stat st{};
    ASSERT_EQ(::stat(QFile::encodeName(kept).constData(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600u);
    EXPECT_EQ(readFile(named), "a,b");
    EXPECT_EQ(readFile(other), "a,b");
    ASSERT_EQ(::stat(QFile::encodeName(named).constData(), &st), 0);
    EXPECT_EQ(st.st_nlink, 2u);
#endif
}
// /dev/stdout is a link to /proc/self/fd/1, here a regular file that the
// shell opened: aglow dnd writes through it in place, where a rename would
// replace the link in /dev.
TEST_F(AglowDrop, DroppedDataGoesToDevStdout)
{
#ifndef AFTERGLOW_AGLOW
    GTEST_SKIP() << "aglow is not built (AFTERGLOW_BUILD_AGLOW=OFF)";
#else
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const QString out = directory.filePath(QStringLiteral("out"));
    ASSERT_TRUE(start(directory.path(),
                      {QStringLiteral("sh"), QStringLiteral("-c"),
                       QStringLiteral("exec \"$0\" dnd --drop-anywhere=copy --drop text/plain:/dev/stdout >\"$1\""),
                       QStringLiteral(AFTERGLOW_AGLOW), out}));
    ASSERT_TRUE(waitFor([&] {
        return service.acceptsDrops();
    }));
    QMimeData mime;
    mime.setText(QStringLiteral("to the device"));
    EXPECT_EQ(drop(mime), Qt::CopyAction);
    ASSERT_TRUE(waitFor([&] {
        return count("o=1:t=r;") == 1;
    }));
    EXPECT_EQ(readFile(out), "to the device");
#endif
}
// Enter pressed twice before the program reads is still Enter alone (F683).
TEST_F(AglowOverwrite, EnterTwiceInOneReadReplacesTheFile)
{
#ifndef AFTERGLOW_AGLOW
    GTEST_SKIP() << "aglow is not built (AFTERGLOW_BUILD_AGLOW=OFF)";
#else
    ASSERT_NO_FATAL_FAILURE(startProgram());
    EXPECT_EQ(dropAnswering([&] {
                  write("\r\r");
              }),
              Qt::CopyAction);
    EXPECT_EQ(readFile(target), "new data");
#endif
}
// A remote tree deeper than the handles that the program keeps open in the
// terminal: the terminal never runs out of handles (F678). Each directory
// keeps its handle while the program reads the one below it, as long as
// it holds more files than the reads in flight. The terminal lists a
// directory in the order of the file system, and only a directory listed
// before the files keeps its handle so: tmpfs lists the newest entry first,
// the directory, created last.
TEST_F(AglowDrop, ADeepRemoteTreeStaysInTheHandleBudget)
{
#ifndef AFTERGLOW_AGLOW
    GTEST_SKIP() << "aglow is not built (AFTERGLOW_BUILD_AGLOW=OFF)";
#else
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const QString tree = directory.filePath(QStringLiteral("tree"));
    const QString destination = directory.filePath(QStringLiteral("destination"));
    QString level = tree;
    ASSERT_TRUE(QDir().mkpath(tree));
    for (int depth = 0; depth < 270; ++depth) {
        for (int i = 0; i < 40; ++i)
            ASSERT_TRUE(writeFile(level + QStringLiteral("/f") + QString::number(i), "x"));
        level += QStringLiteral("/d");
        ASSERT_TRUE(QDir().mkdir(level));
    }
    {
        // The first entry that the terminal will list.
        DIR* top = ::opendir(QFile::encodeName(tree).constData());
        ASSERT_TRUE(top);
        std::string first;
        while (const dirent* entry = ::readdir(top)) {
            if (std::strcmp(entry->d_name, ".") != 0 && std::strcmp(entry->d_name, "..") != 0) {
                first = entry->d_name;
                break;
            }
        }
        ::closedir(top);
        if (first != "d")
            GTEST_SKIP() << "the file system of " << qPrintable(directory.path()) << " lists " << first
                         << " before the directory d, so no handle stays open (tmpfs lists d first)";
    }
    ASSERT_TRUE(QDir().mkpath(destination));
    ASSERT_TRUE(start(
        destination, {QStringLiteral(AFTERGLOW_AGLOW), QStringLiteral("dnd"), QStringLiteral("--drop-anywhere=copy")}));
    ASSERT_TRUE(waitFor([&] {
        return service.acceptsDrops();
    }));
    if (hasMachineId()) {
        ASSERT_TRUE(waitFor([&] {
            return saw("t=a:x=1");
        }));
    }
    service.handle("t=a:x=1;1:remote-test-machine");
    EXPECT_EQ(dropTree(tree), Qt::CopyAction);
    EXPECT_FALSE(contains("ENOMEM"));
    EXPECT_EQ(readFile(destination + QStringLiteral("/tree/d/f0")), "x");
#endif
}
// A directory of the drop goes onto a mount point of the same name in the
// drop directory: the rename gets EBUSY, and the entries go into the mount.
TEST_F(AglowDrop, ADirectoryMergesIntoAMountPoint)
{
#ifndef AFTERGLOW_AGLOW
    GTEST_SKIP() << "aglow is not built (AFTERGLOW_BUILD_AGLOW=OFF)";
#else
    if (!unshareRuns(QStringLiteral("mount -t tmpfs none /tmp")))
        GTEST_SKIP() << "unshare cannot make a mount namespace here";
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const QString tree = directory.filePath(QStringLiteral("tree"));
    const QString destination = directory.filePath(QStringLiteral("destination"));
    ASSERT_TRUE(QDir().mkpath(tree + QStringLiteral("/sub")));
    ASSERT_TRUE(QDir().mkpath(destination + QStringLiteral("/sub")));
    ASSERT_TRUE(writeFile(tree + QStringLiteral("/sub/f"), "data"));
    // The mount is in the namespace of the program only. After the program,
    // the shell copies what the mount holds out to where this test sees it.
    ASSERT_TRUE(start(destination,
                      {QStringLiteral("unshare"), QStringLiteral("-rm"), QStringLiteral("sh"), QStringLiteral("-c"),
                       QStringLiteral("mount -t tmpfs none sub || exit 9; \"$0\" dnd --drop-anywhere=copy; status=$?; "
                                      "cat sub/f > seen; ls -A sub > listed; exit $status"),
                       QStringLiteral(AFTERGLOW_AGLOW)}));
    ASSERT_TRUE(waitFor([&] {
        return service.acceptsDrops() || !running();
    }));
    ASSERT_TRUE(running()) << output.toStdString();
    if (hasMachineId()) {
        ASSERT_TRUE(waitFor([&] {
            return saw("t=a:x=1");
        }));
    }
    EXPECT_EQ(dropTree(tree + QStringLiteral("/sub")), Qt::CopyAction);
    // Its input is in order: once it answers the next drag, the drop is done.
    QMimeData next;
    next.setUrls({QUrl::fromLocalFile(tree)});
    EXPECT_TRUE(hover(next, Qt::CopyAction));
    service.leave();
    // The terminal is in raw mode (no ISIG): Ctrl+C is a key that ends
    // aglow, not a SIGINT that would end the shell too, so the script goes on.
    ASSERT_EQ(::write(master, "\x03", 1), 1);
    int status = 0;
    bool exited = false;
    ASSERT_TRUE(waitFor([&] {
        return exited || (exited = ::waitpid(child, &status, WNOHANG) == child);
    }));
    child = -1;
    EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0) << status << ": " << output.toStdString();
    EXPECT_FALSE(output.contains("Device or resource busy")) << output.toStdString();
    EXPECT_EQ(readFile(destination + QStringLiteral("/seen")), "data");
    EXPECT_EQ(readFile(destination + QStringLiteral("/listed")), "f\n");
    // Nothing went beside the mount, into the directory under it.
    EXPECT_TRUE(QDir(destination + QStringLiteral("/sub")).isEmpty());
#endif
}
// A file that changed after its data went is not the file that the target
// has: a move keeps it (F674).
TEST_F(AglowDrag, AMoveKeepsAFileThatChangedAfterItsDataWent)
{
#ifndef AFTERGLOW_AGLOW
    GTEST_SKIP() << "aglow is not built (AFTERGLOW_BUILD_AGLOW=OFF)";
#else
    ASSERT_TRUE(start(directory.path(), {QStringLiteral(AFTERGLOW_AGLOW), QStringLiteral("dnd"), file}));
    ASSERT_TRUE(waitFor([&] {
        return saw("t=o:x=1");
    }));
    ASSERT_NO_FATAL_FAILURE(dragAndDrop());
    {
        // Written in place: the same inode.
        QFile written(file);
        ASSERT_TRUE(written.open(QIODevice::Append));
        ASSERT_EQ(written.write(" and more"), 9);
    }
    say("t=e:o=2:x=4:y=0");
    // After a move, the program has nothing left to drag.
    EXPECT_TRUE(waitFor([&] {
        return saw("t=o:x=2");
    }));
    EXPECT_EQ(readFile(file), "payload and more");
#endif
}
} // namespace
int main(int argc, char** argv)
{
    // Test discovery runs this binary too, after each build, with the
    // environment of the build: it must never reach the user's session. An
    // inherited QT_QPA_PLATFORM (wayland) would connect to the user's
    // compositor, and QT_QPA_PLATFORMTHEME (kde, qt6ct) would load the user's
    // theme plugin, which reads the user's configuration. The drag tests need
    // the offscreen platform, which ends each drag at once, and its own theme.
    qputenv("QT_QPA_PLATFORM", "offscreen");
    qunsetenv("QT_QPA_PLATFORMTHEME");
    QGuiApplication app(argc, argv);
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
