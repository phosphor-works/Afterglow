// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "SavedEnvironment.h"
#include "app/InstanceSocket.h"
#include "config/Settings.h"
#include "control/Control.h"
#include "control/ControlSocket.h"
#include "control/Ctl.h"
#include "control/IpcClient.h"

#include "MuxProtocol.h"

#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QDir>
#include <QDeadlineTimer>
#include <QMetaMethod>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>

#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

using namespace Afterglow;

namespace {

using Test::Saved;

class ControlSocketTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        ASSERT_TRUE(m_dir.isValid());
        qputenv("XDG_CONFIG_HOME", m_dir.filePath(QStringLiteral("config")).toUtf8());
        qputenv("XDG_DATA_HOME", m_dir.filePath(QStringLiteral("data")).toUtf8());
        // The sockets and their locks go there: never in the user's own.
        m_runtime = m_dir.filePath(QStringLiteral("runtime"));
        ASSERT_TRUE(QDir().mkpath(m_runtime));
        // Qt takes a runtime directory only with mode 0700. Else it makes
        // runtime-USER in TMPDIR, which no test removes.
        ASSERT_TRUE(
            QFile::setPermissions(m_runtime, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("XDG_RUNTIME_DIR", m_runtime.toUtf8());
        // The session that runs the tests may run in a pane of the user's Afterglow.
        qunsetenv("AFTERGLOW_SOCKET");
        qunsetenv("AFTERGLOW_PANE_ID");
    }

    void TearDown() override
    {
        m_socket.reset();
        m_instance.reset();
    }

    bool start(const QByteArray& config = "{}")
    {
        const QString path = m_dir.filePath(QStringLiteral("config.json"));
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly))
            return false;
        file.write(config);
        file.close();
        m_settings = std::make_unique<SettingsStore>(path);
        m_control = std::make_unique<Control>(*m_settings, [](const QString&, const QStringList&, bool) {
            return nullptr;
        });
        m_instance = std::make_unique<InstanceSocket>();
        if (m_instance->listen(socketPath()) != InstanceSocket::Listen::Listening)
            return false;
        m_socket = std::make_unique<ControlSocket>(*m_control, *m_settings, m_instance->router());
        return true;
    }

    QString socketPath() const
    {
        return m_runtime + QStringLiteral("/afterglow-test.sock");
    }

    QTimer* dueTimer() const
    {
        return m_socket->findChild<QTimer*>(QStringLiteral("eventIntervalTimer"));
    }
    /// Whether the timer of the merged events runs. A failure when there is none.
    bool dueTimerActive() const
    {
        const QTimer* timer = dueTimer();
        EXPECT_NE(timer, nullptr) << "no eventIntervalTimer";
        return timer && timer->isActive();
    }

    /// The server runs on this thread: wait with its event loop running.
    static bool waitFor(const std::function<bool()>& done, int timeoutMs = 3000)
    {
        QElapsedTimer clock;
        clock.start();
        while (!done()) {
            if (clock.elapsed() > timeoutMs)
                return false;
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            QThread::msleep(1);
        }
        return true;
    }

    bool connect(QLocalSocket& client)
    {
        client.connectToServer(socketPath());
        return waitFor([&client] {
            return client.state() == QLocalSocket::ConnectedState;
        });
    }

    static void request(QLocalSocket& client, const QJsonObject& frame)
    {
        client.write(QJsonDocument(frame).toJson(QJsonDocument::Compact) + '\n');
    }

    static std::optional<QJsonObject> next(QLocalSocket& client, int timeoutMs = 3000)
    {
        if (!waitFor(
                [&client] {
                    return client.canReadLine();
                },
                timeoutMs))
            return std::nullopt;
        return QJsonDocument::fromJson(client.readLine()).object();
    }

    QJsonObject call(QLocalSocket& client, const QString& fn, const QJsonArray& args = {})
    {
        const qint64 id = ++m_id;
        request(client,
                {{QStringLiteral("type"), QStringLiteral("call")},
                 {QStringLiteral("id"), id},
                 {QStringLiteral("target"), QStringLiteral("control")},
                 {QStringLiteral("fn"), fn},
                 {QStringLiteral("args"), args}});
        const auto frame = next(client);
        EXPECT_TRUE(frame.has_value()) << qPrintable(fn);
        return frame.value_or(QJsonObject{});
    }

    bool subscribe(QLocalSocket& client, const QString& event)
    {
        const qint64 id = ++m_id;
        request(client,
                {{QStringLiteral("type"), QStringLiteral("subscribe")},
                 {QStringLiteral("id"), id},
                 {QStringLiteral("target"), QStringLiteral("control")},
                 {QStringLiteral("signal"), event}});
        const auto frame = next(client);
        if (!frame || frame->value(QStringLiteral("type")).toString() != QLatin1String("reply"))
            return false;
        m_events.insert(id, event);
        return true;
    }

    /// The events as "name:arg1:arg2", until @p count arrived or @p ms
    /// passed. A count of 0 waits the whole time, to see that none come.
    QStringList events(QLocalSocket& client, int count, int ms = 3000)
    {
        QStringList out;
        QElapsedTimer clock;
        clock.start();
        while (clock.elapsed() < ms && (count == 0 || out.size() < count)) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            while ((count == 0 || out.size() < count) && client.canReadLine()) {
                const QJsonObject frame = QJsonDocument::fromJson(client.readLine()).object();
                QString line = m_events.value(frame.value(QStringLiteral("subscriptionId")).toInteger());
                for (const QJsonValue& arg : frame.value(QStringLiteral("args")).toArray()) {
                    line += QLatin1Char(':') + (arg.isString() ? arg.toString() : QString::number(arg.toInteger()));
                }
                out.append(line);
            }
            QThread::msleep(1);
        }
        return out;
    }

    Saved m_configHome{"XDG_CONFIG_HOME"};
    Saved m_dataHome{"XDG_DATA_HOME"};
    Saved m_runtimeDir{"XDG_RUNTIME_DIR"};
    Saved m_display{"WAYLAND_DISPLAY"};
    Saved m_socketVar{"AFTERGLOW_SOCKET"};
    Saved m_paneVar{"AFTERGLOW_PANE_ID"};
    /// Under /tmp: TMPDIR can be too long for the path of a socket in it.
    QTemporaryDir m_dir{QStringLiteral("/tmp/afterglow-control-XXXXXX")};
    QString m_runtime;
    std::unique_ptr<SettingsStore> m_settings;
    std::unique_ptr<Control> m_control;
    std::unique_ptr<InstanceSocket> m_instance;
    std::unique_ptr<ControlSocket> m_socket;
    qint64 m_id = 0;
    QHash<qint64, QString> m_events;
};

