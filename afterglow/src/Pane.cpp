// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "Pane.h"

#include "app/RestoreStore.h"

#include "desktop/UploadArchive.h"
#include "desktop/Download.h"
#include "desktop/FileTransfer.h"
#include "desktop/DragDrop.h"
#include "desktop/Accessibility.h"
#include "desktop/PathLinks.h"
#include "DockArea.h" // IWYU pragma: keep (~Pane deletes the docks: unique_ptr needs the type)
#include "ProgramImages.h"

#include <atomic>
#include <ImageDecoder.h>
#include "PaneLaunch.h"
#include "PaneOverlay.h"
#include "mux/MuxClient.h"

#include "MuxHost.h"

#include "app/InstanceSocket.h"
#include "app/NotificationCenter.h"
#include "config/Theme.h"

#include <AfterglowVt/Unicode.h>
#include <PhosphorShaders/BaseUniforms.h>

#include <QByteArray>
#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QSysInfo>
#include <QThread>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <chrono>
#include <QLoggingCategory>

#include <utility>

#include <pwd.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <sys/wait.h>
#include <QFutureWatcher>
#include <QtConcurrentRun>

Q_LOGGING_CATEGORY(lcPane, "afterglow.pane", QtInfoMsg)
Q_LOGGING_CATEGORY(lcPty, "afterglow.pty", QtInfoMsg)

namespace Afterglow {

// Pane.h declares MuxRelease without its values: m_sessionRelease{} is this one.
static_assert(MuxRelease{} == MuxRelease::Pane);

namespace {
constexpr int InitialCols = 80;
constexpr int InitialRows = 24;
/// How long synchronized output may hold a frame before we draw anyway.
constexpr qint64 SyncTimeoutMs = 1000;
/// How long updates that follow each other may hold frames together: a
/// program that is always inside one when a frame is due still shows.
constexpr qint64 SyncHoldLimitMs = 2 * SyncTimeoutMs;
/// How long to keep the last frame while the shell repaints a resized prompt.
constexpr qint64 PromptRedrawTimeoutMs = 150;
} // namespace

namespace {
std::atomic<quint32> s_nextPaneId{1};
}

Pane::Pane(const AfterglowVt::TerminalOptions& options, QObject* parent)
    : QObject(parent)
    , m_id(s_nextPaneId++)
    , m_terminal(InitialCols, InitialRows, *this, options)
    , m_stopDecode(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK))
{
    qRegisterMetaType<AfterglowVt::NotificationRequest>();
    qRegisterMetaType<AfterglowVt::ClipboardRequest>();
    m_animationTimer.setSingleShot(true);
    m_animationTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_animationTimer, &QTimer::timeout, this, &Pane::tickAnimations);
    m_silenceTimer.setSingleShot(true);
    connect(&m_silenceTimer, &QTimer::timeout, this, [this] {
        Q_EMIT silenceReached(m_silenceMs);
    });
}

Pane::~Pane()
{
    // Its overlay answers "cancelled" while this pane is whole, and its
    // program gets SIGHUP. It is a child, which ~QObject would free only
    // after the rest of the pane is gone.
    if (m_overlay) {
        const std::unique_ptr<PaneOverlay> overlay(m_overlay);
    }
    if (m_searchJob)
        m_searchJob->cancelled = true;
    // A decode that runs ends at once, and so does each one after it.
    if (m_stopDecode.valid()) {
        const std::uint64_t one = 1;
        (void)!::write(m_stopDecode.get(), &one, sizeof one);
    }
    // Stop the pty thread before the terminal it feeds goes away. A thread
    // that paused its output for a download stops too.
    if (m_pty)
        m_pty->stop();
    // A download that streams loses its part file; the writers of those
    // that finished end their renames. The pane does not wait for the disk
    // (DownloadFile::release). Without m_mutex, which a writer takes to
    // report, and while m_pty is whole: a writer resumes it until then.
    std::unique_ptr<DownloadFile> open;
    std::vector<std::pair<quint64, std::unique_ptr<DownloadFile>>> ending;
    {
        std::lock_guard lock(m_mutex);
        open = std::move(m_download);
        ending = std::move(m_endingDownloads);
    }
    // A session pane goes while its program runs on (a detach, another
    // window that took the session, a break out): nothing else tells the
    // user that the file was not saved.
    if (open && m_session) {
        NotificationCenter::instance().showNotice(
            nullptr, tr("Download not saved"),
            tr("%1: the pane left this window before the whole file came.").arg(open->target()));
    }
    DownloadFile::release(std::move(open));
    for (auto& entry : ending)
        DownloadFile::release(std::move(entry.second));
    m_dragDrop.reset();
    m_transferQueue.store(nullptr);
    m_fileTransfers.reset();
    m_pty.reset();
    // A session pane that the user closes ends its program, or its session,
    // or leaves it running (windowCloseRelease): the window said which. One that
    // the session left ends nothing. The frames that it took before go back
    // to the daemon's credit: a pane that runs on still sends its frames,
    // which go nowhere.
    sessionFramesDrawn();
    if (m_session)
        m_session->release(m_sessionPane, m_sessionGone ? MuxRelease::Nothing : m_sessionRelease);
    for (const auto& dock : m_docks)
        releaseDockAccessibility(dock.get());
}

bool Pane::start(AfterglowPty::SpawnOptions opts, const QString& term, int cols, int rows, int cellWidth,
                 int cellHeight, QString* error)
{
    // Size the terminal before the shell starts: programs run from the shell's
    // startup (fastfetch drawing its logo with kitty graphics) query the cell
    // size immediately, and a zero answer makes them fall back to text.
    {
        std::lock_guard lock(m_mutex);
        m_terminal.resize(cols, rows, cellWidth, cellHeight);
    }
    // Lets `afterglow ctl` run in the pane act on that pane by default: always
    // ours. An overlay's program acts on the pane it runs over.
    AfterglowPty::setVariable(opts, "AFTERGLOW_PANE_ID", std::to_string(m_overlayHost ? m_overlayHost->id() : m_id));
    // Marks the overlay's own terminal: an `afterglow ssh` there gets an
    // OSC 24569 answer of its own, apart from the pane's (RemoteSockets).
    if (m_overlayHost)
        AfterglowPty::setVariable(opts, "AFTERGLOW_OVERLAY", "1");
    else
        AfterglowPty::unsetVariable(opts, "AFTERGLOW_OVERLAY");
    // Only the daemon sets it, for a program of its session: one that a
    // launch's env gave a pane of the window would send `afterglow ctl` and
    // `afterglow mux detach` to a session that holds another pane of that ID.
    AfterglowPty::unsetVariable(opts, "AFTERGLOW_SESSION");
    // The pane ID means something only to this process: `afterglow ctl` in a
    // second instance's pane must reach that instance, not the first.
    if (const QString socket = InstanceSocket::processPath(); !socket.isEmpty()) {
        AfterglowPty::setVariable(opts, "AFTERGLOW_SOCKET", QFile::encodeName(socket).toStdString());
    } else {
        AfterglowPty::unsetVariable(opts, "AFTERGLOW_SOCKET");
    }
    opts.cols = cols;
    opts.rows = rows;
    opts.pixelWidth = cols * cellWidth;
    opts.pixelHeight = rows * cellHeight;
    offerTerminalEnvironment(opts, term);
    std::string err;
    opts.deferStart = true;
    if (m_pty)
        m_pty->stop();
    m_pty = AfterglowPty::Pty::spawn(std::move(opts), *this, &err);
    // Once for the process: with no user manager, every pane would say the
    // same. The pane starts as without a scope.
    if (m_pty && !m_pty->scopeWarning().empty()) {
        static std::atomic_flag warned;
        if (!warned.test_and_set())
            qCWarning(lcPty) << "the panes start with no systemd scope of their own (Terminal.paneScopes):"
                             << QString::fromStdString(m_pty->scopeWarning());
    }
    if (m_pty && !m_pty->start(&err)) {
        m_pty->stop();
        m_pty.reset();
    }
    if (!m_pty && error) {
        *error = QString::fromStdString(err);
    }
    return m_pty != nullptr;
}

bool Pane::restoreText(const QByteArray& state, const QString& note, QString* error)
{
    const auto lock = lockTerminal();
    bool read = true;
    if (!state.isEmpty() && !applyPaneState(m_terminal, state, error)) {
        // A part that read is no text to keep: the note alone, on a clean screen.
        m_terminal.feed("\x1b[H\x1b[2J\x1b[3J");
        read = false;
    }
    // The main screen, and no mode of the program that drew the text (DECSTR
    // keeps the text): the shell starts on the next line.
    std::string after = "\x1b[?1049l\x1b[!p";
    if (m_terminal.screen().cursor.x != 0)
        after += "\r\n";
    if (!note.isEmpty())
        after += "\x1b[2m" + note.toStdString() + "\x1b[0m\r\n";
    m_terminal.feed(after);
    return read;
}

void Pane::setOptions(const AfterglowVt::TerminalOptions& options)
{
    const auto lock = lockTerminal();
    // A session pane's colors, cursor and modes are the session's, which
    // its frames carry once the daemon applied the options too.
    if (m_session)
        m_terminal.setViewOptions(options);
    else
        m_terminal.setOptions(options);
    // A shorter scrollback drops rows of the text.
    queueShellCheck();
}

void Pane::resize(int cols, int rows, int cellWidth, int cellHeight)
{
    // A session pane whose session is gone closes once the queued close
    // reaches the window: a resize before then sizes the replica here, as
    // no daemon resizes it any more.
    if (m_session && !m_sessionGone) {
        // The daemon resizes the session's terminal and its PTY. The replica
        // takes the new size with the next frame, so it never shows rows
        // that the program has not drawn for that size. A size that the
        // daemon has already does not go (MuxClient::sendResize).
        m_session->sendResize(m_sessionPane, AfterglowMux::PaneSize{cols, rows, cellWidth, cellHeight});
        return;
    }
    {
        std::lock_guard lock(m_mutex);
        const PendingSize size{cols, rows, cellWidth, cellHeight};
        // The size that the terminal takes: a pending one (applyPendingLocked)
        // is ahead of it.
        const bool same = m_pendingSize ? *m_pendingSize == size
                                        : cols == m_terminal.cols() && rows == m_terminal.rows()
                && cellWidth == m_terminal.cellWidth() && cellHeight == m_terminal.cellHeight();
        if (same)
            return;
        // While the reader thread decodes an image, the terminal is its own:
        // it takes the size, and the PTY with it, at the end of its feed, and
        // its output tells of the change. The window draws the pane at the
        // size it has meanwhile, as it does a session pane until the
        // daemon's frame, and a drag of the window goes on.
        m_pendingSize = size;
        if (m_decoding)
            return;
        applyPendingLocked();
    }
    // A reflow changes the text with no output: a program such as cat draws
    // nothing for the new size. Queued: the window resizes its panes while
    // it lays them out, and the receivers may ask for their text.
    queueShellCheck();
}

void Pane::setVisible(bool visible)
{
    if (visible == m_visible)
        return;
    m_visible = visible;
    std::lock_guard lock(m_mutex);
    // As a size: the reader thread gives the terminal the state at the end
    // of its feed, when the program can hear of it (mode 2033).
    m_pendingVisible = visible;
    if (!m_decoding)
        applyPendingLocked();
}

void Pane::applyPendingLocked()
{
    if (const std::optional<PendingSize> size = std::exchange(m_pendingSize, std::nullopt)) {
        m_terminal.resize(size->cols, size->rows, size->cellWidth, size->cellHeight);
        if (m_pty)
            m_pty->resize(size->cols, size->rows, size->cols * size->cellWidth, size->rows * size->cellHeight);
    }
    if (const std::optional<bool> visible = std::exchange(m_pendingVisible, std::nullopt))
        m_terminal.setVisible(*visible);
}

int Pane::cols() const
{
    std::lock_guard lock(m_mutex);
    return m_terminal.cols();
}

int Pane::rows() const
{
    std::lock_guard lock(m_mutex);
    return m_terminal.rows();
}

bool Pane::sendInput(std::string_view bytes, bool reportFailure)
{
    // A read-only pane refuses with no notice: the user asked for it.
    if (bytes.empty() || m_readOnly || !hasProgram() || m_held.load()) {
        return bytes.empty();
    }
    if (m_scrollOnInput) {
        std::lock_guard lock(m_mutex);
        if (m_terminal.screen().viewportOffset() != 0) {
            m_terminal.resetViewport();
            // The snap shows now, not with the next output: input a program
            // does not echo draws nothing else.
            QMetaObject::invokeMethod(
                this,
                [this] {
                    Q_EMIT contentChanged();
                },
                Qt::QueuedConnection);
            queueShellCheck();
        }
    }
    const bool accepted = writeProgram(bytes);
    if (accepted)
        m_inputFailureReported.store(false);
    else if (reportFailure)
        reportInputFailure();
    return accepted;
}

std::optional<bool> Pane::sendInputAtPrompt(std::string_view bytes, AfterglowVt::ShellState& state)
{
    state = AfterglowVt::ShellState::None;
    if (m_session || bytes.empty() || m_readOnly || !hasProgram() || m_held.load())
        return false;
    // The reader thread feeds the terminal under this lock: the shell stays
    // at its prompt until the bytes went, as MuxPane::inputAtPrompt does.
    std::lock_guard lock(m_mutex);
    state = m_terminal.shellState();
    if (state != AfterglowVt::ShellState::Prompt || m_terminal.shellInput())
        return std::nullopt;
    if (!writeProgram(bytes))
        return false;
    m_inputFailureReported.store(false);
    if (m_scrollOnInput && m_terminal.screen().viewportOffset() != 0) {
        m_terminal.resetViewport();
        QMetaObject::invokeMethod(
            this,
            [this] {
                Q_EMIT contentChanged();
            },
            Qt::QueuedConnection);
        queueShellCheck();
    }
    return true;
}

qint64 Pane::holdRemaining() const
{
    std::lock_guard lock(m_mutex);
    return m_holdDeadline.remainingTime(); // 0 once passed, and for the expired default
}

void Pane::missingPages(const AfterglowVt::Screen& screen, std::size_t first, std::size_t last, std::size_t most,
                        std::vector<std::uint64_t>& pages)
{
    last = std::min(last, screen.absentRows() == 0 ? 0 : screen.absentRows() - 1);
    for (std::size_t index = first; index <= last && index < screen.absentRows() && pages.size() < most;) {
        const std::uint64_t id = screen.rowsDropped() + index;
        const std::uint64_t page = id - id % AfterglowVt::Screen::PageRows;
        if (screen.rowPresent(index)) {
            ++index;
            continue;
        }
        if (std::find(pages.begin(), pages.end(), page) == pages.end())
            pages.push_back(page);
        index = std::size_t(page + AfterglowVt::Screen::PageRows - screen.rowsDropped());
    }
}

void Pane::fetchViewPages()
{
    if (!m_session || m_sessionGone)
        return;
    std::vector<std::uint64_t> pages;
    {
        std::lock_guard lock(m_mutex);
        const AfterglowVt::Screen& screen = m_terminal.primaryScreen();
        const std::size_t absent = screen.absentRows();
        const std::size_t top = screen.viewportTop();
        const std::size_t near = screen.nearRows();
        // The alternate screen shows no history, and a view far below the
        // absent rows needs none of them.
        if (absent == 0 || m_terminal.modes().altScreen || top >= absent + near)
            return;
        const auto seen = std::tuple{top, screen.rowsDropped(), absent, m_terminal.generation()};
        if (seen == m_fetchedFor)
            return;
        m_fetchedFor = seen;
        const std::size_t rows = std::size_t(std::max(1, screen.rows()));
        // The rows that show first, then those above and below them that a
        // scroll shows next.
        missingPages(screen, top, top + rows - 1, AfterglowVt::Screen::MaxPages / 2, pages);
        missingPages(screen, top + rows, top + rows + near - 1, AfterglowVt::Screen::MaxPages / 2, pages);
        missingPages(screen, top - std::min(top, near), top == 0 ? 0 : top - 1, AfterglowVt::Screen::MaxPages / 2,
                     pages);
        std::erase_if(pages, [this](std::uint64_t first) {
            return !m_stateReader.pageWanted(first);
        });
    }
    for (const std::uint64_t first : pages)
        m_session->requestPage(m_sessionPane, first);
}

