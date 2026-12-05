// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "Ctl.h"

#include "ControlSocket.h"
#include "CtlRuns.h"
#include "IpcClient.h"
#include "SessionLaunch.h"
#include "../Pane.h"
#include "../PaneLaunch.h"
#include "../config/Keybinds.h"
#include "../config/Settings.h"
#include "../config/Theme.h"
#include "../mux/MuxSessions.h"
#include "MuxProtocol.h"
#include "../scripting/OverlaySpec.h"

#include <AfterglowProto/Random.h>
#include <AfterglowProto/Run.h>
#include <AfterglowProto/Socket.h>
#include <AfterglowProto/Text.h>
#include <AfterglowPty/Pty.h>
#include <AfterglowVt/KeyNames.h>
#include <AfterglowVt/Terminal.h>
#include <AfterglowVt/Unicode.h>
#include <PhosphorIpc/IpcProtocol.h>
#include <PhosphorIpcCli/PhosphorIpcCli.h>

#include <QCoreApplication>
#include <QRegularExpression>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaMethod>
#include <QSaveFile>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

namespace Afterglow {

namespace {

const char* const Usage = R"(Usage: afterglow ctl [--session NAME | --socket PATH] <command> [options]

Drives a running Afterglow (Control.enabled in the config). Commands act on
--pane N, else $AFTERGLOW_PANE_ID (set in every pane), else the focused pane
of the active window or of the window that was active last.

With --session NAME, the commands act on mux session NAME (afterglow mux),
and pane IDs are those of the mux daemon. In a pane of a session, they act
on that session. While no window shows the session, only ls, send-text,
paste, get-text, send-key, run, wait, colors, set-colors, set-user-var,
signal-program, split, new-tab, move-pane, detach-tab, close, focus,
rename-session and watch work. get-text
then reads no --selection or --last-visited-output: the window has them.
For a session, split and new-tab prepare the program with the settings of
the default config file, not the --config or -o of a running Afterglow.

With --socket PATH, the commands go to the Afterglow at PATH, as with
AFTERGLOW_SOCKET=PATH and no AFTERGLOW_PANE_ID: they act on --pane N, else
its focused pane.

The generic commands of the suite's clients (lambentctl, phosphorctl) reach
any target of the socket. They take no --session or --pane:
  call TARGET.FN [--arg NAME=VALUE...] [--timeout SECONDS]
                                        call FN of TARGET and print what it returns
  list                                  list the targets of the socket
  schema TARGET                         print the JSON Schema of TARGET
  subscribe TARGET.SIGNAL               print the events of SIGNAL as JSON lines
                                        until interrupted

  ls [--json]                           list panes
  send-text [--raw] TEXT...             type TEXT (\n, \r, \t, \e, \\ and \xHH for U+00HH unless --raw)
  send-text --stdin                     type standard input (UTF-8 text)
  paste [--raw] TEXT...                 paste TEXT, as a paste in the window: bracketed when the
                                        program asks, the line ends as Enter, no other controls
  paste --stdin                         paste standard input (UTF-8 text, in one request of 1 MiB)
  get-text [--screen|--scrollback|--selection|--last-output|--first-output-on-screen|
            --last-visited-output] [--ansi] [--cursor] [--wrap-markers]
                                        print pane text (needs Control.allowReadText), with
                                        its colors and links as escape sequences (--ansi),
                                        the cursor's place, shape and visibility at the end
                                        (--cursor), and a CR where a row wraps (--wrap-markers)
  screenshot [--tab|--window] FILE      save the pane, its tab or its window as shown, as a
                                        PNG FILE or on standard output with - (needs
                                        Control.allowReadText)
  split [--left|--right|--up|--down] [LAUNCH...] [-- CMD...]
                                        split, run CMD or the shell, and print the new pane
  move-pane TARGET PLACEMENT            move beside pane TARGET (left, right, up or down),
                                        to a new-tab in the window of TARGET (0: its own),
                                        or to a new-window with TARGET 0
  detach-tab                            move the pane's whole tab to a new window
  move-tab INDEX                        move the pane's tab to INDEX in its window (0 is the
                                        first tab)
  new-tab [--cwd DIR] [LAUNCH...] [-- CMD...]
                                        open a tab and print its pane
  new-window [--cwd DIR] [--env NAME=VALUE] [--var NAME=VALUE] [--hold] [-- CMD...]
                                        open a window and print its pane
  focus | close                         focus or close the pane
  focus --direction DIR                 focus the pane to the left, right, up or down of the
                                        pane and print it, or exit with 1 at the edge
  resize --direction DIR [--cells N]    move an edge of the pane N cells (2) left, right, up
                                        or down, as tmux resize-pane does
  send-key KEY...                       type keys by name: ctrl+c, Return, alt+x, F5, page_up
  run [--timeout MS] [--tail N] [--json] COMMAND...
                                        run COMMAND at the empty prompt of the pane's shell
                                        (shell integration), print its output, and exit with
                                        its status: 124 at the timeout, while it goes on, and
                                        125 when it did not run
  wait --until finished|text|quiet|closed [--pattern REGEX] [--quiet-ms MS]
       [--timeout MS] [--tail N] [--json]
                                        wait for the command to end (its status), new text
                                        that matches REGEX, no new text for MS, or the end of
                                        the pane, and print the text that came
  send-text, paste, send-key ... --wait-text REGEX [--timeout MS] [--tail N] [--json]
                                        then wait for new text that matches REGEX, as wait
                                        --until text does, from where the input went
  scroll LINES | --pages N | --prompt N | --top | --bottom
                                        scroll the pane down LINES (up when negative), N pages,
                                        to the Nth prompt below (above when negative), or to an end
  set-title TITLE...                    set the pane's title ("" to clear)
  set-tab-title TITLE...                set the title of the pane's tab ("" to clear)
  set-window-title TITLE...             set the title of the pane's window ("" to clear)
  colors [--json]                       print the pane's colors: foreground, background,
                                        cursor, selection_foreground, selection_background,
                                        color0 to color255
  set-colors [--all] [--reset] [THEME] [NAME=COLOR...]
                                        set colors of the pane (of every pane with --all) as
                                        its program would: those of a theme name or file, then
                                        NAME=COLOR. --reset first gives back the configured ones
  set-font-size [--all] [+|-]N          set the font size of the pane's window in points, or N
                                        points more or fewer; --all: of every window
  set-opacity N                         set the window's background opacity (0 to 1) until
                                        Window.backgroundOpacity changes
  set-user-var NAME=VALUE...            set user variables of the pane, as OSC 1337 SetUserVar
  signal-program SIGNAL                 send SIGNAL (INT, TERM, 9...) to the program in the
                                        foreground of the pane
  rename-session NAME                   give the mux session of the pane the name NAME
  window [--fullscreen|--maximized|--normal] [--size COLSxROWS]
                                        change the pane's window, and size it for one pane of
                                        COLSxROWS cells
  signal CHANNEL VALUE                  set a shader signal (uSignal[CHANNEL], 0-7)
  notify TITLE [BODY...]                desktop notification from the pane
  scripts [--clear-strikes]             show script and package diagnostics as JSON, or
                                        remove the render graph strikes of every script
                                        and print the IDs of the scripts that had one
  open-directory PATH [--layout NAME]   open a directory, optionally with a saved layout
  projects                              list saved projects
  save-project NAME [--overwrite]       save the pane's window layout
  open-project NAME [--new] [--into-session | --no-session]
                                        switch to a project or launch its layout, into a
                                        mux session or a window as the project says
  action NAME                           run a keybind action (split_right, new_tab...)
                                        or start a script command (script:ID.COMMAND)
  overlay [--capture stdout|file|none] [--cwd DIR] [--title TEXT] [-n|--no-stdin]
          [-w|--width N[%]] [-h|--height N[%]] [--position POS] [--border|--no-border]
          [--stdin-text SCOPE [--stdin-ansi]] -- CMD...
                                        run CMD over the pane until it exits, print its
                                        result and exit with its status. Standard input,
                                        unless it is a terminal or -n is given, goes to
                                        CMD (at most 4 MiB). A width or a height
                                        (cells, or N% of the pane) or --border makes a
                                        popup at POS (center, top, bottom, left, right,
                                        top-left, top-right, bottom-left or bottom-right)
  watch [--text-changes]                print events as JSON lines until interrupted, and
                                        textChanged only with --text-changes

LAUNCH options of split and new-tab, as kitten @ launch has them:
  --env NAME=VALUE   set a variable for CMD (NAME alone removes it), again for more
  --var NAME=VALUE   set a user variable of the pane, as OSC 1337 SetUserVar, again for more
  --hold             keep the pane open after CMD exits
  --no-focus         keep the focus where it is
  --stdin-text SCOPE [--stdin-ansi]
                     the pane's text of a get-text scope as the standard input of CMD,
                     which must be given, with its styles with --stdin-ansi (not for
                     the scope selection). It needs Control.allowReadText. overlay takes it too
A pane of a mux session takes only --env.

Put text or a command that starts with -- after a "--": send-text -- --stdin.
Give a FILE or PATH that starts with -- as ./--FILE or ./--PATH, and a THEME
file with = in its name as ./NAME.
)";

// The events that `watch` subscribes to: the signals of ControlApi.
QStringList events()
{
    QStringList names;
    const QMetaObject& api = ControlApi::staticMetaObject;
    for (int i = QObject::staticMetaObject.methodCount(); i < api.methodCount(); ++i) {
        if (api.method(i).methodType() == QMetaMethod::Signal)
            names << QString::fromLatin1(api.method(i).name());
    }
    return names;
}

// Not a setting: a call that answers in a moment, which a client can repeat.
// Its end tells the user that afterglow hangs, not that the call failed. The
// clients of the socket wait as long as one another. The overlay call waits
// for the user instead, with no limit.
constexpr int ReplyTimeoutMs = AfterglowProto::Run::ReplyTimeoutMs;
// A screenshot waits for a frame (at most 2 seconds), then for the encode of
// its PNG, which grows with the window and with the noise of its packs.
constexpr int ScreenshotTimeoutMs = 3 * ReplyTimeoutMs;
// resize without --cells. Not Window.resizeStepCells: ctl reads no settings.
// Its own default, which the usage names, the same as that setting's.
constexpr int DefaultResizeCells = 2;
static_assert(Control::MaxResizeCells == WindowSettings::MaxResizeStepCells);
static_assert(std::size_t(CtlMaxText) == AfterglowPty::Pty::MaxPendingInput);
// The most bytes of a paste's text in its one request, with its escapes.
constexpr qsizetype CtlMaxPaste = IpcClient::MaxLineBytes - CtlRequestRoom;

int fail(const QString& message, int status = 1)
{
    std::fprintf(stderr, "afterglow ctl: %s\n", qPrintable(message));
    return status;
}

/// The note on stderr for a text of @p pane that getText cut: the text on
/// stdout stays the pane's. A window and the daemon cut at the same limit.
void textCut(qint64 pane)
{
    fail(QStringLiteral("the text of pane %1 is cut at its limit of %2 MiB").arg(pane).arg(Pane::MaxText >> 20));
}

/// The refusal of a paste that does not fit in its one request.
QString pasteTooLong()
{
    return QStringLiteral("a paste goes in one request of %1 MiB").arg(IpcClient::MaxLineBytes >> 20);
}

/// The control target of the afterglow that runs this pane, else of the main
/// one on this display, or of the mux daemon for a session (--session, or a
/// session pane). Connects on the first use and reports its own errors.
/// The socket of a command: --socket @p option when it is given, else
/// $AFTERGLOW_SOCKET, else the socket of the display (findSocket). --socket
/// names an Afterglow, not a pane: the lookup takes no AFTERGLOW_PANE_ID and
/// no AFTERGLOW_SESSION with it.
AfterglowProto::SocketLookup lookUpSocket(const QString& option)
{
    if (option.isEmpty())
        return AfterglowProto::findSocket();
    const std::string path = QFile::encodeName(option).toStdString();
    return AfterglowProto::findSocket([&path](const char* name) -> const char* {
        if (std::strcmp(name, "AFTERGLOW_SOCKET") == 0)
            return path.c_str();
        if (std::strcmp(name, "AFTERGLOW_PANE_ID") == 0 || std::strcmp(name, "AFTERGLOW_SESSION") == 0)
            return nullptr;
        return AfterglowProto::systemEnvironment(name);
    });
}

