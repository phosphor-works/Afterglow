// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QByteArray>
#include <QObject>
#include <QStringList>
#include <functional>
#include <memory>

namespace Afterglow {
/// OSC 5113 sessions. Filesystem and compression work runs off the GUI thread.
class FileTransfer : public QObject
{
    Q_OBJECT
public:
    /// The delta limit in bytes until setDeltaLimit() is called. It matches
    /// the default of Terminal.fileTransferDeltaLimit.
    static constexpr qint64 DefaultDeltaLimit = qint64(64) << 30;

    explicit FileTransfer(QObject* parent = nullptr);
    ~FileTransfer() override;
    void handle(const QByteArray& command);
    /// The answer to permissionRequested. A Yes approves the paths that it
    /// gave, and no others.
    void approve(const QString& token, bool allowed);
    /// The prompt of a permission request from @p asker: the question, with
    /// the first paths, a count of the others and a count of the paths that
    /// the answer does not cover, and the detail, with every path that
    /// permissionRequested gives. @p othersRefused tells whether the paths
    /// that the answer does not cover are refused or get a question of their
    /// own. For a write, it also tells that the files that come while the
    /// question shows are refused, also when it lists every file.
    struct Question
    {
        QString text;
        QString detail;
    };
    static Question question(bool writing, const QStringList& paths, int total, bool othersRefused,
                             const QString& asker = {});
    /// Ends the pause after a wrong password at once, in every pane. A test
    /// calls it, so that its pause does not reach the tests after it.
    static void endPasswordPause();
    /// Paths that the question shows in its text, and the characters of each.
    static constexpr int QuestionPaths = 10;
    static constexpr int QuestionLength = 160;
    void reset();
    void abort();
    void setPassword(const QString& password);
    /// The most bytes that a delta upload without a declared size can write.
    /// Copy operations let a few bytes of input write a whole old file again,
    /// so such an upload has no other bound. 0 sets no limit.
    void setDeltaLimit(qint64 bytes);
    /// Reports the bytes that wait in the PTY input queue. Called on the GUI thread.
    /// Outgoing data pauses while it is large.
    void setInputBacklog(std::function<std::size_t()> backlog);
    /// The bytes of the commands that handle() took and the worker has not
    /// handled yet. Thread-safe.
    qsizetype queuedInput() const;
    /// Called on the worker thread each time that it takes a command off the
    /// input queue. A pane resumes its PTY's output with it (Pane::ptyData).
    /// Set it before the first handle().
    void setInputTaken(std::function<void()> taken);
Q_SIGNALS:
    void sessionClosed(const QString& token);
    void reply(const QByteArray& bytes);
    /// handle() took a command. answered() follows once for each, in order,
    /// after the reply() of each packet that the worker queued until it had
    /// handled the command. A packet that a reset, an abort, an overflow or a
    /// cancel drops is not waited for.
    void answering();
    void answered();
    /// @p paths holds at most the first 100 of the @p total paths that wait,
    /// for display: control characters, line separators, invisible format
    /// characters and backslashes in them are written as \uXXXX (\UXXXXXXXX
    /// above U+FFFF). A path that links lead elsewhere has a second line
    /// that names where. For a read, the files that the program asks for, a
    /// directory with a slash: the program reads all of it. For a write, the
    /// destinations of the files that the program named: a send session asks
    /// once every command that reached the GUI thread before its first
    /// waiting file has reached handle() and the worker. The files wait
    /// until the answer. The paths stay as they are: what comes later waits
    /// for a request of its own, unless @p othersRefused, and a Yes approves
    /// only @p paths.
    /// @p othersRefused: the answer refuses the files that @p paths does not
    /// hold, with no other request for them. That is always so for a read,
    /// and for a write in the request that opens in the cooldown after a No.
    void permissionRequested(const QString& token, bool writing, const QStringList& paths, int total,
                             bool othersRefused);

private:
    /// PaneProtocolTest reads deliveryWindowFull(), and MuxClientTest holds
    /// the worker with runOnWorker().
    friend struct FileTransferTestPeer;

    /// True while outgoing packets wait because the GUI thread has not yet
    /// taken the replies posted to it: the worker reads no more of a file
    /// until it does. From any thread, for a test that runs no events.
    bool deliveryWindowFull() const;
    /// Runs @p work on the worker thread, after the commands that handle()
    /// queued before. A test holds the worker with it, as a slow disk does.
    void runOnWorker(std::function<void()> work);

    struct Worker;
    std::unique_ptr<Worker> m_worker;
};
} // namespace Afterglow