bool Pane::refreshSnapshot(int extraRows)
{
    // Before the lock: the requests go to the daemon.
    fetchViewPages();
    std::lock_guard lock(m_mutex);
    if (m_terminal.modes().synchronizedOutput && m_snapshotGeneration != ~0ull) {
        // Each update a program begins gets its own timeout: one that ends
        // and the next that begins between two frames must not inherit it.
        if (m_terminal.synchronizedOutputSerial() != m_syncSerial) {
            m_syncSerial = m_terminal.synchronizedOutputSerial();
            m_syncTimer.start();
        }
        if (!m_syncTimer.isValid()) {
            m_syncTimer.start();
        }
        if (!m_syncHoldTimer.isValid()) {
            m_syncHoldTimer.start();
        }
        if (m_syncTimer.elapsed() < SyncTimeoutMs && m_syncHoldTimer.elapsed() < SyncHoldLimitMs) {
            m_holdDeadline.setRemainingTime(
                std::min(SyncTimeoutMs - m_syncTimer.elapsed(), SyncHoldLimitMs - m_syncHoldTimer.elapsed()));
            return false;
        }
    } else {
        m_syncTimer.invalidate();
    }
    // A frame is taken below: the next hold starts its own limit.
    m_syncHoldTimer.invalidate();
    if (m_terminal.promptRedrawPending() && m_snapshotGeneration != ~0ull) {
        // The timer starts with the first resize of a drag and is not
        // restarted by later ones, so a continuous drag still updates.
        if (!m_promptTimer.isValid()) {
            m_promptTimer.start();
        }
        if (m_promptTimer.elapsed() < PromptRedrawTimeoutMs) {
            m_holdDeadline.setRemainingTime(PromptRedrawTimeoutMs - m_promptTimer.elapsed());
            return false;
        }
    } else {
        m_promptTimer.invalidate();
    }
    // History rows of the view that the window does not keep: their pages
    // were asked for when the view moved (fetchViewPages()), and come in
    // about a millisecond from a daemon of this computer. A frame drawn in
    // that time would show them blank: the pane shows its last frame
    // instead, until they come or Mux.historyWait passed since the first
    // frame that found them missing. The wait starts again only after a
    // frame that had all of its rows, so a long scroll waits once.
    if (m_session && !m_sessionGone && !m_terminal.modes().altScreen && m_snapshotGeneration != ~0ull) {
        const AfterglowVt::Screen& screen = m_terminal.screen();
        const std::size_t top = screen.viewportTop();
        if (top < screen.absentRows() && !screen.rowsPresent(top, top + std::size_t(std::max(1, screen.rows())) - 1)) {
            if (!m_historyWait.isValid())
                m_historyWait.start();
            if (m_historyWait.elapsed() < m_historyWaitMs) {
                m_holdDeadline.setRemainingTime(m_historyWaitMs - m_historyWait.elapsed());
                return false;
            }
        } else {
            m_historyWait.invalidate();
        }
    }
    m_holdDeadline = {};
    if (m_session && !m_terminal.modes().altScreen) {
        const AfterglowVt::Screen& screen = m_terminal.screen();
        const std::size_t top = screen.viewportTop();
        if (top < screen.absentRows() && !screen.rowsPresent(top, top + std::size_t(std::max(1, screen.rows())) - 1))
            ++m_framesWithAbsentRows;
    }
    // Animations run only for images the viewport draws, and what ticks them
    // (output, a session pane's frame, their timer, a pane that shows again)
    // does not follow the viewport, so a viewport that moves must tick them
    // again. Queued: the tick takes m_mutex.
    if (const std::size_t top = m_terminal.screen().viewportTop(); top != m_animationViewportTop) {
        m_animationViewportTop = top;
        QMetaObject::invokeMethod(this, &Pane::tickAnimations, Qt::QueuedConnection);
    }
    if (m_terminal.generation() != m_snapshotGeneration || m_selectionSerial != m_snapshotSelectionSerial
        || extraRows != m_snapshotExtraRows) {
        const bool selectionHere = m_selection.active && m_selectionOnAltScreen == m_terminal.modes().altScreen;
        AfterglowRender::SearchHighlight highlight;
        if (m_searchActive && m_searchEpoch == m_terminal.screen().layoutEpoch()
            && m_searchAlt == m_terminal.modes().altScreen) {
            highlight.matches = &m_searchMatches;
            highlight.current = m_searchCurrent;
            highlight.matchColor = m_searchColors.match;
            highlight.currentColor = m_searchColors.current;
            highlight.textColor = m_searchColors.text;
        }
        m_snapshot.capture(m_terminal, selectionHere ? &m_selection : nullptr, highlight, extraRows, false);
        m_snapshotSynced = m_sessionSynced;
        applyPreedit();
        m_snapshot.applyBidi(m_terminal);
        m_snapshotSelectionSerial = m_selectionSerial;
        m_snapshotExtraRows = extraRows;
        qCDebug(lcPane) << "snapshot generation" << m_terminal.generation() << "images" << m_snapshot.images.size();
        m_snapshotGeneration = m_terminal.generation();
    }
    return true;
}

AfterglowRender::PaneSnapshot Pane::takeSnapshot()
{
    std::lock_guard lock(m_mutex);
    m_snapshotGeneration = ~0ull;
    // The move keeps the identity; the snapshot left here takes a new one.
    return std::exchange(m_snapshot, {});
}

AfterglowVt::SelectionPoint Pane::selectionPointAt(int col, int row) const
{
    std::lock_guard lock(m_mutex);
    return pointAt(col, row);
}

AfterglowVt::SelectionPoint Pane::pointAt(int col, int row) const
{
    const AfterglowVt::Screen& scr = m_terminal.screen();
    return {scr.rowsDropped() + scr.viewportTop() + std::size_t(std::clamp(row, 0, scr.rows() - 1)),
            std::clamp(col, 0, scr.cols() - 1)};
}

void Pane::selectAll()
{
    // One lock: the screen that the rows are of is the one the selection
    // is made on.
    std::lock_guard lock(m_mutex);
    const AfterglowVt::Screen& scr = m_terminal.screen();
    startSelectionLocked({scr.rowsDropped(), 0}, AfterglowVt::SelectionMode::Normal, true);
    extendSelectionLocked(
        {scr.rowsDropped() + scr.historySize() + std::size_t(std::max(0, scr.cursor.y)), scr.cols() - 1});
}

void Pane::startSelection(AfterglowVt::SelectionPoint anchor, AfterglowVt::SelectionMode mode, bool activeNow)
{
    std::lock_guard lock(m_mutex);
    startSelectionLocked(anchor, mode, activeNow);
}

void Pane::startSelectionLocked(AfterglowVt::SelectionPoint anchor, AfterglowVt::SelectionMode mode, bool activeNow)
{
    m_selection.start(anchor, mode, m_terminal.screen().layoutEpoch(), activeNow);
    m_selectionOnAltScreen = m_terminal.modes().altScreen;
    ++m_selectionSerial;
}

void Pane::extendSelection(AfterglowVt::SelectionPoint head)
{
    std::lock_guard lock(m_mutex);
    extendSelectionLocked(head);
}

void Pane::extendSelectionLocked(AfterglowVt::SelectionPoint head)
{
    if (head == m_selection.head && m_selection.active) {
        return;
    }
    m_selection.head = head;
    // A plain click becomes a selection once the pointer leaves the first cell.
    if (!m_selection.active && head != m_selection.anchor) {
        m_selection.active = true;
    }
    ++m_selectionSerial;
}

void Pane::clearSelection()
{
    std::lock_guard lock(m_mutex);
    if (m_selection.active) {
        m_selection.active = false;
        ++m_selectionSerial;
    }
}

bool Pane::selectionShown() const
{
    // validFor() checks active first.
    return m_selectionOnAltScreen == m_terminal.modes().altScreen && m_selection.validFor(m_terminal.screen());
}

bool Pane::hasSelection() const
{
    std::lock_guard lock(m_mutex);
    return selectionShown();
}

bool Pane::selectionContains(int col, int row) const
{
    // One lock for the cell and the test: a region scroll between them
    // would move the selection's rows but not the cell's.
    std::lock_guard lock(m_mutex);
    // Copy mode draws its cursor as a selection of one cell. A selection
    // that the mouse made meanwhile is a selection.
    const bool copyCursor =
        m_copyMode && !m_copySelecting && m_selection.anchor == m_copyCursor && m_selection.head == m_copyCursor;
    if (!selectionShown() || copyCursor) {
        return false;
    }
    const AfterglowVt::SelectionPoint point = pointAt(col, row);
    return m_selection.range(m_terminal.screen(), m_terminal.options().wordBoundaries).contains(point.row, point.col);
}

std::pair<std::uint64_t, std::uint64_t> Pane::selectionRowsLocked() const
{
    std::uint64_t first = std::min(m_selection.anchor.row, m_selection.head.row);
    const std::uint64_t last = std::max(m_selection.anchor.row, m_selection.head.row);
    if (first > 0
        && (m_selection.mode == AfterglowVt::SelectionMode::Line
            || m_selection.mode == AfterglowVt::SelectionMode::Word))
        --first;
    return {first, last};
}

void Pane::waitForViewPages()
{
    if (!m_session || m_sessionGone)
        return;
    const auto present = [this] {
        std::lock_guard lock(m_mutex);
        const AfterglowVt::Screen& screen = m_terminal.screen();
        const std::size_t top = screen.viewportTop();
        return m_terminal.modes().altScreen
            || screen.rowsPresent(top, top + std::size_t(std::max(1, screen.rows())) - 1);
    };
    if (present())
        return;
    // Each page that comes can let the next requests go.
    m_session->waitForHostCalls(MuxClient::RefreshWaitMs, [this, &present] {
        fetchViewPages();
        return m_sessionGone || present();
    });
}

QString Pane::selectedText() const
{
    refreshSession();
    std::string text;
    std::optional<AfterglowVt::Selection> absent;
    {
        std::lock_guard lock(m_mutex);
        if (!selectionShown()) {
            return {};
        }
        if (!m_selectionOnAltScreen && rowsAbsentLocked(selectionRowsLocked().first, selectionRowsLocked().second)) {
            absent = m_selection;
        } else {
            text = m_selection.text(m_terminal.screen(), m_terminal.options().wordBoundaries);
        }
    }
    if (absent) {
        // Rows that the window does not keep: the daemon reads them, else
        // the text has blank rows in their places.
        SessionTextRead what;
        what.scope = "selection";
        what.limit = MaxSessionCopy;
        what.selection = *absent;
        if (auto read = sessionText(what)) {
            text = std::move(read->text);
        } else {
            std::lock_guard lock(m_mutex);
            text = m_selection.text(m_terminal.screen(), m_terminal.options().wordBoundaries);
        }
    }
    // The reader thread waits on the lock, and a selection can be megabytes.
    return QString::fromStdString(text);
}

QString Pane::selectedHtml(const QString& fontFamily) const
{
    std::string html;
    {
        std::lock_guard lock(m_mutex);
        if (!selectionShown())
            return {};
        html = m_terminal.selectionHtml(m_selection, m_terminal.options().wordBoundaries, fontFamily.toStdString(),
                                        MaxHtmlCopy);
    }
    // Converted after the lock, as selectedText() does.
    return QString::fromStdString(html);
}

namespace {
/// Scrolls so absolute row @p abs is shown, near the middle when it was off screen.
void revealRow(AfterglowVt::Terminal& t, std::size_t abs)
{
    const AfterglowVt::Screen& scr = t.screen();
    const std::size_t top = scr.viewportTop();
    if (abs >= top && abs < top + std::size_t(scr.rows())) {
        return;
    }
    const long desiredTop = std::max(0L, long(abs) - scr.rows() / 2);
    t.scrollViewport(long(top) - desiredTop);
}
} // namespace

void Pane::beginCopyMode()
{
    std::lock_guard lock(m_mutex);
    const auto& screen = m_terminal.screen();
    m_copyCursor = {
        screen.rowsDropped()
            + (screen.viewportOffset() ? screen.viewportTop() : screen.historySize() + std::size_t(screen.cursor.y)),
        screen.viewportOffset() ? 0 : screen.cursor.x};
    m_copyCursor = AfterglowVt::moveSelectionCursor(screen, m_copyCursor, 0, 0);
    m_copyMode = true;
    m_copySelecting = false;
    m_selection = {};
    m_selection.anchor = m_selection.head = m_copyCursor;
    m_selection.layoutEpoch = screen.layoutEpoch();
    m_selection.active = true;
    m_selectionOnAltScreen = m_terminal.modes().altScreen;
    ++m_selectionSerial;
}
bool Pane::moveCopyCursor(int dx, int dy, int edge)
{
    std::lock_guard lock(m_mutex);
    const auto& screen = m_terminal.screen();
    if (!m_copyMode || !m_selection.validFor(screen) || m_selectionOnAltScreen != m_terminal.modes().altScreen)
        return false;
    if (edge == 1)
        m_copyCursor.col = 0;
    if (edge == 2)
        m_copyCursor.col = screen.cols() - 1;
    if (edge == 3)
        m_copyCursor = {screen.rowsDropped(), 0};
    if (edge == 4)
        m_copyCursor = {screen.rowsDropped() + screen.totalRows() - 1, 0};
    m_copyCursor = AfterglowVt::moveSelectionCursor(screen, m_copyCursor, dx, dy);
    if (!m_copySelecting)
        m_selection.anchor = m_copyCursor;
    m_selection.head = m_copyCursor;
    revealRow(m_terminal, std::size_t(m_copyCursor.row - screen.rowsDropped()));
    ++m_selectionSerial;
    queueShellCheck();
    return true;
}
void Pane::toggleCopySelection(AfterglowVt::SelectionMode mode)
{
    std::lock_guard lock(m_mutex);
    m_copySelecting = !m_copySelecting || m_selection.mode != mode;
    m_selection.start(m_copyCursor, mode, m_selection.layoutEpoch, m_selection.active);
    ++m_selectionSerial;
}
void Pane::endCopyMode()
{
    std::lock_guard lock(m_mutex);
    m_copyMode = false;
    m_copySelecting = false;
    m_selection.active = false;
    ++m_selectionSerial;
}
QVariantMap Pane::historyPosition() const
{
    std::lock_guard lock(m_mutex);
    const auto& screen = m_terminal.screen();
    return {{QStringLiteral("position"), double(screen.viewportTop()) / double(screen.totalRows())},
            {QStringLiteral("size"), double(screen.rows()) / double(screen.totalRows())}};
}
void Pane::scrollHistory(double fraction)
{
    {
        std::lock_guard lock(m_mutex);
        const auto& screen = m_terminal.screen();
        // Rounded: the bottom of the scroll bar is 1 - size, whose product
        // with the row count can fall just short of the live view's top row.
        const long top = std::clamp(std::lround(std::clamp(fraction, 0.0, 1.0) * double(screen.totalRows())), 0L,
                                    long(screen.historySize()));
        m_terminal.scrollViewport(long(screen.viewportTop()) - top);
        queueShellCheck();
    }
    // As soon as the view moves, not at the next frame: the pages can come
    // before it.
    fetchViewPages();
}

void Pane::scrollViewport(long rows)
{
    {
        std::lock_guard lock(m_mutex);
        m_terminal.scrollViewport(rows);
        queueShellCheck();
    }
    fetchViewPages();
}

std::size_t Pane::setViewportOffset(std::size_t rowsBack)
{
    std::size_t offset = 0;
    {
        std::lock_guard lock(m_mutex);
        m_terminal.setViewportOffset(rowsBack);
        queueShellCheck();
        offset = m_terminal.screen().viewportOffset();
    }
    fetchViewPages();
    return offset;
}

