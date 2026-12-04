// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "MuxLayout.h"
#include "MuxPane.h"
#include "MuxStream.h"

#include <AfterglowVt/StateSync.h>
#include <PhosphorChannel/Stream.h>

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <poll.h>

namespace AfterglowMux {

/// What the attachments of a daemon sent of their panes' state, for a
/// measurement (aglow-mux with AGLOW_MUX_STATS, Daemon::writeStats()).
struct FrameStats
{
    std::uint64_t frames = 0; ///< frames that the channels took
    std::uint64_t bytes = 0; ///< the bytes of those frames
    std::uint64_t encodes = 0; ///< the frames that the panes made (MuxPane::frame)
    std::uint64_t encodeNs = 0; ///< the time that the panes took to make them
    std::uint64_t blocked = 0; ///< writes that a full channel refused, to try again
};

class Session;

/// The window that a session shows in. The attach call makes it, and its own
/// connection carries the window's stream from then on: a phosphor-channel
/// stream with the session's layout and state to the window, and back the
/// window's input, its layout, its settings, the panes that it closes, its
/// answers to the calls that the daemon passed it, and the bytes of the
/// command connections that it serves (MuxStream.h). So the window reaches
/// it as it reached the daemon, also through a proxy on another host
/// (`aglow-mux proxy`).
///
/// A pane's frame that the channel refuses waits, and no newer frame is made
/// until it went: a frame covers every change since the one before, so the
/// output that comes meanwhile is in the next one. A slow window sees fewer
/// frames, never a growing queue. Each pane's frames also go on the credit
/// that this window gives (Attach::FrameCredit): a pane without credit makes
/// no frame, so a program that floods its pane costs the daemon about one
/// frame for each frame that the window draws, and the window of another
/// session, or another pane, does not wait for it. Input waits too when the program's PTY has
/// no room for it, or when a pane that waits for a decode already holds its
/// bound of input: in the attachment, for that pane, with the pane's input
/// that follows it. The input of the other panes goes on. Only once the
/// input that waits passes MaxHeldInput does the daemon stop reading the
/// window's control channel, which then fills: the window's layouts, its
/// settings and its answers to forwarded calls of `afterglow ctl` come on it
/// too, and wait with it until a program reads its input or the window goes.
///
/// The window says which panes the user can see (Attach::InputType::Visible).
/// A pane that it does not show, in a tab in the background or a window that
/// nobody sees, gets frames without its screens (StateWriter::updateHeld):
/// a program that floods it costs the window nothing to decode, and the
/// frames say only that its text changed (the window's textChanged). The screens
/// catch up once the pane shows, before each of its host calls, before its
/// exit, and when the window reads the pane's text (Attach::InputType::
/// Refresh). A pane shows until the window says otherwise, also one that
/// links only later. Both come on the action channel, never behind the
/// pane's input that waits for its PTY, nor behind the control channel that
/// held input past MaxHeldInput stops: a program that reads nothing holds
/// neither.
///
/// What a window that does not read makes the daemon hold, for each pane:
/// the frames that the pane's channel takes (the stream's window, 4 MiB), one
/// frame that it refused, and the host calls that wait in the pane
/// (Mux.eventQueue). Then the events that wait: Mux.eventQueue, with one host
/// call, one call of `afterglow ctl` or one part of a command connection past
/// it (relayRoom(): the daemon passes no more of them to a window that has no
/// room), the input above (MaxHeldInput, and the one message that passed it:
/// a whole answer to an upload, as much as one PTY queues), and the parts of
/// the answers to uploads that wait for their end: as much as one PTY
/// queues, for all panes together. A session has at most MaxSessionPanes
/// panes.
///
/// The daemon never blocks on a window. A pane whose program exited keeps
/// its terminal here until its last frames and calls went; a takeover, a
/// detach and the end of the session finish the attachment. It gives the
/// host calls that wait back to their panes (returnHostCalls()), and sends
/// what else waits and its last event, up to FinishWaitMs. Meanwhile the
/// window may still send what it sent before it heard (takeLate()).
class Attachment
{
public:
    /// How long a finished attachment may take to send what waits, in
    /// milliseconds.
    static constexpr int FinishWaitMs = 2000;
    /// The input that the daemon holds for panes whose PTYs have no room,
    /// in bytes, with PhosphorChannel::Stream::FrameCost for each message:
    /// past it, the daemon reads no more of the window's input.
    static constexpr std::size_t MaxHeldInput = std::size_t(4) << 20;

