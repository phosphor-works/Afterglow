// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QByteArray>
#include <QByteArrayView>
#include <QHash>
#include <QJsonObject>
#include <QString>

#include <cstddef>
#include <optional>

namespace AfterglowVt {
class Terminal;
}

namespace Afterglow {

/// The windows of an instance that Window.restoreAfterLogout saved, and the
/// text of their panes.
struct RestoreSnapshot
{
    /// "version", "codec", "saved" and "windows": each window with its size,
    /// its state and its layout as a project document (ProjectStore).
    QJsonObject document;
    /// The state of each pane that has one, by its file name in the
    /// document: frames of AfterglowVt::StateCodec (encodePaneState).
    QHash<QString, QByteArray> panes;
};

/// The snapshots of Window.restoreAfterLogout: one folder for each instance
/// under a root in the state folder of Afterglow, with mode 0700, and files
/// with mode 0600. An instance holds a lock while it runs (hold()), so a
/// start does not take the snapshot of an instance that still runs. A
/// snapshot is written whole into a folder of its own and renamed into place
/// (write()). A start takes it by renaming it to a name of its own
/// (claim()): of two starts, one gets it. The folders that a process left
/// when it ended in the middle go with the next store of the same root.
class RestoreStore
{
public:
    /// The version of the document: a snapshot of another version is
    /// deleted at its claim, and nothing restores.
    static constexpr int Version = 1;
    /// The limits of a snapshot: past them, write() refuses it, and claim()
    /// deletes it.
    static constexpr qsizetype MaxWindows = 64;
    static constexpr qsizetype MaxPanes = 1024;
    static constexpr qsizetype MaxDocumentBytes = qsizetype(4) << 20;
    static constexpr qsizetype MaxPaneBytes = qsizetype(64) << 20;
    static constexpr qint64 MaxSnapshotBytes = qint64(1) << 30;

    /// The snapshots under @p root, which this makes with mode 0700 when it
    /// is not there. It removes what a process that ended left.
    explicit RestoreStore(QString root);
    ~RestoreStore();
    RestoreStore(const RestoreStore&) = delete;
    RestoreStore& operator=(const RestoreStore&) = delete;

    /// The name of the snapshot of an instance: the Wayland display, and the
    /// configuration file (empty for the default one) that a separate
    /// instance runs with.
    static QString instanceKey(const QString& display, const QString& configPath);

    /// Takes the lock of @p key for this process, until the store goes.
    /// False, with @p error, while another process holds it: another
    /// instance with the same key runs, and its snapshot is not this one's.
    bool hold(const QString& key, QString* error);
    /// Writes the snapshot of @p key, in place of an older one. Empty on
    /// success, else why it did not: then no snapshot of this write stays.
    QString write(const QString& key, const RestoreSnapshot& snapshot);
    /// Takes the snapshot of @p key, and reads it. Nothing when there is
    /// none, when another process holds the lock of @p key, or when it does
    /// not read: then @p error says why, and the snapshot is gone. The
    /// claimed files stay until finish().
    std::optional<RestoreSnapshot> claim(const QString& key, QString* error);
    /// Removes the files of a claim of @p key, after its restore.
    void finish(const QString& key);
    /// Removes the snapshot of @p key, as after a cancelled logout.
    void discard(const QString& key);

    /// Whether @p name can name a pane's file: pane-N.state.
    static bool validPaneFile(const QString& name);

private:
    QString folder(const QString& key) const;
    QString m_root;
    QHash<QString, int> m_locks; ///< key -> descriptor of its lock
};

/// The text of @p terminal for a snapshot: the screen and up to
/// @p historyRows rows of history, with their styles and links, as frames of
/// AfterglowVt::StateCodec, each after its length in 4 bytes, little-endian.
/// Empty when @p maxBytes would not hold them all.
QByteArray encodePaneState(const AfterglowVt::Terminal& terminal, std::size_t historyRows,
                           qsizetype maxBytes = RestoreStore::MaxPaneBytes);
/// Applies the frames of encodePaneState() to @p terminal. False, with
/// @p error, for bytes that do not read: @p terminal may then hold a part.
bool applyPaneState(AfterglowVt::Terminal& terminal, QByteArrayView state, QString* error);

} // namespace Afterglow