TEST_F(ControlSocketTest, CallsReplyWithResultsOrErrors)
{
    ASSERT_TRUE(start());
    ASSERT_TRUE(m_socket->enabled());
    EXPECT_EQ(InstanceSocket::processPath(), socketPath());
    // Only the owner can connect.
    EXPECT_EQ(QFileInfo(socketPath()).permissions()
                  & (QFile::ReadGroup | QFile::WriteGroup | QFile::ReadOther | QFile::WriteOther),
              QFile::Permissions{});
    QLocalSocket client;
    ASSERT_TRUE(connect(client));

    const QJsonObject panes = call(client, QStringLiteral("listPanes"));
    EXPECT_EQ(panes.value(QStringLiteral("type")).toString(), QStringLiteral("reply"));
    EXPECT_TRUE(panes.value(QStringLiteral("result")).isArray());
    EXPECT_TRUE(panes.value(QStringLiteral("result")).toArray().isEmpty());

    // A call that fails gets an error reply with Control's message, and no result.
    const auto failure = [this, &client](const QString& fn, const QJsonArray& args) {
        const QJsonObject frame = call(client, fn, args);
        EXPECT_EQ(frame.value(QStringLiteral("type")).toString(), QStringLiteral("error")) << qPrintable(fn);
        EXPECT_EQ(frame.value(QStringLiteral("code")).toString(), QStringLiteral("CALL_FAILED")) << qPrintable(fn);
        EXPECT_FALSE(frame.contains(QStringLiteral("result"))) << qPrintable(fn);
        return frame.value(QStringLiteral("message")).toString();
    };
    EXPECT_EQ(failure(QStringLiteral("focusedPane"), {}), QStringLiteral("no focused pane"));
    EXPECT_TRUE(failure(QStringLiteral("sendText"), {7, QStringLiteral("x")}).contains(QLatin1Char('7')));
    EXPECT_TRUE(
        failure(QStringLiteral("getText"), {1, QStringLiteral("everything")}).startsWith(QStringLiteral("scope is")));
    // Reading pane text is off by default, and the check comes first.
    EXPECT_TRUE(failure(QStringLiteral("runAction"), {1, QStringLiteral("copy")})
                    .contains(QStringLiteral("Control.allowReadText")));
    // A pane ID that a conversion would wrap or round onto a real pane.
    for (const double bad : {-1.0, 4294967297.0, 1.5}) {
        EXPECT_TRUE(failure(QStringLiteral("close"), {bad}).startsWith(QStringLiteral("a pane ID is a whole number")))
            << bad;
    }
    EXPECT_EQ(failure(QStringLiteral("close"), {4294967295.0}), QStringLiteral("no pane 4294967295"));

    // A call that succeeds after a failed one replies normally.
    const QJsonObject projects = call(client, QStringLiteral("projects"));
    EXPECT_EQ(projects.value(QStringLiteral("type")).toString(), QStringLiteral("reply"));
    EXPECT_TRUE(projects.value(QStringLiteral("result")).isArray());

    // Only the API is callable, not the QObject's own slots.
    const QJsonObject unknown = call(client, QStringLiteral("deleteLater"));
    EXPECT_EQ(unknown.value(QStringLiteral("type")).toString(), QStringLiteral("error"));
    EXPECT_EQ(unknown.value(QStringLiteral("code")).toString(), QStringLiteral("NO_SUCH_FN"));
}

TEST_F(ControlSocketTest, ScreenshotChecksItsScopeThenFailsWithCodesOfItsOwn)
{
    const auto failure = [this](QLocalSocket& client, const QJsonArray& args) {
        const QJsonObject frame = call(client, QStringLiteral("screenshot"), args);
        EXPECT_EQ(frame.value(QStringLiteral("type")).toString(), QStringLiteral("error"));
        return std::make_pair(frame.value(QStringLiteral("code")).toString(),
                              frame.value(QStringLiteral("message")).toString());
    };
    // A picture shows the text: off without Control.allowReadText.
    ASSERT_TRUE(start());
    QLocalSocket client;
    ASSERT_TRUE(connect(client));
    EXPECT_EQ(failure(client, {7, QStringLiteral("page")}),
              std::make_pair(QStringLiteral("CALL_FAILED"), QStringLiteral("scope is pane, tab or window")));
    EXPECT_EQ(failure(client, {-1, QStringLiteral("pane")}).first, QStringLiteral("CALL_FAILED"));
    const auto denied = failure(client, {7, QStringLiteral("pane")});
    EXPECT_EQ(denied.first, QStringLiteral("denied"));
    EXPECT_TRUE(denied.second.contains(QStringLiteral("Control.allowReadText")));
    // Before the focused pane is looked up: the permission holds for every pane.
    EXPECT_EQ(failure(client, {0, QStringLiteral("pane")}).first, QStringLiteral("denied"));

    // The gate reads the live setting.
    ASSERT_TRUE(m_settings->write(QStringLiteral("Control"), QStringLiteral("allowReadText"), true));
    // No windows here: no pane, also for the focused pane (0).
    EXPECT_EQ(failure(client, {7, QStringLiteral("window")}).first, QStringLiteral("no_pane"));
    EXPECT_EQ(failure(client, {0, QStringLiteral("tab")}).first, QStringLiteral("no_pane"));
    // A refused screenshot ends there: it does not count toward the ones in
    // progress (ControlApi::MaxScreenshots), so no later call is busy.
    for (int i = 0; i <= 2 * ControlApi::MaxScreenshots; ++i) {
        EXPECT_EQ(failure(client, {7, QStringLiteral("pane")}).first, QStringLiteral("no_pane")) << i;
    }
}