    /// An attachment that shows @p session once it has its connection
    /// (adopt()).
    explicit Attachment(std::string session);
    ~Attachment();
    Attachment(const Attachment&) = delete;
    Attachment& operator=(const Attachment&) = delete;

    /// Takes @p fd, the connection whose attach call made it, after the
    /// daemon answered the call: @p unsent is the end of that answer, which
    /// goes first. The window writes first, as its stream opens its
    /// channels: until then nothing more goes, so that the reader of the
    /// window's call takes no byte of the stream.
    void adopt(int fd, std::string unsent);

    const std::string& session() const
    {
        return m_session;
    }
    /// Finds a pane of any session of the daemon by its ID: the answers of
    /// the window to the calls of a pane that went to another session
    /// before the window heard of it still reach the pane's program.
    void setPaneFinder(std::function<MuxPane*(std::uint32_t)> find)
    {
        m_findPane = std::move(find);
    }
    /// The window's stream started: it wrote its first bytes.
    bool connected() const
    {
        return m_stream != nullptr;
    }
    /// finish() ran: the session no longer shows here.
    bool finishing() const
    {
        return m_finish.has_value();
    }

    /// The stream failed: the attachment is over.
    bool failed() const
    {
        return m_failed;
    }
    /// The descriptor to poll and its events.
    pollfd pollFd() const;
    /// Handles what the poll saw on pollFd(), and sends what changed in
    /// @p session, the session of its name, or nullptr when there is none.
    /// Once finishing(), it sends nothing of the session, and reads what the
    /// window sent before it heard (takeLate()). False when the attachment is
    /// over: the window left or failed, it never came, or a finished one's
    /// window closed or its time ran out.
    bool handle(short revents, Session* session);
    /// Reads what the window sent so far, before a takeover or a detach
    /// finishes the attachment: its last layout and the panes that it
    /// closed count, and the new window gets them.
    void catchUp(Session& session);
    /// Reads what a window whose output failed sent before it closed: its
    /// answers to calls, the end of a run, its last input. A write fails when
    /// the window closed, and these are still in the socket.
    void readAfterFailure(Session* session);
    /// What the window of a finished attachment sent before it heard, which
    /// the daemon applies to the session of its name (Daemon::applyLate):
    /// the panes that it closed, and its last layout. Its input for the
    /// programs went to the panes that remain: the answers to the calls that
    /// it got, and what the user typed. A Kill and a resize do not count.
    struct Late
    {
        std::vector<std::uint32_t> closedPanes;
        std::optional<Layout> layout;
        /// Session::layoutChanges() at the finish: a change of `afterglow
        /// ctl` since then counts over the window's late layout.
        std::uint64_t layoutChanges = 0;
    };
    Late takeLate();
    /// Sends what changed in @p session, nullptr once finishing(), and what
    /// waits.
    void pump(Session* session);
    /// Work waits that the next pass can do at once: a frame that can go,
    /// input that went and whose next input the window's channel holds, or
    /// the last event of a finished one. The daemon polls without waiting.
    bool busy() const;
    /// The time left for the window to start its stream, or for a finished
    /// attachment to send what waits; -1 when neither waits.
    int timeoutMs() const;
    /// The window asked to end the session (Attach::InputType::Kill). Once.
    bool takeKill()
    {
        return std::exchange(m_kill, false);
    }