class Client
{
public:
    /// The calls act on mux session @p name (--session).
    void useSession(QString name)
    {
        m_sessionName = std::move(name);
    }
    /// The calls go to the Afterglow at @p path (--socket).
    void useSocket(QString path)
    {
        m_socketPath = std::move(path);
    }
    /// The calls go to the mux daemon, for a session. Connects first.
    bool toDaemon()
    {
        return connected() && m_daemon;
    }
    /// The environment of the selected session, which its new panes start
    /// from, as the daemon's select answer gives it. Null when it gave none.
    const InheritedEnvironment* sessionEnvironment() const
    {
        return m_environment ? &*m_environment : nullptr;
    }

    /// @p timeoutMs: -1 waits as long as the call takes (an overlay waits for the user).
    std::optional<QJsonValue> call(const QString& fn, const QJsonArray& args, int timeoutMs = ReplyTimeoutMs)
    {
        return call(fn, args, nullptr, timeoutMs);
    }

    /// call() that reports no error that @p expected takes.
    std::optional<QJsonValue> call(const QString& fn, const QJsonArray& args,
                                   const std::function<bool(const IpcClient::Error&)>& expected,
                                   int timeoutMs = ReplyTimeoutMs)
    {
        if (!connected())
            return std::nullopt;
        IpcClient::Error error;
        auto result = m_client.call(QLatin1String(ControlSocket::Target), fn, args, timeoutMs, &error);
        if (!result && !(expected && expected(error)))
            report(error, timeoutMs);
        return result;
    }

    bool subscribe(const QString& event)
    {
        if (!connected())
            return false;
        IpcClient::Error error;
        if (m_client.subscribe(QLatin1String(ControlSocket::Target), event, ReplyTimeoutMs, &error))
            return true;
        report(error);
        return false;
    }

    QString eventName(qint64 subscription) const
    {
        return m_client.eventName(subscription);
    }

    /// $AFTERGLOW_PANE_ID when $AFTERGLOW_SOCKET is set, else 0
    /// (AfterglowProto::findSocket). The lookup cannot tell the socket of
    /// the pane's afterglow from that of another one: a user who points
    /// $AFTERGLOW_SOCKET elsewhere clears the pane ID or gives --pane, and
    /// clears $AFTERGLOW_SESSION for a socket that is not a mux daemon's.
    /// Empty after it reported why it cannot connect.
    std::optional<qint64> ownPane()
    {
        if (!connected())
            return std::nullopt;
        return m_pane;
    }

    /// The connection, for afterglow ctl run and wait, which read it in an
    /// event loop with its events (CtlRuns): -1 after it reported why.
    int takeConnection()
    {
        if (!connected())
            return -1;
        IpcClient::Error error;
        const int fd = m_client.release(&error);
        if (fd < 0)
            failed(QStringLiteral("cannot take the connection for the wait: %1").arg(error.message));
        return fd;
    }
    /// Where the panes of the calls are, for messages: the session, or the
    /// Afterglow.
    QString where() const
    {
        if (!m_daemon)
            return QStringLiteral("this Afterglow");
        return m_sessionName.isEmpty() ? QStringLiteral("this session")
                                       : QStringLiteral("session %1").arg(m_sessionName);
    }

    /// The next event, or nothing after it reported why the stream ended.
    std::optional<QJsonObject> readEvent()
    {
        IpcClient::Error error;
        auto frame = m_client.readEvent(&error);
        if (frame)
            return frame;
        // The target also goes when afterglow quits, which then closes the
        // connection: only a socket that still answers had control turned off.
        // The daemon ends the subscriptions of a session itself, and lists no
        // targets: its error says why.
        IpcClient::Error closed;
        if (!m_daemon && error.code == QLatin1String(PhosphorIpc::ErrorCode::NoSuchTarget)
            && !m_client.targets(ReplyTimeoutMs, &closed)) {
            fail(QStringLiteral("Afterglow quit"));
        } else {
            report(error);
        }
        return std::nullopt;
    }

private:
    bool connected()
    {
        // A failure is reported once: a later call fails at once.
        if (m_failed)
            return false;
        if (m_client.connected())
            return true;
        if (!m_sessionName.isEmpty())
            return connectToDaemon();
        // --socket, else the afterglow that runs this pane, else the main one
        // on the display.
        const AfterglowProto::SocketLookup socket = lookUpSocket(m_socketPath);
        if (socket.path.empty())
            return failed(QString::fromStdString(socket.error));
        const QString path = QFile::decodeName(QByteArray::fromStdString(socket.path));
        m_own = socket.own;
        m_pane = socket.pane;
        // A session pane: $AFTERGLOW_SOCKET is the mux daemon's, which acts
        // on the session that holds the pane now. A pane that left its
        // first session keeps the $AFTERGLOW_SESSION of that session: its
        // pane ID names the session that holds it now.
        m_daemon = socket.session;
        IpcClient::Error error;
        if (m_client.connectTo(path, ReplyTimeoutMs, &error)) {
            if (!m_daemon)
                return true;
            if (m_pane <= 0)
                return failed(QStringLiteral("$AFTERGLOW_PANE_ID names no pane of the mux daemon"));
            return select(AfterglowMux::Fn::SelectPane, m_pane);
        }
        // In the words of aglow run. A queue of new connections that stays
        // full: there is an Afterglow, and it does not take the connection.
        if (error.timedOut) {
            report(error);
            m_failed = true;
            return false;
        }
        if (error.noServer)
            return failed(QStringLiteral("%1 (%2)").arg(QString::fromStdString(AfterglowProto::noServerReason(socket)),
                                                        error.message));
        return failed(QStringLiteral("cannot connect to %1: %2")
                          .arg(QString::fromStdString(AfterglowProto::socketOwner(socket)), error.message));
    }

    bool connectToDaemon()
    {
        m_daemon = true;
        const AfterglowProto::MuxSockets sockets = AfterglowProto::muxSockets();
        if (sockets.candidates.empty())
            return failed(QString::fromStdString(sockets.error));
        // As AfterglowMux::connectAny looks: the sockets in their order, past
        // one where nobody listens and past a daemon that ends, which closes
        // the connection unanswered. The first daemon that answers is the
        // one. When none does, the first other failure says why.
        std::optional<IpcClient::Error> refused;
        for (const AfterglowProto::MuxSocket& socket : sockets.candidates) {
            IpcClient::Error error;
            if (!m_client.connectTo(QFile::decodeName(QByteArray::fromStdString(socket.path)), ReplyTimeoutMs,
                                    &error)) {
                if (!error.noServer && !refused)
                    refused = error;
                continue;
            }
            if (const auto selected =
                    m_client.call(QLatin1String(AfterglowMux::Target), QLatin1String(AfterglowMux::Fn::SelectSession),
                                  {AfterglowMux::ProtocolVersion, m_sessionName}, ReplyTimeoutMs, &error)) {
                return selectedSession(*selected);
            }
            if (error.code.isEmpty() && !error.timedOut && !error.tooLong) {
                m_client.disconnect();
                continue;
            }
            reportSelect(error);
            m_failed = true;
            return false;
        }
        if (!refused)
            return failed(QStringLiteral("no mux daemon runs, so there is no session '%1'").arg(m_sessionName));
        if (!refused->timedOut)
            return failed(QStringLiteral("cannot connect to the mux daemon: %1").arg(refused->message));
        report(*refused);
        m_failed = true;
        return false;
    }

    /// Selects the session that the calls act on, with @p fn and @p what.
    bool select(const char* fn, const QJsonValue& what)
    {
        IpcClient::Error error;
        if (const auto selected = m_client.call(QLatin1String(AfterglowMux::Target), QLatin1String(fn),
                                                {AfterglowMux::ProtocolVersion, what}, ReplyTimeoutMs, &error)) {
            return selectedSession(*selected);
        }
        reportSelect(error);
        m_failed = true;
        return false;
    }

    /// Takes the session's environment from the answer @p selected of a
    /// select call: "environment", in the shape of a launch's (pairs of name
    /// and value, AfterglowMux::environmentFrom). One that does not read
    /// fails the command: a pane started over half of it would be wrong.
    bool selectedSession(const QJsonValue& selected)
    {
        const QJsonValue environment = selected.toObject().value(QStringLiteral("environment"));
        if (environment.isUndefined())
            return true;
        std::string why;
        const auto json = AfterglowProto::Json::parse(
            QJsonDocument(QJsonObject{{QStringLiteral("e"), environment}}).toJson(QJsonDocument::Compact).toStdString(),
            &why);
        auto pairs = json ? AfterglowMux::environmentFrom((*json)["e"], &why) : std::nullopt;
        if (!pairs)
            return failed(QStringLiteral("the mux daemon sent a session environment that does not read: %1")
                              .arg(QString::fromStdString(AfterglowProto::printable(why))));
        m_environment = std::move(*pairs);
        return true;
    }

    /// Why a select call failed: a socket without the mux target is not the
    /// daemon's, whatever Control.enabled says.
    void reportSelect(const IpcClient::Error& error) const
    {
        if (error.code != QLatin1String(PhosphorIpc::ErrorCode::NoSuchTarget))
            return report(error);
        fail(m_sessionName.isEmpty()
                 ? QStringLiteral("$AFTERGLOW_SOCKET is not the socket of the mux daemon: clear $AFTERGLOW_SESSION")
                 : QStringLiteral("the mux socket is not the mux daemon's"));
    }

    bool failed(const QString& message)
    {
        fail(message);
        m_failed = true;
        return false;
    }

    /// The afterglow at $AFTERGLOW_SOCKET, for messages: it runs this pane
    /// only when $AFTERGLOW_PANE_ID names one.
    QString owner() const
    {
        if (m_daemon)
            return QStringLiteral("the session");
        return m_pane ? QStringLiteral("the Afterglow that runs this pane")
                      : QStringLiteral("the Afterglow at $AFTERGLOW_SOCKET");
    }

    void report(const IpcClient::Error& error, int timeoutMs = ReplyTimeoutMs) const
    {
        // The program that answers: the mux daemon for a session.
        const QString program = m_daemon ? QStringLiteral("the mux daemon") : QStringLiteral("Afterglow");
        // The socket stays open for launches: the control target is what
        // Control.enabled takes away, also from a running watch.
        if (error.code == QLatin1String(PhosphorIpc::ErrorCode::NoSuchTarget)) {
            fail(QStringLiteral("Control.enabled is off in %1")
                     .arg(m_own || m_daemon ? owner() : QStringLiteral("the running Afterglow")));
        } else if (error.tooLong) {
            fail(QStringLiteral("the request is over what one call carries (%1 MiB)")
                     .arg(IpcClient::MaxLineBytes >> 20));
        } else if (error.timedOut) {
            // A slow afterglow may still do what was asked.
            fail(QStringLiteral("%1 did not answer in %2 seconds").arg(program).arg(timeoutMs / 1000));
        } else if (error.code.isEmpty()) {
            fail(QStringLiteral("lost %1: %2").arg(program, error.message));
        } else {
            fail(error.message);
        }
    }

    IpcClient m_client;
    bool m_own = false; ///< the socket of $AFTERGLOW_SOCKET
    qint64 m_pane = 0;
    QString m_sessionName; ///< --session
    QString m_socketPath; ///< --socket
    bool m_daemon = false; ///< the calls go to the mux daemon
    bool m_failed = false; ///< no connection, or no session to act on: reported
    std::optional<InheritedEnvironment> m_environment; ///< sessionEnvironment()
};

QString unescape(const QString& s)
{
    QString out;
    for (qsizetype i = 0; i < s.size(); ++i) {
        if (s[i] != QLatin1Char('\\') || i + 1 == s.size()) {
            out += s[i];
            continue;
        }
        const QChar c = s[++i];
        if (c == QLatin1Char('n')) {
            out += QLatin1Char('\n');
        } else if (c == QLatin1Char('r')) {
            out += QLatin1Char('\r');
        } else if (c == QLatin1Char('t')) {
            out += QLatin1Char('\t');
        } else if (c == QLatin1Char('e')) {
            out += QChar(0x1b);
        } else if (c == QLatin1Char('x')) {
            // Exactly two hex digits, else the escape stays as typed.
            const auto hex = [&s](qsizetype at) {
                return at < s.size() && QStringView(u"0123456789abcdefABCDEF").contains(s[at]);
            };
            if (hex(i + 1) && hex(i + 2)) {
                out += QChar(s.mid(i + 1, 2).toUShort(nullptr, 16));
                i += 2;
            } else {
                out += QLatin1String("\\x");
            }
        } else {
            out += c;
        }
    }
    return out;
}