TEST_F(ControlSocketTest, OverlayChecksItsArgumentsThenFailsWithCodesOfItsOwn)
{
    ASSERT_TRUE(start());
    QLocalSocket client;
    ASSERT_TRUE(connect(client));
    // The rules of the overlay effect, and a directory that exists: a
    // refusal before anything runs.
    const auto refused = [this, &client](const QJsonArray& args) {
        const QJsonObject frame = call(client, QStringLiteral("overlay"), args);
        EXPECT_EQ(frame.value(QStringLiteral("type")).toString(), QStringLiteral("error"));
        EXPECT_EQ(frame.value(QStringLiteral("code")).toString(), QStringLiteral("CALL_FAILED"));
        return frame.value(QStringLiteral("message")).toString();
    };
    EXPECT_TRUE(refused({7, QJsonArray{}, QJsonObject{}}).contains(QStringLiteral("argv")));
    EXPECT_TRUE(refused({7, QJsonArray{QStringLiteral("fzf")},
                         QJsonObject{{QStringLiteral("capture"), QStringLiteral("stderr")}}})
                    .startsWith(QStringLiteral("capture must be")));
    EXPECT_TRUE(refused({7, QJsonArray{QStringLiteral("fzf")}, QJsonObject{{QStringLiteral("shell"), true}}})
                    .contains(QStringLiteral("shell")));
    const QString missingDirectory = m_dir.filePath(QStringLiteral("missing"));
    EXPECT_EQ(refused({7, QJsonArray{QStringLiteral("fzf")}, QJsonObject{{QStringLiteral("cwd"), missingDirectory}}}),
              QStringLiteral("cwd must name an existing absolute directory"));
    // Qt takes a resource path for absolute, and its root for a directory:
    // the spec refuses it before the directory check.
    EXPECT_EQ(
        refused({7, QJsonArray{QStringLiteral("fzf")}, QJsonObject{{QStringLiteral("cwd"), QStringLiteral(":/")}}}),
        QStringLiteral("cwd must be an absolute path, ~ or a path that starts with ~/"));
    // A new tab looks for its pane first: the pane's host decides which
    // directories it takes (a session of another host takes none).
    const QJsonObject tab = call(client, QStringLiteral("newTab"), {7, QStringLiteral(":/"), QJsonArray{}});
    EXPECT_EQ(tab.value(QStringLiteral("type")).toString(), QStringLiteral("error"));
    EXPECT_EQ(tab.value(QStringLiteral("code")).toString(), QStringLiteral("CALL_FAILED"));
    EXPECT_EQ(tab.value(QStringLiteral("message")).toString(), QStringLiteral("no pane 7"));
    // A new window reaches the directory check before it needs a window:
    // Qt takes ":/" for absolute, and no program starts in it.
    const QJsonObject window = call(client, QStringLiteral("newWindow"), {QStringLiteral(":/"), QJsonArray{}});
    EXPECT_EQ(window.value(QStringLiteral("type")).toString(), QStringLiteral("error"));
    EXPECT_EQ(window.value(QStringLiteral("message")).toString(),
              QStringLiteral("cwd must name an existing absolute directory"));
    // A project directory reaches the directory check itself.
    const QJsonObject project = call(client, QStringLiteral("openDirectory"), {QStringLiteral(":/"), QString()});
    EXPECT_EQ(project.value(QStringLiteral("type")).toString(), QStringLiteral("error"));
    EXPECT_EQ(project.value(QStringLiteral("message")).toString(),
              QStringLiteral("project directory must be absolute or start with ~/"));
    // Past the checks, a failure has its own code: here no pane, also for
    // the focused pane when there is none. ~ is the home directory, which
    // exists.
    const auto noPane = [this, &client](const QJsonArray& args) {
        const QJsonObject frame = call(client, QStringLiteral("overlay"), args);
        EXPECT_EQ(frame.value(QStringLiteral("type")).toString(), QStringLiteral("error"));
        EXPECT_EQ(frame.value(QStringLiteral("code")).toString(), QStringLiteral("no_pane"));
        return frame.value(QStringLiteral("message")).toString();
    };
    EXPECT_TRUE(noPane({7, QJsonArray{QStringLiteral("fzf")}, QJsonObject{}}).contains(QLatin1Char('7')));
    EXPECT_TRUE(
        noPane({7, QJsonArray{QStringLiteral("fzf")}, QJsonObject{{QStringLiteral("cwd"), QStringLiteral("~")}}})
            .contains(QLatin1Char('7')));
    EXPECT_EQ(noPane({0, QJsonArray{QStringLiteral("fzf")}, QJsonObject{}}), QStringLiteral("no focused pane"));
    // A popup's shape, by the rules of the effect: cells as a JSON integer, a percentage as text.
    const QJsonArray fzf{QStringLiteral("fzf")};
    EXPECT_TRUE(
        refused({7, fzf, QJsonObject{{QStringLiteral("width"), 0}}}).startsWith(QStringLiteral("width must be")));
    EXPECT_TRUE(refused({7, fzf, QJsonObject{{QStringLiteral("height"), QStringLiteral("150%")}}})
                    .startsWith(QStringLiteral("height must be")));
    EXPECT_TRUE(refused({7, fzf, QJsonObject{{QStringLiteral("width"), QStringLiteral("40")}}})
                    .startsWith(QStringLiteral("width must be")));
    EXPECT_TRUE(refused({7, fzf, QJsonObject{{QStringLiteral("position"), QStringLiteral("middle")}}})
                    .startsWith(QStringLiteral("position must be")));
    EXPECT_TRUE(refused({7, fzf, QJsonObject{{QStringLiteral("border"), QStringLiteral("no")}}})
                    .startsWith(QStringLiteral("border must be")));
    EXPECT_TRUE(noPane({7, fzf,
                        QJsonObject{{QStringLiteral("width"), 60},
                                    {QStringLiteral("height"), QStringLiteral("60%")},
                                    {QStringLiteral("position"), QStringLiteral("top-right")},
                                    {QStringLiteral("border"), false}}})
                    .contains(QLatin1Char('7')));
}

TEST_F(ControlSocketTest, OverlayInputComesInPartsAndBelongsToItsConnection)
{
    ASSERT_TRUE(start());
    QLocalSocket client;
    ASSERT_TRUE(connect(client));
    const auto error = [](const QJsonObject& frame) {
        EXPECT_EQ(frame.value(QStringLiteral("type")).toString(), QStringLiteral("error"));
        return frame.value(QStringLiteral("message")).toString();
    };
    const auto overlay = [&](const QString& input) {
        return call(client, QStringLiteral("overlay"),
                    {7, QJsonArray{QStringLiteral("fzf")}, QJsonObject{{QStringLiteral("input"), input}}});
    };
    // Parts in order, the last with the end: past the input, the call fails
    // only for the pane, which does not exist here.
    const QString part(512 * 1024, QLatin1Char('x'));
    for (int i = 0; i < 4; ++i)
        EXPECT_TRUE(call(client, QStringLiteral("overlayInput"), {QStringLiteral("list"), part, false})
                        .value(QStringLiteral("result"))
                        .toBool());
    EXPECT_TRUE(call(client, QStringLiteral("overlayInput"), {QStringLiteral("list"), part, true})
                    .value(QStringLiteral("result"))
                    .toBool());
    EXPECT_EQ(overlay(QStringLiteral("list")).value(QStringLiteral("code")).toString(), QStringLiteral("no_pane"));
    // The call took it, whatever it decided.
    EXPECT_EQ(error(overlay(QStringLiteral("list"))), QStringLiteral("no complete input list for this client"));
    const auto accepted = [&](QLocalSocket& on, const QString& name, const QString& chunk, bool eof) {
        return call(on, QStringLiteral("overlayInput"), {name, chunk, eof}).value(QStringLiteral("result"))
            == QJsonValue(true);
    };
    // An input that has not ended is not complete, and goes with the call too.
    ASSERT_TRUE(accepted(client, QStringLiteral("open"), QStringLiteral("a"), false));
    EXPECT_EQ(error(overlay(QStringLiteral("open"))), QStringLiteral("no complete input open for this client"));
    // Nothing comes after the end.
    ASSERT_TRUE(accepted(client, QStringLiteral("done"), QStringLiteral("a"), true));
    EXPECT_EQ(error(call(client, QStringLiteral("overlayInput"), {QStringLiteral("done"), QStringLiteral("b"), true})),
              QStringLiteral("the input done has ended"));
    // stdin and input exclude each other.
    EXPECT_EQ(error(call(client, QStringLiteral("overlay"),
                         {7, QJsonArray{QStringLiteral("fzf")},
                          QJsonObject{{QStringLiteral("input"), QStringLiteral("done")},
                                      {QStringLiteral("stdin"), QStringLiteral("x")}}})),
              QStringLiteral("the overlay options stdin and input exclude each other"));
    // The overlay's limit, 4 MiB: one byte more drops the input.
    const QString limit(int(OverlaySpec::MaxInput), QLatin1Char('y'));
    for (qsizetype at = 0; at < limit.size(); at += part.size())
        EXPECT_TRUE(
            call(client, QStringLiteral("overlayInput"), {QStringLiteral("big"), limit.mid(at, part.size()), false})
                .value(QStringLiteral("result"))
                .toBool());
    EXPECT_EQ(error(call(client, QStringLiteral("overlayInput"), {QStringLiteral("big"), QStringLiteral("z"), true})),
              QStringLiteral("the overlay's stdin is over 4 MiB"));
    EXPECT_EQ(error(overlay(QStringLiteral("big"))), QStringLiteral("no complete input big for this client"));
    // A bad name, and at most four inputs that wait on one connection.
    EXPECT_FALSE(
        error(call(client, QStringLiteral("overlayInput"), {QStringLiteral("a b"), QString(), true})).isEmpty());
    static_assert(ControlApi::MaxWaitingInputs == 4);
    for (int i = 1; i <= ControlApi::MaxWaitingInputs; ++i)
        ASSERT_TRUE(accepted(client, QStringLiteral("w%1").arg(i), QStringLiteral("a"), true)) << i;
    EXPECT_EQ(error(call(client, QStringLiteral("overlayInput"), {QStringLiteral("w5"), QStringLiteral("a"), true})),
              QStringLiteral("4 inputs wait for their overlay already"));
    // Another connection has inputs of its own: it does not see these.
    QLocalSocket other;
    ASSERT_TRUE(connect(other));
    const QJsonObject elsewhere =
        call(other, QStringLiteral("overlay"),
             {7, QJsonArray{QStringLiteral("fzf")}, QJsonObject{{QStringLiteral("input"), QStringLiteral("w1")}}});
    EXPECT_EQ(error(elsewhere), QStringLiteral("no complete input w1 for this client"));
}