    /// Takes the pane whose program exited: its last frames go, then its
    /// channel closes and PaneClosed follows.
    void paneClosed(std::unique_ptr<MuxPane> pane);
    /// Pane @p id left the session, at the window's ClosePane or for another
    /// session (Fn::BreakOut, Fn::JoinPane, the movePane of the control
    /// target): the window no longer shows it, so its channel closes at once
    /// and PaneClosed follows, with no status. The host calls of a pane that
    /// goes on in another session, @p moved, get the answers of a pane that
    /// no window shows, and its bells and notifications go to the window of
    /// the session that holds it then (MuxPane::keepUnsent): this window does
    /// not get them. The bytes that it holds for @p moved, and those that the
    /// window sends it before it hears, still go to its program
    /// (setPaneFinder()), also once the attachment finished.
    void paneRemoved(std::uint32_t id, MuxPane* moved = nullptr)
    {
        panesRemoved({{id, moved}});
    }
    /// paneRemoved() for each pane, with one pass over what waits.
    void panesRemoved(const std::vector<std::pair<std::uint32_t, MuxPane*>>& panes);
    /// Whether pane @p id left this window for another session, and the
    /// window still holds it: it cannot come back into this stream yet.
    bool stillLeaving(std::uint32_t id) const
    {
        return m_leftPanes.contains(id);
    }
    /// Ends the attachment: its input for the session no longer counts but
    /// as takeLate() says, and once the panes that closed sent their last
    /// frames, @p type is the last event. A window that did not connect yet
    /// gets it when it does. The host calls that did not go yet go back to
    /// the panes of @p session (returnHostCalls()), and the calls of the
    /// control target that did not go yet never go. The input that waits
    /// for a PTY goes as for a window that left: the bytes, a reset and a
    /// clear once, without a wait, and no size. Without @p session (it
    /// ended), only the bytes of the panes that went to another session.
    ///
    /// The answers of a program's queries can come out of order then: the
    /// calls that go back are answered at once, as a pane that no window
    /// shows answers them, and the newer calls of a new window too, while the
    /// window answers the older calls that it got before it heard
    /// (readLate()). A program that fences a query with DA1 sees the fence
    /// answered first: the window's answer to the query comes after it.
    void finish(Attach::EventType type, Session* session = nullptr);
    /// Drops the host calls that wait for the channel. Those of the live panes
    /// of @p session get the answers of a pane that no window shows: the
    /// window never gets them. A call whose first parts went goes on unless
    /// @p windowGone: then the stream sends nothing more.
    void returnHostCalls(Session* session, bool windowGone = false);
    /// The bytes of the events that wait in the daemon's queue for the
    /// window: Mux.eventQueue, with Host::CallCost for each. Host calls wait
    /// in each pane's queue past it (MuxPane::setWindow). While the queue is
    /// below it, each pane in turn takes its share of what is left, and at
    /// least one call, so the queue can pass it by one call.
    void setEventQueue(std::size_t bytes)
    {
        m_eventQueue = bytes;
    }
    std::size_t eventQueue() const
    {
        return m_eventQueue;
    }
    /// The most history rows that the window keeps for each pane: the
    /// frames carry no older ones (StateWriter::setReplicaHistory).
    void setReplicaHistory(std::size_t rows)
    {
        m_replicaHistory = rows;
    }
    /// Counts what the panes send in @p stats, which outlives the
    /// attachment, or nothing with nullptr (the default): then no clock is read.
    void setStats(FrameStats* stats)
    {
        m_stats = stats;
    }
    /// Whether the attach answer said that the session is an agent session.
    /// One that becomes one later gets the agent call of the control target
    /// after its layout (pump()), also when it became one before the window
    /// started its stream.
    void setAgentTold(bool told)
    {
        m_agentTold = told;
    }
    /// The session got the name @p name (Fn::RenameSession). The window
    /// hears of it with the sessionRenamed call of the control target after
    /// its layout (pump()): the attach answer may have named the old one.
    void renameSession(std::string name)
    {
        m_session = std::move(name);
        m_nameTold = false;
    }
    /// A window shows the session's panes now: connected, and not finishing.
    bool showing() const
    {
        return m_stream && !m_finish && !m_failed;
    }
    /// The window got the session's layout (the first event): a layout of
    /// another window no longer changes what it shows.
    bool layoutSent() const
    {
        return m_layoutSent;
    }
    /// A number that no other attachment of the daemon has: which window a
    /// pane's host calls wait for (MuxPane::setWindow).
    std::uint64_t serial() const
    {
        return m_serial;
    }
    /// A call of the control target for the window to answer (an
    /// Attach::EventType::Control event): @p json is its {"id", "fn", "args"}
    /// and, for a call of a client, its "client" (MuxStream.h). One that has
    /// not gone when the attachment finishes never goes: the window does not
    /// run a call whose client hears that it failed.
    void sendControl(std::string json);
    /// The answers of the window to those calls, as their JSON, oldest first.
    std::vector<std::string> takeControlReplies()
    {
        return std::exchange(m_controlReplies, {});
    }
    /// A part of a command connection that the window serves (an
    /// Attach::EventType::Commands event).
    void sendRelay(const Attach::RelayFrame& frame);
    /// The events that wait for the window are under eventQueue(): the
    /// daemon reads the next line of a command client. A client that sends
    /// faster than the window takes waits in its socket.
    bool relayRoom() const
    {
        return m_waitingBytes < m_eventQueue;
    }
    /// The parts of command connections that the window sent, oldest first:
    /// Bytes and End only.
    std::vector<Attach::RelayFrame> takeRelayFrames()
    {
        return std::exchange(m_relayFrames, {});
    }
    /// Input of the window for pane @p pane waits for room in its PTY: input
    /// of another client would pass it.
    bool holdsInput(std::uint32_t pane) const
    {
        return m_heldInput.contains(pane);
    }

private:
    struct PaneLink
    {
        std::uint32_t channel = 0;
        PhosphorChannel::StreamWriter* writer = nullptr;
        AfterglowVt::StateWriter state;
        std::string waiting; ///< a frame that the channel refused
        bool started = false; ///< the first frame went
        bool deferred = false; ///< the last frame waits for a decode: the host calls after it wait too
        /// The window shows the pane, or did not say yet (InputType::Visible).
        bool shown = true;
        /// The last sendFrame() was for the screens: the history and images
        /// that wait are work for the next pass.
        bool screens = true;
        /// The Refresh inputs that the next frame marks the text for
        /// (StateWriter::markText).
        std::uint64_t refreshes = 0;
        /// The Refresh inputs whose text the writer marked: their Refreshed
        /// events go once the frames that it made carry it, also one that
        /// waits for the channel (waiting), as many as fit the queue
        /// (Mux.eventQueue) in each pass. The frames carry the screens
        /// meanwhile.
        std::uint64_t marked = 0;
        std::uint64_t frames = 0; ///< the frames written on the channel, which each host call names
        /// The frames that the pane may still send before the window gives
        /// credit back (Attach::FrameCredit, InputType::Credit). A frame
        /// takes one, also one that the channel refused.
        std::uint32_t credit = Attach::FrameCredit;
        /// The frames that the pane may send past its credit after the
        /// window's input for it, until the next Credit, and the frames that
        /// went past it since the last one: together at most
        /// Attach::InputFrameCredit.
        std::uint32_t inputCredit = 0;
        std::uint32_t inputFrames = 0;
        std::unique_ptr<MuxPane> closed; ///< the pane once its program exited
    };

