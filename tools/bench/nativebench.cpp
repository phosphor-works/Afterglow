// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/Application.h"
#include "app/InstanceSocket.h"
#include "app/Startup.h"
#include "PaneLaunchOptions.h"
#include "TerminalWindow.h"
#include "config/Keybinds.h"
#include "config/Settings.h"
#include "mux/MuxClient.h"
#include "scripting/ScriptHost.h"
#include "shaders/ShaderLibrary.h"
#include "shaders/ShaderRefs.h"
#include <AfterglowProto/Socket.h>
#include <QApplication>
#include <QCommandLineParser>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonParseError>
#include <QJsonArray>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QQuickWindow>
#include <QSaveFile>
#include <QScreen>
#include <QThread>
#include <QTimer>
#include <QWheelEvent>
#include <algorithm>
#include <array>
#include <cmath>
#include <ctime>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <numeric>
#include <random>
#include <string>
#include <stdexcept>
#include <sys/resource.h>
#include <unistd.h>

using namespace Afterglow;
namespace {
/// The image of the image case: a photo of the size of a 1080p screen.
constexpr int ImageWidth = 1920, ImageHeight = 1080;
/// The file and the password of the transfer case.
constexpr int TransferMib = 64;
constexpr const char* TransferPassword = "afterglow-benchmark";
double nowMs()
{
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}
double cpuMs()
{
    timespec ts{};
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}
void save(const QString& path, const QJsonObject& data)
{
    QSaveFile f(path);
    const QByteArray bytes = QJsonDocument(data).toJson();
    if (!f.open(QIODevice::WriteOnly) || f.write(bytes) != bytes.size() || !f.commit())
        throw std::runtime_error("Cannot save benchmark results");
}
void waitMs(int ms)
{
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}
/// Tells the runner that the case reached @p phase ("<output>.phase.json").
/// With @p accounting, waits until the runner took its samples of the
/// processes of the path and wrote the phase to "<output>.phase.ack", so
/// that its CPU and memory samples start and end where this process's do.
void phase(const QString& out, const QString& name, bool accounting)
{
    save(out + QStringLiteral(".phase.json"),
         {{QStringLiteral("phase"), name}, {QStringLiteral("pid"), double(getpid())}});
    if (!accounting)
        return;
    const double deadline = nowMs() + 30000;
    QFile ack(out + QStringLiteral(".phase.ack"));
    while (nowMs() < deadline) {
        if (ack.open(QIODevice::ReadOnly)) {
            const bool done = ack.readAll().trimmed() == name.toUtf8();
            ack.close();
            if (done)
                return;
        }
        // Not waitMs: no event of the window may run between two samples.
        usleep(2000);
    }
    throw std::runtime_error("The runner did not take its samples");
}
QJsonObject distribution(const std::vector<double>& values)
{
    if (values.empty())
        return {{QStringLiteral("count"), 0}};
    auto ordered = values;
    std::sort(ordered.begin(), ordered.end());
    auto percentile = [&](double p) {
        return ordered[std::min(ordered.size() - 1, std::size_t(std::ceil(p * ordered.size()) - 1))];
    };
    double sum = 0;
    QJsonArray samples;
    for (double v : values) {
        sum += v;
        samples.append(v);
    }
    return {{QStringLiteral("count"), int(values.size())}, {QStringLiteral("mean_ms"), sum / values.size()},
            {QStringLiteral("p50_ms"), percentile(.5)},    {QStringLiteral("p95_ms"), percentile(.95)},
            {QStringLiteral("p99_ms"), percentile(.99)},   {QStringLiteral("max_ms"), ordered.back()},
            {QStringLiteral("samples_ms"), samples}};
}
QJsonObject memory()
{
    QJsonObject result;
    QFile f(QStringLiteral("/proc/self/smaps_rollup"));
    if (f.open(QIODevice::ReadOnly)) {
        for (const auto& line : f.readAll().split('\n')) {
            const auto parts = line.simplified().split(' ');
            if (parts.size() >= 2 && (parts[0] == "Rss:" || parts[0] == "Pss:" || parts[0] == "Private_Dirty:"))
                result.insert(QString::fromLatin1(parts[0].chopped(1)) + QStringLiteral("_kib"), parts[1].toDouble());
        }
    }
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    result.insert(QStringLiteral("peak_rss_kib"), double(usage.ru_maxrss));
    return result;
}
class BenchApplication : public QApplication
{
public:
    using QApplication::QApplication;
    TerminalWindow* target = nullptr;
    bool measuring = false;
    std::vector<double> frames, intervals, gpu;
    std::function<void()> afterFrame;
    double previous = 0;
    /// When the window submitted its first frame (nowMs()), or 0.
    double firstFrame = 0;
    QJsonArray frameSizes;
    bool notify(QObject* receiver, QEvent* event) override
    {
        if (receiver != target || (event->type() != QEvent::UpdateRequest && event->type() != QEvent::Expose))
            return QApplication::notify(receiver, event);
        if (!measuring) {
            const auto before = target->submittedFrames();
            const bool result = QApplication::notify(receiver, event);
            if (firstFrame == 0 && target->submittedFrames() != before)
                firstFrame = nowMs();
            return result;
        }
        const auto before = target->submittedFrames();
        const double start = nowMs();
        const bool result = QApplication::notify(receiver, event);
        if (target->submittedFrames() == before)
            return result;
        frames.push_back(nowMs() - start);
        const QJsonArray size{target->width(), target->height()};
        if (frameSizes.isEmpty() || frameSizes.last() != size)
            frameSizes.append(size);
        const double elapsedGpu = target->completedGpuSeconds() * 1000;
        if (elapsedGpu > 0 && std::isfinite(elapsedGpu))
            gpu.push_back(elapsedGpu);
        if (previous != 0)
            intervals.push_back(start - previous);
        previous = start;
        if (afterFrame)
            afterFrame();
        return result;
    }
};
// The pane program (pty_workload.py fill) writes the rows itself, so that they
// take the path of the pane: its own PTY, or the daemon, the codec and the
// replica of a session. It starts when the file "<output>.go" appears, and
// writes "<output>.fill.json" when the terminal at the other end answered
// its cursor report. The rows are done here when the window's terminal holds
// @p history rows above a screen whose last row is the program's FILLED.
QJsonObject fill(Pane* pane, const QString& out, int history)
{
    const double begin = nowMs();
    QFile go(out + QStringLiteral(".go"));
    if (!go.open(QIODevice::WriteOnly))
        throw std::runtime_error("Cannot start the pane program");
    go.close();
    const QString report = out + QStringLiteral(".fill.json");
    const double deadline = begin + 600000;
    while (true) {
        const auto rows = pane->withTerminal([](AfterglowVt::Terminal& t) {
            return t.screen().historySize();
        });
        if (rows == std::size_t(history) && QFileInfo::exists(report)
            && pane->text(AfterglowVt::Terminal::TextScope::Screen).trimmed().endsWith(QLatin1String("FILLED")))
            break;
        if (rows > std::size_t(history))
            throw std::runtime_error("History population did not match requested rows");
        if (nowMs() > deadline)
            throw std::runtime_error("The pane program did not fill the terminal");
        waitMs(20);
    }
    QFile file(report);
    QJsonParseError error{};
    QJsonObject result =
        file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll(), &error).object() : QJsonObject();
    result.insert(QStringLiteral("window_ms"), nowMs() - begin);
    return result;
}
void key(TerminalWindow* window, const QString& text)
{
    const int code = text == QStringLiteral("\r") ? int(Qt::Key_Return) : int(text.front().toUpper().unicode());
    QKeyEvent press(QEvent::KeyPress, code, Qt::NoModifier, text);
    QCoreApplication::sendEvent(window, &press);
    QKeyEvent release(QEvent::KeyRelease, code, Qt::NoModifier, text);
    QCoreApplication::sendEvent(window, &release);
}
}
int main(int argc, char** argv)
{
    // The plugin paths and the names, as afterglow sets them.
    Afterglow::prepareApplication();
    BenchApplication qt(argc, argv);
    Afterglow::restoreEnvironment();
    qt.setQuitOnLastWindowClosed(false);
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Vulkan);
    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("Native terminal performance workloads; timings exclude physical display latency."));
    parser.addHelpOption();
    // Not "session": QGuiApplication takes -session and --session out of the
    // arguments (X11 session management) before the parser sees them.
    for (const auto& name :
         {"case",           "output",  "config", "child", "repo",          "width",           "height",    "duration",
          "history",        "samples", "panes",  "path",  "mux-session",   "mux-runtime",     "mux-state", "proxy",
          "window-history", "shaders", "rate",   "aglow", "transfer-data", "scroll-animation"})
        parser.addOption(
            QCommandLineOption(QString::fromLatin1(name), QString::fromLatin1(name), QStringLiteral("value")));
    const QCommandLineOption accountingOption(QStringLiteral("accounting"),
                                              QStringLiteral("Wait for the runner's samples at each phase"));
    parser.addOption(accountingOption);
    // The shader case: "<script>.<command>", which makes a script graph.
    parser.addOption(
        QCommandLineOption(QStringLiteral("graph-command"), QStringLiteral("graph-command"), QStringLiteral("value")));
    // The panes case: each pane's program says first that its shell is on
    // another host, so that Shaders.paneEffects marks every pane in each frame.
    const QCommandLineOption paneAwayOption(QStringLiteral("pane-away"),
                                            QStringLiteral("The panes are on another host (panes case)"));
    parser.addOption(paneAwayOption);
    parser.process(qt);
    auto str = [&](const char* name) {
        return parser.value(QString::fromLatin1(name));
    };
    auto integer = [&](const char* name, int fallback, int min, int max) {
        if (!parser.isSet(QString::fromLatin1(name)))
            return fallback;
        bool ok = false;
        const int v = str(name).toInt(&ok);
        if (!ok || v < min || v > max)
            throw std::runtime_error(std::string("Invalid ") + name);
        return v;
    };
    try {
        const QString mode = str("case"), out = str("output");
        const QStringList modes{QStringLiteral("idle"),    QStringLiteral("idle-blink"), QStringLiteral("scroll"),
                                QStringLiteral("wheel"),   QStringLiteral("resize"),     QStringLiteral("history"),
                                QStringLiteral("input"),   QStringLiteral("input-load"), QStringLiteral("input-flood"),
                                QStringLiteral("scripts"), QStringLiteral("attach"),     QStringLiteral("shader"),
                                QStringLiteral("panes"),   QStringLiteral("overview"),   QStringLiteral("image"),
                                QStringLiteral("transfer")};
        if (!modes.contains(mode) || out.isEmpty() || str("config").isEmpty())
            throw std::runtime_error("Missing or invalid case/output/config");
        // The way to the pane's terminal: its own PTY (local), a session of
        // the runner's mux daemon (mux), or the same session through
        // `aglow-mux proxy` over ssh (ssh).
        const QString path = parser.isSet(QStringLiteral("path")) ? str("path") : QStringLiteral("local");
        if (path != QLatin1String("local") && path != QLatin1String("mux") && path != QLatin1String("ssh"))
            throw std::runtime_error("Invalid path");
        if (path != QLatin1String("local") && mode == QLatin1String("scripts"))
            throw std::runtime_error("The scripts case has only the local path");
        if (path == QLatin1String("local") && mode == QLatin1String("attach"))
            throw std::runtime_error("The attach case needs a session path");
        // The renderer draws the same frames on each path: the cases of the
        // renderer have the local path only.
        const bool rendering =
            mode == QLatin1String("shader") || mode == QLatin1String("panes") || mode == QLatin1String("overview");
        if (path != QLatin1String("local") && rendering)
            throw std::runtime_error("The rendering cases have only the local path");
        if (mode != QLatin1String("scripts") && str("child").isEmpty())
            throw std::runtime_error("Missing child");
        if (mode == QLatin1String("transfer")
            && (str("aglow").isEmpty()
                || (str("transfer-data") != QLatin1String("random") && str("transfer-data") != QLatin1String("text"))))
            throw std::runtime_error("The transfer case needs --aglow and --transfer-data random or text");
        const bool accounting = parser.isSet(accountingOption);
        // 720 pixels fit the 75-column rows of fill() at the benchmark font.
        const int width = integer("width", 1920, 720, 7680), height = integer("height", 1080, 480, 4320);
        const int duration = integer("duration", 15, 1, 120), retained = integer("history", 100000, 0, 1000000);
        const int sampleCount = integer("samples", 100, 1, 1000), paneCount = integer("panes", 8, 1, 128);
        // The rows that each pane of the panes and overview cases writes in a second.
        const int rate = integer("rate", 60, 1, 100000);
        // Animation.scroll: the wheel case runs with the scroll eased (1) and
        // with the view moved by whole rows at once (0).
        const bool scrollAnimation = integer("scroll-animation", 1, 0, 1) == 1;
        QJsonObject result{{QStringLiteral("case"), mode},
                           {QStringLiteral("pid"), double(getpid())},
                           {QStringLiteral("path"), path},
                           {QStringLiteral("qt"), QString::fromLatin1(qVersion())},
                           {QStringLiteral("duration_requested_s"), duration}};
        // The font, shaders and animations are fixed here, not left to the
        // defaults, so runs stay comparable with the recorded baselines: those
        // ran with animated cursor, scrolling and splits, and before the
        // event packs (Shaders.overview and the three others) existed.
        // Every event pack is off, so a pack added later does not change the runs.
        QJsonObject noEventShaders;
        for (const QString& key : ShaderEventKeys)
            noEventShaders.insert(key, QString());
        // The shader cases name their packs (--shaders, a Shaders object).
        if (parser.isSet(QStringLiteral("shaders"))) {
            QJsonParseError error{};
            const QJsonObject chosen = QJsonDocument::fromJson(str("shaders").toUtf8(), &error).object();
            if (error.error != QJsonParseError::NoError)
                throw std::runtime_error("--shaders needs a JSON object");
            // A pack that is not found draws nothing, and the case would
            // measure no shader: every pack must be in the library that the
            // window reads, beside the config file.
            const QStringList known = ShaderLibrary(QFileInfo(str("config")).absolutePath()).packIds();
            for (auto it = chosen.begin(); it != chosen.end(); ++it) {
                const QJsonArray refs = it.value().isArray() ? it.value().toArray() : QJsonArray{it.value()};
                for (const auto& ref : refs) {
                    if (!ref.toString().isEmpty() && !known.contains(ref.toString()))
                        throw std::runtime_error("No shader pack " + ref.toString().toStdString());
                }
                noEventShaders.insert(it.key(), it.value());
            }
        }
        // The shader case can measure a script graph: "<script>.<command>",
        // a command of a script in the scripts folder beside the config file.
        const QString graphCommand = str("graph-command");
        if (!graphCommand.isEmpty() && (mode != QLatin1String("shader") || !graphCommand.contains(QLatin1Char('.'))))
            throw std::runtime_error("--graph-command needs the shader case and <script>.<command>");
        QJsonArray features{QStringLiteral("calt"), QStringLiteral("liga")};
        for (int i = 1; i <= 10; ++i)
            features.append(QStringLiteral("ss%1").arg(i, 2, 10, QLatin1Char('0')));
        QJsonObject settings{
            {QStringLiteral("Terminal"),
             QJsonObject{{QStringLiteral("cursorBlink"), mode == QLatin1String("idle-blink")},
                         {QStringLiteral("scrollback"), 1000000},
                         {QStringLiteral("shellIntegration"), QStringLiteral("disabled")},
                         // The transfer case's program gives it: no permission dialog.
                         {QStringLiteral("fileTransferPassword"),
                          mode == QLatin1String("transfer") ? QString::fromLatin1(TransferPassword) : QString()}}},
            {QStringLiteral("Window"),
             QJsonObject{{QStringLiteral("decorations"), false}, {QStringLiteral("tabBar"), QStringLiteral("never")}}},
            {QStringLiteral("Font"),
             QJsonObject{{QStringLiteral("family"), QStringLiteral("Monaspace Neon Var")},
                         {QStringLiteral("size"), 11},
                         {QStringLiteral("features"), features},
                         {QStringLiteral("antialiasing"), QStringLiteral("grayscale")},
                         {QStringLiteral("hinting"), QStringLiteral("light")}}},
            {QStringLiteral("Shaders"), noEventShaders},
            {QStringLiteral("Animation"),
             QJsonObject{{QStringLiteral("cursor"), true},
                         {QStringLiteral("scroll"), scrollAnimation},
                         {QStringLiteral("splits"), true}}},
            {QStringLiteral("Audio"), QJsonObject{{QStringLiteral("enabled"), false}}},
            {QStringLiteral("Scripts"), QJsonObject{{QStringLiteral("enabled"), !graphCommand.isEmpty()}}}};
        // A script graph of the shader case: a key runs the command of the
        // script beside the config file, which makes the graph on the pane.
        if (!graphCommand.isEmpty())
            settings.insert(
                QStringLiteral("Keybinds"),
                QJsonObject{{QStringLiteral("bindings"),
                             QJsonObject{{QStringLiteral("script:") + graphCommand, QStringLiteral("F12")}}}});
        // The history rows that the window keeps of a session pane:
        // Mux.windowHistory, its default unless the runner gives one.
        MuxSettings mux;
        mux.windowHistory = integer("window-history", mux.windowHistory, 0, 1000000);
        settings.insert(QStringLiteral("Mux"), QJsonObject{{QStringLiteral("windowHistory"), mux.windowHistory}});
        result.insert(QStringLiteral("window_history"), mux.windowHistory);
        result.insert(QStringLiteral("settings"), settings);
        // No listening socket: a benchmark takes no launches or control.
        // What the window reads of a session pane, at each phase. Before the
        // application: the client counts into it until it ends.
        MuxClient::FrameStats muxStats;
        std::map<QString, MuxClient::FrameStats> muxAt;
        InstanceSocket socket;
        // Only the scripts beside the config file: no script of the system
        // takes part in a case.
        Application app(socket, str("config"), settings, Application::ScriptDirectories::ConfigOnly);
        struct ResetObserver
        {
            BenchApplication& qt;
            ~ResetObserver()
            {
                qt.measuring = false;
                qt.target = nullptr;
                qt.afterFrame = {};
            }
        } resetObserver{qt};
        WindowOptions options;
        // The pane program of the case: the same one on each path. The
        // scripts case has no output, and keeps cat.
        QStringList program{QStringLiteral("/bin/cat")};
        if (mode.startsWith(QLatin1String("input")))
            program = {QStringLiteral("python3"), str("child"), mode, out};
        else if (mode == QLatin1String("panes") || mode == QLatin1String("overview")) {
            program = {QStringLiteral("python3"), str("child"), QStringLiteral("stream"), QString::number(rate)};
            if (mode == QLatin1String("panes") && parser.isSet(paneAwayOption))
                program.append(QStringLiteral("away"));
        } else if (mode == QLatin1String("image"))
            program = {QStringLiteral("python3"),   str("child"),
                       QStringLiteral("image"),     out,
                       QString::number(ImageWidth), QString::number(ImageHeight)};
        else if (mode == QLatin1String("transfer"))
            program = {QStringLiteral("python3"),
                       str("child"),
                       QStringLiteral("transfer"),
                       out,
                       str("aglow"),
                       QString::number(TransferMib),
                       QString::fromLatin1(TransferPassword),
                       str("transfer-data")};
        else if (mode != QLatin1String("scripts"))
            program = {QStringLiteral("python3"), str("child"), QStringLiteral("fill"), out,
                       QString::number(mode.startsWith(QLatin1String("idle")) ? 0 : retained)};
        if (path == QLatin1String("local")) {
            options.command = program;
        } else {
            // The runner made the session with the program above
            // (`afterglow mux new --detach`) in a daemon of its own: its
            // directories come here, and the user's daemon is never asked.
            const std::string runtime = str("mux-runtime").toStdString(), state = str("mux-state").toStdString();
            if (runtime.empty() || state.empty() || str("mux-session").isEmpty())
                throw std::runtime_error("A session path needs --mux-session, --mux-runtime and --mux-state");
            AfterglowMux::Route route;
            route.sockets = AfterglowProto::muxSockets([&](const char* name) -> const char* {
                if (std::strcmp(name, "XDG_RUNTIME_DIR") == 0)
                    return runtime.c_str();
                if (std::strcmp(name, "XDG_STATE_HOME") == 0)
                    return state.c_str();
                return nullptr;
            });
            if (path == QLatin1String("ssh")) {
                QJsonParseError error{};
                const QJsonArray proxy = QJsonDocument::fromJson(str("proxy").toUtf8(), &error).array();
                if (error.error != QJsonParseError::NoError || proxy.isEmpty())
                    throw std::runtime_error("The ssh path needs --proxy, a JSON array");
                for (const auto& argument : proxy)
                    route.proxy.push_back(argument.toString().toStdString());
                route.host = "localhost";
            }
            QString error;
            // As the application attaches: Terminal.scrollback above.
            options.session =
                MuxClient::attach(str("mux-session"), false, &error, route, mux.eventQueue, mux.windowRows(1000000));
            if (!options.session)
                throw std::runtime_error("Cannot attach the session: " + error.toStdString());
            options.session->setStats(&muxStats);
            if (mode == QLatin1String("attach")) {
                // A window takes the session over, again and again, as
                // `afterglow mux attach` does: the time of the attach call,
                // and the time until the window's terminal has the screen
                // and the history rows that the window keeps. The panes
                // draw nothing: the case measures the way of the session to
                // the window, not the renderer.
                AfterglowVt::TerminalOptions terminal;
                terminal.maxScrollback = 1000000;
                const auto show = [&](const std::shared_ptr<MuxClient>& client) {
                    if (client->layout().panes().size() != 1)
                        throw std::runtime_error("The session has not one pane");
                    auto shown = std::make_unique<Pane>(terminal);
                    shown->showSession(client, client->layout().panes().front());
                    return shown;
                };
                // The replica has the screen of the fill and the rows that it keeps.
                const std::size_t kept = std::min<std::size_t>(mux.windowRows(1000000), std::size_t(retained));
                const auto has = [&](Pane& shown) {
                    const auto [rows, absent] = shown.withTerminal([](AfterglowVt::Terminal& t) {
                        return std::pair{t.primaryScreen().historySize(), t.primaryScreen().absentRows()};
                    });
                    return rows == std::size_t(retained) && rows - absent >= kept
                        && shown.text(AfterglowVt::Terminal::TextScope::Screen)
                               .trimmed()
                               .endsWith(QLatin1String("FILLED"));
                };
                std::unique_ptr<Pane> shown = show(options.session);
                result.insert(QStringLiteral("fill"), fill(shown.get(), out, retained));
                result.insert(QStringLiteral("history_rows"), double(retained));
                // No window: the size that the runner asked for names the case.
                result.insert(QStringLiteral("width"), width);
                result.insert(QStringLiteral("height"), height);
                phase(out, QStringLiteral("before"), accounting);
                result.insert(QStringLiteral("memory_before"), memory());
                phase(out, QStringLiteral("measure"), accounting);
                std::vector<double> attachTimes, shownTimes;
                const double wallStart = nowMs(), cpuStart = cpuMs();
                std::shared_ptr<MuxClient> client = options.session;
                while (nowMs() - wallStart < duration * 1000.0) {
                    const double start = nowMs();
                    std::shared_ptr<MuxClient> next = MuxClient::attach(str("mux-session"), true, &error, route,
                                                                        mux.eventQueue, mux.windowRows(1000000));
                    if (!next)
                        throw std::runtime_error("Cannot attach the session again: " + error.toStdString());
                    attachTimes.push_back(nowMs() - start);
                    std::unique_ptr<Pane> again = show(next);
                    const double deadline = start + 60000;
                    while (!has(*again)) {
                        if (nowMs() > deadline)
                            throw std::runtime_error("The session did not show again");
                        QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
                    }
                    shownTimes.push_back(nowMs() - start);
                    // The window that lost the session goes once it heard so,
                    // as a window does when another shows its session. A
                    // pane that went before would close the session's pane.
                    while (!shown->leftSession()) {
                        if (nowMs() > deadline)
                            throw std::runtime_error("The window did not hear that it lost the session");
                        QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
                    }
                    shown = std::move(again);
                    client = std::move(next);
                    waitMs(100);
                }
                const double wall = nowMs() - wallStart, cpu = cpuMs() - cpuStart;
                result.insert(QStringLiteral("wall_ms"), wall);
                result.insert(QStringLiteral("cpu_ms"), cpu);
                result.insert(QStringLiteral("cpu_percent_one_core"), 100 * cpu / wall);
                result.insert(QStringLiteral("attach"), distribution(attachTimes));
                result.insert(QStringLiteral("attach_to_screen"), distribution(shownTimes));
                result.insert(QStringLiteral("operations"), int(attachTimes.size()));
                result.insert(QStringLiteral("frame_service"), distribution({}));
                result.insert(QStringLiteral("memory_after"), memory());
                phase(out, QStringLiteral("done"), accounting);
                shown.reset();
                client.reset();
                options.session.reset();
                save(out, result);
                return 0;
            }
        }
        // The window's own start: its renderer, its chrome and the shader
        // packs that it compiles, before its first frame.
        const double windowStart = nowMs();
        auto* window = app.newWindow(options);
        result.insert(QStringLiteral("window_new_ms"), nowMs() - windowStart);
        result.insert(QStringLiteral("window_new_monotonic_ms"), windowStart);
        qt.target = window;
        window->setGpuTimingEnabled(true);
        window->resize(width, height);
        window->show();
        waitMs(2000);
        if (!window->isExposed())
            throw std::runtime_error("Benchmark window is not exposed");
        if (window->size() != QSize(width, height))
            throw std::runtime_error(QStringLiteral("Compositor changed %1x%2 to %3x%4")
                                         .arg(width)
                                         .arg(height)
                                         .arg(window->width())
                                         .arg(window->height())
                                         .toStdString());
        auto* pane = window->focusedPane();
        if (!pane || pane->isHeld())
            throw std::runtime_error("Child did not start");
        // On CLOCK_MONOTONIC, as the runner's start of the process.
        result.insert(QStringLiteral("first_frame_monotonic_ms"), qt.firstFrame);
        result.insert(QStringLiteral("width"), window->width());
        result.insert(QStringLiteral("height"), window->height());
        result.insert(QStringLiteral("dpr"), window->devicePixelRatio());
        result.insert(QStringLiteral("refresh_hz"), window->screen()->refreshRate());
        if (mode == QLatin1String("panes") || mode == QLatin1String("overview")) {
            // The panes case splits one tab into --panes panes, each time the
            // pane with the most room along its longer side, so the panes make
            // a grid. The overview case puts the panes in 4 tabs.
            const int tabs = mode == QLatin1String("overview") ? std::min(4, paneCount) : 1;
            PaneLaunchOptions launch;
            launch.command = program;
            for (int tab = 0; tab < tabs; ++tab) {
                Pane* first = pane;
                QString error;
                if (tab > 0 && !(first = window->openTab(launch, &error)))
                    throw std::runtime_error("Cannot open a tab: " + error.toStdString());
                std::vector<Pane*> inTab{first};
                const int count = paneCount / tabs + (tab < paneCount % tabs ? 1 : 0);
                while (int(inTab.size()) < count) {
                    // A cell is about twice as high as it is wide.
                    const auto room = [](const Pane* p) {
                        return std::max(p->cols(), 2 * p->rows());
                    };
                    Pane* largest = *std::max_element(inTab.begin(), inTab.end(), [&](Pane* a, Pane* b) {
                        return room(a) < room(b);
                    });
                    const auto direction = largest->cols() >= 2 * largest->rows() ? SplitTree::Direction::Right
                                                                                  : SplitTree::Direction::Down;
                    Pane* added = window->splitPane(largest, direction, launch, &error);
                    if (!added)
                        throw std::runtime_error("Cannot split a pane: " + error.toStdString());
                    inTab.push_back(added);
                    // The split lays the panes out in the next frame.
                    waitMs(50);
                }
            }
            if (tabs > 1)
                window->runAction(pane, Action::NextTab);
            waitMs(1000);
            pane = window->focusedPane();
        }
        result.insert(QStringLiteral("cols"), pane->cols());
        result.insert(QStringLiteral("rows"), pane->rows());
        if (!graphCommand.isEmpty()) {
            // F12, the key of the binding, runs the command. The graph compiles on
            // the worker and joins its chain before the measurement.
            QKeyEvent press(QEvent::KeyPress, Qt::Key_F12, Qt::NoModifier);
            QCoreApplication::sendEvent(window, &press);
            QKeyEvent release(QEvent::KeyRelease, Qt::Key_F12, Qt::NoModifier);
            QCoreApplication::sendEvent(window, &release);
            waitMs(5000);
            result.insert(QStringLiteral("graph_command"), graphCommand);
        }
        if (mode.startsWith(QLatin1String("idle"))) {
            result.insert(QStringLiteral("fill"), fill(pane, out, 0));
            window->requestUpdate();
            waitMs(1000);
        }
        phase(out, QStringLiteral("before"), accounting);
        muxAt[QStringLiteral("before")] = muxStats;
        result.insert(QStringLiteral("memory_before"), memory());
        if (mode == QLatin1String("history") || mode == QLatin1String("scroll") || mode == QLatin1String("wheel")
            || mode == QLatin1String("resize") || mode == QLatin1String("shader")) {
            const QJsonObject filled = fill(pane, out, retained);
            result.insert(QStringLiteral("fill"), filled);
            result.insert(QStringLiteral("history_fill_ms"), filled.value(QStringLiteral("window_ms")));
            // The wheel scrolls from the middle of the history: on a session
            // path, rows that the window does not keep (Mux.windowHistory).
            if (mode == QLatin1String("wheel"))
                pane->scrollHistory(0.5);
            window->requestUpdate();
            waitMs(1000);
            result.insert(QStringLiteral("history_rows"), double(retained));
        }
        phase(out, QStringLiteral("measure"), accounting);
        muxAt[QStringLiteral("measure")] = muxStats;
        const double wallStart = nowMs(), cpuStart = cpuMs();
        qt.measuring = true;
        QTimer driver;
        driver.setTimerType(Qt::PreciseTimer);
        int operations = 0;
        std::vector<double> operationTimes, inputTimes;
        int received = 0;
        // Frames that showed rows that the window had not got from the
        // daemon yet (Pane::framesWithAbsentRows()).
        const std::uint64_t absentBefore = pane->framesWithAbsentRows();
        // The frames that the overview was open for (overview case).
        std::vector<double> overviewFrames;
        // The GPU times of frames that the overview was open for.
        std::vector<double> overviewGpu;
        int overviewRefused = 0;
        if (mode == QLatin1String("scroll") || mode == QLatin1String("shader")) {
            // The shader case scrolls as the scroll case does, so that each
            // frame has new rows for the packs to draw over.
            QObject::connect(&driver, &QTimer::timeout, [&] {
                const double start = nowMs();
                // Repeated scrollbar traversal, including near-oldest and newest rows.
                pane->scrollHistory(double((operations * 37) % 1000) / 1000.0);
                window->requestUpdate();
                ++operations;
                operationTimes.push_back(nowMs() - start);
            });
            driver.start(16);
            waitMs(duration * 1000);
        } else if (mode == QLatin1String("wheel")) {
            // The rows of history that the view showed before each request.
            const auto offset = [&] {
                return double(pane->readTerminal([](const AfterglowVt::Terminal& t) {
                    return t.screen().viewportOffset();
                }));
            };
            // By the kind of second (a notch or 10 notches a request, up or
            // down): the rows that the view moved in it, and the rows that the
            // view was behind the requests at its end. An eased view moves
            // the rows of its second less the change in how far behind it is.
            std::array<std::vector<double>, 4> moved, behind;
            double phaseStart = offset(), requested = phaseStart;
            const QPointF at(window->width() / 2.0, window->height() / 2.0);
            QObject::connect(&driver, &QTimer::timeout, [&] {
                const double start = nowMs();
                // Each second in turn: a wheel event of 1 notch (3 rows,
                // Terminal.scrollLines) a request, of 10 notches (a flick),
                // then the same down. The events take the window's path of a
                // real wheel, with Animation.scroll.
                const int phase = (operations / 62) % 4;
                if (operations > 0 && operations % 62 == 0) {
                    const double now = offset();
                    const int ended = (phase + 3) % 4;
                    moved[ended].push_back(now - phaseStart);
                    behind[ended].push_back(ended < 2 ? requested - now : now - requested);
                    phaseStart = now;
                }
                const int notches = phase % 2 == 0 ? 1 : 10;
                requested += (phase < 2 ? 3.0 : -3.0) * notches;
                QWheelEvent wheel(at, window->mapToGlobal(at), QPoint(), QPoint(0, (phase < 2 ? 120 : -120) * notches),
                                  Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
                QCoreApplication::sendEvent(window, &wheel);
                ++operations;
                operationTimes.push_back(nowMs() - start);
            });
            driver.start(16);
            waitMs(duration * 1000);
            driver.stop();
            const auto summary = [](const std::vector<double>& values) {
                QJsonArray samples;
                for (double v : values)
                    samples.append(v);
                const double sum = std::accumulate(values.begin(), values.end(), 0.0);
                return QJsonObject{{QStringLiteral("count"), int(values.size())},
                                   {QStringLiteral("mean"), values.empty() ? 0.0 : sum / values.size()},
                                   {QStringLiteral("samples"), samples}};
            };
            // Each second asks for 186 rows (notches) or 1,860 (flicks).
            const char* kinds[] = {"notch_up", "flick_up", "notch_down", "flick_down"};
            QJsonObject rows, rowsBehind;
            for (std::size_t i = 0; i < moved.size(); ++i) {
                rows.insert(QLatin1String(kinds[i]), summary(moved[i]));
                rowsBehind.insert(QLatin1String(kinds[i]), summary(behind[i]));
            }
            result.insert(QStringLiteral("wheel_rows_per_second"), rows);
            result.insert(QStringLiteral("wheel_rows_behind"), rowsBehind);
            result.insert(QStringLiteral("scroll_animation"), scrollAnimation);
        } else if (mode == QLatin1String("panes")) {
            // The panes write their rows: the window draws what they change.
            waitMs(duration * 1000);
        } else if (mode == QLatin1String("image") || mode == QLatin1String("transfer")) {
            // The pane program starts its images or transfers now, and
            // times them itself (<output>.child.json).
            QFile go(out + QStringLiteral(".go"));
            if (!go.open(QIODevice::WriteOnly))
                throw std::runtime_error("Cannot start the pane program");
            go.close();
            waitMs(duration * 1000);
        } else if (mode == QLatin1String("overview")) {
            // Every 200 ms in turn: open the overview, move the highlight to
            // the next card 6 times, close it.
            // The GPU time that a frame reads is that of a frame that the GPU
            // finished before it, up to two frames back: an overview frame's
            // once the overview was open for three frames.
            int openFrames = 0;
            std::size_t gpuSeen = qt.gpu.size();
            qt.afterFrame = [&] {
                openFrames = window->overviewOpen() ? openFrames + 1 : 0;
                if (openFrames > 0)
                    overviewFrames.push_back(qt.frames.back());
                if (openFrames >= 3 && qt.gpu.size() > gpuSeen)
                    overviewGpu.push_back(qt.gpu.back());
                gpuSeen = qt.gpu.size();
            };
            QObject::connect(&driver, &QTimer::timeout, [&] {
                const double start = nowMs();
                const int step = operations % 8;
                if (step == 0) {
                    // No exception through the event loop: the case checks after it.
                    if (!window->openOverview())
                        ++overviewRefused;
                } else {
                    const int code = step == 7 ? int(Qt::Key_Escape) : int(Qt::Key_Tab);
                    QKeyEvent press(QEvent::KeyPress, code, Qt::NoModifier);
                    QCoreApplication::sendEvent(window, &press);
                    QKeyEvent release(QEvent::KeyRelease, code, Qt::NoModifier);
                    QCoreApplication::sendEvent(window, &release);
                }
                ++operations;
                operationTimes.push_back(nowMs() - start);
            });
            driver.start(200);
            waitMs(duration * 1000);
            qt.afterFrame = {};
            if (overviewRefused)
                throw std::runtime_error("The overview did not open");
        } else if (mode == QLatin1String("resize")) {
            QObject::connect(&driver, &QTimer::timeout, [&] {
                const double start = nowMs();
                const int step = operations % 20, delta = (step <= 10 ? step : 20 - step) * 16;
                window->resize(width - delta, height - delta / 2);
                ++operations;
                operationTimes.push_back(nowMs() - start);
            });
            driver.start(50);
            waitMs(duration * 1000);
        } else if (mode.startsWith(QLatin1String("input"))) {
            // Each sample has its times from the Return key: when the window
            // heard of the change (the pane's contentChanged, with the
            // acknowledgement in the terminal's first row) and when a frame
            // with it was submitted. The pane program adds when it read the
            // Return key and when it wrote the acknowledgement.
            struct Sample
            {
                QString ack;
                double sent = 0, content = -1, sinceFrame = -1, submitted = -1;
            };
            std::vector<Sample> samples;
            QString pending;
            QEventLoop loop;
            QTimer deadline;
            deadline.setSingleShot(true);
            QObject::connect(&deadline, &QTimer::timeout, &loop, &QEventLoop::quit);
            const QMetaObject::Connection contentWatch = QObject::connect(pane, &Pane::contentChanged, [&] {
                if (pending.isEmpty() || samples.back().content >= 0)
                    return;
                const QString first = pane->withTerminal([](AfterglowVt::Terminal& t) {
                    QString text;
                    for (const auto& cell : t.screen().row(0).cells)
                        text += QChar(ushort(cell.codepoint()));
                    return text;
                });
                if (!first.contains(pending))
                    return;
                Sample& s = samples.back();
                s.content = nowMs() - s.sent;
                if (qt.previous != 0)
                    s.sinceFrame = s.sent + s.content - qt.previous;
            });
            qt.afterFrame = [&] {
                if (pending.isEmpty())
                    return;
                const auto& snapshot = pane->snapshot();
                QString first;
                for (int i = 0; i < snapshot.cols && i < int(snapshot.cells.size()); ++i)
                    first += QChar(ushort(snapshot.cells[i].cp));
                if (first.contains(pending)) {
                    samples.back().submitted = nowMs() - samples.back().sent;
                    pending.clear();
                    ++received;
                    if (received == sampleCount)
                        loop.quit();
                    else
                        driver.start();
                }
            };
            // A fixed request period that is a multiple of the display's
            // frame interval (100 ms at 60 Hz) puts every request at the same
            // phase of the frames, and the result then depends on the phase
            // that one run happened to start at. The next request goes 80 ms
            // after the last frame, plus a random part of one frame interval.
            const double refresh = window->screen()->refreshRate();
            const double frameInterval = refresh > 0 ? 1000.0 / refresh : 1000.0 / 60;
            std::mt19937 rng(1);
            std::uniform_real_distribution<double> jitter(0, frameInterval);
            driver.setSingleShot(true);
            QObject::connect(&driver, &QTimer::timeout, [&] {
                ++operations;
                pending = QStringLiteral("ACK%1").arg(operations, 6, 10, QLatin1Char('0'));
                for (QChar ch : pending)
                    key(window, QString(ch));
                samples.push_back({pending, nowMs()});
                // The program acts on the Return key, so the times start here.
                key(window, QStringLiteral("\r"));
                driver.setInterval(int(std::lround(80 + jitter(rng))));
            });
            driver.start(int(std::lround(80 + jitter(rng))));
            deadline.start(sampleCount * int(100 + frameInterval) + 30000);
            loop.exec();
            qt.afterFrame = {};
            QObject::disconnect(contentWatch);
            if (received != sampleCount)
                throw std::runtime_error("Input acknowledgements timed out");
            // The pane program logs "ACK read written" for each request, in
            // CLOCK_MONOTONIC seconds, after it wrote the acknowledgement.
            std::map<QString, std::pair<double, double>> program;
            const QString acks = out + QStringLiteral(".acks");
            for (int tries = 0; tries < 100 && program.size() < samples.size(); ++tries) {
                program.clear();
                QFile log(acks);
                if (log.open(QIODevice::ReadOnly)) {
                    for (const auto& line : log.readAll().split('\n')) {
                        const auto parts = line.split(' ');
                        if (parts.size() == 3)
                            program[QString::fromLatin1(parts[0])] = {parts[1].toDouble() * 1000,
                                                                      parts[2].toDouble() * 1000};
                    }
                }
                if (program.size() < samples.size())
                    waitMs(20);
            }
            std::vector<double> keyToProgram, programToContent, programTime, keyToContent, contentToSubmitted,
                sinceFrame;
            for (const Sample& s : samples) {
                inputTimes.push_back(s.submitted);
                if (s.content >= 0) {
                    keyToContent.push_back(s.content);
                    contentToSubmitted.push_back(s.submitted - s.content);
                }
                if (s.sinceFrame >= 0)
                    sinceFrame.push_back(s.sinceFrame);
                const auto times = program.find(s.ack);
                if (times == program.end())
                    continue;
                keyToProgram.push_back(times->second.first - s.sent);
                programTime.push_back(times->second.second - times->second.first);
                if (s.content >= 0)
                    programToContent.push_back(s.sent + s.content - times->second.second);
            }
            if (keyToProgram.size() != samples.size())
                throw std::runtime_error("The pane program did not log every acknowledgement");
            // A frame that started before the pane's notice can show the
            // acknowledgement: the renderer reads the terminal, which the
            // PTY reader thread fed. Those samples have no content time.
            result.insert(QStringLiteral("input_shown_before_notice"), int(samples.size() - keyToContent.size()));
            result.insert(QStringLiteral("input_to_submitted_snapshot"), distribution(inputTimes));
            result.insert(QStringLiteral("input_key_to_program"), distribution(keyToProgram));
            result.insert(QStringLiteral("input_program"), distribution(programTime));
            result.insert(QStringLiteral("input_program_to_content"), distribution(programToContent));
            result.insert(QStringLiteral("input_key_to_content"), distribution(keyToContent));
            result.insert(QStringLiteral("input_content_to_submitted"), distribution(contentToSubmitted));
            result.insert(QStringLiteral("input_content_since_frame"), distribution(sinceFrame));
            result.insert(QStringLiteral("frame_interval_nominal_ms"), frameInterval);
            result.insert(QStringLiteral("output_target_bytes_per_second"),
                          mode == QLatin1String("input-load")        ? 4194304
                              : mode == QLatin1String("input-flood") ? -1
                                                                     : 0);
        } else if (mode == QLatin1String("scripts")) {
            const QString scriptDir = QFileInfo(str("config")).absolutePath() + QStringLiteral("/benchmark-scripts");
            QDir().mkpath(scriptDir);
            QFile source(str("repo") + QStringLiteral("/examples/phosphor/scripts/phosphor.luau"));
            if (!source.open(QIODevice::ReadOnly))
                throw std::runtime_error("Cannot read Phosphor script");
            QByteArray scriptSource = source.readAll();
            const QByteArray marker("return script");
            const auto index = scriptSource.lastIndexOf(marker);
            if (index < 0)
                throw std::runtime_error("Missing script export");
            scriptSource.insert(index,
                                "local measured = script.on_command_finished\n"
                                "script.on_command_finished = function(ev) measured(ev); return nil end\n");
            QFile dest(scriptDir + QStringLiteral("/phosphor.luau"));
            if (!dest.open(QIODevice::WriteOnly) || dest.write(scriptSource) != scriptSource.size())
                throw std::runtime_error("Cannot copy Phosphor script");
            dest.close();
            QVariantList panes;
            for (int i = 1; i <= paneCount; ++i)
                panes << QVariantMap{{QStringLiteral("id"), i},
                                     {QStringLiteral("tab_id"), 1},
                                     {QStringLiteral("window"), 1},
                                     {QStringLiteral("command"), QStringLiteral("")}};
            const QVariantMap state{{QStringLiteral("version"), 1},
                                    {QStringLiteral("panes"), panes},
                                    {QStringLiteral("active_pane"), 1},
                                    {QStringLiteral("active_tab"), 1},
                                    {QStringLiteral("active_window"), 1}};
            ScriptHost::Callbacks callbacks;
            callbacks.state = [&] {
                return state;
            };
            callbacks.paneInfo = [&](quint32 id) {
                return panes.value(int(id) - 1).toMap();
            };
            callbacks.apply = [](const QVariantMap&) {
                return ScriptHost::EffectResult{};
            };
            ScriptHost host(callbacks);
            host.setSearchPaths({scriptDir});
            // The load: the VM, the prelude and the script's own top level.
            const double loadStart = nowMs();
            host.setEnabled(true);
            result.insert(QStringLiteral("script_load_ms"), nowMs() - loadStart);
            if (host.scriptIds() != QStringList{QStringLiteral("phosphor")})
                throw std::runtime_error("Phosphor script did not load");
            // Execute the real callback, but discard returned effects to isolate VM time.
            // The host runs at most MaxCallbacksPerSecond callbacks of a script
            // in a second and drops the others: the calls come at 60 a second,
            // for the duration of the case, and each one must have run.
            constexpr int CallsPerSecond = 60;
            static_assert(CallsPerSecond < ScriptHost::MaxCallbacksPerSecond);
            const int calls = duration * CallsPerSecond;
            quint64 ran = host.diagnostics().first().toMap().value(QStringLiteral("calls")).toULongLong();
            QElapsedTimer pace;
            pace.start();
            for (int i = 0; i < calls; ++i) {
                if (const qint64 wait = qint64(i) * 1000 / CallsPerSecond - pace.elapsed(); wait > 0)
                    QThread::msleep(static_cast<unsigned long>(wait));
                host.dispatch(QStringLiteral("on_command_finished"), 1,
                              {{QStringLiteral("exit_code"), 0}, {QStringLiteral("duration_ms"), 2000}});
                const auto diag = host.diagnostics().first().toMap();
                if (diag.value(QStringLiteral("handler_errors")).toULongLong() != 0
                    || host.isDisabled(QStringLiteral("phosphor")))
                    throw std::runtime_error("Script callback failed");
                if (diag.value(QStringLiteral("calls")).toULongLong() != ++ran)
                    throw std::runtime_error("The script host dropped a callback");
                operationTimes.push_back(diag.value(QStringLiteral("last_call_ms")).toDouble());
            }
            result.insert(QStringLiteral("script_diagnostics"), QJsonArray::fromVariantList(host.diagnostics()));
            result.insert(QStringLiteral("snapshot_panes"), paneCount);
            operations = calls;
        } else
            waitMs(duration * 1000);
        driver.stop();
        qt.measuring = false;
        const double wall = nowMs() - wallStart, cpu = cpuMs() - cpuStart;
        result.insert(QStringLiteral("wall_ms"), wall);
        result.insert(QStringLiteral("cpu_ms"), cpu);
        result.insert(QStringLiteral("cpu_percent_one_core"), 100 * cpu / wall);
        result.insert(QStringLiteral("frame_service"), distribution(qt.frames));
        if (mode == QLatin1String("overview")) {
            result.insert(QStringLiteral("overview_frame_service"), distribution(overviewFrames));
            result.insert(QStringLiteral("overview_gpu_elapsed"), distribution(overviewGpu));
        }
        if (rendering)
            result.insert(QStringLiteral("panes"), paneCount);
        result.insert(QStringLiteral("frames_with_absent_rows"), double(pane->framesWithAbsentRows() - absentBefore));
        result.insert(QStringLiteral("terminal_gpu_elapsed"), distribution(qt.gpu));
        result.insert(QStringLiteral("frame_intervals"), distribution(qt.intervals));
        result.insert(QStringLiteral("submitted_frame_sizes"), qt.frameSizes);
        result.insert(QStringLiteral("operation"), distribution(operationTimes));
        result.insert(QStringLiteral("operations"), operations);
        result.insert(QStringLiteral("memory_after"), memory());
        phase(out, QStringLiteral("done"), accounting);
        if (path != QLatin1String("local")) {
            muxAt[QStringLiteral("done")] = muxStats;
            // Before the measurement (the history of the fill cases) and in it.
            const auto delta = [&](const QString& first, const QString& last) {
                const MuxClient::FrameStats &a = muxAt[first], &b = muxAt[last];
                const double frames = double(b.frames - a.frames), bytes = double(b.bytes - a.bytes);
                return QJsonObject{{QStringLiteral("frames"), frames},
                                   {QStringLiteral("bytes"), bytes},
                                   {QStringLiteral("reads"), double(b.reads - a.reads)},
                                   {QStringLiteral("apply_ms"), double(b.applyNs - a.applyNs) / 1e6},
                                   {QStringLiteral("bytes_per_frame"), frames > 0 ? bytes / frames : 0.0}};
            };
            QJsonObject measured = delta(QStringLiteral("measure"), QStringLiteral("done"));
            measured.insert(QStringLiteral("frames_per_s"),
                            wall > 0 ? measured.value(QStringLiteral("frames")).toDouble() * 1000 / wall : 0.0);
            result.insert(QStringLiteral("mux_window"),
                          QJsonObject{{QStringLiteral("before_measure"),
                                       delta(QStringLiteral("before"), QStringLiteral("measure"))},
                                      {QStringLiteral("measure_done"), measured}});
        }
        save(out, result);
        qt.target = nullptr;
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