TEST_F(ControlSocketTest, AnOverlayTakesItsInputForABadPaneAndControlOffDropsTheInputs)
{
    ASSERT_TRUE(start());
    QLocalSocket client;
    ASSERT_TRUE(connect(client));
    const auto input = [&](const QString& name) {
        return call(client, QStringLiteral("overlayInput"), {name, QStringLiteral("a"), true})
            .value(QStringLiteral("result"))
            .toBool();
    };
    const auto overlay = [&](double pane, const QString& name) {
        return call(client, QStringLiteral("overlay"),
                    {pane, QJsonArray{QStringLiteral("fzf")}, QJsonObject{{QStringLiteral("input"), name}}})
            .value(QStringLiteral("message"))
            .toString();
    };
    ASSERT_TRUE(input(QStringLiteral("bad")));
    EXPECT_TRUE(overlay(-1, QStringLiteral("bad")).startsWith(QLatin1String("a pane ID is")))
        << qPrintable(overlay(-1, QStringLiteral("bad")));
    EXPECT_EQ(overlay(7, QStringLiteral("bad")), QStringLiteral("no complete input bad for this client"));

    // No overlay call can take an input while control is off: it goes.
    ASSERT_TRUE(input(QStringLiteral("off")));
    ASSERT_TRUE(m_settings->write(QStringLiteral("Control"), QStringLiteral("enabled"), false));
    ASSERT_TRUE(m_settings->write(QStringLiteral("Control"), QStringLiteral("enabled"), true));
    ASSERT_TRUE(m_socket->enabled());
    EXPECT_EQ(overlay(7, QStringLiteral("off")), QStringLiteral("no complete input off for this client"));
}

TEST_F(ControlSocketTest, WaitingOverlayInputHasACapForAllConnectionsThatAClosedConnectionGivesBack)
{
    ASSERT_TRUE(start());
    // Full connections, each with the most inputs at the overlay's limit.
    static_assert(ControlApi::MaxWaitingInputBytes == 4 * ControlApi::MaxWaitingInputs * OverlaySpec::MaxInput);
    const QString part(512 * 1024, QLatin1Char('x'));
    std::vector<std::unique_ptr<QLocalSocket>> full;
    for (int c = 0; c < 4; ++c) {
        full.push_back(std::make_unique<QLocalSocket>());
        ASSERT_TRUE(connect(*full.back()));
        for (int i = 0; i < ControlApi::MaxWaitingInputs; ++i) {
            for (qsizetype at = 0; at < OverlaySpec::MaxInput; at += part.size()) {
                const bool last = at + part.size() >= OverlaySpec::MaxInput;
                ASSERT_EQ(call(*full.back(), QStringLiteral("overlayInput"), {QStringLiteral("i%1").arg(i), part, last})
                              .value(QStringLiteral("result")),
                          QJsonValue(true))
                    << c << " " << i << " " << at;
            }
        }
    }
    // The cap holds for a connection with none of its own.
    QLocalSocket late;
    ASSERT_TRUE(connect(late));
    const QJsonObject refused =
        call(late, QStringLiteral("overlayInput"), {QStringLiteral("one"), QStringLiteral("a"), true});
    EXPECT_EQ(refused.value(QStringLiteral("type")).toString(), QStringLiteral("error"));
    EXPECT_EQ(refused.value(QStringLiteral("message")).toString(),
              QStringLiteral("afterglow keeps at most 64 MiB of input for overlays that have not started"));
    // A connection that closes gives its bytes back.
    full.front()->disconnectFromServer();
    ASSERT_TRUE(waitFor([&] {
        return full.front()->state() == QLocalSocket::UnconnectedState;
    }));
    EXPECT_TRUE(waitFor([&] {
        return call(late, QStringLiteral("overlayInput"), {QStringLiteral("one"), QStringLiteral("a"), true})
                   .value(QStringLiteral("result"))
            == QJsonValue(true);
    }));
}

/// Runs @p work on a thread of its own while this thread's event loop
/// serves the socket: the client blocks. A client that has not ended after
/// @p timeoutMs fails the test: @p cancel then closes the server's side of
/// its connections, so that its reads end, and the thread is joined. It is
/// never terminated, which could leave a lock of the heap held and hang the
/// binary later; one that still hangs leaves the end to ctest's timeout.
template<typename Work>
bool runBlocking(Work work, const std::function<void()>& cancel, int timeoutMs = 20000)
{
    std::unique_ptr<QThread> thread(QThread::create(std::move(work)));
    thread->start();
    const auto pump = [&thread](int ms) {
        QElapsedTimer clock;
        clock.start();
        while (!thread->isFinished() && clock.elapsed() < ms) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            QThread::msleep(1);
        }
    };
    pump(timeoutMs);
    if (thread->wait(QDeadlineTimer(1000)))
        return true;
    cancel();
    pump(5000);
    thread->wait();
    return false;
}