    /// The window wrote its first bytes: its stream starts here too.
    void startStream();
    void readInput(Session& session);
    /// Reads the bytes of the window's command connections (m_relayFrames).
    /// False when the window failed.
    bool readCommands();
    /// readInput() once finishing(): what counts goes to m_late. Without
    /// @p session (it ended), the bytes of the panes that went to another
    /// session still go.
    void readLate(Session* session);
    /// Gives @p message to its pane: one of @p session, or for its bytes one
    /// that went to another session. Without @p session (it ended), only
    /// the latter. False when the pane takes no bytes now and @p windowLeft
    /// is not: its PTY has no room, or the pane's input that waits behind a
    /// decode reached its bound (MuxPane::Input::Full). Then it waits. With
    /// @p windowLeft, bytes that the pane refuses are lost, and so are the
    /// pane's bytes after them (m_cutPanes). The answer to an upload goes
    /// as bytes too, only when it is this window's (MuxPane::uploadAnswer()).
    bool deliver(Session* session, const Attach::Input& message, bool windowLeft);
    /// Holds @p message behind the input that waits for its pane.
    void hold(Attach::Input message);
    /// Takes a part of an upload's answer (Attach::InputType::UploadAnswer
    /// and UploadAnswerPart) into m_uploads, or other input. Gives back the
    /// message to deliver: the whole answer as an UploadAnswer once its last
    /// part came, other input as it is. Nothing for a part, and for a window
    /// that failed (m_failed): answers that wait for their parts larger
    /// together than a PTY's queue, or input of the pane in the middle of
    /// its answer.
    std::optional<Attach::Input> takeUpload(Attach::Input message);
    /// Sends the input that waits for room in each PTY, as far as it goes;
    /// with @p windowLeft, it waits for nothing. True when some went.
    bool sendHeldInput(Session& session, bool windowLeft);
    /// The pane's link, made now with the lowest channel that is free.
    /// Nullptr when no channel is free, until the window reads one that
    /// closed to its end, before the window's hello, whose limits it waits
    /// for, or when the stream failed (m_failed).
    PaneLink* link(MuxPane& pane);
    /// Sends the next frame of @p pane. True when nothing of it waits: no
    /// refused frame, no change and no history. The frames of a pane that
    /// the window does not show leave out the screens, until the pane shows,
    /// a host call waits, or its program exited (MuxPane::frame).
    bool sendFrame(PaneLink& link, MuxPane& pane);
    /// Sends the host calls of @p pane that fit @p budget bytes of the queue,
    /// and at least one while the queue is below its limit, in parts when a
    /// call is larger than one frame (Attach::HostPartBytes), each with the
    /// frames that @p link wrote before it.
    void sendHostCalls(const PaneLink& link, MuxPane& pane, std::size_t budget);
    /// The last frames, calls and PaneClosed of the panes whose programs
    /// exited.
    void sendClosed();
    /// @p call: the host call that the event holds or holds a part of.
    void sendEvent(const Attach::Event& event, std::shared_ptr<const std::string> call = {});
    void flushEvents();
    bool finished() const;