namespace {
/// The vt library's search errors, in the user's language.
QString searchError(const AfterglowVt::TextSearchResult& result)
{
    using AfterglowVt::SearchError;
    switch (result.errorKind) {
    case SearchError::None:
        return {};
    case SearchError::PatternTooLong:
        return Pane::tr("Pattern exceeds %1 characters").arg(AfterglowVt::MaxSearchPattern);
    case SearchError::NoMemory:
        return Pane::tr("Not enough memory to search");
    case SearchError::TimeLimit:
        return Pane::tr("Search time limit reached");
    case SearchError::ComplexityLimit:
        return Pane::tr("Search complexity limit reached");
    case SearchError::InvalidPattern:
        return Pane::tr("Invalid regular expression at character %1").arg(result.errorPosition);
    }
    return QString::fromStdString(result.error);
}
} // namespace

void Pane::captureSearch(const std::shared_ptr<SearchJob>& job)
{
    if (job != m_searchJob || job->cancelled)
        return;
    job->waitsForPages = false;
    bool more = false;
    std::vector<std::uint64_t> pages;
    {
        std::lock_guard lock(m_mutex);
        const auto& screen = m_terminal.screen();
        if (screen.layoutEpoch() != job->epoch || m_terminal.modes().altScreen != job->alt) {
            job->cancelled = true;
        } else {
            const auto begin = std::max(job->nextRow, screen.rowsDropped());
            auto end = std::min({begin + 128, job->lastRow, screen.rowsDropped() + screen.totalRows()});
            for (auto row = begin; row < end; ++row) {
                const auto index = std::size_t(row - screen.rowsDropped());
                // A row that the replica does not keep: its page comes, and
                // the capture goes on from it then. The pages after it come
                // with it, as many as stay in the screen together. A row that
                // is still on its way from the daemon reads blank: the search
                // says so (partial).
                if (!screen.rowPresent(index) && !rowsArrivingLocked(row, row)) {
                    missingPages(
                        screen, index,
                        std::min<std::size_t>(index + SearchPages * AfterglowVt::Screen::PageRows, screen.absentRows())
                            - 1,
                        SearchPages, pages);
                    std::erase_if(pages, [this](std::uint64_t first) {
                        return !m_stateReader.pageWanted(first);
                    });
                    job->waitsForPages = true;
                    end = row;
                    break;
                }
                if (!AfterglowVt::appendTextRow(job->text, screen, index))
                    break;
            }
            job->nextRow = end;
            more = !job->waitsForPages && end < std::min(job->lastRow, screen.rowsDropped() + screen.totalRows())
                && !job->text.truncated;
        }
    }
    if (job->cancelled) {
        m_searchJob.reset();
        // The screen can be back as it was by the next search: that one
        // starts again rather than show the empty result of this one.
        m_searchStale = true;
        Q_EMIT searchStatusChanged(tr("Layout changed. Search again"));
        return;
    }
    if (job->waitsForPages) {
        // A page that comes takes it on (applySessionFrame), and so does
        // the end of the session, which forgets the rows (forgetAbsentRows).
        // Pages that wait already bring theirs.
        for (const std::uint64_t first : pages)
            m_session->requestPage(m_sessionPane, first);
        return;
    }
    if (more) {
        QTimer::singleShot(0, this, [this, job] {
            captureSearch(job);
        });
        return;
    }
    auto* watcher = new QFutureWatcher<AfterglowVt::TextSearchResult>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, job] {
        auto result = watcher->result();
        watcher->deleteLater();
        if (job != m_searchJob || result.cancelled)
            return;
        m_searchJob.reset();
        bool scrolled = false;
        {
            std::lock_guard lock(m_mutex);
            if (m_terminal.screen().layoutEpoch() != job->epoch || m_terminal.modes().altScreen != job->alt) {
                // search() below sees the change and starts again.
                result.matches.clear();
            }
            // Text moved inside a scroll region while the search ran: from
            // that row on, a match can name a row that holds other text now,
            // and rows can be missing or found twice. The rows above stand.
            // A program that keeps scrolling would restart a search forever,
            // so the next search starts again instead.
            const std::size_t found = result.matches.size();
            std::erase_if(result.matches, [this](const auto& match) {
                return match.end.row >= m_movedFrom;
            });
            scrolled = result.matches.size() != found || m_movedFrom != NoRow;
            std::erase_if(result.matches, [this](const auto& match) {
                return m_terminal.screen().absoluteIndexOf(match.start.row) < 0;
            });
            m_searchMatches = std::move(result.matches);
            m_searchCurrent = int(m_searchMatches.size()) - 1;
            m_searchNotice = scrolled ? tr("Text moved during the search. Search again") : searchError(result);
            if (result.truncated)
                m_searchNotice =
                    m_searchNotice.isEmpty() ? tr("Limited results") : tr("%1 (limited results)").arg(m_searchNotice);
            if (job->partial)
                m_searchNotice = m_searchNotice.isEmpty()
                    ? tr("Older lines are still arriving")
                    : tr("%1 (older lines are still arriving)").arg(m_searchNotice);
            if (m_searchCurrent >= 0)
                revealRow(m_terminal,
                          std::size_t(m_terminal.screen().absoluteIndexOf(m_searchMatches.back().start.row)));
            ++m_selectionSerial;
        }
        queueShellCheck();
        search(QString::fromStdU32String(m_searchQuery), 0, m_searchRegex);
        // A search that started again just now (the layout changed) takes
        // the moved text fresh: only a result that stays is stale.
        m_searchStale = scrolled && !m_searchJob;
        Q_EMIT contentChanged();
    });
    watcher->setFuture(QtConcurrent::run([job] {
        return AfterglowVt::searchText(job->text, job->query, job->regex, job->cancelled);
    }));
}

void Pane::resumeSearch()
{
    if (!m_searchJob || !m_searchJob->waitsForPages)
        return;
    m_searchJob->waitsForPages = false;
    QTimer::singleShot(0, this, [this, job = m_searchJob] {
        captureSearch(job);
    });
}

void Pane::search(const QString& query, int direction, bool regex)
{
    // A session pane that the user could not see has older screens until a refresh.
    refreshSession();
    const auto needle = query.toStdU32String();
    bool layoutChanged = false;
    bool arrived = false;
    {
        std::lock_guard lock(m_mutex);
        layoutChanged =
            m_searchEpoch != m_terminal.screen().layoutEpoch() || m_searchAlt != m_terminal.modes().altScreen;
        // Older rows that came add to the history without a new layout: a
        // search that stepped through the matches would never see them.
        arrived = m_searchPartial && !historyArrivingLocked();
    }
    if (layoutChanged || arrived || m_searchStale || needle != m_searchQuery || regex != m_searchRegex
        || !m_searchActive) {
        clearSearch();
        m_searchStale = false;
        m_searchActive = true;
        m_searchRegex = regex;
        m_searchQuery = needle;
        m_searchNotice.clear();
        auto job = std::make_shared<SearchJob>();
        {
            std::lock_guard lock(m_mutex);
            const auto& screen = m_terminal.screen();
            job->epoch = m_searchEpoch = screen.layoutEpoch();
            job->alt = m_searchAlt = m_terminal.modes().altScreen;
            m_movedFrom = NoRow;
            job->lastRow = screen.rowsDropped() + screen.totalRows();
            job->nextRow = screen.rowsDropped();
            job->partial = m_searchPartial = historyArrivingLocked();
        }
        job->query = needle;
        job->regex = regex;
        m_searchJob = job;
        Q_EMIT searchStatusChanged(tr("Searching…"));
        captureSearch(job);
        return;
    }
    if (m_searchJob)
        return;
    QString status;
    {
        std::lock_guard lock(m_mutex);
        if (!m_searchMatches.empty()) {
            const int count = int(m_searchMatches.size());
            m_searchCurrent = (m_searchCurrent + direction + count) % count;
            const auto row =
                m_terminal.screen().absoluteIndexOf(m_searchMatches[std::size_t(m_searchCurrent)].start.row);
            if (row >= 0)
                revealRow(m_terminal, std::size_t(row));
            queueShellCheck();
            status = tr("%1 of %2").arg(m_searchCurrent + 1).arg(count);
        } else
            status = tr("No matches");
        ++m_selectionSerial;
    }
    Q_EMIT searchStatusChanged(m_searchNotice.isEmpty() ? status : status + QStringLiteral(" · ") + m_searchNotice);
}

void Pane::clearSearch()
{
    if (m_searchJob) {
        m_searchJob->cancelled = true;
        m_searchJob.reset();
    }
    std::lock_guard lock(m_mutex);
    if (!m_searchActive) {
        return;
    }
    m_searchActive = false;
    m_searchMatches.clear();
    m_searchQuery.clear();
    m_searchCurrent = -1;
    ++m_selectionSerial;
}

void Pane::setPreedit(const QString& text, int cursor)
{
    std::lock_guard lock(m_mutex);
    const std::u32string preedit = text.toStdU32String();
    cursor = int(text.left(std::clamp(cursor, 0, int(text.size()))).toStdU32String().size());
    if (preedit == m_preedit && cursor == m_preeditCursor) {
        return;
    }
    m_preedit = preedit;
    m_preeditCursor = cursor;
    ++m_selectionSerial; // recapture with the new overlay
}

void Pane::applyPreedit()
{
    // As foot does: the composition replaces the cells at the cursor,
    // underlined, shifted left if it would run past the edge, with the
    // cursor drawn as a bar at the input method's caret.
    AfterglowRender::PaneSnapshot& s = m_snapshot;
    if (m_preedit.empty() || !s.cursorVisible || s.cursorY >= s.rows) {
        return;
    }
    // The composition is not the terminal's: the next capture converts the
    // row again.
    s.forgetRow(s.cursorY);
    std::vector<std::pair<std::u32string, int>> cells;
    int total = 0;
    int caretCol = -1;
    // The terminal's own clusters and widths, so that the composition takes
    // the cells that the committed text will: Qt's grapheme boundaries put
    // a variation selector in a cluster of its own.
    AfterglowVt::Unicode::GraphemeSegmenter segmenter;
    std::size_t clusterStart = 0;
    const auto flush = [&](std::size_t end) {
        std::u32string cluster = m_preedit.substr(clusterStart, end - clusterStart);
        const int width = std::clamp(m_terminal.clusterWidth(cluster), 1, 2);
        if (m_preeditCursor >= int(clusterStart) && m_preeditCursor < int(end))
            caretCol = total;
        cells.emplace_back(std::move(cluster), width);
        total += width;
        clusterStart = end;
    };
    for (std::size_t i = 0; i < m_preedit.size(); ++i) {
        if (segmenter.breaksBefore(m_preedit[i]) && i > clusterStart)
            flush(i);
    }
    if (clusterStart < m_preedit.size())
        flush(m_preedit.size());
    if (caretCol < 0) {
        caretCol = total;
    }
    const int start = std::max(0, std::min(s.cursorX, s.cols - std::min(total + 1, s.cols)));
    const auto cellAt = [&s](int col) -> AfterglowRender::SnapshotCell& {
        return s.cells[std::size_t(s.cursorY) * std::size_t(s.cols) + std::size_t(col)];
    };
    // A wide character that the composition covers half of goes blank: its
    // other half would draw over the composition, or be a tail with no head.
    const auto blank = [](AfterglowRender::SnapshotCell& c) {
        c.cp = U' ';
        c.width = 1;
        c.grapheme = 0;
    };
    if (start > 0 && cellAt(start).width == 0)
        blank(cellAt(start - 1));
    int x = start;
    for (const auto& [cluster, w] : cells) {
        if (x + w > s.cols) {
            break;
        }
        AfterglowRender::SnapshotCell& c = s.cells[std::size_t(s.cursorY) * std::size_t(s.cols) + std::size_t(x)];
        c = {};
        c.logicalColumn = x;
        c.cp = cluster.front();
        c.width = std::uint8_t(w);
        c.fg = s.defaultFg;
        c.bg = s.defaultBg;
        c.underline = AfterglowVt::UnderlineStyle::Single;
        c.underlineColor = s.defaultFg;
        if (cluster.size() > 1) {
            // Graphemes hold the codepoints after cp, as captured cells do.
            s.graphemes.push_back(cluster.substr(1));
            c.grapheme = std::uint32_t(s.graphemes.size());
        }
        c.link = 0;
        if (w == 2 && x + 1 < s.cols) {
            AfterglowRender::SnapshotCell& tail =
                s.cells[std::size_t(s.cursorY) * std::size_t(s.cols) + std::size_t(x + 1)];
            tail = c;
            tail.cp = 0;
            tail.width = 0;
        }
        x += w;
    }
    if (x > start && x < s.cols && cellAt(x).width == 0)
        blank(cellAt(x));
    s.cursorX = std::min(start + caretCol, s.cols - 1);
    s.cursorShape = AfterglowVt::CursorShape::Bar;
}

bool Pane::jumpToPrompt(int direction)
{
    const bool moved = moveToPrompt(direction);
    if (moved)
        fetchViewPages();
    return moved;
}

bool Pane::moveToPrompt(int direction)
{
    // The prompts of a session pane that the user could not see are older
    // until a refresh, as for its other reads.
    refreshSession();
    std::lock_guard lock(m_mutex);
    const AfterglowVt::Screen& scr = m_terminal.screen();
    const std::size_t top = scr.viewportTop();
    // A row that the replica of a session pane does not keep has no marks:
    // the shell's regions say where its prompts start.
    std::vector<std::uint64_t> absentPrompts;
    if (!m_terminal.modes().altScreen && scr.absentRows() > 0) {
        for (const AfterglowVt::SemanticRegion& region : m_terminal.semanticRegions()) {
            if (region.kind == AfterglowVt::SemanticZoneKind::Prompt)
                absentPrompts.push_back(region.start.row);
        }
        std::sort(absentPrompts.begin(), absentPrompts.end());
    }
    const auto promptAt = [&](std::size_t abs) {
        if (abs >= scr.absentRows() || scr.rowPresent(abs))
            return scr.absoluteRow(abs).promptStart;
        return std::binary_search(absentPrompts.begin(), absentPrompts.end(), scr.rowsDropped() + abs);
    };
    if (direction < 0) {
        for (std::size_t abs = top; abs-- > 0;) {
            if (promptAt(abs)) {
                m_terminal.scrollViewport(long(top) - long(abs));
                if (const auto output = m_terminal.commandOutputAt(scr.rowsDropped() + abs))
                    m_lastVisitedOutput = output;
                queueShellCheck();
                return true;
            }
        }
        return false;
    }
    for (std::size_t abs = top + 1; abs < scr.totalRows(); ++abs) {
        if (promptAt(abs)) {
            // Past the live screen's top is the live screen itself: from
            // there, a prompt on the live screen is no place to move to.
            const long target = std::min<long>(long(abs), long(scr.historySize()));
            if (target == long(top))
                return false;
            m_terminal.scrollViewport(long(top) - target);
            if (const auto output = m_terminal.commandOutputAt(scr.rowsDropped() + abs))
                m_lastVisitedOutput = output;
            queueShellCheck();
            return true;
        }
    }
    return false;
}

std::optional<std::uint64_t> Pane::commandOutputAtRow(int row) const
{
    // Whether a region is there depends on the rows that came.
    refreshSession();
    std::lock_guard lock(m_mutex);
    const AfterglowVt::Screen& scr = m_terminal.screen();
    if (m_terminal.modes().altScreen || row < 0 || row >= scr.rows())
        return std::nullopt;
    return m_terminal.commandOutputAt(scr.rowsDropped() + scr.viewportTop() + std::uint64_t(row));
}

std::optional<std::uint64_t> Pane::firstOutputOnScreen() const
{
    refreshSession();
    std::lock_guard lock(m_mutex);
    const AfterglowVt::Screen& scr = m_terminal.screen();
    if (m_terminal.modes().altScreen)
        return std::nullopt;
    const std::uint64_t top = scr.rowsDropped() + scr.viewportTop();
    return m_terminal.firstCommandOutputIn(top, top + std::uint64_t(std::max(1, scr.rows())) - 1);
}