TEST_F(ControlSocketTest, ClientCallsAndReadsTheServersErrors)
{
    ASSERT_TRUE(start());
    struct Outcome
    {
        bool connected = false;
        pid_t peer = 0;
        std::optional<QJsonValue> projects, part, tooLong, after;
        IpcClient::Error partError, tooLongError;
    } outcome;
    ASSERT_TRUE(runBlocking(
        [&] {
            IpcClient client;
            IpcClient::Error error;
            outcome.connected = client.connectTo(socketPath(), 3000, &error);
            if (!outcome.connected)
                return;
            outcome.peer = client.peerPid();
            outcome.projects = client.call(QStringLiteral("control"), QStringLiteral("projects"), {}, 3000, &error);
            // The most text that a send-text part holds, each unit a control
            // character that JSON writes as six bytes, fits in a request.
            const QString part(CtlTextPart, QChar(0x01));
            outcome.part =
                client.call(QStringLiteral("control"), QStringLiteral("sendText"), {1, part}, 3000, &outcome.partError);
            // A request over the router's line limit is not sent: the connection
            // stays, where the router would have closed it.
            const QString tooLong(IpcClient::MaxLineBytes / 4, QChar(0x01));
            outcome.tooLong = client.call(QStringLiteral("control"), QStringLiteral("sendText"), {1, tooLong}, 3000,
                                          &outcome.tooLongError);
            outcome.after = client.call(QStringLiteral("control"), QStringLiteral("projects"), {}, 3000, &error);
        },
        [this] {
            m_socket.reset();
            m_instance.reset();
        }));
    ASSERT_TRUE(outcome.connected);
    EXPECT_EQ(outcome.peer, getpid());
    ASSERT_TRUE(outcome.projects.has_value());
    EXPECT_TRUE(outcome.projects->isArray());
    EXPECT_FALSE(outcome.part.has_value());
    EXPECT_EQ(outcome.partError.code, QStringLiteral("CALL_FAILED")) << qPrintable(outcome.partError.message);
    EXPECT_FALSE(outcome.tooLong.has_value());
    EXPECT_TRUE(outcome.tooLongError.tooLong);
    EXPECT_TRUE(outcome.after.has_value());
}

TEST_F(ControlSocketTest, ClientTakesAnErrorWithNoIdAsTheAnswer)
{
    // A server that could not read a line answers without an id, and keeps
    // the connection: the call ends with that error, not at its timeout.
    QLocalServer server;
    const QString path = m_runtime + QStringLiteral("/fake.sock");
    ASSERT_TRUE(server.listen(path));
    QObject::connect(&server, &QLocalServer::newConnection, &server, [&server] {
        QLocalSocket* peer = server.nextPendingConnection();
        QObject::connect(peer, &QLocalSocket::readyRead, peer, [peer] {
            while (peer->canReadLine()) {
                peer->readLine();
                peer->write(R"({"type":"error","code":"MALFORMED_REQUEST","message":"unreadable"})"
                            "\n");
            }
        });
    });
    std::optional<QJsonValue> result;
    IpcClient::Error error;
    qint64 took = 0;
    ASSERT_TRUE(runBlocking(
        [&] {
            IpcClient client;
            if (!client.connectTo(path, 3000, &error))
                return;
            QElapsedTimer clock;
            clock.start();
            result = client.call(QStringLiteral("control"), QStringLiteral("projects"), {}, 5000, &error);
            took = clock.elapsed();
        },
        [&server] {
            qDeleteAll(server.findChildren<QLocalSocket*>());
        }));
    EXPECT_FALSE(result.has_value());
    EXPECT_EQ(error.code, QStringLiteral("MALFORMED_REQUEST"));
    EXPECT_EQ(error.message, QStringLiteral("unreadable"));
    EXPECT_FALSE(error.timedOut);
    EXPECT_LT(took, 4000);
}

TEST_F(ControlSocketTest, FollowsControlEnabled)
{
    ASSERT_TRUE(start(R"({"Control": {"enabled": false}})"));
    // The socket stays open for launches. Only the control target goes.
    EXPECT_FALSE(m_socket->enabled());
    EXPECT_TRUE(QFileInfo::exists(socketPath()));
    QLocalSocket client;
    ASSERT_TRUE(connect(client));
    QJsonObject off = call(client, QStringLiteral("listPanes"));
    EXPECT_EQ(off.value(QStringLiteral("code")).toString(), QStringLiteral("NO_SUCH_TARGET"));

    ASSERT_TRUE(m_settings->write(QStringLiteral("Control"), QStringLiteral("enabled"), true));
    ASSERT_TRUE(m_socket->enabled());
    EXPECT_EQ(call(client, QStringLiteral("listPanes")).value(QStringLiteral("type")).toString(),
              QStringLiteral("reply"));
    ASSERT_TRUE(subscribe(client, QStringLiteral("titleChanged")));
    const qint64 subscription = m_id;

    // Turning control off ends the subscription, and the client hears it.
    ASSERT_TRUE(m_settings->write(QStringLiteral("Control"), QStringLiteral("enabled"), false));
    EXPECT_FALSE(m_socket->enabled());
    const auto ended = next(client);
    ASSERT_TRUE(ended.has_value());
    EXPECT_EQ(ended->value(QStringLiteral("type")).toString(), QStringLiteral("error"));
    EXPECT_EQ(ended->value(QStringLiteral("id")).toInteger(), subscription);
    EXPECT_EQ(ended->value(QStringLiteral("code")).toString(), QStringLiteral("NO_SUCH_TARGET"));
    off = call(client, QStringLiteral("listPanes"));
    EXPECT_EQ(off.value(QStringLiteral("code")).toString(), QStringLiteral("NO_SUCH_TARGET"));

    // Back on, the old subscription stays ended: no event without a new one.
    // An event of it would come before the reply to the next request, and
    // the new subscription gets the next title alone.
    ASSERT_TRUE(m_settings->write(QStringLiteral("Control"), QStringLiteral("enabled"), true));
    ASSERT_TRUE(m_settings->write(QStringLiteral("Control"), QStringLiteral("eventInterval"), 0));
    Q_EMIT m_control->titleChanged(1, QStringLiteral("after"));
    ASSERT_TRUE(subscribe(client, QStringLiteral("titleChanged")));
    const qint64 renewed = m_id;
    Q_EMIT m_control->titleChanged(1, QStringLiteral("again"));
    const auto event = next(client);
    ASSERT_TRUE(event.has_value());
    EXPECT_EQ(event->value(QStringLiteral("subscriptionId")).toInteger(), renewed);
    EXPECT_EQ(event->value(QStringLiteral("args")).toArray(), (QJsonArray{1, QStringLiteral("again")}));
    // And the old one does not hear that title either.
    EXPECT_EQ(call(client, QStringLiteral("listPanes")).value(QStringLiteral("type")).toString(),
              QStringLiteral("reply"));
}

TEST_F(ControlSocketTest, OneProcessListensOnAPath)
{
    ASSERT_TRUE(start());
    // Another process (here another socket) cannot take a held path.
    InstanceSocket second;
    EXPECT_EQ(second.listen(socketPath()), InstanceSocket::Listen::Held);
    EXPECT_FALSE(second.listening());
    EXPECT_EQ(InstanceSocket::processPath(), socketPath());
    // Gone, its file and its lock go with it, and the path is free.
    m_socket.reset();
    m_instance.reset();
    EXPECT_FALSE(QFileInfo::exists(socketPath()));
    EXPECT_FALSE(QFileInfo::exists(socketPath() + QStringLiteral(".lock")));
    EXPECT_TRUE(InstanceSocket::processPath().isEmpty());
    EXPECT_EQ(second.listen(socketPath()), InstanceSocket::Listen::Listening);
}

/// A socket file with no listener, as a process that died leaves it.
bool makeStaleSocket(const QString& path)
{
    const QByteArray name = QFile::encodeName(path);
    sockaddr_un address{};
    if (std::size_t(name.size()) >= sizeof(address.sun_path))
        return false;
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return false;
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, name.constData(), std::size_t(name.size()));
    const bool bound = ::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0;
    ::close(fd);
    return bound;
}

