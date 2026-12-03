// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// The session monitor of the restore after a logout, against an Inhibit
// portal that this test plays on the private session bus of dbus-run-session
// (CMakeLists.txt), whose configuration (session-bus.conf) has no service
// files: no call reaches the user's desktop, and none starts a real portal.

#include "app/SessionEnd.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusArgument>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusVirtualObject>
#include <QElapsedTimer>

#include <gtest/gtest.h>

#include <cstdlib>

using namespace Afterglow;

namespace {

/// The portal: CreateMonitor, Inhibit, QueryEndResponse and the Close of a
/// request or a session, each call recorded as "Method path".
class FakePortal : public QDBusVirtualObject
{
public:
    explicit FakePortal(QDBusConnection bus)
        : m_bus(std::move(bus))
    {
    }
    bool refuse = false; ///< CreateMonitor answers with an error
    uint response = 0; ///< the code of the Response to CreateMonitor
    QStringList calls;
    QString session = QStringLiteral("/org/freedesktop/portal/desktop/session/test/one");

    QString introspect(const QString&) const override
    {
        return {};
    }
    bool handleMessage(const QDBusMessage& message, const QDBusConnection& connection) override
    {
        calls << message.member() + QLatin1Char(' ') + message.path();
        if (message.member() == QLatin1String("CreateMonitor")) {
            if (refuse) {
                connection.send(message.createErrorReply(QStringLiteral("org.freedesktop.DBus.Error.NotSupported"),
                                                         QStringLiteral("no monitors here")));
                return true;
            }
            // The Request path that the caller expects, from its token.
            // The a{sv} comes as a QDBusArgument: toMap() would give none.
            const QVariantMap options = qdbus_cast<QVariantMap>(message.arguments().value(1));
            QString sender = message.service().mid(1);
            sender.replace(QLatin1Char('.'), QLatin1Char('_'));
            const QString request = QStringLiteral("/org/freedesktop/portal/desktop/request/") + sender
                + QLatin1Char('/') + options.value(QStringLiteral("handle_token")).toString();
            connection.send(message.createReply(QVariant::fromValue(QDBusObjectPath(request))));
            QDBusMessage done = QDBusMessage::createSignal(request, QStringLiteral("org.freedesktop.portal.Request"),
                                                           QStringLiteral("Response"));
            done << response << QVariantMap{{QStringLiteral("session_handle"), session}};
            connection.send(done);
            return true;
        }
        if (message.member() == QLatin1String("Inhibit")) {
            connection.send(message.createReply(QVariant::fromValue(QDBusObjectPath(message.path()))));
            return true;
        }
        connection.send(message.createReply());
        return true;
    }
    /// Sends StateChanged with @p state for @p handle (the monitor's by default).
    void state(uint state, QString handle = {})
    {
        QDBusMessage changed = QDBusMessage::createSignal(QStringLiteral("/org/freedesktop/portal/desktop"),
                                                          QStringLiteral("org.freedesktop.portal.Inhibit"),
                                                          QStringLiteral("StateChanged"));
        changed << QVariant::fromValue(QDBusObjectPath(handle.isEmpty() ? session : handle))
                << QVariantMap{{QStringLiteral("session-state"), state}};
        m_bus.send(changed);
    }
    /// The recorded calls of @p method.
    QStringList of(const QString& method) const
    {
        QStringList out;
        for (const QString& call : calls) {
            if (call.startsWith(method + QLatin1Char(' ')))
                out << call;
        }
        return out;
    }

private:
    QDBusConnection m_bus;
};

class SessionEndTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        if (qEnvironmentVariableIsEmpty("DBUS_SESSION_BUS_ADDRESS"))
            GTEST_SKIP() << "no private session bus (run under dbus-run-session)";
        static int next = 0;
        portalName = QStringLiteral("fake-portal-%1").arg(++next);
        portalBus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, portalName);
        ASSERT_TRUE(portalBus.isConnected());
        portal = std::make_unique<FakePortal>(portalBus);
    }
    void TearDown() override
    {
        portalBus.unregisterObject(QStringLiteral("/org/freedesktop/portal/desktop"), QDBusConnection::UnregisterTree);
        portalBus.unregisterService(QStringLiteral("org.freedesktop.portal.Desktop"));
        QDBusConnection::disconnectFromBus(portalName);
    }
    /// The portal takes its name and every path under its object.
    void serve()
    {
        ASSERT_TRUE(portalBus.registerVirtualObject(QStringLiteral("/org/freedesktop/portal/desktop"), portal.get(),
                                                    QDBusConnection::SubPath));
        ASSERT_TRUE(portalBus.registerService(QStringLiteral("org.freedesktop.portal.Desktop")));
    }
    static bool waitFor(const std::function<bool()>& done, int ms = 5000)
    {
        QElapsedTimer clock;
        clock.start();
        while (!done() && clock.elapsed() < ms)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        return done();
    }

    QString portalName;
    QDBusConnection portalBus{QString()};
    std::unique_ptr<FakePortal> portal;
};

} // namespace