int usage(const QString& message)
{
    std::fprintf(stderr, "afterglow ctl: %s\n\n%s", qPrintable(message), Usage);
    return 2;
}

// Titles and directories come from programs: the characters that a
// terminal acts on (controls, bidi controls, line separators) would reach
// this terminal. The filter of aglow run.
QString printable(const QString& text)
{
    return QString::fromStdString(AfterglowProto::printable(text.toStdString()));
}

// Qt's JSON writer escapes only C0 controls. The other characters that
// printable() changes are escaped here, so that they reach the terminal as
// text. They occur only in strings.
QByteArray terminalSafe(const QByteArray& json)
{
    const std::string_view text(json.constData(), std::size_t(json.size()));
    const auto escape = [](QByteArray& out, char32_t unit) {
        out += "\\u" + QByteArray::number(uint(unit), 16).rightJustified(4, '0');
    };
    QByteArray out;
    out.reserve(json.size());
    for (std::size_t i = 0; i < text.size();) {
        const std::size_t at = i;
        char32_t cp = 0;
        // ASCII below DEL is Qt's: escaped in strings, layout outside them.
        if (static_cast<unsigned char>(text[at]) < 0x7f || !AfterglowProto::nextUtf8(text, i, cp)) {
            out += text[at];
            i = at + 1;
            continue;
        }
        const std::string_view character = text.substr(at, i - at);
        if (AfterglowProto::printable(character) == character) {
            out.append(character.data(), qsizetype(character.size()));
        } else if (cp > 0xffff) {
            escape(out, 0xd800 + ((cp - 0x10000) >> 10));
            escape(out, 0xdc00 + ((cp - 0x10000) & 0x3ff));
        } else {
            escape(out, cp);
        }
    }
    return out;
}

void printJson(const QJsonDocument& document, QJsonDocument::JsonFormat format)
{
    // Indented JSON ends with a newline already, compact JSON does not.
    QByteArray out = terminalSafe(document.toJson(format));
    if (!out.endsWith('\n'))
        out += '\n';
    std::fwrite(out.constData(), 1, std::size_t(out.size()), stdout);
}

// @p text cut and padded to @p cells terminal cells: printf pads by bytes,
// and a cut by UTF-16 units can split a character.
QString column(const QString& text, int cells)
{
    QString out;
    int used = 0;
    for (qsizetype i = 0; i < text.size();) {
        char32_t cp = text[i].unicode();
        qsizetype length = 1;
        if (text[i].isHighSurrogate() && i + 1 < text.size() && text[i + 1].isLowSurrogate()) {
            cp = QChar::surrogateToUcs4(text[i], text[i + 1]);
            length = 2;
        }
        const int width = AfterglowVt::Unicode::props(cp).width;
        if (used + width > cells)
            break;
        out += QStringView(text).mid(i, length);
        used += width;
        i += length;
    }
    return out + QString(cells - used, QLatin1Char(' '));
}

// A pane ID as aglow run reads one, or a count of cells: decimal digits
// only, no sign and no space, which QString::toUInt would take.
std::optional<quint32> decimal(const QString& text)
{
    const bool digits = std::all_of(text.cbegin(), text.cend(), [](QChar c) {
        return c.unicode() >= u'0' && c.unicode() <= u'9';
    });
    bool ok = false;
    const uint id = digits && !text.isEmpty() ? text.toUInt(&ok) : 0;
    return ok ? std::optional<quint32>(id) : std::nullopt;
}

bool isUtf8(const QByteArray& bytes)
{
    const std::string_view text(bytes.constData(), std::size_t(bytes.size()));
    char32_t cp = 0;
    for (std::size_t i = 0; i < text.size();) {
        if (!AfterglowProto::nextUtf8(text, i, cp))
            return false;
    }
    return true;
}

/// Standard input as text, or nothing after it said why in @p status. Input
/// over @p limit bytes or not UTF-8 is refused as aglow run refuses its
/// input, with the status of a usage error and the message @p tooLong.
std::optional<QString> readStdin(qsizetype limit, const QString& tooLong, int& status)
{
    // One byte past the limit tells that the input is over it.
    // read() tells an error from the end, which QFile does not.
    QByteArray bytes;
    char buffer[64 * 1024];
    while (bytes.size() <= limit) {
        const ssize_t got = ::read(STDIN_FILENO, buffer, sizeof buffer);
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            // A descriptor that another program left non-blocking: the input
            // has not come yet, which is no error.
            pollfd in{STDIN_FILENO, POLLIN, 0};
            if (::poll(&in, 1, -1) >= 0 || errno == EINTR)
                continue;
        }
        if (got < 0) {
            status = fail(
                QStringLiteral("cannot read standard input: %1").arg(QString::fromLocal8Bit(std::strerror(errno))));
            return std::nullopt;
        }
        if (got == 0)
            break;
        bytes.append(buffer, qsizetype(got));
    }
    if (bytes.size() > limit) {
        status = fail(tooLong, AfterglowProto::Run::UsageError);
        return std::nullopt;
    }
    // Decoding would put U+FFFD in place of the bytes.
    if (!isUtf8(bytes)) {
        status = fail(QStringLiteral("standard input is not UTF-8 text"), AfterglowProto::Run::UsageError);
        return std::nullopt;
    }
    return QString::fromUtf8(bytes);
}

// The running afterglow resolves directories itself: send it absolute ones.
// None when the path is relative and the current directory was removed:
// it has no path then, and the directory would become /.
std::optional<QString> absolute(const QString& path)
{
    // Not QDir::isAbsolutePath: it takes ":dir" for a Qt resource.
    if (path.isEmpty() || path.startsWith(QLatin1Char('~')) || path.startsWith(QLatin1Char('/')))
        return path;
    const QString here = QDir::currentPath();
    if (here.isEmpty())
        return std::nullopt;
    return QDir::cleanPath(here + QLatin1Char('/') + path);
}

/// NAME=VALUE of a user variable, with a name as OSC 1337 SetUserVar takes
/// one, or nothing.
std::optional<std::pair<QString, QString>> userVar(const QString& word)
{
    const qsizetype eq = word.indexOf(QLatin1Char('='));
    if (eq <= 0 || !Control::userVarName(word.left(eq)).isEmpty())
        return std::nullopt;
    return std::pair{word.left(eq), word.mid(eq + 1)};
}

/// Why @p scope is not a scope of get-text for --stdin-text.
std::optional<QString> stdinScopeError(const QString& scope)
{
    if (Control::scopeFromName(scope))
        return std::nullopt;
    return QStringLiteral("--stdin-text takes %1, not %2").arg(Control::TextScopeNames, scope);
}

const QString NoCurrentDirectory = QStringLiteral("the current directory was removed, so give an absolute directory");

/// The generic commands of the suite's clients, which PhosphorIpcCli runs
/// (runGenericCommand). The completions offer them apart from Commands: they
/// take no --session.
const QStringList GenericCommands = {
    QStringLiteral("call"),
    QStringLiteral("list"),
    QStringLiteral("schema"),
    QStringLiteral("subscribe"),
};

const QStringList Commands = {
    QStringLiteral("ls"),
    QStringLiteral("run"),
    QStringLiteral("wait"),
    QStringLiteral("send-text"),
    QStringLiteral("paste"),
    QStringLiteral("get-text"),
    QStringLiteral("split"),
    QStringLiteral("move-pane"),
    QStringLiteral("detach-tab"),
    QStringLiteral("move-tab"),
    QStringLiteral("new-tab"),
    QStringLiteral("new-window"),
    QStringLiteral("focus"),
    QStringLiteral("close"),
    QStringLiteral("set-title"),
    QStringLiteral("signal"),
    QStringLiteral("notify"),
    QStringLiteral("scripts"),
    QStringLiteral("open-directory"),
    QStringLiteral("projects"),
    QStringLiteral("save-project"),
    QStringLiteral("open-project"),
    QStringLiteral("action"),
    QStringLiteral("watch"),
    QStringLiteral("overlay"),
    QStringLiteral("screenshot"),
    QStringLiteral("resize"),
    QStringLiteral("send-key"),
    QStringLiteral("scroll"),
    QStringLiteral("set-tab-title"),
    QStringLiteral("set-window-title"),
    QStringLiteral("colors"),
    QStringLiteral("set-colors"),
    QStringLiteral("set-font-size"),
    QStringLiteral("set-opacity"),
    QStringLiteral("set-user-var"),
    QStringLiteral("signal-program"),
    QStringLiteral("rename-session"),
    QStringLiteral("window"),
};

// The standard input of `overlay`, as much as an overlay takes. It goes in
// parts before the call (overlayInput), each a string of at most half of a
// request line (IpcClient::MaxLineBytes) once written as JSON.
constexpr qsizetype CtlOverlayInput = OverlaySpec::MaxInput;
// The part that aglow run sends: half of a request line.
static_assert(AfterglowProto::Run::InputPartBytes * 2 <= std::size_t(IpcClient::MaxLineBytes));

/// Opens /dev/null on a closed stdin, stdout or stderr, before Qt opens its
/// first descriptor: else its event descriptor takes number 0, and a read of
/// standard input waits on it for ever.
void keepStandardDescriptors()
{
    for (int fd = 0; fd <= 2; ++fd) {
        if (::fcntl(fd, F_GETFD) != -1 || errno != EBADF)
            continue;
        // The lowest free number, which is this one: the ones below are open.
        const int opened = ::open("/dev/null", O_RDWR | O_CLOEXEC);
        if (opened > 2)
            ::close(opened);
    }
}

} // namespace

/// call, list, schema and subscribe: the generic commands of the suite's
/// clients, from phosphor-ipc's PhosphorIpcCli, on the socket that the other
/// commands use.
int runGenericCommand(const QString& command, const QStringList& args, const std::optional<QString>& sessionName,
                      const QString& socketOption)
{
    // The mux daemon answers only the calls of its own clients: list and
    // schema it does not take, and a call must name a pane first.
    if (sessionName)
        return usage(QStringLiteral("%1 takes no --session").arg(command));
    if (args.contains(QStringLiteral("--pane")))
        return usage(QStringLiteral("%1 takes no --pane").arg(command));
    const AfterglowProto::SocketLookup socket = lookUpSocket(socketOption);
    if (socket.session && !args.contains(QStringLiteral("--socket")) && !args.contains(QStringLiteral("-s"))) {
        return fail(QStringLiteral("in a pane of a mux session, $AFTERGLOW_SOCKET is the mux daemon's, which takes "
                                   "no %1: give --socket PATH")
                        .arg(command));
    }
    if (socket.path.empty() && !args.contains(QStringLiteral("--socket")) && !args.contains(QStringLiteral("-s")))
        return fail(QString::fromStdString(socket.error));
    return PhosphorIpcCli::runCommand(QStringLiteral("afterglow ctl"), command, args,
                                      QFile::decodeName(QByteArray::fromStdString(socket.path)));
}