TEST_F(ControlSocketTest, TakesOverThePathOfACrashedProcess)
{
    // A crash leaves the socket and frees the lock: the next process gets the
    // path without a probe that two launches could both pass.
    ASSERT_TRUE(makeStaleSocket(socketPath()));
    ASSERT_TRUE(start());
    QLocalSocket client;
    EXPECT_TRUE(connect(client));
    // A live listener that holds no lock (another build) keeps its path.
    const QString other = m_runtime + QStringLiteral("/afterglow-other.sock");
    QLocalServer server;
    ASSERT_TRUE(server.listen(other));
    InstanceSocket second;
    EXPECT_EQ(second.listen(other), InstanceSocket::Listen::Held);
    EXPECT_TRUE(server.isListening());
}

TEST_F(ControlSocketTest, AHeldLockKeepsAStaleSocketFromTheNextLaunch)
{
    // Between its lock and its bind, a launch holds the path although the
    // file there still refuses connections: another launch must neither
    // take the path nor remove the file.
    ASSERT_TRUE(makeStaleSocket(socketPath()));
    // Closed also when an assertion ends the test: the lock goes with it.
    struct Lock
    {
        int fd = -1;
        ~Lock()
        {
            release();
        }
        void release()
        {
            if (fd >= 0)
                ::close(std::exchange(fd, -1));
        }
    } held{::open(QFile::encodeName(socketPath() + QStringLiteral(".lock")).constData(), O_RDWR | O_CREAT | O_CLOEXEC,
                  0600)};
    ASSERT_GE(held.fd, 0);
    ASSERT_EQ(::flock(held.fd, LOCK_EX | LOCK_NB), 0);
    InstanceSocket second;
    EXPECT_EQ(second.listen(socketPath()), InstanceSocket::Listen::Held);
    InstanceSocket::removeStaleSockets();
    EXPECT_TRUE(QFileInfo::exists(socketPath()));
    held.release();
    // Its holder gone, the path is free.
    EXPECT_EQ(second.listen(socketPath()), InstanceSocket::Listen::Listening);
}

TEST_F(ControlSocketTest, RemovesDeadSocketsOfOtherProcesses)
{
    const QString dead = m_runtime + QStringLiteral("/afterglow-wayland-9-4242.sock");
    const QString other = m_runtime + QStringLiteral("/other.sock");
    const QString file = m_runtime + QStringLiteral("/afterglow-notes.sock");
    const QString live = m_runtime + QStringLiteral("/afterglow-wayland-9.sock");
    const QString lockOnly = m_runtime + QStringLiteral("/afterglow-gone.sock.lock");
    ASSERT_TRUE(makeStaleSocket(dead));
    ASSERT_TRUE(makeStaleSocket(other));
    QFile note(file);
    ASSERT_TRUE(note.open(QIODevice::WriteOnly));
    note.close();
    QFile lock(lockOnly);
    ASSERT_TRUE(lock.open(QIODevice::WriteOnly));
    lock.close();
    QLocalServer server;
    ASSERT_TRUE(server.listen(live));
    // A process that listens holds its lock: the sweep leaves it alone.
    ASSERT_TRUE(start());

    InstanceSocket::removeStaleSockets();
    EXPECT_FALSE(QFileInfo::exists(dead));
    EXPECT_FALSE(QFileInfo::exists(lockOnly));
    // Not Afterglow's, not a socket, or alive.
    EXPECT_TRUE(QFileInfo::exists(other));
    EXPECT_TRUE(QFileInfo::exists(file));
    EXPECT_TRUE(QFileInfo::exists(live));
    EXPECT_TRUE(server.isListening());
    EXPECT_TRUE(QFileInfo::exists(socketPath()));
    EXPECT_TRUE(QFileInfo::exists(socketPath() + QStringLiteral(".lock")));
}

TEST_F(ControlSocketTest, SocketPathsFollowTheDisplay)
{
    const QString pid = QString::number(QCoreApplication::applicationPid());
    qputenv("WAYLAND_DISPLAY", "wayland-1");
    EXPECT_EQ(InstanceSocket::sharedPath(), m_runtime + QStringLiteral("/afterglow-wayland-1.sock"));
    EXPECT_EQ(InstanceSocket::ownPath(), m_runtime + QStringLiteral("/afterglow-wayland-1-%1.sock").arg(pid));
    // Two absolute displays with the same name are two displays.
    qputenv("WAYLAND_DISPLAY", "/tmp/nested/wayland-0");
    EXPECT_EQ(InstanceSocket::sharedPath(), m_runtime + QStringLiteral("/afterglow-tmp_nested_wayland-0.sock"));
    qputenv("WAYLAND_DISPLAY", "a b:c");
    EXPECT_EQ(InstanceSocket::sharedPath(), m_runtime + QStringLiteral("/afterglow-a_b_c.sock"));
    qunsetenv("WAYLAND_DISPLAY");
    EXPECT_EQ(InstanceSocket::sharedPath(), m_runtime + QStringLiteral("/afterglow-wayland-0.sock"));
    qputenv("XDG_RUNTIME_DIR", QByteArray());
    EXPECT_TRUE(InstanceSocket::sharedPath().isEmpty());
    EXPECT_TRUE(InstanceSocket::ownPath().isEmpty());
}

TEST_F(ControlSocketTest, MergesFastStateEventsOfAPane)
{
    ASSERT_TRUE(start(R"({"Control": {"eventInterval": 400}})"));
    QLocalSocket client;
    ASSERT_TRUE(connect(client));
    ASSERT_TRUE(subscribe(client, QStringLiteral("titleChanged")));
    ASSERT_TRUE(subscribe(client, QStringLiteral("bell")));

    // The first goes at once. The rest of the interval merges into the newest.
    Q_EMIT m_control->titleChanged(1, QStringLiteral("a"));
    Q_EMIT m_control->titleChanged(1, QStringLiteral("b"));
    Q_EMIT m_control->titleChanged(1, QStringLiteral("c"));
    // Another pane has its own interval.
    Q_EMIT m_control->titleChanged(2, QStringLiteral("x"));
    for (int i = 0; i < 50; ++i)
        Q_EMIT m_control->bell(1);
    EXPECT_EQ(events(client, 3),
              (QStringList{QStringLiteral("titleChanged:1:a"), QStringLiteral("titleChanged:2:x"),
                           QStringLiteral("bell:1")}));
    // Events that wait for the same moment have no order between them.
    QStringList merged = events(client, 2);
    merged.sort();
    EXPECT_EQ(merged, (QStringList{QStringLiteral("bell:1"), QStringLiteral("titleChanged:1:c")}));

    // With nothing left to send, the timer stops.
    QTimer* due = dueTimer();
    ASSERT_NE(due, nullptr);
    EXPECT_TRUE(waitFor(
        [due] {
            return !due->isActive();
        },
        2000));
    // An event after a quiet interval goes at once again.
    Q_EMIT m_control->titleChanged(1, QStringLiteral("d"));
    EXPECT_EQ(events(client, 1), QStringList{QStringLiteral("titleChanged:1:d")});
}

