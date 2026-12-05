// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ControlSocket.h"

#include "MuxProtocol.h"
#include "RemoteSockets.h"
#include "../config/Settings.h"

#include <AfterglowProto/IpcServer.h>

#include <QJsonObject>
#include <QLoggingCategory>
#include <QPointer>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <utility>

Q_LOGGING_CATEGORY(lcControl, "afterglow.control", QtInfoMsg)

namespace Afterglow {

namespace {

// Commands and user variables can carry secrets: they leave the process
// only with read access.
QString readable(const SettingsStore& settings, const QString& text)
{
    return settings.settings().control.allowReadText ? text : QString();
}

QJsonValue paneValue(quint32 id)
{
    return QJsonValue(qint64(id));
}

} // namespace

ControlApi::ControlApi(Control& control, SettingsStore& settings, QObject* parent)
    : QObject(parent)
    , m_control(control)
    , m_settings(settings)
{
}

bool ControlApi::failed(const QString& error)
{
    if (error.isEmpty())
        return false;
    sendErrorReply(error);
    return true;
}

std::optional<quint32> ControlApi::paneId(double value)
{
    // JSON numbers arrive as doubles. A conversion to uint would wrap -1 and
    // 2^32 + 1 onto real panes, and round 1.6 to pane 2.
    if (Control::isWhole(value) && value >= 0 && value <= double(std::numeric_limits<quint32>::max()))
        return quint32(value);
    failed(QStringLiteral("a pane ID is a whole number from 0 to %1").arg(std::numeric_limits<quint32>::max()));
    return std::nullopt;
}

QVariantList ControlApi::listPanes()
{
    QVariantList panes;
    // As those of userVarChanged and the command: only with read access,
    // which also reads the command lines of the foreground processes.
    const bool readText = m_settings.settings().control.allowReadText;
    for (const PaneInfo& p : m_control.panes(true, readText))
        panes.append(m_control.clientPaneMap(Control::paneMap(p)));
    return panes;
}

uint ControlApi::focusedPane()
{
    if (const auto pane = m_control.focusedPane())
        return *pane;
    failed(QStringLiteral("no focused pane"));
    return 0;
}

void ControlApi::sendText(double pane, const QString& text)
{
    if (const auto id = paneId(pane))
        failed(m_control.sendText(*id, text));
}

void ControlApi::paste(double pane, const QString& text)
{
    paste(pane, text, {});
}

void ControlApi::paste(double pane, const QString& text, const QVariantMap& options)
{
    // As the daemon checks them, before the pane.
    bool atPrompt = false;
    bool enter = false;
    for (auto it = options.cbegin(); it != options.cend(); ++it) {
        bool* flag = it.key() == QLatin1String("prompt") ? &atPrompt
            : it.key() == QLatin1String("enter")         ? &enter
                                                         : nullptr;
        if (!flag || it.value().typeId() != QMetaType::Bool) {
            failWithCode(QStringLiteral("the options of paste are prompt and enter, true or false"),
                         QLatin1String(AfterglowProto::IpcErrorCode::InvalidArg));
            return;
        }
        *flag = it.value().toBool();
    }
    if (const auto id = paneId(pane)) {
        QString code;
        failWithCode(m_control.paste(*id, text, &code, atPrompt, enter), code);
    }
}

void ControlApi::failWithCode(const QString& error, const QString& code)
{
    if (error.isEmpty())
        return;
    if (code.isEmpty()) {
        failed(error);
        return;
    }
    // A code of its own goes only through a pending reply. Past the
    // router's limit of waiting calls, the router fails the call.
    if (const PendingReply reply = deferCall(error))
        reply->fail(code, error);
}

ControlApi::PendingReply ControlApi::deferCall(const QString& noClient)
{
    auto reply = std::make_shared<PhosphorIpc::IpcPendingReply>(deferReply());
    if (reply->isValid())
        return reply;
    // A call from no connection has nobody to answer later; past the
    // router's limit of waiting calls, the router fails it.
    if (!connectionId())
        failed(noClient);
    return nullptr;
}

std::optional<quint32> ControlApi::targetPane(PhosphorIpc::IpcPendingReply& reply, quint32 id)
{
    if (id != 0)
        return id;
    if (const auto focused = m_control.focusedPane())
        return *focused;
    reply.fail(QStringLiteral("no_pane"), QStringLiteral("no focused pane"));
    return std::nullopt;
}

void ControlApi::screenshot(double pane, const QString& scope)
{
    const auto id = paneId(pane);
    if (!id)
        return;
    const auto captureScope = Control::captureScopeFromName(scope);
    if (!captureScope) {
        failed(QStringLiteral("scope is pane, tab or window"));
        return;
    }
    const PendingReply reply = deferCall(QStringLiteral("a screenshot needs a client connection"));
    if (!reply)
        return;
    // From here on a failure has a code of its own, which only the pending
    // reply sends. The permission goes first: it holds for every pane.
    QString code;
    if (const QString refused = m_control.captureRefusal(code); !refused.isEmpty()) {
        reply->fail(code, refused);
        return;
    }
    const auto target = targetPane(*reply, *id);
    if (!target)
        return;
    // The reply moves on with the answer, which Control posts to its thread,
    // the router's: it ends there, as IpcPendingReply wants.
    const QString error = m_control.screenshot(
        *target, *captureScope,
        [reply, api = QPointer<ControlApi>(this)](const QString& error, const QString& code,
                                                  const QJsonObject& result) {
            if (!api)
                reply->fail(QStringLiteral("failed"), QStringLiteral("the control socket closed"));
            else if (!error.isEmpty())
                reply->fail(code, error);
            else
                reply->finish(result);
        },
        code);
    if (!error.isEmpty())
        reply->fail(code, error);
}

void ControlApi::getText(double pane, const QString& scope)
{
    getText(pane, scope, {});
}

void ControlApi::getText(double pane, const QString& scope, const QVariantMap& options)
{
    const auto id = paneId(pane);
    if (!id)
        return;
    // The options, then the scope, as the daemon checks them.
    AfterglowVt::TextFormat format;
    std::optional<AfterglowVt::TextMark> mark;
    if (failed(Control::textFormat(options, format, &mark)))
        return;
    const bool since = scope == QLatin1String("since");
    if (since != mark.has_value()) {
        failed(QLatin1String(AfterglowMux::MarkScopeError));
        return;
    }
    const auto s = Control::scopeFromName(scope);
    if (!s && !since) {
        failed(QStringLiteral("scope is ") + QLatin1String(AfterglowMux::GetTextScopeNames));
        return;
    }
    // The answer goes from here, so that a refusal can have a code of its
    // own: TRY_AGAIN for rows that a session pane still gets, STALE_MARK
    // for a mark from before a reflow or a clear.
    const PendingReply reply = deferCall(QStringLiteral("getText needs a client connection"));
    if (!reply)
        return;
    QString text, code;
    bool truncated = false, trimmed = false;
    const QString error = since ? m_control.readTextSince(*id, *mark, format, text, truncated, trimmed, code)
                                : m_control.readText(*id, *s, text, format, &truncated, &code);
    if (!error.isEmpty()) {
        if (code.isEmpty())
            reply->fail(error);
        else
            reply->fail(code, error);
        return;
    }
    QJsonObject answer{{QStringLiteral("text"), text}, {QStringLiteral("truncated"), truncated}};
    if (since)
        answer.insert(QStringLiteral("trimmed"), trimmed);
    reply->finish(answer);
}

QVariantMap ControlApi::mark(double pane)
{
    QVariantMap mark;
    if (const auto id = paneId(pane)) {
        QString code;
        failWithCode(m_control.markOfPane(*id, mark, code), code);
    }
    return mark;
}

QVariantList ControlApi::shellRegions(double pane)
{
    return shellRegions(pane, 0);
}

QVariantList ControlApi::shellRegions(double pane, double after)
{
    QVariantList regions;
    const auto id = paneId(pane);
    if (!id)
        return regions;
    if (!Control::isWhole(after) || after < 0 || after >= Control::RegionIdLimit) {
        failWithCode(Control::BadRegionAfter, QLatin1String(AfterglowProto::IpcErrorCode::InvalidArg));
        return regions;
    }
    QString code;
    failWithCode(m_control.shellRegions(*id, quint64(after), regions, code), code);
    return regions;
}

QString ControlApi::launchCode(const QString& error)
{
    return error == Control::NoRoomForPane ? QLatin1String(AfterglowMux::Error::NoRoom) : QString();
}

uint ControlApi::split(double pane, const QString& direction, const QStringList& command)
{
    quint32 created = 0;
    if (const auto id = paneId(pane)) {
        const QString error = m_control.split(*id, direction, command, {}, created);
        failWithCode(error, launchCode(error));
    }
    return created;
}

uint ControlApi::newTab(double pane, const QString& workingDirectory, const QStringList& command)
{
    quint32 created = 0;
    if (const auto id = paneId(pane))
        failed(m_control.newTab(*id, workingDirectory, command, created));
    return created;
}

uint ControlApi::split(double pane, const QString& direction, const QStringList& command, const QVariantMap& options)
{
    quint32 created = 0;
    if (const auto id = paneId(pane)) {
        const QString error = m_control.clientSplit(*id, direction, command, options, created);
        failWithCode(error, launchCode(error));
    }
    return created;
}

uint ControlApi::newTab(double pane, const QString& workingDirectory, const QStringList& command,
                        const QVariantMap& options)
{
    quint32 created = 0;
    if (const auto id = paneId(pane))
        failed(m_control.clientNewTab(*id, workingDirectory, command, options, created));
    return created;
}

uint ControlApi::newWindow(const QString& workingDirectory, const QStringList& command, const QVariantMap& options)
{
    quint32 created = 0;
    failed(m_control.clientNewWindow(workingDirectory, command, options, created));
    return created;
}

uint ControlApi::newWindow(const QString& workingDirectory, const QStringList& command)
{
    quint32 created = 0;
    failed(m_control.newWindow(workingDirectory, command, created));
    return created;
}

void ControlApi::focus(double pane)
{
    if (const auto id = paneId(pane))
        failed(m_control.focus(*id));
}

void ControlApi::close(double pane)
{
    if (const auto id = paneId(pane))
        failed(m_control.close(*id));
}

void ControlApi::setTitle(double pane, const QString& title)
{
    if (const auto id = paneId(pane))
        failed(m_control.setTitle(*id, title));
}

uint ControlApi::focusNeighbor(double pane, const QString& direction)
{
    const auto id = paneId(pane);
    if (!id)
        return 0;
    quint32 focused = 0;
    failed(m_control.focusNeighbor(*id, direction, focused));
    return focused;
}

void ControlApi::resizePane(double pane, const QString& direction, double cells)
{
    if (const auto id = paneId(pane))
        failed(m_control.resizePane(*id, direction, cells));
}

void ControlApi::sendKeys(double pane, const QStringList& keys)
{
    if (const auto id = paneId(pane)) {
        QString code;
        failWithCode(m_control.sendKeys(*id, keys, &code), code);
    }
}

void ControlApi::scroll(double pane, const QString& unit, double amount)
{
    if (const auto id = paneId(pane))
        failed(m_control.scroll(*id, unit, amount));
}

void ControlApi::setTabTitle(double pane, const QString& title)
{
    if (const auto id = paneId(pane))
        failed(m_control.setTabTitle(*id, title));
}

void ControlApi::setWindowTitle(double pane, const QString& title)
{
    if (const auto id = paneId(pane))
        failed(m_control.setWindowTitle(*id, title));
}

void ControlApi::moveTab(double pane, double index)
{
    const auto id = paneId(pane);
    if (!id)
        return;
    if (!Control::isWhole(index) || index < 0 || index > double(std::numeric_limits<int>::max())) {
        failed(QStringLiteral("a tab index is a whole number of 0 or more"));
        return;
    }
    failed(m_control.moveTab(*id, int(index)));
}

QVariantMap ControlApi::getColors(double pane)
{
    QVariantMap colors;
    if (const auto id = paneId(pane))
        failed(m_control.colors(*id, colors));
    return colors;
}

void ControlApi::setColors(double pane, const QVariantMap& colors, bool reset)
{
    const auto id = paneId(pane);
    if (!id)
        return;
    QString code;
    failWithCode(m_control.setColors(*id, colors, reset, &code), code);
}

void ControlApi::setFontSize(double pane, const QString& size)
{
    setFontSize(pane, size, false);
}

void ControlApi::setFontSize(double pane, const QString& size, bool all)
{
    if (const auto id = paneId(pane))
        failed(m_control.setFontSize(*id, size, all));
}

void ControlApi::setOpacity(double pane, double opacity)
{
    if (const auto id = paneId(pane))
        failed(m_control.setOpacity(*id, opacity));
}

void ControlApi::setUserVar(double pane, const QString& name, const QString& value)
{
    if (const auto id = paneId(pane))
        failed(m_control.setUserVar(*id, name, value));
}

void ControlApi::signalProgram(double pane, const QString& signal)
{
    if (const auto id = paneId(pane))
        failed(m_control.signalProgram(*id, signal));
}

void ControlApi::setWindowState(double pane, const QString& state, double cols, double rows)
{
    if (const auto id = paneId(pane))
        failed(m_control.setWindowState(*id, state, cols, rows));
}

void ControlApi::signal(double pane, double channel, double value)
{
    if (const auto id = paneId(pane))
        failed(m_control.signal(*id, channel, value));
}

void ControlApi::notify(double pane, const QString& title, const QString& body)
{
    if (const auto id = paneId(pane))
        failed(m_control.notify(*id, title, body));
}

void ControlApi::runAction(double pane, const QString& action)
{
    if (const auto id = paneId(pane))
        failed(m_control.runClientAction(*id, action));
}

void ControlApi::renameSession(double pane, const QString& name)
{
    const auto id = paneId(pane);
    if (!id)
        return;
    const PendingReply reply = deferCall(QStringLiteral("renaming a session needs a client connection"));
    if (!reply)
        return;
    const QString refused = m_control.renameSession(*id, name, [reply](const QString& error) {
        if (error.isEmpty())
            reply->finish(QJsonValue());
        else
            reply->fail(error);
    });
    if (!refused.isEmpty())
        reply->fail(refused);
}

Control::PaneMoved ControlApi::movedReply(const PendingReply& reply)
{
    // Control answers on its thread, the router's, as IpcPendingReply wants.
    return [reply, api = QPointer<ControlApi>(this)](const QString& error, const QVariantMap& result) {
        if (!error.isEmpty())
            reply->fail(error);
        else if (!api)
            reply->fail(QStringLiteral("the control socket closed"));
        else
            reply->finish(QJsonObject::fromVariantMap(api->m_control.clientPaneMap(result)));
    };
}

void ControlApi::movePane(double pane, double target, const QString& placement)
{
    const auto id = paneId(pane);
    if (!id)
        return;
    const auto to = paneId(target);
    if (!to)
        return;
    // Taken first: a call that cannot wait moves nothing.
    const PendingReply reply = deferCall(QStringLiteral("moving a pane needs a client connection"));
    if (!reply)
        return;
    m_control.movePane(*id, *to, placement, movedReply(reply));
}

void ControlApi::detachTab(double pane)
{
    const auto id = paneId(pane);
    if (!id)
        return;
    const PendingReply reply = deferCall(QStringLiteral("moving a tab needs a client connection"));
    if (!reply)
        return;
    m_control.detachTab(*id, movedReply(reply));
}

QVariantMap ControlApi::openDirectory(const QString& directory, const QString& layout)
{
    QVariantMap result;
    failed(m_control.openDirectory(directory, layout, result));
    return result;
}

QStringList ControlApi::projects()
{
    return m_control.projectNames();
}

QVariantMap ControlApi::saveProject(double pane, const QString& name, bool overwrite)
{
    QVariantMap result;
    if (const auto id = paneId(pane))
        failed(m_control.saveProject(*id, name, overwrite, result));
    return result;
}

void ControlApi::openProject(const QString& name, bool newInstance, const QString& mode)
{
    // A session waits for the mux daemon off the GUI thread: the call is
    // answered then. Taken first: a call that cannot wait opens nothing.
    const PendingReply reply = deferCall(QStringLiteral("opening a project needs a client connection"));
    if (!reply)
        return;
    m_control.openProject(name, newInstance, mode, [reply](const QString& error, const QVariantMap& result) {
        if (error.isEmpty())
            reply->finish(QJsonObject::fromVariantMap(result));
        else
            reply->fail(error);
    });
}

QVariantList ControlApi::scriptDiagnostics()
{
    return m_control.scriptDiagnostics();
}

QStringList ControlApi::clearGraphStrikes()
{
    QStringList cleared;
    failed(m_control.clearGraphStrikes(cleared));
    return cleared;
}

bool ControlApi::remoteCommandsEnabled()
{
    return m_remote && m_remote->enabled();
}

QVariantMap ControlApi::openRemoteSocket(double pane, double pid, const QString& host, const QString& directory,
                                         double protocol, const QStringList& ssh, const QString& destination,
                                         bool overlay)
{
    const auto id = paneId(pane);
    if (!id)
        return {};
    if (!m_remote) {
        failed(QStringLiteral("this afterglow has no remote sockets"));
        return {};
    }
    if (!Control::isWhole(pid) || !Control::isWhole(protocol) || std::abs(protocol) > 1e9) {
        failed(QStringLiteral("the process ID and the protocol are whole numbers"));
        return {};
    }
    // The pane is the one that the caller and the process it names run in:
    // a process of another terminal that names the pane gets no socket that
    // runs remote commands for it.
    const auto runsIn = [&](qint64 process) {
        return m_paneProcesses ? m_paneProcesses(*id, process, overlay) : m_control.runsIn(*id, process, overlay);
    };
    if (!runsIn(connectionPid()) || !runsIn(qint64(std::clamp(pid, -1.0, 1e12)))) {
        failed(QStringLiteral("only `afterglow ssh` in pane %1 opens a remote socket for it").arg(*id));
        return {};
    }
    RemoteSockets::Opened opened;
    if (failed(m_remote->open(
            {*id, qint64(std::clamp(pid, -1.0, 1e12)), host, directory, int(protocol), ssh, destination, overlay},
            opened)))
        return {};
    QVariantMap result{{QStringLiteral("token"), opened.token}};
    if (!opened.error.isEmpty()) {
        result.insert(QStringLiteral("error"), opened.error);
        return result;
    }
    result.insert(QStringLiteral("socket"), opened.socket);
    result.insert(QStringLiteral("path"), opened.path);
    return result;
}

void ControlApi::remoteSocketForwarded(const QString& token)
{
    if (!m_remote) {
        failed(QStringLiteral("this afterglow has no remote sockets"));
        return;
    }
    failed(m_remote->forwarded(token));
}

void ControlApi::remoteSocketFailed(const QString& token, const QString& reason)
{
    if (!m_remote) {
        failed(QStringLiteral("this afterglow has no remote sockets"));
        return;
    }
    failed(m_remote->failed(token, reason));
}

bool ControlApi::overlayInput(const QString& input, const QString& chunk, bool eof)
{
    const quint64 connection = connectionId();
    if (!connection)
        return !failed(QStringLiteral("an input needs a client connection"));
    return !failed(m_inputs.add(QString::number(connection), input, chunk, eof));
}

void ControlApi::overlay(double pane, const QStringList& argv, const QVariantMap& given)
{
    // Standard input that came in parts: the call takes it, whatever it
    // decides, also for a pane ID that it refuses.
    QVariantMap options = given;
    if (failed(m_inputs.resolve(QString::number(connectionId()), options)))
        return;
    const auto id = paneId(pane);
    if (!id)
        return;
    QString error;
    const auto spec = Control::clientOverlaySpec(argv, options, error);
    if (failed(error))
        return;
    const quint64 connection = connectionId();
    const PendingReply reply = deferCall(QStringLiteral("an overlay needs a client connection"));
    if (!reply)
        return;
    // From here on a failure has a code of its own, which only the pending
    // reply sends.
    const auto target = targetPane(*reply, *id);
    if (!target)
        return;
    QString code;
    error = m_control.clientOverlay(
        overlayOwner(connection), *target, *spec,
        [reply](const QString& error, const QString& code, const QVariantMap& result) {
            if (!error.isEmpty())
                reply->fail(code, error);
            else
                reply->finish(QJsonObject::fromVariantMap(result));
        },
        code);
    if (!error.isEmpty()) {
        reply->fail(code, error);
        return;
    }
    m_overlayClients.insert(connection);
}

void ControlApi::cancelOverlays(const QString& message)
{
    const QSet<quint64> clients = std::exchange(m_overlayClients, {});
    for (const quint64 connection : clients)
        m_control.closeOverlays(overlayOwner(connection), message);
}

void ControlApi::dropInputs()
{
    m_inputs.clear();
}

void ControlApi::connectionClosed(quint64 connection)
{
    m_inputs.drop(QString::number(connection));
    if (m_overlayClients.remove(connection))
        m_control.closeOverlays(overlayOwner(connection), QStringLiteral("The client went away"));
}

ControlSocket::ControlSocket(Control& control, SettingsStore& settings, PhosphorIpc::IpcRouter& router, QObject* parent)
    : QObject(parent)
    , m_control(control)
    , m_settings(settings)
    , m_api(control, settings)
    , m_router(router)
    , m_due(this)
{
    m_clock.start();
    m_due.setObjectName(QStringLiteral("eventIntervalTimer"));
    m_due.setSingleShot(true);
    connect(&m_due, &QTimer::timeout, this, &ControlSocket::sendDue);

    // A client that goes takes its overlays with it: nobody waits for them.
    connect(&router, &PhosphorIpc::IpcRouter::connectionClosed, this, [this](quint64 connection) {
        m_api.connectionClosed(connection);
    });
    connect(&control, &Control::paneCreated, this, [this](quint32 p) {
        sendNow("paneCreated", p, {paneValue(p)});
    });
    connect(&control, &Control::paneMoved, this, [this](quint32 p) {
        sendNow("paneMoved", p, {paneValue(p)});
    });
    connect(&control, &Control::paneClosed, this, [this](quint32 p) {
        sendNow("paneClosed", p, {paneValue(p)});
        // Nothing more comes for the pane.
        forgetPane(p);
    });
    connect(&control, &Control::focusChanged, this, [this](quint32 p) {
        sendNow("focusChanged", p, {paneValue(p)});
    });
    connect(&control, &Control::commandStarted, this, [this](quint32 p, const QString& c) {
        sendNow("commandStarted", p, {paneValue(p), readable(m_settings, c)});
    });
    connect(&control, &Control::commandFinished, this, [this](quint32 p, const QString& c, int code, qint64 ms) {
        sendNow("commandFinished", p, {paneValue(p), readable(m_settings, c), code, ms});
    });
    connect(&control, &Control::titleChanged, this, [this](quint32 p, const QString& title) {
        sendMerged("titleChanged", p, {}, {paneValue(p), title});
    });
    connect(&control, &Control::bell, this, [this](quint32 p) {
        sendMerged("bell", p, {}, {paneValue(p)});
    });
    connect(&control, &Control::statusChanged, this, [this](quint32 p, const QString& state, const QString& text) {
        sendMerged("statusChanged", p, {}, {paneValue(p), state, text});
    });
    connect(&control, &Control::contextChanged, this, [this](quint32 p, const QString& context) {
        sendMerged("contextChanged", p, {}, {paneValue(p), context});
    });
    // At once, as the end of a command: a client waits for the prompt.
    connect(&control, &Control::shellChanged, this, [this](quint32 p, const QString& state) {
        sendNow("shellChanged", p, {paneValue(p), state});
    });
    // Merged as a title: it comes with each burst of output. It carries no
    // text, so it needs no read access.
    connect(&control, &Control::textChanged, this, [this](quint32 p) {
        sendMerged("textChanged", p, {}, {paneValue(p)});
    });
    // The value is gated when it goes out: a value that waits must not
    // leave after read access was taken away.
    connect(&control, &Control::userVarChanged, this, [this](quint32 p, const QString& name, const QString& value) {
        sendMerged("userVarChanged", p, name, {paneValue(p), name, value});
    });
    // The last client of an event went away: what waits for it would go to
    // no one, and would keep the timer running.
    connect(&router, &PhosphorIpc::IpcRouter::subscribersChanged, this,
            [this](const QString& target, const QString& signalName) {
                if (target != QLatin1String(Target) || m_router.hasSubscribers(target, signalName))
                    return;
                for (auto it = m_merged.begin(); it != m_merged.end();) {
                    if (signalName == QLatin1String(it->event)) {
                        it = m_merged.erase(it);
                    } else {
                        ++it;
                    }
                }
                scheduleDue();
            });
    connect(&settings, &SettingsStore::changed, this, &ControlSocket::applySettings);
    applySettings();
}

ControlSocket::~ControlSocket()
{
    m_router.unregisterTarget(QLatin1String(Target), &m_api);
}

void ControlSocket::applySettings()
{
    const bool want = m_settings.settings().control.enabled;
    if (want != m_enabled) {
        if (want) {
            m_enabled = m_router.registerTarget(QLatin1String(Target), &m_api);
            if (!m_enabled)
                qCWarning(lcControl) << "another object holds the control target";
        } else {
            // Ends the subscriptions too: a client must subscribe again
            // after control comes back.
            m_router.unregisterTarget(QLatin1String(Target), &m_api);
            m_enabled = false;
            m_merged.clear();
            m_due.stop();
            // Its waiting overlay calls would still answer, and the overlays
            // hold the keyboard for clients that control no longer serves.
            m_api.cancelOverlays(QStringLiteral("Control.enabled is off"));
            // Control ends those of the clients of sessions itself.
            // No overlay call can take them now: a client sends them again.
            m_api.dropInputs();
        }
    }
    if (m_merged.isEmpty())
        return;
    if (m_settings.settings().control.eventInterval <= 0) {
        // Every later event goes at once: what waits must go before it.
        for (const Merged& m : std::as_const(m_merged)) {
            if (m.waiting)
                send(m.event, m.args);
        }
        m_merged.clear();
        m_due.stop();
        return;
    }
    // A shorter interval can make waiting events due sooner.
    scheduleDue();
}

void ControlSocket::send(const char* event, QJsonArray args)
{
    if (!m_enabled)
        return;
    if (std::strcmp(event, "userVarChanged") == 0)
        args[2] = readable(m_settings, args[2].toString());
    m_router.broadcastEvent(QLatin1String(Target), QLatin1String(event), args);
}

void ControlSocket::sendNow(const char* event, quint32 pane, const QJsonArray& args)
{
    // A client reads the pane's state in order: what waits for the pane goes
    // before an event that is never merged.
    const qint64 now = m_clock.elapsed();
    for (Merged& m : m_merged) {
        if (m.pane != pane || !m.waiting)
            continue;
        m.waiting = false;
        m.sentAt = now;
        send(m.event, m.args);
    }
    send(event, args);
}

void ControlSocket::sendMerged(const char* event, quint32 pane, const QString& name, const QJsonArray& args)
{
    // An event that no client subscribed to needs no entry and no timer. A
    // client that subscribes later gets the next one.
    if (!m_enabled || !m_router.hasSubscribers(QLatin1String(Target), QLatin1String(event)))
        return;
    if (m_settings.settings().control.eventInterval <= 0) {
        // What still waits from before the interval became 0 goes first.
        sendNow(event, pane, args);
        return;
    }
    const QString key = QString::number(pane) + QLatin1Char('/') + QLatin1String(event) + QLatin1Char('/') + name;
    const qint64 now = m_clock.elapsed();
    const auto it = m_merged.find(key);
    if (it == m_merged.end()) {
        m_merged.insert(key, {event, pane, {}, now, false});
        send(event, args);
    } else {
        // An entry is younger than the interval: sendDue removes it when it
        // is due and nothing waits.
        it->args = args;
        it->waiting = true;
    }
    // A new entry is due last, after everything that the timer waits for.
    if (!m_due.isActive())
        scheduleDue();
}

void ControlSocket::sendDue()
{
    const qint64 interval = m_settings.settings().control.eventInterval;
    const qint64 now = m_clock.elapsed();
    for (auto it = m_merged.begin(); it != m_merged.end();) {
        if (now - it->sentAt < interval) {
            ++it;
        } else if (it->waiting) {
            it->waiting = false;
            it->sentAt = now;
            send(it->event, it->args);
            ++it;
        } else {
            it = m_merged.erase(it);
        }
    }
    scheduleDue();
}

void ControlSocket::forgetPane(quint32 pane)
{
    for (auto it = m_merged.begin(); it != m_merged.end();) {
        if (it->pane == pane) {
            it = m_merged.erase(it);
        } else {
            ++it;
        }
    }
    scheduleDue();
}

void ControlSocket::scheduleDue()
{
    if (m_merged.isEmpty()) {
        m_due.stop();
        return;
    }
    const qint64 interval = m_settings.settings().control.eventInterval;
    qint64 next = std::numeric_limits<qint64>::max();
    for (const Merged& m : std::as_const(m_merged))
        next = std::min(next, m.sentAt + interval);
    m_due.start(int(std::clamp<qint64>(next - m_clock.elapsed(), 0, interval)));
}

} // namespace Afterglow