int runCtl(int argc, char** argv)
{
    keepStandardDescriptors();
    QCoreApplication app(argc, argv);
    QStringList args = app.arguments().mid(1);
    if (args.isEmpty() || args[0] == QLatin1String("-h") || args[0] == QLatin1String("--help")) {
        std::fputs(Usage, args.isEmpty() ? stderr : stdout);
        return args.isEmpty() ? 2 : 0;
    }
    // The session or the socket comes before the command: it says where the
    // command goes.
    std::optional<QString> sessionName;
    QString socketOption;
    if (args[0] == QLatin1String("--socket")) {
        if (args.size() < 2 || args[1].isEmpty())
            return usage(QStringLiteral("--socket needs the path of a socket"));
        // As for $AFTERGLOW_SOCKET: a relative path would follow the working
        // directory.
        if (!args[1].startsWith(QLatin1Char('/')))
            return usage(QStringLiteral("--socket needs an absolute path: %1").arg(args[1]));
        socketOption = args[1];
        args.remove(0, 2);
        if (args.isEmpty())
            return usage(QStringLiteral("no command after --socket %1").arg(socketOption));
        if (args[0] == QLatin1String("--session"))
            return usage(QStringLiteral("--session and --socket are both given"));
    }
    if (args[0] == QLatin1String("--session")) {
        // No name starts with -: the word is an option, as in --session --pane 3.
        if (args.size() < 2 || args[1].startsWith(QLatin1Char('-')))
            return usage(QStringLiteral("--session needs the name of a session"));
        sessionName = args[1];
        args.remove(0, 2);
        if (!AfterglowMux::validSessionName(sessionName->toStdString())) {
            return usage(QStringLiteral("--session takes the name of a session: %1")
                             .arg(QLatin1String(AfterglowMux::SessionNameRule)));
        }
        if (args.isEmpty())
            return usage(QStringLiteral("no command after --session %1").arg(*sessionName));
        if (args[0] == QLatin1String("--session"))
            return usage(QStringLiteral("--session is given more than once"));
        if (args[0] == QLatin1String("--socket"))
            return usage(QStringLiteral("--session and --socket are both given"));
    }
    if (args[0] == QLatin1String("--socket"))
        return usage(QStringLiteral("--socket is given more than once"));
    const QString command = args.takeFirst();
    if (GenericCommands.contains(command))
        return runGenericCommand(command, args, sessionName, socketOption);
    if (!Commands.contains(command))
        return usage(QStringLiteral("unknown command %1").arg(command));

    // Options before "--". What follows is a command to run, or more text.
    // The text joins the words only after the options are taken, so that
    // words after "--" are never read as options.
    QStringList trailing;
    if (const qsizetype dash = args.indexOf(QStringLiteral("--")); dash >= 0) {
        trailing = args.mid(dash + 1);
        args = args.mid(0, dash);
    }
    // Only these read words after "--": elsewhere they would be dropped unseen.
    static const QStringList TakesTrailing = {
        QStringLiteral("new-window"), QStringLiteral("split"),           QStringLiteral("new-tab"),
        QStringLiteral("send-text"),  QStringLiteral("paste"),           QStringLiteral("set-title"),
        QStringLiteral("notify"),     QStringLiteral("overlay"),         QStringLiteral("set-tab-title"),
        QStringLiteral("run"),        QStringLiteral("set-window-title")};
    if (!trailing.isEmpty() && !TakesTrailing.contains(command)) {
        return usage(QStringLiteral("unexpected argument %1").arg(trailing.first()));
    }
    // The options of the command that take a value: a word is an option only
    // where no such option before it takes it as its value, whatever the
    // order in which they are taken. A title or a directory can be spelled
    // like an option, as the shell completions read it.
    QStringList valueOptions{QStringLiteral("--pane")};
    if (command == QLatin1String("overlay")) {
        valueOptions += {QStringLiteral("--capture"), QStringLiteral("--cwd"),      QStringLiteral("--title"),
                         QStringLiteral("-w"),        QStringLiteral("--width"),    QStringLiteral("-h"),
                         QStringLiteral("--height"),  QStringLiteral("--position"), QStringLiteral("--stdin-text")};
    } else if (command == QLatin1String("new-window") || command == QLatin1String("new-tab")
               || command == QLatin1String("split")) {
        valueOptions += {QStringLiteral("--env"), QStringLiteral("--var")};
        if (command != QLatin1String("split"))
            valueOptions += QStringLiteral("--cwd");
        if (command != QLatin1String("new-window"))
            valueOptions += QStringLiteral("--stdin-text");
    } else if (command == QLatin1String("open-directory")) {
        valueOptions += QStringLiteral("--layout");
    } else if (command == QLatin1String("focus")) {
        valueOptions += QStringLiteral("--direction");
    } else if (command == QLatin1String("resize")) {
        valueOptions += {QStringLiteral("--direction"), QStringLiteral("--cells")};
    } else if (command == QLatin1String("scroll")) {
        valueOptions += {QStringLiteral("--pages"), QStringLiteral("--prompt")};
    } else if (command == QLatin1String("window")) {
        valueOptions += QStringLiteral("--size");
    } else if (command == QLatin1String("run")) {
        valueOptions += {QStringLiteral("--timeout"), QStringLiteral("--tail")};
    } else if (command == QLatin1String("wait")) {
        valueOptions += {QStringLiteral("--until"), QStringLiteral("--pattern"), QStringLiteral("--quiet-ms"),
                         QStringLiteral("--timeout"), QStringLiteral("--tail")};
    }
    if (command == QLatin1String("send-text") || command == QLatin1String("paste")
        || command == QLatin1String("send-key")) {
        valueOptions += {QStringLiteral("--wait-text"), QStringLiteral("--timeout"), QStringLiteral("--tail")};
    }
    auto indexOfOption = [&args, &valueOptions](const QString& flag) -> qsizetype {
        for (qsizetype i = 0; i < args.size(); ++i) {
            if (args[i] == flag)
                return i;
            if (valueOptions.contains(args[i]))
                ++i;
        }
        return -1;
    };
    // A flag given twice is a usage error too, as an option with a value is.
    std::optional<QString> repeatedFlag;
    auto takeFlag = [&args, &indexOfOption, &repeatedFlag](const QString& flag) {
        int found = 0;
        for (qsizetype i = indexOfOption(flag); i >= 0; i = indexOfOption(flag)) {
            args.removeAt(i);
            ++found;
        }
        if (found > 1 && !repeatedFlag)
            repeatedFlag = flag;
        return found > 0;
    };
    // An option that needs a value and came last: a usage error of its own,
    // not an unknown option. So is one given twice, which shows as a word
    // left once every option took its value (extra).
    std::optional<QString> missingValue;
    QStringList takenValues;
    auto takeValue = [&args, &missingValue, &takenValues,
                      &indexOfOption](const QString& flag) -> std::optional<QString> {
        const qsizetype i = indexOfOption(flag);
        if (i < 0)
            return std::nullopt;
        takenValues.append(flag);
        if (i + 1 >= args.size()) {
            missingValue = flag;
            args.removeAt(i);
            return std::nullopt;
        }
        const QString v = args[i + 1];
        args.remove(i, 2);
        return v;
    };

    // An option that can come more than once: each value, in order.
    auto takeValues = [&takeValue, &indexOfOption, &missingValue](const QString& flag) {
        QStringList values;
        while (!missingValue && indexOfOption(flag) >= 0) {
            if (const auto value = takeValue(flag))
                values << *value;
        }
        return values;
    };
    // At most one of @p flags: the one given, without its --, else
    // @p fallback. Nothing when more than one is given.
    auto takeOneOf = [&takeFlag](std::initializer_list<const char*> flags,
                                 const QString& fallback) -> std::optional<QString> {
        std::optional<QString> chosen;
        bool many = false;
        for (const char* flag : flags) {
            if (!takeFlag(QLatin1String(flag)))
                continue;
            many = many || chosen.has_value();
            chosen = QLatin1String(flag + 2);
        }
        if (many)
            return std::nullopt;
        return chosen.value_or(fallback);
    };
    // The options of a launch as kitten @ launch has them: --env NAME=VALUE
    // (NAME alone removes it), --var NAME=VALUE (a user variable), --hold,
    // --no-focus, and --stdin-text SCOPE [--stdin-ansi], the pane's text as
    // the program's standard input. The window takes them in the options of
    // its call. A session's daemon starts the program: only --env reaches it.
    struct LaunchFlags
    {
        QJsonObject options;
        QVariantMap environment;
        QString windowOnly; ///< a flag that a pane of a session cannot take
    };
    auto takeLaunch = [&](bool reads, bool focuses, LaunchFlags& out) -> std::optional<QString> {
        QJsonObject env, vars;
        for (const QString& entry : takeValues(QStringLiteral("--env"))) {
            const qsizetype eq = entry.indexOf(QLatin1Char('='));
            const QString name = eq < 0 ? entry : entry.left(eq);
            if (name.isEmpty() || name.contains(QChar::Null))
                return QStringLiteral("--env takes NAME=VALUE, or NAME to remove it");
            // false removes the variable, as the env of a script's launch.
            env.insert(name, eq < 0 ? QJsonValue(false) : QJsonValue(entry.mid(eq + 1)));
            out.environment.insert(name, eq < 0 ? QVariant(false) : QVariant(entry.mid(eq + 1)));
        }
        for (const QString& entry : takeValues(QStringLiteral("--var"))) {
            const auto var = userVar(entry);
            if (!var)
                return QStringLiteral("--var takes NAME=VALUE, with a name of 1 to %1 bytes")
                    .arg(Control::MaxUserVarName);
            vars.insert(var->first, var->second);
        }
        if (!env.isEmpty())
            out.options.insert(QStringLiteral("env"), env);
        if (!vars.isEmpty()) {
            out.options.insert(QStringLiteral("vars"), vars);
            out.windowOnly = QStringLiteral("--var");
        }
        if (takeFlag(QStringLiteral("--hold"))) {
            out.options.insert(QStringLiteral("hold"), true);
            out.windowOnly = QStringLiteral("--hold");
        }
        if (focuses && takeFlag(QStringLiteral("--no-focus"))) {
            out.options.insert(QStringLiteral("focus"), false);
            out.windowOnly = QStringLiteral("--no-focus");
        }
        if (reads) {
            if (const auto scope = takeValue(QStringLiteral("--stdin-text"))) {
                if (const auto error = stdinScopeError(*scope))
                    return error;
                // A shell reads its standard input as commands: each line
                // of the pane's text would run.
                if (trailing.isEmpty())
                    return QStringLiteral("--stdin-text needs a command after --: the shell would run the text");
                out.options.insert(QStringLiteral("stdin_text"), *scope);
                out.windowOnly = QStringLiteral("--stdin-text");
            }
            if (takeFlag(QStringLiteral("--stdin-ansi"))) {
                if (!out.options.contains(QStringLiteral("stdin_text")))
                    return QStringLiteral("--stdin-ansi needs --stdin-text");
                out.options.insert(QStringLiteral("stdin_ansi"), true);
            }
        }
        return std::nullopt;
    };

    Client client;
    // Options left after a command took its own are typing errors. With
    // @p shortOptions the command has options such as -n: a word like -W is
    // one too, and not an argument.
    auto extra = [&args, &missingValue, &takenValues,
                  &repeatedFlag](qsizetype positional, bool shortOptions = false) -> std::optional<QString> {
        if (missingValue)
            return QStringLiteral("%1 needs a value").arg(*missingValue);
        if (repeatedFlag)
            return QStringLiteral("%1 is given more than once").arg(*repeatedFlag);
        for (const QString& arg : std::as_const(args)) {
            if (takenValues.contains(arg))
                return QStringLiteral("%1 is given more than once").arg(arg);
        }
        for (const QString& arg : std::as_const(args)) {
            const bool shortOption = shortOptions && arg.size() > 1 && arg[0] == QLatin1Char('-') && arg[1].isLetter();
            if (arg.startsWith(QLatin1String("--")) || shortOption)
                return QStringLiteral("unknown option %1").arg(arg);
        }
        if (positional >= 0 && args.size() > positional)
            return QStringLiteral("unexpected argument %1").arg(args.value(positional));
        return std::nullopt;
    };

    const std::optional<QString> paneArg = takeValue(QStringLiteral("--pane"));
    if (missingValue)
        return usage(QStringLiteral("--pane needs a pane ID"));
    if (sessionName)
        client.useSession(*sessionName);
    if (!socketOption.isEmpty())
        client.useSocket(socketOption);
    // These act on no pane: a --pane given to them is a mistake.
    static const QStringList Paneless = {QStringLiteral("ls"),        QStringLiteral("watch"),
                                         QStringLiteral("scripts"),   QStringLiteral("open-directory"),
                                         QStringLiteral("projects"),  QStringLiteral("open-project"),
                                         QStringLiteral("new-window")};
    if (paneArg && Paneless.contains(command))
        return usage(QStringLiteral("%1 takes no --pane").arg(command));
    // A pane ID as `aglow run --pane` takes it: 0 names no pane.
    const std::optional<quint32> paneId = paneArg ? decimal(*paneArg) : std::nullopt;
    if (paneArg && (!paneId || *paneId == 0))
        return usage(QStringLiteral("--pane takes a pane ID from 1"));
    // @p focused: for none, ask afterglow for its focused pane. Else 0 goes,
    // which a script command takes for the focused pane or none.
    auto targetPane = [&](bool focused) -> std::optional<qint64> {
        if (paneId)
            return *paneId;
        // The lookup's: $AFTERGLOW_PANE_ID whenever $AFTERGLOW_SOCKET is
        // set, whichever afterglow listens there, else 0.
        const auto own = client.ownPane();
        if (!own)
            return std::nullopt;
        if (*own || !focused)
            return *own;
        const auto result = client.call(QStringLiteral("focusedPane"), {});
        if (!result)
            return std::nullopt;
        return result->toInteger();
    };
    auto run = [&client](const QString& fn, const QJsonArray& callArgs) {
        return client.call(fn, callArgs) ? 0 : 1;
    };
    // The last argument of a split or a new tab in @p directory: for a
    // session, the launch that its daemon starts, which this command
    // prepares, else the options of the window. An error for a flag that a
    // session's pane does not take.
    auto launchArgument = [&](QJsonArray& callArgs, const QString& directory,
                              const LaunchFlags& launch) -> std::optional<QString> {
        if (client.toDaemon()) {
            if (!launch.windowOnly.isEmpty())
                return QStringLiteral("%1 is not for a pane of a mux session").arg(launch.windowOnly);
            const SettingsStore store;
            callArgs.append(
                sessionLaunch(store.settings(), directory, trailing, client.sessionEnvironment(), launch.environment));
        } else if (!launch.options.isEmpty()) {
            callArgs.append(launch.options);
        }
        return std::nullopt;
    };
    auto printPane = [&client](const QString& fn, const QJsonArray& callArgs) {
        const auto result = client.call(fn, callArgs);
        if (!result)
            return 1;
        std::printf("%lld\n", result->toInteger());
        return 0;
    };
    auto printObject = [&client](const QString& fn, const QJsonArray& callArgs, int timeoutMs = ReplyTimeoutMs) {
        const auto result = client.call(fn, callArgs, timeoutMs);
        if (!result)
            return 1;
        printJson(QJsonDocument(result->toObject()), QJsonDocument::Compact);
        return 0;
    };

    if (command == QLatin1String("ls")) {
        const bool json = takeFlag(QStringLiteral("--json"));
        if (const auto error = extra(0))
            return usage(*error);
        const auto result = client.call(QStringLiteral("listPanes"), {});
        if (!result)
            return 1;
        const QJsonArray panes = result->toArray();
        if (json) {
            printJson(QJsonDocument(panes), QJsonDocument::Indented);
            return 0;
        }
        // TAB is the tab's position from 0, as in --json.
        std::printf("%-5s %-4s %-4s %-12s %-30s %s\n", "PANE", "WIN", "TAB", "SHELL", "TITLE", "DIRECTORY");
        for (const QJsonValue& value : panes) {
            const QJsonObject p = value.toObject();
            const QString id = QString::number(p.value(QLatin1String("id")).toInteger())
                + (p.value(QLatin1String("focused")).toBool() ? QStringLiteral("*") : QString());
            std::printf("%-5s %-4lld %-4lld %-12s %s %s\n", qPrintable(id),
                        p.value(QLatin1String("window")).toInteger(), p.value(QLatin1String("tab")).toInteger(),
                        qPrintable(printable(p.value(QLatin1String("shell")).toString())),
                        qPrintable(column(printable(p.value(QLatin1String("title")).toString()), 30)),
                        qPrintable(printable(p.value(QLatin1String("cwd")).toString())));
        }
        return 0;
    }
    if (command == QLatin1String("watch")) {
        // textChanged comes with each burst of output, also with the lines
        // that a watch prints into a pane that it watches, which would then
        // feed itself: only when asked for.
        const bool textChanges = takeFlag(QStringLiteral("--text-changes"));
        if (const auto error = extra(0))
            return usage(*error);
        for (const QString& event : events()) {
            if (event == QLatin1String("textChanged") && !textChanges)
                continue;
            if (!client.subscribe(event))
                return 1;
        }
        while (const auto frame = client.readEvent()) {
            // An event for this connection alone (another target's output)
            // has no subscription, and no name here.
            if (!frame->contains(QLatin1String(PhosphorIpc::Field::SubscriptionId)))
                continue;
            const QJsonObject line{
                {QStringLiteral("event"),
                 client.eventName(frame->value(QLatin1String(PhosphorIpc::Field::SubscriptionId)).toInteger())},
                {QStringLiteral("args"), frame->value(QLatin1String(PhosphorIpc::Field::Args))}};
            printJson(QJsonDocument(line), QJsonDocument::Compact);
            std::fflush(stdout);
        }
        return 1;
    }
    if (command == QLatin1String("scripts")) {
        const bool clearStrikes = takeFlag(QStringLiteral("--clear-strikes"));
        if (const auto error = extra(0))
            return usage(*error);
        const auto result =
            client.call(clearStrikes ? QStringLiteral("clearGraphStrikes") : QStringLiteral("scriptDiagnostics"), {});
        if (!result)
            return 1;
        printJson(QJsonDocument(result->toArray()), QJsonDocument::Compact);
        return 0;
    }
    if (command == QLatin1String("open-directory")) {
        const auto layout = takeValue(QStringLiteral("--layout")).value_or(QString());
        if (const auto error = extra(1))
            return usage(*error);
        if (args.size() != 1)
            return usage(QStringLiteral("open-directory takes PATH [--layout NAME]"));
        const auto path = absolute(args.first());
        if (!path)
            return fail(NoCurrentDirectory);
        return printObject(QStringLiteral("openDirectory"), {*path, layout});
    }
    if (command == QLatin1String("projects")) {
        if (const auto error = extra(0))
            return usage(*error);
        const auto result = client.call(QStringLiteral("projects"), {});
        if (!result)
            return 1;
        for (const QJsonValue& name : result->toArray()) {
            std::printf("%s\n", qPrintable(name.toString()));
        }
        return 0;
    }
    if (command == QLatin1String("open-project")) {
        const bool fresh = takeFlag(QStringLiteral("--new"));
        const bool session = takeFlag(QStringLiteral("--into-session"));
        const bool window = takeFlag(QStringLiteral("--no-session"));
        if (session && window)
            return usage(QStringLiteral("open-project takes --into-session or --no-session, not both"));
        if (const auto error = extra(1))
            return usage(*error);
        if (args.size() != 1)
            return usage(QStringLiteral("open-project takes NAME [--new] [--into-session | --no-session]"));
        const QString mode = session ? QStringLiteral("session") : window ? QStringLiteral("window") : QString();
        // A session can wait for the daemon to start, and for another open
        // of the project.
        return printObject(QStringLiteral("openProject"), {args.first(), fresh, mode}, 3 * ReplyTimeoutMs);
    }
    if (command == QLatin1String("new-window")) {
        const QString cwd = takeValue(QStringLiteral("--cwd")).value_or(QString());
        LaunchFlags launch;
        if (const auto error = takeLaunch(false, false, launch))
            return usage(*error);
        if (const auto error = extra(0))
            return usage(*error);
        const auto dir = absolute(cwd);
        if (!dir)
            return fail(NoCurrentDirectory);
        QJsonArray callArgs{*dir, QJsonArray::fromStringList(trailing)};
        if (!launch.options.isEmpty())
            callArgs.append(launch.options);
        return printPane(QStringLiteral("newWindow"), callArgs);
    }

    // In parts, each whole: a surrogate pair never splits. Text over
    // CtlMaxText was refused before.
    auto sendText = [&run](qint64 pane, const QString& text) {
        qsizetype at = 0;
        do {
            qsizetype size = std::min(CtlTextPart, text.size() - at);
            if (at + size < text.size() && text[at + size - 1].isHighSurrogate())
                --size;
            if (run(QStringLiteral("sendText"), {pane, text.mid(at, size)}) != 0)
                return 1;
            at += size;
        } while (at < text.size());
        return 0;
    };

    // The limits of a run or a wait, by the names of the arguments of
    // PaneRuns: --timeout in milliseconds, --tail in lines. Each branch
    // takes the two options itself, as the shell completions read them.
    auto waitLimits = [](const std::optional<QString>& ms, const std::optional<QString>& lines,
                         QJsonObject& into) -> std::optional<QString> {
        if (ms) {
            bool ok = false;
            const int value = ms->toInt(&ok);
            if (!ok || value < 1)
                return QStringLiteral("--timeout takes milliseconds, from 1");
            into.insert(QStringLiteral("timeout_ms"), value);
        }
        if (lines) {
            bool ok = false;
            const int value = lines->toInt(&ok);
            if (!ok || value < 1)
                return QStringLiteral("--tail takes a number of lines, from 1");
            into.insert(QStringLiteral("tail_lines"), value);
        }
        return std::nullopt;
    };
    auto badPattern = [](const QString& option, const QString& pattern) -> std::optional<QString> {
        const QRegularExpression expression(pattern);
        if (expression.isValid())
            return std::nullopt;
        return QStringLiteral("%1 is not a valid regular expression: %2 at offset %3")
            .arg(option, expression.errorString())
            .arg(expression.patternErrorOffset());
    };
    // A run, a wait or a send with a wait, over the connection of the
    // client, which goes to the event loop of PaneRuns.
    auto paneCommand = [&client](CtlRun paneRun, qint64 pane) {
        // A window has only a replica of the terminal of a session pane, and
        // cannot check its prompt and write in one step: the daemon of a
        // session of this computer runs it, on its own ID of the pane. A
        // session of another host stays with the window, which says why it
        // cannot.
        Client daemon;
        Client* to = &client;
        if (!client.toDaemon()) {
            const auto panes = client.call(QStringLiteral("listPanes"), {});
            if (!panes)
                return CtlRunFailed;
            for (const QJsonValue& value : panes->toArray()) {
                const QJsonObject shown = value.toObject();
                const QString session = shown.value(QLatin1String("session")).toString();
                if (shown.value(QLatin1String("id")).toInteger() != pane || session.isEmpty()
                    || !shown.value(QLatin1String("session_host")).toString().isEmpty())
                    continue;
                daemon.useSession(session);
                to = &daemon;
                pane = shown.value(QLatin1String("session_pane")).toInteger();
                break;
            }
        }
        const int fd = to->takeConnection();
        if (fd < 0)
            return CtlRunFailed;
        // After the connection, which tells a daemon from a window.
        paneRun.where = to->where();
        paneRun.arguments.insert(QStringLiteral("pane"), pane);
        if (!paneRun.waitArguments.isEmpty())
            paneRun.waitArguments.insert(QStringLiteral("pane"), pane);
        const SettingsStore store;
        return runPaneCommand(fd, paneRun, store.settings());
    };
    // send-text, paste and send-key with --wait-text: the input, then a wait
    // until text from where it went. --timeout, --tail and --json go with it.
    std::optional<CtlRun> sendWait;
    if (command == QLatin1String("send-text") || command == QLatin1String("paste")
        || command == QLatin1String("send-key")) {
        const std::optional<QString> pattern = takeValue(QStringLiteral("--wait-text"));
        const bool json = takeFlag(QStringLiteral("--json"));
        QJsonObject wait{{QStringLiteral("until"), QStringLiteral("text")}};
        if (const auto error =
                waitLimits(takeValue(QStringLiteral("--timeout")), takeValue(QStringLiteral("--tail")), wait))
            return usage(*error);
        if (pattern) {
            if (const auto error = badPattern(QStringLiteral("--wait-text"), *pattern))
                return usage(*error);
            wait.insert(QStringLiteral("pattern"), *pattern);
            sendWait = CtlRun{CtlRun::Kind::SendWait, {}, wait, json, {}};
        } else if (json || wait.size() > 1) {
            return usage(QStringLiteral("--timeout, --tail and --json go with --wait-text"));
        }
    }

    // The commands on a pane check their arguments before the pane is
    // looked up, and send-text, paste and overlay read their standard
    // input then: a usage error
    // or refused input never waits for a connection, nor fails as one. Each
    // leaves what it does with the pane in act.
    std::function<int(qint64 pane)> act;
    // act takes no pane, and none is looked up.
    bool paneless = false;
    const bool scriptAction = command == QLatin1String("action") && Keybinds::isScriptTarget(args.value(0));
    if (command == QLatin1String("save-project")) {
        const bool overwrite = takeFlag(QStringLiteral("--overwrite"));
        if (const auto error = extra(1))
            return usage(*error);
        if (args.size() != 1)
            return usage(QStringLiteral("save-project takes NAME [--overwrite]"));
        act = [&, name = args.first(), overwrite](qint64 pane) {
            return printObject(QStringLiteral("saveProject"), {pane, name, overwrite});
        };
    } else if (command == QLatin1String("run")) {
        CtlRun paneRun{CtlRun::Kind::Run, {}, {}, takeFlag(QStringLiteral("--json")), {}};
        if (const auto error = waitLimits(takeValue(QStringLiteral("--timeout")), takeValue(QStringLiteral("--tail")),
                                          paneRun.arguments))
            return usage(*error);
        if (const auto error = extra(-1))
            return usage(*error);
        const QString line = (args + trailing).join(QLatin1Char(' '));
        if (line.trimmed().isEmpty())
            return usage(QStringLiteral("run needs a command"));
        paneRun.arguments.insert(QStringLiteral("command"), line);
        act = [&paneCommand, paneRun](qint64 pane) {
            return paneCommand(paneRun, pane);
        };
    } else if (command == QLatin1String("wait")) {
        CtlRun paneRun{CtlRun::Kind::Wait, {}, {}, takeFlag(QStringLiteral("--json")), {}};
        const std::optional<QString> until = takeValue(QStringLiteral("--until"));
        const std::optional<QString> pattern = takeValue(QStringLiteral("--pattern"));
        const std::optional<QString> quiet = takeValue(QStringLiteral("--quiet-ms"));
        if (const auto error = waitLimits(takeValue(QStringLiteral("--timeout")), takeValue(QStringLiteral("--tail")),
                                          paneRun.arguments))
            return usage(*error);
        if (const auto error = extra(0))
            return usage(*error);
        static const QStringList Untils{QStringLiteral("finished"), QStringLiteral("text"), QStringLiteral("quiet"),
                                        QStringLiteral("closed")};
        if (!until || !Untils.contains(*until))
            return usage(QStringLiteral("wait needs --until finished, text, quiet or closed"));
        paneRun.arguments.insert(QStringLiteral("until"), *until);
        if (*until == QLatin1String("text")) {
            if (!pattern)
                return usage(QStringLiteral("wait --until text needs --pattern REGEX"));
            if (const auto error = badPattern(QStringLiteral("--pattern"), *pattern))
                return usage(*error);
            paneRun.arguments.insert(QStringLiteral("pattern"), *pattern);
        } else if (pattern) {
            return usage(QStringLiteral("--pattern goes with --until text"));
        }
        if (*until == QLatin1String("quiet")) {
            bool ok = false;
            const int ms = quiet ? quiet->toInt(&ok) : 0;
            if (!ok || ms < 1)
                return usage(QStringLiteral("wait --until quiet needs --quiet-ms MS, from 1"));
            paneRun.arguments.insert(QStringLiteral("quiet_ms"), ms);
        } else if (quiet) {
            return usage(QStringLiteral("--quiet-ms goes with --until quiet"));
        }
        act = [&paneCommand, paneRun](qint64 pane) {
            return paneCommand(paneRun, pane);
        };
    } else if (command == QLatin1String("send-text") || command == QLatin1String("paste")) {
        const bool paste = command == QLatin1String("paste");
        QString text;
        // Refused as aglow run refuses its input, with the status of a
        // usage error. A paste goes in one request: no more is read for it.
        const qsizetype most = paste ? CtlMaxPaste : CtlMaxText;
        const QString tooLong = paste ? pasteTooLong() : QStringLiteral("text over %1 MiB").arg(CtlMaxText >> 20);
        if (takeFlag(QStringLiteral("--stdin"))) {
            if (const auto error = extra(0))
                return usage(*error);
            if (!trailing.isEmpty())
                return usage(QStringLiteral("unexpected argument %1").arg(trailing.first()));
            int status = 0;
            const std::optional<QString> input = readStdin(most, tooLong, status);
            if (!input)
                return status;
            text = *input;
        } else {
            const bool raw = takeFlag(QStringLiteral("--raw"));
            if (const auto error = extra(-1))
                return usage(*error);
            text = (args + trailing).join(QLatin1Char(' '));
            if (!raw) {
                text = unescape(text);
            }
            if (text.toUtf8().size() > most)
                return fail(tooLong, AfterglowProto::Run::UsageError);
        }
        if (paste) {
            // One request: a paste in parts would bracket each part as a
            // paste of its own. The text with its JSON escaping fits in the
            // request line, with room for the rest of the request.
            const qsizetype escaped = QJsonDocument(QJsonArray{text}).toJson(QJsonDocument::Compact).size();
            if (escaped > CtlMaxPaste) {
                return fail(QStringLiteral("%1, and this text needs %2 bytes there with its escapes")
                                .arg(pasteTooLong())
                                .arg(escaped),
                            AfterglowProto::Run::UsageError);
            }
            act = [&run, text](qint64 pane) {
                return run(QStringLiteral("paste"), {pane, text});
            };
        } else {
            act = [&sendText, text](qint64 pane) {
                return sendText(pane, text);
            };
        }
        if (sendWait) {
            CtlRun paneRun = *sendWait;
            paneRun.arguments.insert(paste ? QStringLiteral("paste") : QStringLiteral("text"), text);
            act = [&paneCommand, paneRun](qint64 pane) {
                return paneCommand(paneRun, pane);
            };
        }
    } else if (command == QLatin1String("screenshot")) {
        const bool tab = takeFlag(QStringLiteral("--tab"));
        const bool window = takeFlag(QStringLiteral("--window"));
        if (tab && window)
            return usage(QStringLiteral("screenshot takes --tab or --window, not both"));
        if (const auto error = extra(1))
            return usage(*error);
        if (args.size() != 1)
            return usage(QStringLiteral("screenshot takes FILE (- for standard output)"));
        // The terminal of the pane would get the bytes of the PNG: as -, or as
        // a FILE such as /dev/tty. Checked before the window draws the frame.
        if (args.first() == QLatin1String("-") && isatty(STDOUT_FILENO)) {
            return usage(QStringLiteral("screenshot - writes a PNG: send standard output to a file or a program"));
        }
        // Only a character device can be a terminal: a FIFO or a file is not
        // opened here, where an open and a close would end a FIFO's reader.
        const QByteArray encoded = QFile::encodeName(args.first());
        struct stat st = {};
        const bool found = args.first() != QLatin1String("-") && ::stat(encoded.constData(), &st) == 0;
        // A socket (/dev/stdout of a service) cannot be opened by its name.
        if (found && S_ISSOCK(st.st_mode)) {
            return fail(QStringLiteral("%1 is a socket: give - to write to standard output").arg(args.first()),
                        AfterglowProto::Run::UsageError);
        }
        if (found && S_ISCHR(st.st_mode)) {
            const int fd = ::open(encoded.constData(), O_WRONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
            const bool terminal = fd >= 0 && isatty(fd);
            if (fd >= 0)
                ::close(fd);
            if (terminal) {
                return fail(QStringLiteral("%1 is a terminal: screenshot writes a PNG").arg(args.first()),
                            AfterglowProto::Run::UsageError);
            }
        }
        const QString scope = window ? QStringLiteral("window") : tab ? QStringLiteral("tab") : QStringLiteral("pane");
        act = [&client, scope, path = args.first()](qint64 pane) {
            const auto result = client.call(QStringLiteral("screenshot"), {pane, scope}, ScreenshotTimeoutMs);
            if (!result)
                return 1;
            const QByteArray png =
                QByteArray::fromBase64(result->toObject().value(QLatin1String("png")).toString().toLatin1(),
                                       QByteArray::AbortOnBase64DecodingErrors);
            if (png.isEmpty())
                return fail(QStringLiteral("the reply holds no image"));
            if (path == QLatin1String("-")) {
                if (std::fwrite(png.constData(), 1, std::size_t(png.size()), stdout) != std::size_t(png.size())
                    || std::fflush(stdout) != 0) {
                    return fail(QStringLiteral("cannot write standard output: %1")
                                    .arg(QString::fromLocal8Bit(std::strerror(errno))));
                }
                return 0;
            }
            // A pipe or a device (/dev/fd/N, >(program)) has no file to
            // replace: it is written as it is.
            if (const QFileInfo info(path); info.exists() && !info.isFile()) {
                QFile out(path);
                if (!out.open(QIODevice::WriteOnly) || out.write(png) != png.size() || !out.flush()) {
                    return fail(QStringLiteral("cannot write %1: %2").arg(path, out.errorString()));
                }
                return 0;
            }
            // Through a new file in the same directory, renamed over FILE: a
            // failed write leaves FILE as it was. In a directory that takes no
            // new file, an existing FILE is written in place, and a failed
            // write can leave part of the image.
            QSaveFile file(path);
            file.setDirectWriteFallback(true);
            if (!file.open(QIODevice::WriteOnly) || file.write(png) != png.size() || !file.commit()) {
                return fail(QStringLiteral("cannot write %1: %2").arg(path, file.errorString()));
            }
            return 0;
        };
    } else if (command == QLatin1String("get-text")) {
        const std::optional<QString> scope = takeOneOf({"--screen", "--scrollback", "--selection", "--last-output",
                                                        "--first-output-on-screen", "--last-visited-output"},
                                                       QStringLiteral("screen"));
        // As kitten @ get-text --ansi, --add-cursor and --add-wrap-markers.
        QJsonObject options;
        if (takeFlag(QStringLiteral("--ansi")))
            options.insert(QStringLiteral("ansi"), true);
        if (takeFlag(QStringLiteral("--cursor")))
            options.insert(QStringLiteral("cursor"), true);
        if (takeFlag(QStringLiteral("--wrap-markers")))
            options.insert(QStringLiteral("wrap_markers"), true);
        if (!scope)
            return usage(QStringLiteral("get-text takes one scope"));
        if (const auto error = extra(0))
            return usage(*error);
        act = [&client, scope = *scope, options](qint64 pane) {
            // The options only when they ask for something: (pane, scope) is
            // the call of plain text.
            QJsonArray callArgs{pane, scope};
            if (!options.isEmpty())
                callArgs.append(options);
            const auto result = client.call(QStringLiteral("getText"), callArgs);
            if (!result)
                return 1;
            const QJsonObject answer = result->toObject();
            const QByteArray text = answer.value(QLatin1String("text")).toString().toUtf8();
            std::fwrite(text.constData(), 1, std::size_t(text.size()), stdout);
            if (answer.value(QLatin1String("truncated")).toBool()) {
                // On stderr: the text on stdout stays the pane's.
                textCut(pane);
            }
            // A line feed after the cursor's sequences would move the
            // cursor that they put back.
            if (!text.endsWith('\n') && !options.contains(QLatin1String("cursor"))) {
                std::fputc('\n', stdout);
            }
            return 0;
        };
    } else if (command == QLatin1String("split")) {
        const std::optional<QString> dir = takeOneOf({"--left", "--right", "--up", "--down"}, QStringLiteral("right"));
        if (!dir)
            return usage(QStringLiteral("split takes one direction"));
        LaunchFlags launch;
        if (const auto error = takeLaunch(true, true, launch))
            return usage(*error);
        if (const auto error = extra(0))
            return usage(*error);
        act = [&, dir = *dir, launch](qint64 pane) {
            QJsonArray callArgs{pane, dir, QJsonArray::fromStringList(trailing)};
            if (const auto error = launchArgument(callArgs, {}, launch))
                return usage(*error);
            return printPane(QStringLiteral("split"), callArgs);
        };
    } else if (command == QLatin1String("new-tab")) {
        const QString cwd = takeValue(QStringLiteral("--cwd")).value_or(QString());
        LaunchFlags launch;
        if (const auto error = takeLaunch(true, true, launch))
            return usage(*error);
        if (const auto error = extra(0))
            return usage(*error);
        const auto dir = absolute(cwd);
        if (!dir)
            return fail(NoCurrentDirectory);
        act = [&, dir = *dir, launch](qint64 pane) {
            // The daemon starts the program in the directory as it comes: a
            // ~ is this command's to expand, as a window expands it.
            QJsonArray callArgs{pane, client.toDaemon() ? expandHome(dir) : dir, QJsonArray::fromStringList(trailing)};
            if (const auto error = launchArgument(callArgs, dir, launch))
                return usage(*error);
            return printPane(QStringLiteral("newTab"), callArgs);
        };
    } else if (command == QLatin1String("move-pane")) {
        const std::optional<quint32> target = decimal(args.value(0));
        if (const auto error = extra(2))
            return usage(*error);
        if (!target || args.size() != 2)
            return usage(QStringLiteral("move-pane needs TARGET and PLACEMENT"));
        act = [&, to = *target, placement = args[1]](qint64 pane) {
            return run(QStringLiteral("movePane"), {pane, qint64(to), placement});
        };
    } else if (command == QLatin1String("focus") && indexOfOption(QStringLiteral("--direction")) >= 0) {
        const std::optional<QString> direction = takeValue(QStringLiteral("--direction"));
        if (const auto error = extra(0))
            return usage(*error);
        if (!direction || !Control::splitDirection(*direction))
            return usage(QStringLiteral("--direction is left, right, up or down"));
        act = [&, direction = *direction](qint64 pane) {
            return printPane(QStringLiteral("focusNeighbor"), {pane, direction});
        };
    } else if (command == QLatin1String("resize")) {
        const std::optional<QString> direction = takeValue(QStringLiteral("--direction"));
        const std::optional<QString> cellsText = takeValue(QStringLiteral("--cells"));
        if (const auto error = extra(0))
            return usage(*error);
        if (!direction || !Control::splitDirection(*direction))
            return usage(QStringLiteral("resize needs --direction left, right, up or down"));
        const std::optional<quint32> cells =
            cellsText ? decimal(*cellsText) : std::optional<quint32>(DefaultResizeCells);
        if (!cells || *cells < 1 || *cells > quint32(Control::MaxResizeCells))
            return usage(QStringLiteral("--cells takes a number from 1 to %1").arg(Control::MaxResizeCells));
        act = [&, direction = *direction, cells = qint64(*cells)](qint64 pane) {
            return run(QStringLiteral("resizePane"), {pane, direction, cells});
        };
    } else if (command == QLatin1String("send-key")) {
        if (const auto error = extra(-1))
            return usage(*error);
        if (args.isEmpty())
            return usage(QStringLiteral("send-key needs a key"));
        if (std::size_t(args.size()) > AfterglowVt::MaxKeysAtOnce)
            return usage(QStringLiteral("send-key sends at most %1 keys at once").arg(AfterglowVt::MaxKeysAtOnce));
        // Checked here by the rules that afterglow reads them by.
        for (const QString& name : std::as_const(args)) {
            if (!AfterglowVt::parseKeyName(name.toStdString()))
                return usage(QStringLiteral("no key is named '%1'").arg(name));
        }
        act = [&, keys = args](qint64 pane) {
            return run(QStringLiteral("sendKeys"), {pane, QJsonArray::fromStringList(keys)});
        };
        if (sendWait) {
            CtlRun paneRun = *sendWait;
            paneRun.arguments.insert(QStringLiteral("keys"), QJsonArray::fromStringList(args));
            act = [&paneCommand, paneRun](qint64 pane) {
                return paneCommand(paneRun, pane);
            };
        }
    } else if (command == QLatin1String("scroll")) {
        const auto pages = takeValue(QStringLiteral("--pages"));
        const auto prompts = takeValue(QStringLiteral("--prompt"));
        const bool top = takeFlag(QStringLiteral("--top"));
        const bool bottom = takeFlag(QStringLiteral("--bottom"));
        if (const auto error = extra(1))
            return usage(*error);
        const std::optional<QString> lines = args.isEmpty() ? std::nullopt : std::optional(args.first());
        if (int(bool(pages)) + int(bool(prompts)) + int(top) + int(bottom) + int(bool(lines)) != 1)
            return usage(QStringLiteral("scroll takes one of LINES, --pages N, --prompt N, --top and --bottom"));
        QString unit = top ? QStringLiteral("top")
            : bottom       ? QStringLiteral("bottom")
            : pages        ? QStringLiteral("pages")
            : prompts      ? QStringLiteral("prompt")
                           : QStringLiteral("lines");
        qint64 amount = 0;
        if (const auto text = pages ? pages : prompts ? prompts : lines) {
            // A count, negative up: -5, 5 or +5.
            const bool negative = text->startsWith(QLatin1Char('-'));
            const QString digits =
                text->startsWith(QLatin1Char('-')) || text->startsWith(QLatin1Char('+')) ? text->mid(1) : *text;
            const std::optional<quint32> count = decimal(digits);
            if (!count || *count > Control::MaxScrollAmount)
                return usage(QStringLiteral("a count is a whole number from -%1 to %1, not %2")
                                 .arg(Control::MaxScrollAmount)
                                 .arg(*text));
            amount = negative ? -qint64(*count) : qint64(*count);
        }
        act = [&, unit, amount](qint64 pane) {
            return run(QStringLiteral("scroll"), {pane, unit, amount});
        };
    } else if (command == QLatin1String("colors")) {
        const bool json = takeFlag(QStringLiteral("--json"));
        if (const auto error = extra(0))
            return usage(*error);
        act = [&client, json](qint64 pane) {
            const auto result = client.call(QStringLiteral("getColors"), {pane});
            if (!result)
                return 1;
            const QJsonObject colors = result->toObject();
            if (json) {
                printJson(QJsonDocument(colors), QJsonDocument::Indented);
                return 0;
            }
            // As kitten @ get-colors: one "name #rrggbb" line each, the
            // named colours first. One that follows another has none.
            QStringList names{QStringLiteral("foreground"), QStringLiteral("background"), QStringLiteral("cursor"),
                              QStringLiteral("selection_foreground"), QStringLiteral("selection_background")};
            for (int i = 0; i < 256; ++i)
                names << QStringLiteral("color%1").arg(i);
            for (const QString& name : std::as_const(names)) {
                const QJsonValue value = colors.value(name);
                if (value.isString())
                    std::printf("%-21s %s\n", qPrintable(name), qPrintable(value.toString()));
            }
            return 0;
        };
    } else if (command == QLatin1String("set-colors")) {
        const bool all = takeFlag(QStringLiteral("--all"));
        const bool reset = takeFlag(QStringLiteral("--reset"));
        if (const auto error = extra(-1))
            return usage(*error);
        // NAME=COLOR words, and at most one theme: a name or a file. The
        // words' colours go over the theme's.
        QJsonObject colors;
        QStringList themes;
        QJsonObject given;
        for (const QString& word : std::as_const(args)) {
            // No color name has a /: a word with one before its = is a
            // theme file, as ./a=b.conf.
            const qsizetype eq = word.indexOf(QLatin1Char('='));
            if (eq < 0 || word.left(eq).contains(QLatin1Char('/'))) {
                themes << word;
                continue;
            }
            const auto rgb = Themes::rgbFromName(word.mid(eq + 1));
            if (!rgb)
                return usage(QStringLiteral("%1 is no color").arg(word.mid(eq + 1)));
            if (!AfterglowVt::Terminal::colorOscOf(word.left(eq).toStdString(), *rgb))
                return usage(QStringLiteral("no color is named %1").arg(word.left(eq)));
            given.insert(word.left(eq), Themes::hexName(*rgb));
        }
        if (themes.size() > 1)
            return usage(QStringLiteral("set-colors takes one theme"));
        if (!themes.isEmpty()) {
            const QString path = Themes::locate(themes.first(), Themes::searchDirs(), QDir::currentPath());
            if (path.isEmpty())
                return fail(QStringLiteral("no theme %1 in the theme directories or as a file").arg(themes.first()));
            QFile file(path);
            if (!file.open(QIODevice::ReadOnly))
                return fail(QStringLiteral("cannot read %1: %2").arg(path, file.errorString()));
            QString error;
            const auto theme = Themes::parse(file.readAll(), &error);
            if (!theme)
                return fail(QStringLiteral("%1: %2").arg(path, error));
            const auto put = [&colors](const char* name, const std::optional<AfterglowVt::Rgb>& rgb) {
                if (rgb)
                    colors.insert(QLatin1String(name), Themes::hexName(*rgb));
            };
            put("foreground", theme->foreground);
            put("background", theme->background);
            put("cursor", theme->cursor);
            put("selection_foreground", theme->selectionForeground);
            put("selection_background", theme->selectionBackground);
            for (std::size_t i = 0; i < theme->palette.size(); ++i) {
                if (theme->palette[i])
                    colors.insert(QStringLiteral("color%1").arg(i), Themes::hexName(*theme->palette[i]));
            }
        }
        for (auto it = given.constBegin(); it != given.constEnd(); ++it)
            colors.insert(it.key(), it.value());
        if (colors.isEmpty() && !reset)
            return usage(QStringLiteral("set-colors needs NAME=COLOR, a theme or --reset"));
        // Every pane: none is looked up, and none is named.
        if (all && paneArg)
            return usage(QStringLiteral("set-colors --all takes no --pane"));
        paneless = all;
        act = [&client, colors, reset, all](qint64 pane) {
            if (!all)
                return client.call(QStringLiteral("setColors"), {pane, colors, reset}) ? 0 : 1;
            // Each pane of the windows, or of the session.
            const auto listed = client.call(QStringLiteral("listPanes"), {});
            if (!listed)
                return 1;
            int status = 0;
            // The panes of mux sessions in the windows: their daemons have
            // their colors, which --session sets.
            int sessionPanes = 0;
            const auto sessionPane = [&sessionPanes](const IpcClient::Error& error) {
                if (error.code != QLatin1String(Control::SessionPaneCode))
                    return false;
                ++sessionPanes;
                return true;
            };
            for (const QJsonValue& each : listed->toArray()) {
                const qint64 id = each.toObject().value(QLatin1String("id")).toInteger();
                const int before = sessionPanes;
                if (!client.call(QStringLiteral("setColors"), {id, colors, reset}, sessionPane)
                    && sessionPanes == before)
                    status = 1;
            }
            if (sessionPanes) {
                std::fprintf(stderr,
                             "afterglow ctl: %d %s of mux sessions kept their colors: set them with --session NAME "
                             "set-colors --all\n",
                             sessionPanes, sessionPanes == 1 ? "pane" : "panes");
            }
            return status;
        };
    } else if (command == QLatin1String("set-font-size")) {
        const bool all = takeFlag(QStringLiteral("--all"));
        if (const auto error = extra(1))
            return usage(*error);
        bool ok = false;
        const double points = args.value(0).toDouble(&ok);
        if (args.size() != 1 || !ok || !std::isfinite(points))
            return usage(QStringLiteral("set-font-size takes a size in points, or +N or -N"));
        act = [&, size = args.value(0), all](qint64 pane) {
            return run(QStringLiteral("setFontSize"), all ? QJsonArray{pane, size, true} : QJsonArray{pane, size});
        };
    } else if (command == QLatin1String("set-opacity")) {
        if (const auto error = extra(1))
            return usage(*error);
        bool ok = false;
        const double opacity = args.value(0).toDouble(&ok);
        if (args.size() != 1 || !ok || !(opacity >= 0 && opacity <= 1))
            return usage(QStringLiteral("set-opacity takes a number from 0 to 1"));
        act = [&, opacity](qint64 pane) {
            return run(QStringLiteral("setOpacity"), {pane, opacity});
        };
    } else if (command == QLatin1String("set-user-var")) {
        if (const auto error = extra(-1))
            return usage(*error);
        if (args.isEmpty())
            return usage(QStringLiteral("set-user-var needs NAME=VALUE"));
        std::vector<std::pair<QString, QString>> vars;
        for (const QString& word : std::as_const(args)) {
            const auto var = userVar(word);
            if (!var)
                return usage(QStringLiteral("set-user-var takes NAME=VALUE, with a name of 1 to %1 bytes")
                                 .arg(Control::MaxUserVarName));
            vars.push_back(*var);
        }
        act = [&, vars](qint64 pane) {
            for (const auto& [name, value] : vars) {
                if (run(QStringLiteral("setUserVar"), {pane, name, value}) != 0)
                    return 1;
            }
            return 0;
        };
    } else if (command == QLatin1String("signal-program")) {
        if (const auto error = extra(1))
            return usage(*error);
        if (args.size() != 1 || !AfterglowPty::signalNumber(args.first().toStdString()))
            return usage(QStringLiteral("signal-program takes a signal: a name such as INT or TERM, or a number"));
        act = [&, signal = args.first()](qint64 pane) {
            return run(QStringLiteral("signalProgram"), {pane, signal});
        };
    } else if (command == QLatin1String("rename-session")) {
        if (const auto error = extra(1))
            return usage(*error);
        if (args.size() != 1)
            return usage(QStringLiteral("rename-session takes the new name of the session"));
        if (!AfterglowMux::validSessionName(args.first().toStdString()))
            return usage(QStringLiteral("the name must be %1").arg(QLatin1String(AfterglowMux::SessionNameRule)));
        act = [&, name = args.first()](qint64 pane) {
            return run(QStringLiteral("renameSession"), {pane, name});
        };
    } else if (command == QLatin1String("window")) {
        const std::optional<QString> state = takeOneOf({"--fullscreen", "--maximized", "--normal"}, QString());
        const std::optional<QString> size = takeValue(QStringLiteral("--size"));
        if (const auto error = extra(0))
            return usage(*error);
        if (!state)
            return usage(QStringLiteral("window takes one of --fullscreen, --maximized and --normal"));
        qint64 cols = 0, rows = 0;
        if (size) {
            const QStringList parts = size->split(QLatin1Char('x'));
            const auto c = parts.size() == 2 ? decimal(parts[0]) : std::nullopt;
            const auto r = parts.size() == 2 ? decimal(parts[1]) : std::nullopt;
            if (!c || !r || *c < 1 || *r < 1 || *c > quint32(Control::MaxWindowCells)
                || *r > quint32(Control::MaxWindowCells))
                return usage(QStringLiteral("--size takes COLSxROWS, each from 1 to %1").arg(Control::MaxWindowCells));
            cols = *c;
            rows = *r;
        }
        if (state->isEmpty() && !size)
            return usage(QStringLiteral("window needs --fullscreen, --maximized, --normal or --size"));
        act = [&, state = *state, cols, rows](qint64 pane) {
            return run(QStringLiteral("setWindowState"), {pane, state, cols, rows});
        };
    } else if (command == QLatin1String("set-tab-title")) {
        if (const auto error = extra(-1))
            return usage(*error);
        act = [&, title = (args + trailing).join(QLatin1Char(' '))](qint64 pane) {
            return run(QStringLiteral("setTabTitle"), {pane, title});
        };
    } else if (command == QLatin1String("set-window-title")) {
        if (const auto error = extra(-1))
            return usage(*error);
        act = [&, title = (args + trailing).join(QLatin1Char(' '))](qint64 pane) {
            return run(QStringLiteral("setWindowTitle"), {pane, title});
        };
    } else if (command == QLatin1String("move-tab")) {
        const std::optional<quint32> index = decimal(args.value(0));
        if (const auto error = extra(1))
            return usage(*error);
        if (!index || args.size() != 1)
            return usage(QStringLiteral("move-tab needs a tab INDEX of 0 or more"));
        act = [&, index = qint64(*index)](qint64 pane) {
            return run(QStringLiteral("moveTab"), {pane, index});
        };
    } else if (command == QLatin1String("detach-tab") || command == QLatin1String("focus")
               || command == QLatin1String("close")) {
        if (const auto error = extra(0))
            return usage(*error);
        // focus and close have the names of their calls.
        const QString fn = command == QLatin1String("detach-tab") ? QStringLiteral("detachTab") : command;
        act = [&, fn](qint64 pane) {
            return run(fn, {pane});
        };
    } else if (command == QLatin1String("set-title")) {
        if (const auto error = extra(-1))
            return usage(*error);
        act = [&, title = (args + trailing).join(QLatin1Char(' '))](qint64 pane) {
            return run(QStringLiteral("setTitle"), {pane, title});
        };
    } else if (command == QLatin1String("signal")) {
        bool okValue = false;
        // The channel as afterglow takes it: one that it would refuse is a usage error here.
        const std::optional<quint32> channel = decimal(args.value(0));
        const double value = args.value(1).toDouble(&okValue);
        if (const auto error = extra(2))
            return usage(*error);
        if (!channel || !okValue || !std::isfinite(value)) {
            return usage(QStringLiteral("signal needs a channel and a number"));
        }
        if (*channel >= quint32(Pane::SignalCount))
            return usage(QStringLiteral("signal channels are 0 to %1").arg(Pane::SignalCount - 1));
        act = [&, channel = int(*channel), value](qint64 pane) {
            return run(QStringLiteral("signal"), {pane, channel, value});
        };
    } else if (command == QLatin1String("notify")) {
        if (const auto error = extra(-1))
            return usage(*error);
        const QStringList words = args + trailing;
        if (words.isEmpty()) {
            return usage(QStringLiteral("notify needs a title"));
        }
        act = [&, title = words.value(0), body = words.mid(1).join(QLatin1Char(' '))](qint64 pane) {
            return run(QStringLiteral("notify"), {pane, title, body});
        };
    } else if (command == QLatin1String("overlay")) {
        // Both spellings are taken, so neither is left over as an argument.
        const bool shortNoInput = takeFlag(QStringLiteral("-n"));
        const bool longNoInput = takeFlag(QStringLiteral("--no-stdin"));
        const bool noInput = shortNoInput || longNoInput;
        const bool border = takeFlag(QStringLiteral("--border"));
        const bool noBorder = takeFlag(QStringLiteral("--no-border"));
        const QString capture = takeValue(QStringLiteral("--capture")).value_or(QStringLiteral("stdout"));
        // By default the directory of ctl, which "." names.
        const QString cwd = takeValue(QStringLiteral("--cwd")).value_or(QStringLiteral("."));
        const std::optional<QString> title = takeValue(QStringLiteral("--title"));
        // A popup, in tmux's forms: -w 80% or -w 60.
        const auto width = takeValue(QStringLiteral("-w")), longWidth = takeValue(QStringLiteral("--width"));
        const auto height = takeValue(QStringLiteral("-h")), longHeight = takeValue(QStringLiteral("--height"));
        const auto position = takeValue(QStringLiteral("--position"));
        // The pane's text in place of standard input, as kitten @ launch
        // --stdin-source: read with getText before the call.
        const auto stdinText = takeValue(QStringLiteral("--stdin-text"));
        const bool stdinAnsi = takeFlag(QStringLiteral("--stdin-ansi"));
        if (const auto error = extra(0, true))
            return usage(*error);
        if (const auto error = stdinText ? stdinScopeError(*stdinText) : std::nullopt)
            return usage(*error);
        if (stdinAnsi && !stdinText)
            return usage(QStringLiteral("--stdin-ansi needs --stdin-text"));
        if (stdinText && noInput)
            return usage(QStringLiteral("--stdin-text and -n exclude each other"));
        if (trailing.isEmpty())
            return usage(QStringLiteral("overlay needs a command after --"));
        if (width && longWidth)
            return usage(QStringLiteral("-w and --width exclude each other"));
        if (height && longHeight)
            return usage(QStringLiteral("-h and --height exclude each other"));
        if (border && noBorder)
            return usage(QStringLiteral("--border and --no-border exclude each other"));
        const auto dir = absolute(cwd);
        if (!dir)
            return fail(NoCurrentDirectory);
        QJsonObject options{{QStringLiteral("capture"), capture}, {QStringLiteral("cwd"), *dir}};
        std::optional<QByteArray> overlayInput;
        if (title)
            options.insert(QStringLiteral("title"), *title);
        // A count of cells goes as a number, a percentage as text, by the
        // rules of afterglow.overlay, which take no leading zero in either.
        auto size = [](const QString& value) {
            const std::optional<quint32> cells = value.startsWith(QLatin1Char('0')) ? std::nullopt : decimal(value);
            return cells ? QJsonValue(qint64(*cells)) : QJsonValue(value);
        };
        if (const auto w = width ? width : longWidth)
            options.insert(QStringLiteral("width"), size(*w));
        if (const auto h = height ? height : longHeight)
            options.insert(QStringLiteral("height"), size(*h));
        if (position)
            options.insert(QStringLiteral("position"), *position);
        if (border || noBorder)
            options.insert(QStringLiteral("border"), border);
        // Checked here by the rules afterglow reads them by: a bad value is a
        // usage error before any input is read or a connection made.
        // Its messages start as sentences do; usage errors do not.
        if (QString problem; !OverlaySpec::read(trailing, options.toVariantMap(), &problem)) {
            if (!problem.isEmpty())
                problem[0] = problem[0].toLower();
            return usage(problem);
        }
        // A list piped in, as for fzf. A terminal is no list: the program
        // reads the pane instead, and the call does not wait for an end of
        // file that never comes.
        if (!noInput && !stdinText && !isatty(STDIN_FILENO)) {
            int status = 0;
            const std::optional<QString> input = readStdin(
                CtlOverlayInput,
                QStringLiteral("standard input over %1 MiB, the most that an overlay takes").arg(CtlOverlayInput >> 20),
                status);
            if (!input)
                return status;
            overlayInput = input->toUtf8();
        }
        act = [&, options, overlayInput, stdinText, stdinAnsi](qint64 pane) mutable {
            if (stdinText) {
                QJsonArray textArgs{pane, *stdinText};
                if (stdinAnsi)
                    textArgs.append(QJsonObject{{QStringLiteral("ansi"), true}});
                const auto text = client.call(QStringLiteral("getText"), textArgs);
                if (!text)
                    return 1;
                overlayInput = text->toObject().value(QLatin1String("text")).toString().toUtf8();
                // The program reads what was kept, as the text of get-text.
                if (text->toObject().value(QLatin1String("truncated")).toBool())
                    textCut(pane);
            }
            if (overlayInput) {
                // In parts before the call: a list can be larger than one request.
                const auto name = AfterglowProto::randomHex(16);
                if (!name)
                    return fail(QStringLiteral("the kernel gave no random bytes for the name of the input"));
                const std::string_view bytes(overlayInput->constData(), std::size_t(overlayInput->size()));
                std::size_t at = 0;
                do {
                    const std::size_t size =
                        AfterglowProto::Run::inputPart(bytes.substr(at), true, AfterglowProto::Run::InputPartBytes);
                    const bool last = at + size == bytes.size();
                    const QString part = QString::fromUtf8(bytes.substr(at, size).data(), qsizetype(size));
                    if (!client.call(QStringLiteral("overlayInput"), {QString::fromStdString(*name), part, last}))
                        return 1;
                    at += size;
                } while (at < bytes.size());
                options.insert(QStringLiteral("input"), QString::fromStdString(*name));
            }
            const auto result =
                client.call(QStringLiteral("overlay"), {pane, QJsonArray::fromStringList(trailing), options}, -1);
            if (!result)
                return 1;
            const QJsonObject done = result->toObject();
            const QByteArray out = done.value(QLatin1String("stdout")).toString().toUtf8();
            std::fwrite(out.constData(), 1, std::size_t(out.size()), stdout);
            // Without read access the reply has no stdout, and nothing was cut here.
            if (done.contains(QLatin1String("stdout")) && done.value(QLatin1String("truncated")).toBool())
                fail(QStringLiteral("the result was cut at %1 MiB").arg(OverlaySpec::MaxOutput >> 20));
            const qint64 status = done.value(QLatin1String("exit_code")).toInteger(-1);
            return status >= 0 && status <= 255 ? int(status) : 1;
        };
    } else if (command == QLatin1String("action")) {
        if (const auto error = extra(1))
            return usage(*error);
        if (args.isEmpty()) {
            return usage(QStringLiteral("action needs a name"));
        }
        act = [&, name = args.value(0)](qint64 pane) {
            return run(QStringLiteral("runAction"), {pane, name});
        };
    }
    if (!act) {
        std::fputs(Usage, stderr);
        return 2;
    }
    if (paneless)
        return act(0);
    const std::optional<qint64> pane = targetPane(!scriptAction);
    if (!pane) {
        return 1;
    }
    return act(*pane);
}

} // namespace Afterglow