TEST_F(ControlSocketTest, WhatWaitsGoesBeforeTheNextEventOfThePane)
{
    ASSERT_TRUE(start(R"({"Control": {"eventInterval": 5000}})"));
    QLocalSocket client;
    ASSERT_TRUE(connect(client));
    for (const char* event : {"titleChanged", "userVarChanged", "commandFinished", "paneClosed"}) {
        ASSERT_TRUE(subscribe(client, QLatin1String(event)));
    }
    Q_EMIT m_control->titleChanged(3, QStringLiteral("old"));
    Q_EMIT m_control->titleChanged(3, QStringLiteral("last"));
    // A client that reads the state at the end of a command sees it current.
    Q_EMIT m_control->commandFinished(3, QStringLiteral("make"), 0, 10);
    EXPECT_EQ(events(client, 3),
              (QStringList{QStringLiteral("titleChanged:3:old"), QStringLiteral("titleChanged:3:last"),
                           QStringLiteral("commandFinished:3::0:10")}));
    // The title that went out still counts for the interval.
    Q_EMIT m_control->titleChanged(3, QStringLiteral("next"));
    EXPECT_TRUE(events(client, 0, 100).isEmpty());

    // User variables merge by name: a waits with its newest value, b is new
    // and goes at once.
    Q_EMIT m_control->userVarChanged(3, QStringLiteral("a"), QStringLiteral("1"));
    Q_EMIT m_control->userVarChanged(3, QStringLiteral("a"), QStringLiteral("2"));
    Q_EMIT m_control->userVarChanged(3, QStringLiteral("b"), QStringLiteral("3"));
    // Values stay empty without Control.allowReadText.
    EXPECT_EQ(events(client, 2),
              (QStringList{QStringLiteral("userVarChanged:3:a:"), QStringLiteral("userVarChanged:3:b:")}));
    Q_EMIT m_control->paneClosed(3);
    QStringList closing = events(client, 3);
    ASSERT_EQ(closing.size(), 3) << qPrintable(closing.join(QLatin1Char(' ')));
    EXPECT_EQ(closing.last(), QStringLiteral("paneClosed:3"));
    closing.removeLast();
    closing.sort();
    EXPECT_EQ(closing, (QStringList{QStringLiteral("titleChanged:3:next"), QStringLiteral("userVarChanged:3:a:")}));
    EXPECT_FALSE(dueTimerActive());
}

TEST_F(ControlSocketTest, ReadAccessCountsWhenTheValueGoesOut)
{
    ASSERT_TRUE(start(R"({"Control": {"eventInterval": 5000, "allowReadText": true}})"));
    QLocalSocket client;
    ASSERT_TRUE(connect(client));
    ASSERT_TRUE(subscribe(client, QStringLiteral("userVarChanged")));
    ASSERT_TRUE(subscribe(client, QStringLiteral("paneClosed")));
    Q_EMIT m_control->userVarChanged(1, QStringLiteral("token"), QStringLiteral("first"));
    EXPECT_EQ(events(client, 1), QStringList{QStringLiteral("userVarChanged:1:token:first")});
    Q_EMIT m_control->userVarChanged(1, QStringLiteral("token"), QStringLiteral("secret"));
    // The value waits. The user takes read access away before it goes.
    ASSERT_TRUE(m_settings->write(QStringLiteral("Control"), QStringLiteral("allowReadText"), false));
    Q_EMIT m_control->paneClosed(1);
    EXPECT_EQ(events(client, 2),
              (QStringList{QStringLiteral("userVarChanged:1:token:"), QStringLiteral("paneClosed:1")}));
}

TEST_F(ControlSocketTest, ZeroIntervalSendsEveryChangeAndCommandsFollowReadAccess)
{
    ASSERT_TRUE(start(R"({"Control": {"eventInterval": 0, "allowReadText": true}})"));
    QLocalSocket client;
    ASSERT_TRUE(connect(client));
    ASSERT_TRUE(subscribe(client, QStringLiteral("titleChanged")));
    ASSERT_TRUE(subscribe(client, QStringLiteral("commandStarted")));

    Q_EMIT m_control->titleChanged(1, QStringLiteral("a"));
    Q_EMIT m_control->titleChanged(1, QStringLiteral("b"));
    Q_EMIT m_control->commandStarted(1, QStringLiteral("make"));
    ASSERT_TRUE(m_settings->write(QStringLiteral("Control"), QStringLiteral("allowReadText"), false));
    Q_EMIT m_control->commandStarted(1, QStringLiteral("secret"));
    EXPECT_EQ(events(client, 4),
              (QStringList{QStringLiteral("titleChanged:1:a"), QStringLiteral("titleChanged:1:b"),
                           QStringLiteral("commandStarted:1:make"), QStringLiteral("commandStarted:1:")}));
}

TEST_F(ControlSocketTest, IntervalTurnedToZeroSendsWhatWaitsFirst)
{
    ASSERT_TRUE(start(R"({"Control": {"eventInterval": 5000}})"));
    QLocalSocket client;
    ASSERT_TRUE(connect(client));
    ASSERT_TRUE(subscribe(client, QStringLiteral("titleChanged")));
    Q_EMIT m_control->titleChanged(1, QStringLiteral("a"));
    Q_EMIT m_control->titleChanged(1, QStringLiteral("old"));
    ASSERT_TRUE(m_settings->write(QStringLiteral("Control"), QStringLiteral("eventInterval"), 0));
    Q_EMIT m_control->titleChanged(1, QStringLiteral("new"));
    // The client ends on the newest title.
    EXPECT_EQ(events(client, 3),
              (QStringList{QStringLiteral("titleChanged:1:a"), QStringLiteral("titleChanged:1:old"),
                           QStringLiteral("titleChanged:1:new")}));
    EXPECT_TRUE(events(client, 0, 100).isEmpty());
    EXPECT_FALSE(dueTimerActive());
}