std::optional<std::uint64_t> Pane::lastVisitedOutput() const
{
    std::lock_guard lock(m_mutex);
    return m_lastVisitedOutput;
}

void Pane::setLastVisitedOutput(std::uint64_t id)
{
    std::lock_guard lock(m_mutex);
    m_lastVisitedOutput = id;
}

bool Pane::selectOutput(std::uint64_t id)
{
    refreshSession();
    AfterglowVt::SelectionPoint first;
    AfterglowVt::SelectionPoint last;
    // One lock for the look and the selection: a switch to the alternate
    // screen between them would make it there.
    std::lock_guard lock(m_mutex);
    {
        if (m_terminal.modes().altScreen)
            return false;
        const auto regions = m_terminal.semanticRegions();
        const auto region = std::find_if(regions.begin(), regions.end(), [&](const auto& r) {
            return r.id == id;
        });
        if (region == regions.end() || !region->available || region->startTrimmed)
            return false;
        const int cols = m_terminal.screen().cols();
        first = {region->start.row, region->start.col};
        // C comes where the command line ends: the output starts on the row
        // after it.
        if (first.col > 0 && region->end.row > first.row)
            first = {first.row + 1, 0};
        // The end is the cell before D, which a last line feed puts at the
        // start of a row.
        if (region->end.col > 0) {
            last = {region->end.row, region->end.col - 1};
        } else if (region->end.row > first.row) {
            last = {region->end.row - 1, cols - 1};
        } else {
            return false;
        }
        if (last.row < first.row || (last.row == first.row && last.col < first.col))
            return false;
    }
    startSelectionLocked(first, AfterglowVt::SelectionMode::Normal, true);
    extendSelectionLocked(last);
    return true;
}

QString Pane::title() const
{
    std::lock_guard lock(m_mutex);
    return m_userTitle.isEmpty() ? m_title : m_userTitle;
}

QString Pane::userTitle() const
{
    std::lock_guard lock(m_mutex);
    return m_userTitle;
}

void Pane::setSignal(int channel, float value)
{
    if (channel < 0 || channel >= SignalCount) {
        return;
    }
    setSignals({{channel, value}}, std::chrono::steady_clock::now(), PhosphorShaders::drawLegSeed());
}

void Pane::setSignals(const QList<QPair<int, float>>& values, std::chrono::steady_clock::time_point time, float seed)
{
    bool changed = false;
    for (const auto& [channel, value] : values) {
        if (channel >= 0 && channel < SignalCount) {
            m_signals[std::size_t(channel)] = {value, time, seed};
            changed = true;
        }
    }
    if (changed)
        Q_EMIT shaderSignalsChanged();
}

void Pane::setSearchColors(std::uint32_t match, std::uint32_t current, std::uint32_t text)
{
    std::lock_guard lock(m_mutex);
    if (m_searchColors.match == match && m_searchColors.current == current && m_searchColors.text == text)
        return;
    m_searchColors = {match, current, text};
    ++m_selectionSerial; // the next snapshot draws the highlights again
}

void Pane::setUserTitle(const QString& title)
{
    bool changed = false;
    {
        std::lock_guard lock(m_mutex);
        changed = m_userTitle != title;
        m_userTitle = title;
        m_shownTitle = m_userTitle.isEmpty() ? m_title : m_userTitle;
    }
    announceTitle();
    if (changed)
        Q_EMIT userTitleChanged();
}

pid_t Pane::programPid() const
{
    return m_pty ? m_pty->pid() : 0;
}

std::optional<AfterglowPty::ForegroundProcess> Pane::foreground(bool withCmdline) const
{
    return m_pty ? m_pty->foreground(withCmdline) : std::nullopt;
}

QMap<QString, QString> Pane::userVars() const
{
    std::lock_guard lock(m_mutex);
    QMap<QString, QString> out;
    for (auto it = m_userVars.constBegin(); it != m_userVars.constEnd(); ++it)
        out.insert(it.key(), it.value());
    return out;
}

QVariantMap Pane::colors() const
{
    std::vector<AfterglowVt::Terminal::NamedColor> named;
    {
        std::lock_guard lock(m_mutex);
        named = m_terminal.namedColors();
    }
    QVariantMap out;
    for (const auto& color : named) {
        out.insert(QString::fromStdString(color.name),
                   color.rgb ? QVariant(Themes::hexName(*color.rgb)) : QVariant::fromValue(nullptr));
    }
    return out;
}

bool Pane::applyColors(const std::vector<std::string>& payloads)
{
    bool applied = true;
    std::size_t count = 0;
    {
        const auto lock = lockTerminal();
        for (const std::string& payload : payloads) {
            if (!m_terminal.applyColorOsc(payload)) {
                applied = false;
                break;
            }
            ++count;
        }
    }
    // Colors change no text and no shell state: no shell check.
    if (count > 0)
        Q_EMIT contentChanged();
    return applied;
}

bool Pane::signalProgram(int signal)
{
    if (m_pty)
        return m_pty->signalForeground(signal);
    errno = 0;
    return false;
}

bool Pane::uploadRequested()
{
    // m_mutex held, on the reader thread or for a session pane the GUI thread.
    if (m_uploadAsked.exchange(true))
        return false;
    m_uploadOrphaned.store(false);
    // Without shell integration no command end comes: a change of the
    // foreground group at the answer says that the command ended.
    m_uploadGroup.store(ptyForegroundGroup());
    queueRequest([this] {
        Q_EMIT uploadAsked();
    });
    return true;
}

void Pane::orphanUploadLocked()
{
    if (!m_uploadAsked.load() || m_uploadOrphaned.exchange(true))
        return;
    queueRequest([this] {
        Q_EMIT uploadCancelled();
    });
}

pid_t Pane::ptyForegroundGroup() const
{
    // The child's tpgid: the group that has the terminal also when its
    // leader exited ("cmd | it2ul" after cmd ended).
    const pid_t child = m_pty ? m_pty->pid() : -1;
    const auto stat = child > 0 ? AfterglowPty::processStat(child) : std::nullopt;
    return stat && stat->foregroundGroup > 0 ? pid_t(stat->foregroundGroup) : -1;
}

void Pane::refuseUpload()
{
    // Under m_mutex: an orphanUploadLocked() comes before or after, and
    // queues no uploadCancelled for a question that is gone.
    std::lock_guard lock(m_mutex);
    m_uploadAsked.store(false);
    m_uploadOrphaned.store(false);
    m_uploadGroup.store(-1);
}

bool Pane::answerUpload(const std::optional<std::string>& answer)
{
    pid_t group = -1;
    bool orphaned = false;
    {
        // As refuseUpload(): the command that asked ends before the answer,
        // or after it, and not between its flags.
        std::lock_guard lock(m_mutex);
        m_uploadAsked.store(false);
        group = m_uploadGroup.exchange(-1);
        orphaned = m_uploadOrphaned.exchange(false);
    }
    // The command that asked ended: the shell reads the input now, and would
    // take each line of the answer for a command.
    if (orphaned || (group > 0 && ptyForegroundGroup() != group))
        return !answer;
    // One write: the answer goes whole, or the program gets the cancel. The
    // daemon of a session pane writes it in one piece too. A reply, not
    // typing: the view stays where it is.
    const auto send = [this](std::string_view bytes) {
        if (m_session)
            return !m_sessionGone && m_session->sendUploadAnswer(m_sessionPane, bytes);
        return sendReply(bytes);
    };
    if (answer && send(*answer))
        return true;
    send(UploadArchive::Cancel);
    return !answer;
}

bool Pane::setUserVar(const QString& name, const QString& value)
{
    const QByteArray n = name.toUtf8(), v = value.toUtf8();
    std::lock_guard lock(m_mutex);
    return keepUserVar(std::string_view(n.constData(), std::size_t(n.size())),
                       std::string_view(v.constData(), std::size_t(v.size())));
}

Pane::ShellReading Pane::readShellLocked() const
{
    return {m_terminal.shellState(), m_terminal.lastPromptId(), m_terminal.contentGeneration()};
}

void Pane::setMonitorSilence(int ms)
{
    m_silenceMs = std::max(0, ms);
    // The silence counts from now: a pane that is quiet already tells of it.
    if (m_silenceMs > 0)
        m_silenceTimer.start(m_silenceMs);
    else
        m_silenceTimer.stop();
}

void Pane::noteNewText()
{
    if (m_silenceMs > 0)
        m_silenceTimer.start(m_silenceMs);
}

void Pane::tellShellState(const ShellReading& now)
{
    const ShellReading told = std::exchange(m_shellTold, now);
    if (now.content != told.content)
        Q_EMIT textChanged();
    // A new prompt counts as a change: a short command starts and ends
    // within one read, and its state is the prompt before and after it.
    if (now.state != told.state || now.prompt != told.prompt)
        Q_EMIT shellStateChanged(now.state);
}

void Pane::queueShellCheck()
{
    if (std::exchange(m_shellCheckQueued, true))
        return;
    QMetaObject::invokeMethod(
        this,
        [this] {
            m_shellCheckQueued = false;
            deliverEvents(true);
        },
        Qt::QueuedConnection);
}

Pane::ShellFacts Pane::shellFacts() const
{
    std::lock_guard lock(m_mutex);
    return {m_terminal.shellState(), m_terminal.shellInput(), m_terminal.lastExitCode()};
}

AfterglowVt::TextMark Pane::textMark() const
{
    // A session pane that the user could not see has an older cursor until
    // a refresh: a mark there would take output that came before it.
    refreshSession();
    std::lock_guard lock(m_mutex);
    return m_terminal.textMark();
}

std::vector<AfterglowVt::SemanticRegion> Pane::semanticRegionsAfter(std::uint64_t after) const
{
    // As semanticRegions(): whether a region is available depends on the
    // rows that came.
    refreshSession();
    std::vector<AfterglowVt::SemanticRegion> regions;
    {
        std::lock_guard lock(m_mutex);
        regions = m_terminal.semanticRegions();
        std::erase_if(regions, [after](const AfterglowVt::SemanticRegion& region) {
            return region.id <= after;
        });
        for (AfterglowVt::SemanticRegion& region : regions)
            region.available = region.available && !regionArrivingLocked(region);
    }
    return regions;
}

void Pane::announceTitle()
{
    QString shown;
    {
        std::lock_guard lock(m_mutex);
        shown = m_shownTitle;
    }
    if (shown == m_announcedTitle)
        return;
    m_announcedTitle = shown;
    Q_EMIT titleUpdated(shown);
}

QString Pane::text(AfterglowVt::Terminal::TextScope scope, const AfterglowVt::TextFormat& format, bool* arriving,
                   bool* truncated, std::size_t limit)
{
    refreshSession();
    if (scope == AfterglowVt::Terminal::TextScope::Screen)
        waitForViewPages();
    if (auto read = absentScopeText(scope, format, std::min(limit, MaxText))) {
        if (arriving)
            *arriving = false;
        if (truncated)
            *truncated = read->truncated;
        return QString::fromStdString(read->text);
    }
    std::string text;
    {
        std::lock_guard lock(m_mutex);
        text = m_terminal.text(scope, limit, truncated, format);
        if (arriving) {
            using Scope = AfterglowVt::Terminal::TextScope;
            *arriving = scope == Scope::LastOutput ? lastOutputArrivingLocked()
                                                   : scope == Scope::All && historyArrivingLocked();
        }
    }
    // Converted after the lock: the reader thread waits on it.
    return QString::fromStdString(text);
}

QString Pane::textSince(const AfterglowVt::TextMark& from, const AfterglowVt::TextFormat& format, bool* truncated,
                        bool* trimmed, bool* stale, bool* arriving)
{
    refreshSession();
    bool absent = false;
    {
        // The window checks the mark against its own epoch: the daemon has
        // another.
        std::lock_guard lock(m_mutex);
        const AfterglowVt::TextMark cursor = m_terminal.textMark();
        absent = !m_terminal.modes().altScreen && from.epoch == cursor.epoch && from.row <= cursor.row
            && rowsAbsentLocked(from.row, cursor.row);
    }
    if (absent) {
        SessionTextRead what;
        what.scope = "since";
        what.format = format;
        what.since = {from.row, from.col};
        if (auto read = sessionText(what)) {
            if (truncated)
                *truncated = read->truncated;
            if (trimmed)
                *trimmed = read->trimmed;
            if (stale)
                *stale = read->stale;
            if (arriving)
                *arriving = false;
            return QString::fromStdString(read->text);
        }
    }
    std::string text;
    {
        std::lock_guard lock(m_mutex);
        text = m_terminal.textSince(from, MaxText, truncated, trimmed, stale, format);
        // As the last output: rows from the mark to the cursor that did not
        // come yet are blank places in the text.
        if (arriving) {
            const AfterglowVt::TextMark cursor = m_terminal.textMark();
            *arriving =
                !m_terminal.modes().altScreen && from.row <= cursor.row && rowsArrivingLocked(from.row, cursor.row);
        }
    }
    return QString::fromStdString(text);
}

QVariantMap Pane::readText(AfterglowVt::Terminal::TextScope scope, std::size_t limit)
{
    refreshSession();
    if (scope == AfterglowVt::Terminal::TextScope::Screen)
        waitForViewPages();
    if (auto read = absentScopeText(scope, {}, limit)) {
        return {{QStringLiteral("text"), QString::fromStdString(read->text)},
                {QStringLiteral("truncated"), read->truncated},
                {QStringLiteral("available"), true}};
    }
    std::string text;
    bool truncated = false;
    bool available = true;
    {
        std::lock_guard lock(m_mutex);
        text = m_terminal.text(scope, limit, &truncated);
        using Scope = AfterglowVt::Terminal::TextScope;
        available = scope != Scope::LastOutput || m_terminal.hasCommandOutput();
        // Rows on their way are blank places in the text: it is not the
        // program's yet.
        if ((scope == Scope::LastOutput && lastOutputArrivingLocked())
            || (scope == Scope::All && historyArrivingLocked())) {
            available = false;
            truncated = false;
            text.clear();
        }
    }
    // Converted after the lock: the text can be many megabytes, and the
    // reader thread waits on the lock.
    return {{QStringLiteral("text"), QString::fromStdString(text)},
            {QStringLiteral("truncated"), truncated},
            {QStringLiteral("available"), available}};
}

std::optional<Pane::SessionText> Pane::absentScopeText(AfterglowVt::Terminal::TextScope scope,
                                                       const AfterglowVt::TextFormat& format, std::size_t limit) const
{
    using Scope = AfterglowVt::Terminal::TextScope;
    {
        std::lock_guard lock(m_mutex);
        const AfterglowVt::Screen& screen = m_terminal.primaryScreen();
        if (scope == Scope::All) {
            if (!rowsAbsentLocked(screen.rowsDropped(), screen.rowsDropped() + screen.totalRows()))
                return std::nullopt;
        } else if (scope == Scope::LastOutput) {
            const auto rows = m_terminal.lastOutputRows();
            if (!rows || !rowsAbsentLocked(rows->first, rows->second))
                return std::nullopt;
        } else {
            return std::nullopt;
        }
    }
    SessionTextRead what;
    what.scope = scope == Scope::All ? "scrollback" : "last-output";
    what.format = format;
    what.limit = limit;
    return sessionText(what);
}

bool Pane::lastOutputArriving() const
{
    std::lock_guard lock(m_mutex);
    return lastOutputArrivingLocked();
}

bool Pane::historyArrivingLocked() const
{
    if (!m_session || m_terminal.modes().altScreen)
        return false;
    const AfterglowVt::Screen& screen = m_terminal.screen();
    if (screen.totalRows() == 0)
        return false;
    // From id 0: received() then counts the older rows that the daemon has
    // and did not send yet, as well as the blank places of newer ones.
    return rowsArrivingLocked(0, screen.rowsDropped() + screen.totalRows() - 1);
}