TEST_F(SessionEndTest, AQueryEndTakesAnInhibitAnswersAndLetsGoOnceSaved)
{
    serve();
    SessionEndWatch watch(QDBusConnection::sessionBus());
    int ready = 0;
    QObject::connect(&watch, &SessionEndWatch::monitorReady, [&ready] {
        ++ready;
    });
    int ending = 0;
    QObject::connect(&watch, &SessionEndWatch::sessionEnding, [&ending] {
        ++ending;
    });
    watch.start();
    ASSERT_TRUE(waitFor([&] {
        return ready == 1;
    })) << portal->calls.join(QLatin1String(", ")).toStdString();
    EXPECT_TRUE(watch.monitoring());
    // Another session's state is not this one's.
    portal->state(2, QStringLiteral("/org/freedesktop/portal/desktop/session/test/other"));
    portal->state(2);
    ASSERT_TRUE(waitFor([&] {
        return ending == 1 && !portal->of(QStringLiteral("QueryEndResponse")).isEmpty();
    }));
    EXPECT_EQ(ending, 1);
    // The inhibit before the answer: the session waits for the save.
    const qsizetype inhibit = portal->calls.indexOf(portal->of(QStringLiteral("Inhibit")).value(0));
    const qsizetype answer = portal->calls.indexOf(portal->of(QStringLiteral("QueryEndResponse")).value(0));
    EXPECT_GE(inhibit, 0);
    EXPECT_LT(inhibit, answer);
    EXPECT_TRUE(portal->of(QStringLiteral("Close")).isEmpty());
    // The save is done: the inhibit's request closes.
    watch.saved();
    ASSERT_TRUE(waitFor([&] {
        return !portal->of(QStringLiteral("Close")).isEmpty();
    }));
    EXPECT_TRUE(portal->of(QStringLiteral("Close")).first().contains(QLatin1String("/request/")));
    // A second query end while it ends asks nothing more.
    portal->state(2);
    QCoreApplication::processEvents(QEventLoop::AllEvents, 200);
    EXPECT_EQ(ending, 1);
}

TEST_F(SessionEndTest, ARunningStateAfterAQueryEndCancels)
{
    serve();
    SessionEndWatch watch(QDBusConnection::sessionBus());
    int ready = 0;
    QObject::connect(&watch, &SessionEndWatch::monitorReady, [&ready] {
        ++ready;
    });
    int ending = 0;
    QObject::connect(&watch, &SessionEndWatch::sessionEnding, [&ending] {
        ++ending;
    });
    int cancelled = 0;
    QObject::connect(&watch, &SessionEndWatch::endCancelled, [&cancelled] {
        ++cancelled;
    });
    watch.start();
    ASSERT_TRUE(waitFor([&] {
        return ready == 1;
    })) << portal->calls.join(QLatin1String(", ")).toStdString();
    // Running with no query end before it is nothing.
    portal->state(1);
    portal->state(2);
    ASSERT_TRUE(waitFor([&] {
        return ending == 1;
    }));
    portal->state(1);
    ASSERT_TRUE(waitFor([&] {
        return cancelled == 1;
    }));
    // The inhibit goes with the cancel, and a later query end counts again.
    EXPECT_TRUE(waitFor([&] {
        return !portal->of(QStringLiteral("Close")).isEmpty();
    }));
    portal->state(2);
    ASSERT_TRUE(waitFor([&] {
        return ending == 2;
    }));
}

// The portal can send a state as soon as the watch says that it is ready:
// the bus routes it to the watch, which ended the session at once.
TEST_F(SessionEndTest, AStateRightAfterTheMonitorIsReadyArrives)
{
    serve();
    for (int run = 0; run < 20; ++run) {
        SCOPED_TRACE(run);
        SessionEndWatch watch(QDBusConnection::sessionBus());
        int ending = 0;
        QObject::connect(&watch, &SessionEndWatch::sessionEnding, [&ending] {
            ++ending;
        });
        QObject::connect(&watch, &SessionEndWatch::monitorReady, [this] {
            portal->state(2);
        });
        watch.start();
        ASSERT_TRUE(waitFor([&] {
            return ending == 1;
        })) << portal->calls.join(QLatin1String(", ")).toStdString();
    }
}

TEST_F(SessionEndTest, NoPortalARefusalOrAnEndedRequestFail)
{
    {
        // No portal on the bus.
        SessionEndWatch watch(QDBusConnection::sessionBus());
        int failed = 0;
        QObject::connect(&watch, &SessionEndWatch::monitorFailed, [&failed] {
            ++failed;
        });
        watch.start();
        ASSERT_TRUE(waitFor([&] {
            return failed == 1;
        }));
        EXPECT_FALSE(watch.monitoring());
    }
    serve();
    for (const bool refuse : {true, false}) {
        portal->refuse = refuse;
        portal->response = refuse ? 0 : 2;
        SessionEndWatch watch(QDBusConnection::sessionBus());
        int failed = 0;
        QObject::connect(&watch, &SessionEndWatch::monitorFailed, [&failed] {
            ++failed;
        });
        int ready = 0;
        QObject::connect(&watch, &SessionEndWatch::monitorReady, [&ready] {
            ++ready;
        });
        watch.start();
        ASSERT_TRUE(waitFor([&] {
            return failed == 1;
        })) << refuse;
        EXPECT_EQ(ready, 0);
        EXPECT_FALSE(watch.monitoring());
    }
}

TEST_F(SessionEndTest, AWatchThatGoesClosesItsMonitor)
{
    serve();
    {
        SessionEndWatch watch(QDBusConnection::sessionBus());
        int ready = 0;
        QObject::connect(&watch, &SessionEndWatch::monitorReady, [&ready] {
            ++ready;
        });
        watch.start();
        ASSERT_TRUE(waitFor([&] {
            return ready == 1;
        }));
    }
    ASSERT_TRUE(waitFor([&] {
        return portal->of(QStringLiteral("Close")).contains(QStringLiteral("Close ") + portal->session);
    }));
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