// The options of getText, mark and shellRegions as the daemon reads them: a
// mark is {row, col, epoch} for the scope since and no other, keep_end is a
// flag of every scope, and a bad `after` fails with INVALID_ARG in the
// daemon's words. Each fails before a pane is looked up, and a pane that is
// not there fails after.
TEST_F(ControlSocketTest, TextCallsCheckTheirArgumentsAsTheDaemonDoes)
{
    ASSERT_TRUE(start(R"({"Control": {"allowReadText": true}})"));
    QLocalSocket client;
    ASSERT_TRUE(connect(client));
    const auto failure = [this, &client](const QString& fn, const QJsonArray& args) {
        const QJsonObject frame = call(client, fn, args);
        EXPECT_EQ(frame.value(QStringLiteral("type")).toString(), QStringLiteral("error")) << qPrintable(fn);
        return std::make_pair(frame.value(QStringLiteral("code")).toString(),
                              frame.value(QStringLiteral("message")).toString());
    };
    const auto getText = [&failure](const QString& scope, const QJsonObject& options) {
        return failure(QStringLiteral("getText"), {7, scope, options});
    };
    const auto called = std::make_pair(QStringLiteral("CALL_FAILED"), QString());
    const auto calledWith = [&called](const char* message) {
        return std::make_pair(called.first, QString::fromLatin1(message));
    };
    const QJsonObject mark{{QStringLiteral("row"), 3}, {QStringLiteral("col"), 0}, {QStringLiteral("epoch"), 1}};
    const QString noPane = QStringLiteral("no pane 7");
    EXPECT_EQ(getText(QStringLiteral("since"), {{QStringLiteral("mark"), mark}}), std::make_pair(called.first, noPane));
    // A mark of the old shape, without its epoch, and one with a key more.
    QJsonObject old = mark;
    old.remove(QStringLiteral("epoch"));
    EXPECT_EQ(getText(QStringLiteral("since"), {{QStringLiteral("mark"), old}}),
              calledWith(AfterglowMux::MarkOptionError));
    QJsonObject more = mark;
    more.insert(QStringLiteral("x"), 1);
    EXPECT_EQ(getText(QStringLiteral("since"), {{QStringLiteral("mark"), more}}),
              calledWith(AfterglowMux::MarkOptionError));
    QJsonObject negative = mark;
    negative.insert(QStringLiteral("epoch"), -1);
    EXPECT_EQ(getText(QStringLiteral("since"), {{QStringLiteral("mark"), negative}}),
              calledWith(AfterglowMux::MarkOptionError));
    EXPECT_EQ(getText(QStringLiteral("since"), {}), calledWith(AfterglowMux::MarkScopeError));
    EXPECT_EQ(getText(QStringLiteral("screen"), {{QStringLiteral("mark"), mark}}),
              calledWith(AfterglowMux::MarkScopeError));
    // The options before the scope, as the daemon checks them.
    EXPECT_EQ(getText(QStringLiteral("everything"), {{QStringLiteral("nope"), true}}).second,
              QStringLiteral("unknown getText option nope: ") + QLatin1String(AfterglowMux::TextOptionNames));
    EXPECT_EQ(getText(QStringLiteral("everything"), {}).second,
              QStringLiteral("scope is ") + QLatin1String(AfterglowMux::GetTextScopeNames));
    // keep_end is a flag of every scope but the selection.
    EXPECT_EQ(getText(QStringLiteral("screen"), {{QStringLiteral("keep_end"), true}}),
              std::make_pair(called.first, noPane));
    EXPECT_EQ(getText(QStringLiteral("screen"), {{QStringLiteral("keep_end"), 1}}).second,
              QStringLiteral("the getText option keep_end is true or false"));
    EXPECT_TRUE(getText(QStringLiteral("selection"), {{QStringLiteral("keep_end"), true}})
                    .second.startsWith(QStringLiteral("the selection is plain text")));

    const auto badAfter = std::make_pair(QStringLiteral("INVALID_ARG"), Control::BadRegionAfter);
    for (const double after : {-1.0, 1.5, Control::RegionIdLimit})
        EXPECT_EQ(failure(QStringLiteral("shellRegions"), {7, after}), badAfter) << after;
    EXPECT_EQ(failure(QStringLiteral("shellRegions"), {7, Control::RegionIdLimit - 1}),
              std::make_pair(called.first, noPane));
    EXPECT_EQ(failure(QStringLiteral("mark"), {7}), std::make_pair(called.first, noPane));
    // An empty paste still names its pane.
    EXPECT_EQ(failure(QStringLiteral("paste"), {7, QString()}), std::make_pair(called.first, noPane));
    // The options of a paste, as the daemon's: checked before the pane.
    const auto badPasteOption = std::make_pair(
        QStringLiteral("INVALID_ARG"), QStringLiteral("the options of paste are prompt and enter, true or false"));
    EXPECT_EQ(failure(QStringLiteral("paste"), {7, QStringLiteral("ls"), QJsonObject{{QStringLiteral("nope"), true}}}),
              badPasteOption);
    EXPECT_EQ(failure(QStringLiteral("paste"), {7, QStringLiteral("ls"), QJsonObject{{QStringLiteral("prompt"), 1}}}),
              badPasteOption);
    EXPECT_EQ(failure(QStringLiteral("paste"),
                      {7, QStringLiteral("ls"),
                       QJsonObject{{QStringLiteral("prompt"), true}, {QStringLiteral("enter"), true}}}),
              std::make_pair(called.first, noPane));
}

// textChanged merges as a title does: a burst of output is one event at the
// start of the interval and one at its end, and the timer stops after.
TEST_F(ControlSocketTest, MergesTheTextChangesOfAPane)
{
    ASSERT_TRUE(start(R"({"Control": {"eventInterval": 300}})"));
    QLocalSocket client;
    ASSERT_TRUE(connect(client));
    ASSERT_TRUE(subscribe(client, QStringLiteral("textChanged")));
    ASSERT_TRUE(subscribe(client, QStringLiteral("shellChanged")));
    for (int i = 0; i < 100; ++i)
        Q_EMIT m_control->textChanged(4);
    // shellChanged goes at once, after what waits for its pane.
    Q_EMIT m_control->shellChanged(4, QStringLiteral("prompt"));
    EXPECT_EQ(events(client, 3),
              (QStringList{QStringLiteral("textChanged:4"), QStringLiteral("textChanged:4"),
                           QStringLiteral("shellChanged:4:prompt")}));
    EXPECT_TRUE(events(client, 0, 500).isEmpty());
    EXPECT_FALSE(dueTimerActive());
}

TEST_F(ControlSocketTest, MergesNoEventThatNoClientSubscribedTo)
{
    ASSERT_TRUE(start(R"({"Control": {"eventInterval": 5000}})"));
    QLocalSocket client;
    ASSERT_TRUE(connect(client));
    ASSERT_TRUE(subscribe(client, QStringLiteral("bell")));
    for (int i = 0; i < 10; ++i)
        Q_EMIT m_control->textChanged(4);
    EXPECT_FALSE(dueTimerActive());

    // A text change waits behind the first one. The last client goes away,
    // and the timer stops with what waits.
    QLocalSocket watcher;
    ASSERT_TRUE(connect(watcher));
    ASSERT_TRUE(subscribe(watcher, QStringLiteral("textChanged")));
    Q_EMIT m_control->textChanged(4);
    Q_EMIT m_control->textChanged(4);
    EXPECT_EQ(events(watcher, 1), QStringList{QStringLiteral("textChanged:4")});
    EXPECT_TRUE(dueTimerActive());
    watcher.disconnectFromServer();
    EXPECT_TRUE(waitFor([&] {
        return !dueTimerActive();
    }));

    // A new client gets the next change at once, not the one that waited.
    QLocalSocket next;
    ASSERT_TRUE(connect(next));
    ASSERT_TRUE(subscribe(next, QStringLiteral("textChanged")));
    Q_EMIT m_control->textChanged(5);
    EXPECT_EQ(events(next, 1), QStringList{QStringLiteral("textChanged:5")});
    EXPECT_TRUE(events(next, 0, 300).isEmpty());
}

} // namespace

// The events of a session in the daemon are the window's: `afterglow ctl
// watch` subscribes to every signal of ControlApi, and a session that
// refused one would end the watch.
TEST(ControlEvents, AreTheSignalsOfTheControlTarget)
{
    QStringList signalNames;
    const QMetaObject& api = ControlApi::staticMetaObject;
    for (int i = QObject::staticMetaObject.methodCount(); i < api.methodCount(); ++i) {
        if (api.method(i).methodType() == QMetaMethod::Signal)
            signalNames << QString::fromLatin1(api.method(i).name());
    }
    QStringList daemon;
    for (const std::string_view event : AfterglowMux::ControlEvents)
        daemon << QString::fromLatin1(event.data(), qsizetype(event.size()));
    signalNames.sort();
    daemon.sort();
    EXPECT_EQ(signalNames, daemon);
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