bool Pane::rowsArrivingLocked(std::uint64_t first, std::uint64_t last) const
{
    // A session pane's history comes over several frames: newer rows that did
    // not come yet are blank places, and after an attach, older rows are
    // missing until they come.
    return m_session && !m_stateReader.received(first, last);
}

bool Pane::lastOutputArrivingLocked() const
{
    const auto rows = m_terminal.lastOutputRows();
    return rows && rowsArrivingLocked(rows->first, rows->second);
}

QString Pane::runningCommand() const
{
    std::lock_guard lock(m_mutex);
    return m_command;
}

void Pane::commandStarted(std::string_view command)
{
    // m_mutex held
    m_command = QString::fromUtf8(command.data(), qsizetype(command.size()));
    m_commandStart = std::chrono::steady_clock::now();
    const bool queued = queueEvent(
        [this, command = m_command] {
            Q_EMIT commandBegan(command);
        },
        std::size_t(m_command.size()) * sizeof(QChar), m_commandBudget);
    m_commandStartEvent = queued ? CommandStart::Queued : CommandStart::Dropped;
}

void Pane::commandFinished(int exitCode)
{
    const auto elapsed = std::chrono::steady_clock::now() - m_commandStart;
    finishCommand(exitCode, std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
}

void Pane::finishCommand(int exitCode, qint64 ms)
{
    // The command that asked for files ended: its answer must not go to
    // the shell.
    orphanUploadLocked();
    const QString command = std::exchange(m_command, QString());
    // An end alone would end a command that, for the receivers, never ran:
    // its start was dropped, or a session pane's window never got it.
    const CommandStart start = std::exchange(m_commandStartEvent, CommandStart::None);
    if (start == CommandStart::None)
        return;
    if (start == CommandStart::Dropped) {
        ++m_commandBudget.dropped;
        return;
    }
    queueEvent(
        [this, command, exitCode, ms] {
            Q_EMIT commandEnded(command, exitCode, ms);
        },
        std::size_t(command.size()) * sizeof(QChar), m_commandBudget, start == CommandStart::Queued);
}

QString Pane::foregroundJob() const
{
    if (m_session) {
        const auto id = sessionJobPane();
        return id ? m_session->paneJob(*id) : QString();
    }
    if (!m_pty || m_held.load()) {
        return {};
    }
    if (const std::string job = m_pty->foregroundProcess(); !job.empty()) {
        return QString::fromStdString(job);
    }
    return m_launchedProgram;
}

std::optional<std::uint32_t> Pane::sessionJobPane() const
{
    if (!m_session || m_sessionGone || m_held.load())
        return std::nullopt;
    return m_sessionPane;
}

QString Pane::knownDirectory() const
{
    // The program of a session of another host runs there: what its shell
    // reports names a path on that host, and a directory here of the same
    // name is not the one the program is in.
    if (m_session && m_session->remote())
        return {};
    QString reported;
    {
        std::lock_guard lock(m_mutex);
        reported = m_reportedDirectory;
    }
    // A shell in a container can report a path that is not on this machine.
    // Checked once for each path that the shell reports: scripts read every
    // pane for each event, and a stat waits as long as its mount does.
    if (reported != m_checkedDirectory) {
        m_checkedDirectory = reported;
        m_checkedDirectoryExists = !reported.isEmpty() && QFileInfo(reported).isDir();
    }
    if (m_checkedDirectoryExists)
        return reported;
    return m_pty ? QFile::decodeName(QByteArray::fromStdString(m_pty->currentWorkingDirectory())) : QString();
}

QString Pane::workingDirectory() const
{
    const QString known = knownDirectory();
    // A daemon on another host answers through its ssh link, and with a path
    // there: the window asks it itself where a new pane of that session
    // starts (TerminalWindow::createSessionLaunchPane).
    if (!known.isEmpty() || !m_session || m_sessionGone || m_session->remote())
        return known;
    // A local daemon shares the machine with the window, so its path is one
    // here, though the directory can go before the window uses it.
    const QString asked = m_session->directory(m_sessionPane);
    return QFileInfo(asked).isDir() ? asked : QString();
}

std::optional<QString> Pane::localPathDirectory(const QStringList& remoteClients) const
{
    // The program of a session of another host runs there, and names that
    // host's files.
    if (m_session && (m_sessionGone || m_session->remote()))
        return std::nullopt;
    QString reported, command;
    AfterglowVt::ShellState state = AfterglowVt::ShellState::None;
    {
        std::lock_guard lock(m_mutex);
        if (m_directoryElsewhere || m_contextKind == QLatin1String("remote")
            || m_contextKind == QLatin1String("container"))
            return std::nullopt;
        reported = m_reportedDirectory;
        state = m_terminal.shellState();
        command = m_command;
    }
    if (m_session) {
        // Its processes are the daemon's, which the GUI thread would wait
        // for: the shell of the replica tells what runs. At its prompt the
        // shell runs; else only the command line it reported names the
        // program, and without one the pane could show another host.
        if (state == AfterglowVt::ShellState::Running) {
            if (command.isEmpty() || PathLinks::startsRemoteClient(command, remoteClients))
                return std::nullopt;
        } else if (state == AfterglowVt::ShellState::None) {
            return std::nullopt;
        }
        // Without a reported directory a relative path names nothing: the
        // daemon's answer would hold up the GUI thread.
        return reported;
    }
    // A client such as ssh without shell integration on the far side tells
    // nothing of where its output comes from: its name does.
    if (PathLinks::isRemoteClient(foregroundJob(), remoteClients))
        return std::nullopt;
    if (!reported.isEmpty())
        return reported;
    return m_pty ? QFile::decodeName(QByteArray::fromStdString(m_pty->currentWorkingDirectory())) : QString();
}

void Pane::reportInputFailure()
{
    // One notice for each run of rejected input, not one for each key typed
    // at a program that stopped reading: the next comes only after some
    // input got through.
    if (m_inputFailureReported.exchange(true))
        return;
    QMetaObject::invokeMethod(
        this,
        [this] {
            Q_EMIT inputRejected();
        },
        Qt::QueuedConnection);
}

namespace {
/// The bytes that the pane holds for the GUI thread: the protocol commands,
/// and the reports that wait behind them.
constexpr qsizetype ProtocolBudget = 16 * 1024 * 1024;
/// The bytes of protocol commands that wait for the GUI thread and the file
/// transfer worker, past which the reader of a pane's PTY pauses its output
/// (Pane::ptyData), and a session pane holds its session's events
/// (Pane::holdSessionProtocol). It resumes at half. Below ProtocolBudget and
/// below the worker's input queue, with room for one read of the PTY past
/// it.
constexpr qsizetype ProtocolHold = 8 * 1024 * 1024;
} // namespace

void Pane::writeToPty(std::string_view bytes)
{
    // m_mutex held, on the pty thread or the GUI thread (a resize, a session
    // pane's host call). The replies to protocol commands are written on the
    // GUI thread when the commands run, and for file transfer when the worker
    // has handled them.
    // A report that the terminal answers at once must not pass the replies to
    // commands that the program wrote before it. What a command sends later
    // is not ordered: file data, an answer after a permission dialog, the
    // drag data that the pump timer sends after an "r" request. kitty sends
    // these later too, and the client waits for them anyway. The reply to an
    // OSC 72 command after a report can come before a report that waits for
    // file transfer. Each aglow command uses only one of the two protocols.
    if (m_protocolQueued.load() > 0) {
        const auto size = qsizetype(bytes.size());
        if (m_protocolBytes.fetch_add(size) + size > ProtocolBudget) {
            m_protocolBytes.fetch_sub(size);
            reportInputFailure();
            return;
        }
        // One closure for each run of reports, however many the program asks for.
        if (!m_openReports) {
            auto batch = std::make_shared<std::string>();
            postProtocolCommand([this, batch] {
                std::string reports;
                {
                    std::lock_guard lock(m_mutex);
                    reports = std::move(*batch);
                    if (m_openReports == batch)
                        m_openReports.reset();
                }
                // The file transfer commands before this batch have begun
                // their holds, and no command after it has run.
                if (m_answersEnded != m_answersBegun) {
                    if (!m_parkedReports.empty() && m_parkedReports.back().first == m_answersBegun)
                        m_parkedReports.back().second += reports;
                    else
                        m_parkedReports.emplace_back(m_answersBegun, std::move(reports));
                    return;
                }
                writeReports(reports);
            });
            m_openReports = std::move(batch);
        }
        m_openReports->append(bytes);
        return;
    }
    // A held pane's program exited: nothing reads a report (a resize's,
    // mode 2048), and no input failed.
    if (!hasProgram() || m_held.load())
        return;
    if (writeProgram(bytes))
        m_inputFailureReported.store(false);
    else
        reportInputFailure();
}

void Pane::writeReports(const std::string& reports)
{
    m_protocolBytes.fetch_sub(qsizetype(reports.size()));
    releaseProtocolHold();
    if (hasProgram() && !m_held.load() && !writeProgram(reports))
        reportInputFailure();
}

bool Pane::sendReply(std::string_view bytes)
{
    if (bytes.empty())
        return true;
    if (!hasProgram() || m_held.load())
        return false;
    return writeProgram(bytes);
}

bool Pane::hasProgram() const
{
    // A session that no longer shows takes no input, also while the rest of
    // the pane's exit is on its way: a reply then reports no failure.
    return m_session ? !m_sessionGone && m_session->showing() : m_pty != nullptr;
}

bool Pane::writeProgram(std::string_view bytes)
{
    if (m_session)
        return !m_sessionGone && m_session->sendInput(m_sessionPane, bytes);
    return m_pty && m_pty->write(bytes);
}

bool Pane::showsSession(const QString& name, const QString& host) const
{
    return m_session && !m_sessionGone && m_session->showing() && m_session->session() == name
        && m_session->host() == host;
}

void Pane::showSession(std::shared_ptr<MuxClient> session, std::uint32_t id, bool launched)
{
    m_session = std::move(session);
    m_sessionPane = id;
    // Before bind(), which may apply frames that waited.
    m_sessionLaunched = launched;
    {
        // The window keeps the newest Mux.windowHistory rows of the history,
        // and fetches the pages of the older ones when it needs them.
        std::lock_guard lock(m_mutex);
        m_stateReader.setFetchesPages(true);
    }
    m_session->bind(id, *this);
}

bool Pane::closeEndsProgram() const
{
    return !m_session || m_sessionRelease != MuxRelease::Nothing;
}

bool Pane::setSessionVisible(bool visible)
{
    if (!m_session || m_sessionGone || m_sessionVisible == int(visible))
        return false;
    m_sessionVisible = int(visible);
    // Until a refresh, also once visible again: the screens that the daemon
    // held are on their way, and a read must not take the old ones. The
    // answer to a Refresh asked before this change lacks the screens that
    // the daemon holds after it: its ticket goes.
    if (!visible)
        m_sessionHeld = true;
    m_sessionRefresh = 0;
    m_session->sendVisible(m_sessionPane, visible);
    return true;
}

std::uint64_t Pane::askSessionRefresh() const
{
    if (!sessionScreensHeld())
        return 0;
    if (m_sessionRefresh != 0 && m_sessionVisible == 1)
        return m_sessionRefresh;
    m_sessionRefresh = m_session->askRefresh(m_sessionPane);
    // Nothing comes: the replica has all that it gets.
    if (m_sessionRefresh == 0)
        m_sessionHeld = m_sessionVisible == 0;
    return m_sessionRefresh;
}

void Pane::refreshSession() const
{
    if (m_refreshScopes > 0 && m_refreshedInScope)
        return;
    if (const std::uint64_t ticket = askSessionRefresh()) {
        m_session->waitRefreshed({{m_sessionPane, ticket}});
        m_refreshedInScope = m_refreshScopes > 0;
    }
}

void Pane::sessionRefreshed(std::uint64_t ticket) const
{
    // The answer to a Refresh asked before the pane's sight changed.
    if (m_sessionRefresh == 0 || ticket < m_sessionRefresh)
        return;
    m_sessionRefresh = 0;
    // A pane that the user cannot see gets held frames again.
    m_sessionHeld = m_sessionVisible == 0;
}

bool Pane::applySessionFrame(std::string_view frame)
{
    std::string error;
    bool pageCame = false;
    {
        std::lock_guard lock(m_mutex);
        const std::string title = m_terminal.title();
        const std::string directory = m_terminal.workingDirectory();
        if (!m_stateReader.apply(m_terminal, frame, &error)) {
            qCWarning(lcPane) << "a frame of the session does not apply, so the window lets the session go:"
                              << QString::fromStdString(error);
            return false;
        }
        m_terminal.flushHistoryPacking();
        if (!m_sessionSynced) {
            m_sessionSynced = true;
            // Before the queued statusChanged of this frame reads it.
            for (const AfterglowVt::StatusRecord& r : m_terminal.programStatus().records()) {
                m_statusBaseline = std::max<quint64>(m_statusBaseline, r.serial);
            }
            // The blank replica became the session's: no news of the text
            // or the shell of a program that ran before the window showed
            // it. The first prompt of one that the window started is news.
            if (!m_sessionLaunched)
                m_shellTold = readShellLocked();
        }
        // As for output of a program of its own: a frame that changed the
        // screen, its images included, is that output. History that catches
        // up is none.
        if (m_scrollOnOutput.load(std::memory_order_relaxed) && m_stateReader.screenChanged())
            m_terminal.resetViewport();
        // The replica takes them as they are: the pane hears of a change
        // as it does from a program of its own.
        if (m_terminal.title() != title)
            titleChanged(m_terminal.title());
        if (m_terminal.workingDirectory() != directory)
            workingDirectoryChanged(m_terminal.workingDirectory());
        pageCame = m_stateReader.pageCame();
    }
    if (pageCame)
        resumeSearch();
    // As after output (ptyData): an animated image that came starts its
    // clock, and one that went stops it. Once for the frames that came
    // together, as output is coalesced: each tick scans the viewport.
    if (!std::exchange(m_sessionTickQueued, true)) {
        QMetaObject::invokeMethod(
            this,
            [this] {
                m_sessionTickQueued = false;
                tickAnimations();
            },
            Qt::QueuedConnection);
    }
    // After the frames and the host calls of this read: a command's start
    // or end that they bring comes before the state that it left.
    queueShellCheck();
    // Before the window hears of it: the window gives the credit back at
    // once when it does not draw the pane.
    if (m_drawnByWindow)
        ++m_sessionCredit;
    Q_EMIT contentChanged();
    return true;
}

void Pane::applySessionHostCall(const AfterglowMux::Host::Call& call)
{
    using AfterglowMux::Host::Kind;
    // As the terminal makes them: with the lock held, on the thread that
    // holds it, here the GUI thread.
    std::lock_guard lock(m_mutex);
    switch (call.kind) {
    case Kind::Bell:
        bell();
        break;
    case Kind::Flash:
        flash();
        break;
    case Kind::Notify:
        queueNotification(call.title, call.text, call.missed);
        break;
    case Kind::DesktopNotification:
        queueDesktopNotification(call.notification, call.missed);
        break;
    case Kind::ClipboardWrite:
        clipboardWrite(call.title, call.text);
        break;
    case Kind::ClipboardRequest:
        clipboardRequest(call.clipboard);
        break;
    case Kind::TerminalProtocol:
        terminalProtocol(call.number, call.text);
        holdSessionProtocol();
        break;
    case Kind::PointerShape:
        pointerShapeChanged(call.text);
        break;
    case Kind::UserVar:
        userVarChanged(call.title, call.text);
        break;
    case Kind::CommandStarted:
        commandStarted(call.text);
        break;
    // The daemon measured the command: the start and the end can come here
    // together.
    case Kind::CommandFinished:
        finishCommand(call.number, qint64(std::min<std::uint64_t>(call.value, std::numeric_limits<qint64>::max())));
        break;
    case Kind::DownloadBegin:
        downloadBegin(call.title, call.value ? std::int64_t(call.value - 1) : -1);
        break;
    case Kind::DownloadData:
        // A write that fails stops the download in the daemon too. The data
        // waits for the disk on the download's own thread. Past its queue,
        // the window reads no more of the session's events until the writer
        // has room (createDownload): the GUI thread does not wait for the
        // disk, and the daemon holds the rest.
        if (m_download) {
            if (!downloadData(call.text)) {
                downloadEnd(false);
                if (m_session)
                    m_session->answerDownload(m_sessionPane, AfterglowMux::Attach::DownloadReply::Stop);
            } else if (m_session) {
                m_download->pauseIfFull([this] {
                    m_session->holdEvents(m_sessionPane, MuxClient::EventHold::Download, true);
                });
            }
        }
        break;
    case Kind::DownloadEnd:
        downloadEnd(call.number == 1);
        break;
    // The daemon's terminal let the window answer. A request while another
    // waits is refused as a window's terminal refuses it: with nothing.
    case Kind::UploadRequest:
        uploadRequested();
        break;
    case Kind::Report:
        writeToPty(call.text);
        break;
    case Kind::ProtocolLost:
        loseProtocolCommands(call.number == AfterglowMux::Host::LostPackets     ? DragDrop::Lost::Packets
                                 : call.number == AfterglowMux::Host::LostReset ? DragDrop::Lost::Reset
                                                                                : DragDrop::Lost::Nothing,
                             call.value != 0);
        break;
    }
}

void Pane::forgetSessionRows()
{
    // No page can come any more: the rows that the window does not keep
    // leave the history, and a search that waited for them goes on.
    {
        std::lock_guard lock(m_mutex);
        m_stateReader.forgetAbsentRows(m_terminal);
    }
    resumeSearch();
    Q_EMIT contentChanged();
}

void Pane::sessionPaneExited(int status)
{
    // Once: the pane may have heard of the end of its session already.
    if (m_sessionGone.exchange(true))
        return;
    forgetSessionRows();
    ptyClosed(status);
}

bool Pane::sessionLost(MuxLoss loss, bool notice)
{
    if (m_sessionGone.exchange(true))
        return false;
    forgetSessionRows();
    // A detach or a kill that the user asked for closes the pane as asked.
    // The others close it without a word from the user: say why, once for
    // the window.
    // A session of another host is named with its host, whose daemon
    // `afterglow mux ls` asks only with --ssh.
    const QString host = m_session && m_session->remote() ? m_session->host() : QString();
    const QString name = !m_session ? QString()
        : host.isEmpty()            ? m_session->session()
                                    : tr("%1 on %2").arg(m_session->session(), host);
    const QString list =
        host.isEmpty() ? QStringLiteral("afterglow mux ls") : QStringLiteral("afterglow mux ls --ssh %1").arg(host);
    if (notice && loss == MuxLoss::TakenOver) {
        NotificationCenter::instance().showNotice(this, tr("Session %1 moved").arg(name),
                                                  tr("Another window shows session %1 now.").arg(name));
    } else if (notice && loss == MuxLoss::Broken) {
        // The daemon ended, or the window let the session go (a frame that
        // did not apply, a full queue of calls): the session can run on.
        NotificationCenter::instance().showNotice(
            this, tr("Session %1 is gone from this window").arg(name),
            tr("This window lost its link to session %1. Run %2 to see whether the session still runs.")
                .arg(name, list));
    } else if (notice && loss == MuxLoss::MovedOut) {
        // A break out or a join whose answer did not come in time: the
        // daemon moved the pane all the same, to a new session that no
        // window shows, or to the session that it joined.
        NotificationCenter::instance().showNotice(this, tr("Pane moved to another session"),
                                                  tr("The mux daemon moved the pane to another session, but its answer "
                                                     "came too late. Run %1 to find the session.")
                                                      .arg(list));
    }
    m_leftSession = true;
    QMetaObject::invokeMethod(
        this,
        [this] {
            Q_EMIT sessionLeft();
        },
        Qt::QueuedConnection);
    return true;
}

void Pane::clearScreen()
{
    clearSelection();
    if (m_session) {
        if (!m_sessionGone)
            m_session->sendClear(m_sessionPane);
        return;
    }
    // At a prompt the shell redraws it on the cleared screen.
    const bool atPrompt = withTerminal([](AfterglowVt::Terminal& t) {
        t.clearScreenAndHistory();
        return t.atShellPrompt() && !t.modes().altScreen;
    });
    queueShellCheck();
    if (atPrompt)
        sendInput("\x0c");
}

void Pane::clearScrollback()
{
    clearSelection();
    if (m_session) {
        if (!m_sessionGone)
            m_session->sendClearHistory(m_sessionPane);
        return;
    }
    withTerminal([](AfterglowVt::Terminal& t) {
        t.clearHistory();
    });
}

void Pane::resetTerminal()
{
    clearSelection();
    if (m_session) {
        if (!m_sessionGone)
            m_session->sendReset(m_sessionPane);
        return;
    }
    // A reset forgets the shell's marks: at a prompt the shell draws it
    // again, with its marks, as for a session pane (MuxPane::reset). Only a
    // shell that marks its prompts gets the key, not a program that would
    // read it.
    const bool atPrompt = withTerminal([](AfterglowVt::Terminal& t) {
        const bool prompt = t.shellState() == AfterglowVt::ShellState::Prompt && !t.modes().altScreen;
        t.reset();
        return prompt;
    });
    queueShellCheck();
    if (atPrompt)
        sendInput("\x0c");
}

void Pane::titleChanged(std::string_view title)
{
    // m_mutex held: on the pty thread, or for a session pane on the GUI thread
    // (applySessionFrame). Programs set the same title at every prompt, and a
    // loop can set thousands in a second: the GUI thread gets the newest one.
    m_title = QString::fromUtf8(title.data(), qsizetype(title.size()));
    const QString shown = m_userTitle.isEmpty() ? m_title : m_userTitle;
    if (shown == m_shownTitle)
        return;
    m_shownTitle = shown;
    queueOnce(m_titleQueued, [this] {
        announceTitle();
    });
}

void Pane::workingDirectoryChanged(std::string_view directory)
{
    // m_mutex held: on the pty thread, or for a session pane on the GUI thread
    // (applySessionFrame). OSC 7 sends file://host/path, percent encoded; the
    // others send a plain path. A directory on another host leaves /proc to
    // answer, which knows the local end of the session (for a pane of a
    // local session, the daemon's, through workingDirectory).
    QByteArray path;
    m_directoryElsewhere = false;
    if (directory.starts_with("file://")) {
        const std::string_view rest = directory.substr(7);
        const std::size_t slash = rest.find('/');
        const QString host = QString::fromUtf8(rest.substr(0, slash == std::string_view::npos ? rest.size() : slash));
        static const QString here = QSysInfo::machineHostName();
        const bool local = host.isEmpty() || host.compare(QLatin1String("localhost"), Qt::CaseInsensitive) == 0
            || host.compare(here, Qt::CaseInsensitive) == 0;
        m_directoryElsewhere = !local;
        if (local && slash != std::string_view::npos) {
            const std::string_view encoded = rest.substr(slash);
            path = QByteArray::fromPercentEncoding(QByteArray(encoded.data(), qsizetype(encoded.size())));
        }
    } else if (directory.starts_with('/') && m_contextKind != QLatin1String("remote")) {
        path = QByteArray(directory.data(), qsizetype(directory.size()));
    }
    // Decoded, the path may hold a control byte that the URI hid.
    if (std::any_of(path.cbegin(), path.cend(), [](char c) {
            return (unsigned char)c < 0x20 || c == 0x7F;
        }))
        path.clear();
    m_reportedDirectory = QFile::decodeName(path);
}

void Pane::queueOnce(std::atomic_bool& queued, std::function<void()> deliver)
{
    // One delivery of each kind at a time, so a burst of output (a binary
    // file full of BEL bytes) cannot flood the GUI thread. These are few
    // (one for each kind), so the limits of queueEvent leave them alone.
    if (queued.exchange(true))
        return;
    m_events.push_back([&queued, deliver = std::move(deliver)] {
        queued = false;
        deliver();
    });
    postEvents();
}

bool Pane::queueEvent(std::function<void()> event, std::size_t bytes, EventBudget& budget, bool paired)
{
    // Each of these events matters on its own, so they are not coalesced as
    // a title is: bounds keep a flood of them (a program that writes OSC 9
    // in a loop, or clipboard writes of 128 MiB each) from growing without end.
    // A paired end goes past them by one at most: each start has one end.
    if (!paired
        && (budget.events >= MaxQueuedEvents || (budget.bytes > 0 && budget.bytes + bytes > MaxQueuedEventBytes))) {
        ++budget.dropped;
        return false;
    }
    ++budget.events;
    budget.bytes += bytes;
    m_events.push_back(std::move(event));
    postEvents();
    return true;
}

void Pane::postEvents()
{
    if (m_eventsPosted.exchange(true))
        return;
    QMetaObject::invokeMethod(
        this,
        [this] {
            deliverEvents();
        },
        Qt::QueuedConnection);
}

void Pane::deliverEvents(bool checkShell)
{
    std::deque<std::function<void()>> events;
    std::size_t droppedRequests = 0;
    std::size_t droppedCommands = 0;
    ShellReading shell;
    {
        std::lock_guard lock(m_mutex);
        // Cleared under the lock: an event queued after the swap posts
        // another delivery.
        m_eventsPosted = false;
        events.swap(m_events);
        droppedRequests = std::exchange(m_requestBudget, {}).dropped;
        droppedCommands = std::exchange(m_commandBudget, {}).dropped;
        // Under the same lock: the reader thread may queue a command's start
        // after the swap, which the next delivery brings before its state.
        if (checkShell)
            shell = readShellLocked();
    }
    if (droppedRequests > 0)
        qCWarning(lcPane) << "dropped" << droppedRequests
                          << "notifications or clipboard requests that came faster than the window took them";
    if (droppedCommands > 0)
        qCWarning(lcPane) << "dropped" << droppedCommands
                          << "command events that came faster than the window took them";
    for (const auto& event : events)
        event();
    if (checkShell)
        tellShellState(shell);
}

void Pane::setRemoteSocket(const AfterglowProto::Remote::Answer& answer,
                           const std::optional<AfterglowProto::Remote::Answer>& overlay)
{
    {
        std::lock_guard lock(m_mutex);
        m_remoteSocket = answer;
    }
    // The overlay's program has the pane's AFTERGLOW_PANE_ID. Its terminal
    // answers for an ssh session that it runs itself, else as the pane does.
    if (m_overlay)
        m_overlay->pane()->setRemoteSocket(overlay.value_or(answer));
}

AfterglowProto::Remote::Answer Pane::remoteSocketAnswer() const
{
    std::lock_guard lock(m_mutex);
    return m_remoteSocket;
}

void Pane::bell()
{
    queueOnce(m_bellQueued, [this] {
        Q_EMIT bellRang();
    });
}

void Pane::clipboardWrite(std::string_view selection, std::string_view data)
{
    // m_mutex held. A burst of writes sets the clipboard once,
    // to the last text, instead of once for each sequence.
    const QByteArray decoded = QByteArray::fromBase64(QByteArray(data.data(), qsizetype(data.size())));
    const QString text = QString::fromUtf8(decoded);
    // xterm targets: 'c' clipboard, 'p'/'s' primary selection. Empty means the clipboard.
    if (selection.empty() || selection.find('c') != std::string_view::npos) {
        m_pendingClipboard = text;
    }
    if (selection.find_first_of("ps") != std::string_view::npos) {
        m_pendingPrimary = text;
    }
    queueOnce(m_clipboardQueued, [this] {
        std::optional<QString> clipboard;
        std::optional<QString> primary;
        {
            std::lock_guard lock(m_mutex);
            clipboard.swap(m_pendingClipboard);
            primary.swap(m_pendingPrimary);
        }
        if (clipboard)
            Q_EMIT clipboardWriteRequested(*clipboard, false);
        if (primary)
            Q_EMIT clipboardWriteRequested(*primary, true);
    });
}

namespace {

QString localUser()
{
    // The reentrant lookup: this runs on a reader thread, and getpwuid's
    // shared buffer is the GUI thread's too (Pty::defaultShell).
    passwd entry{};
    passwd* found = nullptr;
    std::vector<char> buffer(16384);
    if (getpwuid_r(getuid(), &entry, buffer.data(), buffer.size(), &found) != 0 || !found)
        return {};
    return QString::fromLocal8Bit(found->pw_name);
}

} // namespace

// The images that programs send decode in processes of their own
// (ProgramImages), on the reader thread, in the middle of its feed. The
// process's CPU limit and the decoder's wait bound a decode, and the pane's
// end stops it at once (m_stopDecode). Meanwhile the window draws the pane
// as it was: the decode lets m_mutex go (decodeOutsideLock).

std::unique_lock<std::mutex> Pane::lockTerminal() const
{
    std::unique_lock lock(m_mutex);
    m_decodeDone.wait(lock, [this] {
        return !m_decoding;
    });
    return lock;
}

void Pane::feedLocked(std::unique_lock<std::mutex>& lock, const std::function<void()>& feed)
{
    m_feedLock = &lock;
    struct Unset
    {
        std::unique_lock<std::mutex>*& lock;
        ~Unset()
        {
            lock = nullptr;
        }
    } unset{m_feedLock};
    feed();
    // What the GUI thread changed during a decode of this feed: it saw
    // m_decoding each time it had the lock, which the feed holds from its
    // last decode to here.
    applyPendingLocked();
}

bool Pane::decodeOutsideLock(const std::function<bool()>& decode)
{
    // The terminal stays the reader's, in the middle of a command that the
    // parse finishes after the decode: the GUI thread reads it meanwhile,
    // and what changes it waits (lockTerminal). Without a feed of the reader
    // (one that the GUI thread makes, withTerminal), the decode keeps the lock.
    if (!m_feedLock)
        return decode();
    m_decoding = true;
    m_feedLock->unlock();
    struct Relock
    {
        Pane& pane;
        ~Relock()
        {
            pane.m_feedLock->lock();
            pane.m_decoding = false;
            pane.m_decodeDone.notify_all();
        }
    } relock{*this};
    return decode();
}

bool Pane::decodePng(std::string_view png, std::uint32_t& width, std::uint32_t& height, std::vector<std::uint8_t>& rgba)
{
    return decodeOutsideLock([&] {
        AfterglowMux::ImageDecoder* decoder = ProgramImages::decoder();
        return decoder
            && decoder->decode(png, AfterglowMux::ImageFormats::Png, width, height, rgba, m_stopDecode.get());
    });
}

bool Pane::decodeImageFrames(std::string_view data, std::size_t maxBytes, std::vector<AfterglowVt::ImageFrame>& frames,
                             std::vector<std::uint32_t>& delays)
{
    return decodeOutsideLock([&] {
        AfterglowMux::ImageDecoder* decoder = ProgramImages::decoder();
        return decoder && decoder->decodeFrames(data, maxBytes, frames, delays, m_stopDecode.get());
    });
}

void Pane::contextChanged()
{
    // m_mutex held: on the pty thread, or for a session pane on the GUI thread
    // (applySessionFrame). The innermost context says who and where.
    static const QString hereHost = QSysInfo::machineHostName();
    static const QString hereUser = localUser();
    QString user;
    QString host;
    QString kind;
    for (const AfterglowVt::ShellContext& c : m_terminal.contexts().stack()) {
        auto str = [](const std::string& v) {
            return QString::fromStdString(v);
        };
        if (!c.user.empty()) {
            user = str(c.user);
        }
        if (!c.hostname.empty()) {
            host = str(c.hostname);
        }
        if (c.type == "elevate" || c.type == "chpriv") {
            user = c.targetUser.empty() ? QStringLiteral("root") : str(c.targetUser);
        } else if (c.type == "remote" && !c.targetHost.empty()) {
            host = str(c.targetHost);
            if (!c.targetUser.empty()) {
                user = str(c.targetUser);
            }
        } else if (c.type == "container" && !c.container.empty()) {
            host = str(c.container);
            kind = QStringLiteral("container");
        } else if (c.type == "vm" && !c.vm.empty()) {
            host = str(c.vm);
            kind = QStringLiteral("container");
        }
    }
    const bool otherUser = !user.isEmpty() && user != hereUser;
    const bool otherHost = !host.isEmpty() && host != hereHost;
    QString label;
    if (otherUser && otherHost) {
        label = user + QLatin1Char('@') + host;
    } else if (otherHost) {
        label = host;
    } else if (otherUser) {
        label = user;
    }
    if (kind.isEmpty() && !label.isEmpty()) {
        kind = otherHost ? QStringLiteral("remote") : QStringLiteral("elevated");
    }
    // A container named like this host has no label, and then no kind.
    if (label.isEmpty())
        kind.clear();
    if (label != m_contextLabel || kind != m_contextKind) {
        m_contextLabel = label;
        m_contextKind = kind;
        queueOnce(m_contextQueued, [this] {
            Q_EMIT contextUpdated();
        });
    }
}

void Pane::regionScrolled(const AfterglowVt::RegionScroll& scroll)
{
    // m_mutex held: on the pty thread, or for a session pane on the GUI thread
    // (applySessionFrame). What the pane keeps by stable row id on the
    // screen that scrolled moves with the rows; what leaves the region goes.
    const bool altScreen = m_terminal.modes().altScreen;
    bool changed = false;
    // A running search may have taken rows before the text moved between
    // them. The other screen's rows have ids of their own.
    if (altScreen == m_searchAlt)
        m_movedFrom = std::min(m_movedFrom, scroll.top);
    if (m_copyMode && m_selectionOnAltScreen == altScreen && scroll.contains(m_copyCursor)) {
        // A cursor whose row left stays at the edge the text went past.
        if (const auto moved = scroll.map(m_copyCursor))
            m_copyCursor = *moved;
        else
            m_copyCursor.row = scroll.delta < 0 ? scroll.top : scroll.bottom;
        changed = true;
    }
    if (m_selection.active && m_selectionOnAltScreen == altScreen) {
        if (!m_selection.followScroll(scroll)) {
            m_copySelecting = false;
            if (m_copyMode) {
                // Copy mode keeps its cursor: the selection starts there again.
                m_selection.start(m_copyCursor, m_selection.mode, m_selection.layoutEpoch, true);
            } else {
                m_selection.active = false;
            }
        }
        changed = true;
    }
    if (!m_searchMatches.empty() && m_searchAlt == altScreen) {
        // Matches move with their text; a match that left the region, or
        // that a narrower region cut, is no longer on the screen as found.
        const std::size_t current = m_searchCurrent >= 0 ? std::size_t(m_searchCurrent) : m_searchMatches.size();
        std::vector<AfterglowVt::SearchMatch> kept;
        kept.reserve(m_searchMatches.size());
        int newCurrent = -1;
        // The last match before the current one that stays, in the new list.
        int keptBefore = -1;
        for (std::size_t i = 0; i < m_searchMatches.size(); ++i) {
            AfterglowVt::SearchMatch match = m_searchMatches[i];
            if (scroll.contains(match.start) || scroll.contains(match.end)) {
                const auto start = scroll.map(match.start);
                const auto end = scroll.map(match.end);
                if (!scroll.fullWidth || !start || !end || scroll.contains(match.start) != scroll.contains(match.end)) {
                    if (i == current)
                        keptBefore = int(kept.size()) - 1;
                    continue;
                }
                match = {*start, *end};
                changed = true;
            }
            if (i == current)
                newCurrent = int(kept.size());
            kept.push_back(match);
        }
        if (kept.size() != m_searchMatches.size()) {
            changed = true;
            // The current match went: the nearest one before it that stays
            // is current, else the first one after it.
            if (newCurrent < 0 && m_searchCurrent >= 0 && !kept.empty())
                newCurrent = std::max(0, keptBefore);
        }
        m_searchMatches = std::move(kept);
        m_searchCurrent = newCurrent;
    }
    if (changed)
        ++m_selectionSerial;
}

void Pane::userVarChanged(std::string_view name, std::string_view value)
{
    keepUserVar(name, value);
}

bool Pane::keepUserVar(std::string_view name, std::string_view value)
{
    const QString n = QString::fromUtf8(name.data(), qsizetype(name.size()));
    const QString v = QString::fromUtf8(value.data(), qsizetype(value.size()));
    if (const auto it = m_userVars.constFind(n); it != m_userVars.constEnd() && *it == v) {
        return true; // shells set the same values at every prompt
    }
    if (std::size_t(m_userVars.size()) >= MaxUserVars && !m_userVars.contains(n)) {
        // Enough: the pane keeps its variables for its whole life. Said once,
        // so a program that wonders where its variable went can find out.
        if (!std::exchange(m_userVarsFull, true))
            qCWarning(lcPane) << "pane" << m_id << "has" << MaxUserVars << "user variables: new ones are ignored";
        return false;
    }
    m_userVars.insert(n, v);
    // Only the newest value of each name reaches the GUI thread, in the order
    // of the last changes.
    std::erase_if(m_pendingUserVars, [&n](const auto& p) {
        return p.first == n;
    });
    m_pendingUserVars.emplace_back(n, v);
    queueOnce(m_userVarsQueued, [this] {
        std::vector<std::pair<QString, QString>> changed;
        {
            std::lock_guard lock(m_mutex);
            changed.swap(m_pendingUserVars);
        }
        for (const auto& [name, value] : changed)
            Q_EMIT userVarUpdated(name, value);
    });
    return true;
}

QString Pane::contextLabel() const
{
    std::lock_guard lock(m_mutex);
    return m_contextLabel;
}

QString Pane::contextKind() const
{
    std::lock_guard lock(m_mutex);
    return m_contextKind;
}

void Pane::setSeen(bool seen)
{
    if (seen == m_seen)
        return;
    m_seen = seen;
    if (seen) {
        tickAnimations();
    } else {
        m_animationTimer.stop();
        // No frame of the window draws the pane now: the frames that came
        // need not wait for one.
        sessionFramesDrawn();
    }
}

void Pane::sessionFramesDrawn()
{
    if (m_session && m_sessionCredit > 0)
        m_session->giveCredit(m_sessionPane, std::exchange(m_sessionCredit, 0));
}

bool Pane::advanceAnimations()
{
    if (!m_seen) {
        m_animationTimer.stop();
        return false;
    }
    using namespace std::chrono;
    const auto now = std::uint64_t(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
    std::uint64_t next = 0;
    bool changed = false;
    {
        std::lock_guard lock(m_mutex);
        // The images are the reader thread's while it decodes one in the
        // middle of its feed. The timer stays stopped: the call that the
        // feed's end queues (ptyData) ticks them, and starts it again.
        if (m_decoding)
            return false;
        const std::uint64_t before = m_terminal.generation();
        next = m_terminal.advanceAnimations(now);
        changed = m_terminal.generation() != before;
    }
    if (next != 0) {
        // A gap of a replica's image can pass an int of milliseconds.
        const std::uint64_t wait = std::clamp<std::uint64_t>(next - std::min(next, now), 1, std::uint64_t(INT_MAX));
        m_animationTimer.start(int(wait));
    } else {
        m_animationTimer.stop();
    }
    return changed;
}

void Pane::tickAnimations()
{
    if (advanceAnimations()) {
        Q_EMIT contentChanged();
    }
}

void Pane::notify(std::string_view title, std::string_view body)
{
    queueNotification(title, body, false);
}

void Pane::queueNotification(std::string_view title, std::string_view body, bool missed)
{
    QString heading = QString::fromUtf8(title.data(), qsizetype(title.size()));
    QString text = QString::fromUtf8(body.data(), qsizetype(body.size()));
    const std::size_t bytes = std::size_t(heading.size() + text.size()) * sizeof(QChar);
    queueEvent(
        [this, heading = std::move(heading), text = std::move(text), missed] {
            Q_EMIT notificationRequested(heading, text, missed);
        },
        bytes, m_requestBudget);
}

void Pane::pointerShapeChanged(std::string_view shape)
{
    // m_mutex held: only the last shape of a burst matters.
    m_pendingPointerShape = QString::fromUtf8(shape.data(), qsizetype(shape.size()));
    queueOnce(m_pointerShapeQueued, [this] {
        QString shape;
        {
            std::lock_guard lock(m_mutex);
            shape = std::exchange(m_pendingPointerShape, QString());
        }
        Q_EMIT pointerShapeRequested(shape);
    });
}

void Pane::desktopNotification(const AfterglowVt::NotificationRequest& request)
{
    queueDesktopNotification(request, false);
}

void Pane::queueDesktopNotification(const AfterglowVt::NotificationRequest& request, bool missed)
{
    // The icon data is what can be large.
    const bool queued = queueEvent(
        [this, request, missed] {
            Q_EMIT desktopNotificationRequested(request, missed);
        },
        request.title.size() + request.body.size() + request.iconData.size(), m_requestBudget);
    // A query that finds the queue full still gets an answer, as a program
    // waits for it: none that the window did not show.
    if (!queued && request.kind == AfterglowVt::NotificationRequest::Kind::Alive)
        writeToPty(request.aliveReply());
}

bool Pane::clipboardRequest(const AfterglowVt::ClipboardRequest& request)
{
    // A request that finds the queue full gets EBUSY: the program may ask
    // again. ENOSYS, the answer to a false return, would tell it that the
    // terminal has no clipboard, and a client remembers that.
    std::size_t bytes = 0;
    for (const auto& [mime, data] : request.data)
        bytes += mime.size() + data.size();
    if (!queueEvent(
            [this, request] {
                Q_EMIT clipboardRequested(request);
            },
            bytes, m_requestBudget))
        writeToPty(request.refusal("EBUSY"));
    return true;
}

std::string Pane::notificationCapabilities()
{
    return m_notificationsEnabled ? NotificationCenter::capabilities() : std::string();
}

void Pane::flash()
{
    queueOnce(m_flashQueued, [this] {
        Q_EMIT flashRequested();
    });
}

void Pane::programStatusChanged()
{
    // Called on the pty thread, or on the GUI thread by a reset through
    // withTerminal or a session pane's frame: either way m_mutex is held, and
    // the receivers read status().
    queueOnce(m_statusQueued, [this] {
        Q_EMIT statusChanged();
    });
}

QList<PaneStatusRecord> Pane::status() const
{
    std::lock_guard lock(m_mutex);
    const AfterglowVt::ProgramStatus& ps = m_terminal.programStatus();
    QList<PaneStatusRecord> out;
    out.reserve(qsizetype(ps.records().size()));
    auto str = [](std::string_view s) {
        return QString::fromUtf8(s.data(), qsizetype(s.size()));
    };
    for (const AfterglowVt::StatusRecord& r : ps.records()) {
        out.append(PaneStatusRecord{str(r.id), r.state, r.kind, r.progress, str(ps.effectiveApp(r)), str(r.title),
                                    str(r.msg), r.serial});
    }
    return out;
}

Pane::NewestStatus Pane::newestStatus() const
{
    std::lock_guard lock(m_mutex);
    // The newest record stands for the pane, as in the mux daemon
    // (MuxPane::statusOf).
    const AfterglowVt::StatusRecord* newest = nullptr;
    for (const AfterglowVt::StatusRecord& r : m_terminal.programStatus().records()) {
        if (!newest || r.serial >= newest->serial)
            newest = &r;
    }
    if (!newest)
        return {};
    const std::string& text = newest->msg.empty() ? newest->title : newest->msg;
    return {newest->state, QString::fromUtf8(text.data(), qsizetype(text.size()))};
}

void Pane::ptyDataEnd()
{
    // The last history rows of the output go to the packer now, not when
    // more output fills their batch.
    std::lock_guard lock(m_mutex);
    m_terminal.flushHistoryPacking();
}

void Pane::ptyData(std::string_view bytes)
{
    {
        std::unique_lock lock(m_mutex);
        // No bytes after a pause: the output that the terminal held, which
        // can ask again.
        feedLocked(lock, [&] {
            m_terminal.feed(bytes);
        });
        // Transfer and drag commands that wait past their bound hold the
        // output until half of them went (releaseProtocolHold). The look
        // after the pause catches a release that came before it.
        if (m_pty && std::exchange(m_protocolFed, false) && protocolWaiting() > ProtocolHold) {
            m_protocolHeld.store(true);
            m_pty->pauseOutput(true);
            if (protocolWaiting() <= ProtocolHold / 2) {
                m_protocolHeld.store(false);
                m_pty->pauseOutput(false);
            }
        }
        // A download's question holds the output, and so does a download's
        // data that waits for the disk: the PTY reads no more of it, so the
        // program waits, as iTerm2 pauses it, while what the user types still
        // reaches it. The answer, the end of the question and the download's
        // writer resume it (resumeOutputLocked), under this lock or after
        // the pause.
        if (m_pty) {
            if (m_terminal.holdsInput())
                m_pty->pauseOutput(true);
            else if (m_download)
                m_download->pauseIfFull([this] {
                    m_pty->pauseOutput(true);
                });
        }
        if (m_scrollOnOutput.load(std::memory_order_relaxed)) {
            m_terminal.resetViewport();
        }
    }
    // One queued notification at a time. The flag is cleared on the GUI thread
    // when the notification is delivered, so output arriving after that point
    // always produces another one, whether or not a frame was drawn.
    if (!m_notifyPending.exchange(true)) {
        QMetaObject::invokeMethod(
            this,
            [this] {
                m_notifyPending.store(false);
                advanceAnimations();
                // The events of the output that came since this was posted
                // go first: their state is the one that the terminal has now.
                deliverEvents(true);
                Q_EMIT contentChanged();
            },
            Qt::QueuedConnection);
    }
}

void Pane::ptyOutput(std::string_view bytes)
{
    std::lock_guard lock(m_outputMutex);
    const std::size_t room = m_outputLimit > m_output.size() ? m_outputLimit - m_output.size() : 0;
    // Read on to the end, so the program never blocks on a full pipe.
    if (bytes.size() > room)
        m_outputTruncated = true;
    m_output.append(bytes.substr(0, room));
}

std::string Pane::takeOutput(bool* truncated)
{
    std::lock_guard lock(m_outputMutex);
    if (truncated)
        *truncated = m_outputTruncated;
    return std::exchange(m_output, {});
}

void Pane::ptyClosed(int status)
{
    // -1 when the status is unknown, which is no failure to hold for.
    const int code = status == -1 ? -1 : WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
    m_exitCode.store(code);
    if (status == -1) {
        qCInfo(lcPane) << "shell exit status unknown";
    } else if (WIFSIGNALED(status)) {
        qCWarning(lcPane) << "shell killed by signal" << WTERMSIG(status) << (WCOREDUMP(status) ? "(core dumped)" : "");
    } else {
        qCInfo(lcPane) << "shell exited with status" << WEXITSTATUS(status);
    }
    {
        std::unique_lock lock(m_mutex);
        feedLocked(lock, [this] {
            m_terminal.programExited();
        });
        // The command that asked for files is gone. A reset (protocol code
        // 0) is not its end: it still waits for the answer.
        orphanUploadLocked();
        if (m_hold.load() || (m_holdOnFailure.load() && code > 0)) {
            // What waitpid said: a status that is unknown is not 0, and a
            // signal is not the status 128 + N of a shell's $?.
            const QString ending = status == -1 ? tr("The program ended")
                : WIFSIGNALED(status)           ? tr("The program was killed by signal %1").arg(WTERMSIG(status))
                                                : tr("The program exited with status %1").arg(WEXITSTATUS(status));
            m_terminal.feed("\r\n\x1b[0;2m[" + tr("%1. Press any key to close.").arg(ending).toStdString()
                            + "]\x1b[0m\x1b[?25l");
            m_held.store(true);
        }
    }
    if (m_held.load()) {
        QMetaObject::invokeMethod(
            this,
            [this] {
                deliverEvents(true);
                Q_EMIT contentChanged();
            },
            Qt::QueuedConnection);
        return;
    }
    // On the GUI thread, after the events queued before it, and to the
    // window the pane is in by then.
    QMetaObject::invokeMethod(
        this,
        [this] {
            Q_EMIT closed();
        },
        Qt::QueuedConnection);
}

void Pane::holdStartFailure()
{
    {
        const auto lock = lockTerminal();
        m_terminal.feed(
            "\r\n["
            + tr("Unable to start a process. Check the project or the configuration. Press any key to close.")
                  .toStdString()
            + "]\r\n");
        m_held.store(true);
    }
    queueShellCheck();
    Q_EMIT contentChanged();
}

} // namespace Afterglow

namespace Afterglow {
TerminalText Pane::accessibleText(bool cursorRow) const
{
    std::lock_guard lock(m_mutex);
    return TerminalText::capture(m_terminal.screen(),
                                 m_selectionOnAltScreen == m_terminal.modes().altScreen ? &m_selection : nullptr,
                                 cursorRow, m_terminal.options().wordBoundaries);
}
}

namespace Afterglow {
void Pane::queueRequest(std::function<void()> emit)
{
    m_events.push_back(std::move(emit));
    postEvents();
}

std::unique_ptr<DownloadFile> Pane::createDownload(const QString& path, quint64 serial, bool replace, QString& error)
{
    // The writer resumes the output that its full queue paused (ptyData).
    // pauseOutput() is thread-safe; m_pty outlives the calls of each writer
    // (~Pane, DownloadFile::release).
    auto room = [this] {
        if (m_pty)
            m_pty->pauseOutput(false);
        // A session pane held its session's events (applySessionHostCall).
        // Queued: the writer thread; the call goes with the pane.
        else
            QMetaObject::invokeMethod(
                this,
                [this] {
                    if (m_session)
                        m_session->holdEvents(m_sessionPane, MuxClient::EventHold::Download, false);
                },
                Qt::QueuedConnection);
    };
    // The writer's report, in the order of the program's other events.
    auto ended = [this, serial](const QString& target, bool ok, const QString& why) {
        std::lock_guard lock(m_mutex);
        queueRequest([this, serial, target, ok, why] {
            reapDownload(serial);
            Q_EMIT downloadFinished(target, ok, why);
        });
    };
    return DownloadFile::create(path, replace, std::move(room), std::move(ended), error);
}

void Pane::reapDownload(quint64 serial)
{
    std::unique_ptr<DownloadFile> ended;
    {
        std::lock_guard lock(m_mutex);
        const auto it = std::find_if(m_endingDownloads.begin(), m_endingDownloads.end(), [serial](const auto& d) {
            return d.first == serial;
        });
        if (it == m_endingDownloads.end())
            return;
        ended = std::move(it->second);
        m_endingDownloads.erase(it);
    }
    // Its writer has reported, and ends at once: the join takes no time.
}

void Pane::resumeOutputLocked()
{
    if (m_pty)
        m_pty->pauseOutput(false);
}

bool Pane::downloadBegin(std::string_view name, std::int64_t size)
{
    // m_mutex held: the reader thread, or for a session pane the GUI thread.
    // The window asks first, as iTerm2 does; meanwhile the terminal holds the
    // output, and the reader pauses it (ptyData()).
    m_downloadAsked = true;
    const quint64 serial = ++m_downloadSerial;
    queueRequest([this, clean = cleanDownloadName(name), size, serial] {
        Q_EMIT downloadRequested(clean, size, serial);
    });
    return true;
}

void Pane::answerDownload(const QString& path, quint64 serial, bool replace)
{
    // GUI thread. A file only for the question that still waits: one that a
    // reset or the program ended goes without it, and so does a question
    // that a newer one took the place of.
    {
        std::lock_guard lock(m_mutex);
        if (!m_downloadAsked || (serial != 0 && serial != m_downloadSerial))
            return;
        serial = m_downloadSerial;
    }
    // Made without the lock: an open waits as long as its file system does.
    std::unique_ptr<DownloadFile> file;
    if (!path.isEmpty()) {
        QString error;
        file = createDownload(path, serial, replace, error);
        if (!file)
            QMetaObject::invokeMethod(
                this,
                [this, path, error] {
                    Q_EMIT downloadFinished(path, false, error);
                },
                Qt::QueuedConnection);
    }
    // Declared after the file: a file that the question no longer wants goes
    // after the lock.
    const auto lock = lockTerminal();
    if (!m_downloadAsked || serial != m_downloadSerial)
        return;
    m_downloadAsked = false;
    const bool accept = file != nullptr;
    m_download = std::move(file);
    if (m_session) {
        m_session->answerDownload(m_sessionPane,
                                  accept ? AfterglowMux::Attach::DownloadReply::Accept
                                         : AfterglowMux::Attach::DownloadReply::Refuse);
        return;
    }
    m_terminal.answerDownload(accept);
    // The reader parses the output that waited, on its own thread: nothing
    // of the download waits for the GUI thread. A pane without a PTY (a
    // test's feed) has no reader.
    if (m_pty)
        resumeOutputLocked();
    else
        m_terminal.feed({});
}

bool Pane::downloadData(std::string_view bytes)
{
    // m_mutex held. The download's writer takes the bytes.
    return m_download && m_download->write(bytes);
}

void Pane::downloadEnd(bool complete)
{
    // m_mutex held. Before an answer: the window's question goes, and the
    // output that it paused goes on (a reset ended it on the GUI thread).
    if (std::exchange(m_downloadAsked, false)) {
        queueRequest([this] {
            Q_EMIT downloadCancelled();
        });
        resumeOutputLocked();
        return;
    }
    if (!m_download)
        return;
    // The writer renames or removes the file once its queue is written, and
    // reports downloadFinished().
    m_download->finish(complete, tr("The program did not send the whole file."));
    m_endingDownloads.emplace_back(m_downloadSerial, std::move(m_download));
}
}

namespace Afterglow {
FileTransfer* Pane::fileTransfers()
{
    if (!m_fileTransfers) {
        m_fileTransfers = std::make_unique<FileTransfer>();
        // The PTY's output that waits for the worker goes on as it takes the
        // commands (ptyData). The worker ends before m_pty goes (~Pane).
        m_fileTransfers->setInputTaken([this] {
            releaseProtocolHold();
        });
        m_transferQueue.store(m_fileTransfers.get());
        // A program that reads slowly holds the transfer back before the
        // input queue fills and a refused reply ends it.
        m_fileTransfers->setInputBacklog([this] {
            return m_session ? m_session->pendingInput(m_sessionPane) : m_pty ? m_pty->pendingInput() : std::size_t(0);
        });
        connect(m_fileTransfers.get(), &FileTransfer::permissionRequested, this,
                &Pane::fileTransferPermissionRequested);
        // The worker writes the replies of a command after its command
        // closure returned. Until then the reports after it wait.
        connect(m_fileTransfers.get(), &FileTransfer::answering, this, [this] {
            ++m_answersBegun;
            m_protocolQueued.fetch_add(1);
        });
        connect(m_fileTransfers.get(), &FileTransfer::answered, this, &Pane::endAnswerHold);
        connect(m_fileTransfers.get(), &FileTransfer::reply, this, [this](const QByteArray& bytes) {
            if (sendReply(std::string_view(bytes.constData(), std::size_t(bytes.size()))))
                return;
            // A held pane's program has exited, and a session pane's window
            // no longer shows it: no input failed, nothing reads it.
            if (hasProgram() && !isHeld())
                reportInputFailure();
            m_fileTransfers->reset();
        });
    }
    return m_fileTransfers.get();
}
std::pair<std::uint64_t, std::uint64_t> Pane::accessibleSerial() const
{
    std::lock_guard lock(m_mutex);
    // A frame of an animated image changes no text that a reader reads.
    return {m_terminal.textGeneration(), m_selectionSerial};
}

DragDrop* Pane::dragDrop()
{
    if (!m_dragDrop) {
        m_dragDrop = std::make_unique<DragDrop>();
        m_dragDrop->setInputBacklog([this] {
            return m_session ? m_session->pendingInput(m_sessionPane) : m_pty ? m_pty->pendingInput() : std::size_t(0);
        });
        m_dragDrop->setCommandDelivery([this](int waitMs) {
            deliverProtocolCommands(waitMs);
        });
        m_dragDrop->setAnswerWait(m_dragAnswerWait);
        connect(m_dragDrop.get(), &DragDrop::dragStarting, this, &Pane::programDragStarting);
        connect(m_dragDrop.get(), &DragDrop::reply, this, [this](const QByteArray& bytes) {
            if (sendReply(std::string_view(bytes.constData(), std::size_t(bytes.size()))))
                return;
            // A held pane's program has exited, and a session pane's window
            // no longer shows it: no input failed, nothing reads it.
            if (hasProgram() && !isHeld())
                reportInputFailure();
            // Not a terminal reset: the chunks that the program still sends are dropped.
            m_dragDrop->end();
        });
    }
    return m_dragDrop.get();
}
void Pane::setDragAnswerWait(int ms)
{
    m_dragAnswerWait = ms;
    if (m_dragDrop)
        m_dragDrop->setAnswerWait(ms);
}
namespace {
/// What a gap holds for drag and drop after it also took a command of
/// protocol @p code, which the program wrote after the others.
DragDrop::Lost lostAfter(DragDrop::Lost lost, int code)
{
    return code == 72 ? DragDrop::Lost::Packets : code == 0 ? DragDrop::Lost::Reset : lost;
}
} // namespace
void Pane::terminalProtocol(int code, std::string_view payload)
{
    const QByteArray bytes(payload.data(), qsizetype(payload.size()));
    if (code == 72) {
        // Capability replies must precede a DA query in the same PTY read.
        const auto response = DragDrop::queryReply(bytes);
        if (!response.isEmpty()) {
            writeToPty(std::string_view(response.constData(), std::size_t(response.size())));
            return;
        }
    }
    if (m_protocolBlocked) {
        loseProtocolCommands(lostAfter(DragDrop::Lost::Nothing, code), code == 0);
        return;
    }
    const auto charge = bytes.size() + 128;
    if (m_protocolBytes.fetch_add(charge) + charge > ProtocolBudget) {
        m_protocolBytes.fetch_sub(charge);
        loseProtocolCommands(lostAfter(DragDrop::Lost::Nothing, code), code == 0);
        return;
    }
    const auto generation = m_protocolGeneration.load();
    postProtocolCommand([this, code, bytes, generation, charge] {
        m_protocolBytes.fetch_sub(charge);
        if (generation == m_protocolGeneration.load())
            Q_EMIT terminalProtocolRequested(code, bytes);
        else {
            m_protocolStale = lostAfter(m_protocolStale, code);
            m_protocolStaleReset = m_protocolStaleReset || code == 0;
        }
        // After the handler: a transfer command now waits for the worker.
        releaseProtocolHold();
    });
    m_protocolFed = true;
}
void Pane::loseProtocolCommands(DragDrop::Lost lost, bool reset)
{
    if (m_protocolBlocked) {
        // Later commands of the same gap: the last that holds something for
        // drag and drop says what.
        if (lost != DragDrop::Lost::Nothing)
            m_protocolLost = lost;
        m_protocolLostReset = m_protocolLostReset || reset;
        return;
    }
    m_protocolBlocked = true;
    m_protocolLost = lost;
    m_protocolLostReset = reset;
    m_protocolGeneration.fetch_add(1);
    // Queued after every stale command, so it reads the whole gap. The
    // lock keeps a command from being dropped after the gap was read.
    postProtocolCommand([this] {
        DragDrop::Lost lost;
        bool reset;
        {
            std::lock_guard lock(m_mutex);
            lost = m_protocolLost == DragDrop::Lost::Nothing ? m_protocolStale : m_protocolLost;
            reset = m_protocolLostReset || m_protocolStaleReset;
            m_protocolLost = DragDrop::Lost::Nothing;
            m_protocolLostReset = false;
            m_protocolBlocked = false;
        }
        m_protocolStale = DragDrop::Lost::Nothing;
        m_protocolStaleReset = false;
        Q_EMIT terminalProtocolLost(lost, reset);
    });
}

qsizetype Pane::protocolWaiting() const
{
    const FileTransfer* transfer = m_transferQueue.load();
    return m_protocolBytes.load() + (transfer ? transfer->queuedInput() : 0);
}

void Pane::holdSessionProtocol()
{
    // As ptyData() holds the output of a pane's own PTY: the daemon holds
    // the events that the window does not read, and past Mux.eventQueue it
    // pauses the program. The worker that waits for a slow disk does not
    // take the commands past its input queue, which would end every
    // transfer of the pane with ENOMEM.
    if (!m_session || m_protocolHeld.load() || protocolWaiting() <= ProtocolHold)
        return;
    m_protocolHeld.store(true);
    m_session->holdEvents(m_sessionPane, MuxClient::EventHold::Protocol, true);
    // The look after the hold catches a worker that took enough before it.
    releaseProtocolHold();
}

void Pane::releaseProtocolHold()
{
    if (!m_protocolHeld.load() || protocolWaiting() > ProtocolHold / 2)
        return;
    if (m_pty) {
        if (m_protocolHeld.exchange(false))
            m_pty->pauseOutput(false);
        return;
    }
    // A session pane: the GUI thread decides, so that a hold that it makes
    // again in the meantime is not let go by a release from the worker.
    if (QThread::currentThread() != thread()) {
        QMetaObject::invokeMethod(
            this,
            [this] {
                releaseProtocolHold();
            },
            Qt::QueuedConnection);
        return;
    }
    if (m_protocolHeld.exchange(false) && m_session)
        m_session->holdEvents(m_sessionPane, MuxClient::EventHold::Protocol, false);
}

void Pane::postProtocolCommand(std::function<void()> command)
{
    m_protocolQueued.fetch_add(1);
    // A report after this command follows its replies.
    m_openReports.reset();
    // The count drops after the command and the replies that it wrote.
    QMetaObject::invokeMethod(
        &m_protocolCommands,
        [this, command = std::move(command)] {
            command();
            m_protocolQueued.fetch_sub(1);
        },
        Qt::QueuedConnection);
    {
        std::lock_guard lock(m_postedMutex);
        ++m_postedSerial;
    }
    m_posted.notify_all();
}
void Pane::endAnswerHold()
{
    // The worker answers the commands in order.
    ++m_answersEnded;
    while (!m_parkedReports.empty() && m_parkedReports.front().first <= m_answersEnded) {
        writeReports(m_parkedReports.front().second);
        m_parkedReports.pop_front();
    }
    // Last: a report that the program writes meanwhile waits for the parked ones.
    m_protocolQueued.fetch_sub(1);
}
void Pane::deliverProtocolCommands(int waitMs)
{
    std::uint64_t seen;
    {
        std::lock_guard lock(m_postedMutex);
        seen = m_postedSerial;
    }
    QCoreApplication::sendPostedEvents(&m_protocolCommands, QEvent::MetaCall);
    // Commands came since the last call: the caller reads them before it waits.
    const bool delivered = std::exchange(m_deliveredSerial, seen) != seen;
    if (waitMs <= 0 || delivered)
        return;
    const auto posted = [&] {
        std::lock_guard lock(m_postedMutex);
        return m_postedSerial != seen;
    };
    if (m_session && !m_sessionGone && m_session->showing()) {
        // A session pane's commands come on the session's stream, which only
        // this thread reads: the wait reads it, or it would always time out.
        // A session that no longer shows sends none: the wait below sleeps.
        if (!m_session->waitForHostCalls(waitMs, posted))
            return;
        std::lock_guard lock(m_postedMutex);
        m_deliveredSerial = m_postedSerial;
    } else {
        // A command posted after the delivery above ends the wait at once.
        std::unique_lock lock(m_postedMutex);
        if (!m_posted.wait_for(lock, std::chrono::milliseconds(waitMs), [&] {
                return m_postedSerial != seen;
            }))
            return;
        m_deliveredSerial = m_postedSerial;
    }
    QCoreApplication::sendPostedEvents(&m_protocolCommands, QEvent::MetaCall);
}
} // namespace Afterglow