    int m_fd = -1; ///< the connection, until the stream takes it
    std::string m_unsent; ///< the end of the answer to the attach call
    std::string m_session;
    std::chrono::steady_clock::time_point m_deadline; ///< for the window's stream, then to finish
    std::unique_ptr<PhosphorChannel::Stream> m_stream;
    PhosphorChannel::StreamWriter* m_events = nullptr;
    struct WaitingEvent
    {
        std::string encoded;
        std::uint32_t pane = 0;
        /// A host call, or a part of one: the call whole, which goes back to
        /// its pane when the window does not get it.
        std::shared_ptr<const std::string> call;
        bool last = true; ///< not a part that more parts follow
        bool control = false; ///< a call of the control target (sendControl())
    };
    /// The call whose parts go, after its first went: its other parts go too.
    std::shared_ptr<const std::string> m_partSent;
    std::deque<WaitingEvent> m_waitingEvents; ///< events that the channel did not take yet
    std::size_t m_waitingBytes = 0; ///< with Host::CallCost for each
    std::size_t m_eventQueue = std::size_t(DefaultEventQueue);
    std::size_t m_replicaHistory = ~std::size_t(0);
    FrameStats* m_stats = nullptr;
    std::uint64_t m_serial = 0;
    std::map<std::uint32_t, PaneLink> m_panes; ///< by pane id
    /// Panes whose programs exited before they had a channel: they link
    /// once one is free, and then close as the others do.
    std::vector<std::unique_ptr<MuxPane>> m_closedUnlinked;
    /// No channel was free in this pump: the other panes do not ask again.
    bool m_noChannel = false;
    /// The pane whose turn comes first in the next pump.
    std::size_t m_turn = 0;
    /// By pane: the input that its PTY refused (MuxPane::Input::Full), and
    /// the pane's input that came after it, in order.
    std::map<std::uint32_t, std::deque<Attach::Input>> m_heldInput;
    std::size_t m_heldBytes = 0; ///< of m_heldInput, as MaxHeldInput counts
    bool m_inputDue = false; ///< held input went in pump(): the next handle() reads what follows it
    Late m_late;
    std::function<MuxPane*(std::uint32_t)> m_findPane;
    /// The panes that went to another session while this window showed them,
    /// while they run.
    std::set<std::uint32_t> m_movedPanes;
    /// The panes that went to another session while this window showed
    /// them, until the window let them go (InputType::PaneForgotten).
    std::set<std::uint32_t> m_leftPanes;
    /// The panes whose bytes a PTY refused after the window left: their
    /// bytes after those go nowhere, so that a paste cut in the middle does
    /// not run with the Enter after it.
    std::set<std::uint32_t> m_cutPanes;
    /// What the window said of each pane of the session that it can see
    /// (InputType::Visible), also before the pane's link: a link starts
    /// with it.
    std::map<std::uint32_t, bool> m_visible;
    std::optional<Attach::EventType> m_finish;
    bool m_finishSent = false;
    bool m_layoutSent = false; ///< the first event, before any PaneOpened
    bool m_agentTold = false; ///< the window knows that the session is an agent's (setAgentTold())
    bool m_nameTold = true; ///< the window knows the session's name (renameSession())
    std::vector<std::string> m_controlReplies; ///< Attach::InputType::ControlReply, for the daemon
    std::string m_controlReplyParts; ///< the ControlReplyPart frames of the reply that comes
    /// By pane: the UploadAnswerPart frames of the answer that comes. The
    /// program gets none of it unless all of it came: a cut archive would
    /// hold it as long as a missing one, and Ctrl+C is the person's.
    std::map<std::uint32_t, std::string> m_uploads;
    std::size_t m_uploadBytes = 0; ///< of m_uploads
    std::vector<Attach::RelayFrame> m_relayFrames; ///< from CommandsChannel, for the daemon
    bool m_outputEnded = false; ///< all went, and the stream's output ended: the window closes

    bool m_kill = false;
    bool m_failed = false;
};

} // namespace AfterglowMux
