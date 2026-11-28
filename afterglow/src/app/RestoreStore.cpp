// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "RestoreStore.h"

#include <AfterglowProto/Lock.h>
#include <AfterglowVt/StateSync.h>
#include <AfterglowVt/Terminal.h>

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <string>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace Afterglow {

namespace {

constexpr QFileDevice::Permissions OwnerOnly = QFileDevice::ReadOwner | QFileDevice::WriteOwner;
constexpr QFileDevice::Permissions OwnerFolder = OwnerOnly | QFileDevice::ExeOwner;
const QString DocumentFile = QStringLiteral("windows.json");
const QString LockSuffix = QStringLiteral(".lock");
/// The folders of a write and of a claim, with the process that made them.
const QString WritingSuffix = QStringLiteral(".writing-");
const QString ClaimedSuffix = QStringLiteral(".claimed-");
const QString OldSuffix = QStringLiteral(".old-");

/// A folder with mode 0700: a new one, or one that is there, which it sets.
bool ownerFolder(const QString& path)
{
    if (!QDir().mkpath(path))
        return false;
    return QFile::setPermissions(path, OwnerFolder);
}

/// Writes @p bytes to the new file @p path with mode 0600 from the start.
bool writeOwnerFile(const QString& path, const QByteArray& bytes)
{
    const QByteArray name = QFile::encodeName(path);
    const int fd = ::open(name.constData(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return false;
    QFile file;
    if (!file.open(fd, QIODevice::WriteOnly, QFileDevice::AutoCloseHandle)) {
        ::close(fd);
        return false;
    }
    return file.write(bytes) == bytes.size() && file.flush() && ::fsync(fd) == 0;
}

/// The process ID at the end of a folder name after @p suffix, or 0.
qint64 processOf(const QString& name, const QString& suffix)
{
    const qsizetype at = name.lastIndexOf(suffix);
    if (at < 0)
        return 0;
    bool ok = false;
    const qint64 pid = name.mid(at + suffix.size()).toLongLong(&ok);
    return ok && pid > 0 ? pid : 0;
}

bool processRuns(qint64 pid)
{
    return pid > 0 && (::kill(pid_t(pid), 0) == 0 || errno == EPERM);
}

/// Why @p snapshot is not one that this version writes or reads, or empty.
QString invalid(const RestoreSnapshot& snapshot)
{
    const QJsonObject& document = snapshot.document;
    if (document.value(QLatin1String("version")).toInt() != RestoreStore::Version)
        return QStringLiteral("it is of another version of Afterglow");
    if (document.value(QLatin1String("codec")).toString()
        != QLatin1String(AfterglowVt::StateCodec.data(), qsizetype(AfterglowVt::StateCodec.size())))
        return QStringLiteral("its text is in another format");
    const QJsonValue windows = document.value(QLatin1String("windows"));
    if (!windows.isArray())
        return QStringLiteral("it has no windows");
    if (windows.toArray().size() > RestoreStore::MaxWindows)
        return QStringLiteral("it has more than %1 windows").arg(RestoreStore::MaxWindows);
    if (snapshot.panes.size() > RestoreStore::MaxPanes)
        return QStringLiteral("it has more than %1 panes").arg(RestoreStore::MaxPanes);
    qint64 total = 0;
    for (auto it = snapshot.panes.constBegin(); it != snapshot.panes.constEnd(); ++it) {
        if (!RestoreStore::validPaneFile(it.key()))
            return QStringLiteral("it names a pane file %1").arg(it.key());
        if (it.value().size() > RestoreStore::MaxPaneBytes)
            return QStringLiteral("the text of a pane is over %1 MiB").arg(RestoreStore::MaxPaneBytes >> 20);
        total += it.value().size();
    }
    if (total > RestoreStore::MaxSnapshotBytes)
        return QStringLiteral("its text is over %1 MiB").arg(RestoreStore::MaxSnapshotBytes >> 20);
    return {};
}

} // namespace

RestoreStore::RestoreStore(QString root)
    : m_root(std::move(root))
{
    if (!ownerFolder(m_root))
        return;
    // A write or a claim that its process left when it ended, and an older
    // snapshot that a replace did not remove.
    const QDir dir(m_root);
    for (const QFileInfo& entry : dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden)) {
        const QString name = entry.fileName();
        for (const QString& suffix : {WritingSuffix, ClaimedSuffix, OldSuffix}) {
            const qint64 pid = processOf(name, suffix);
            if (pid && pid != QCoreApplication::applicationPid() && !processRuns(pid))
                QDir(entry.absoluteFilePath()).removeRecursively();
        }
    }
}

RestoreStore::~RestoreStore()
{
    for (auto it = m_locks.constBegin(); it != m_locks.constEnd(); ++it)
        AfterglowProto::unlockFile(QFile::encodeName(folder(it.key()) + LockSuffix).toStdString(), it.value());
}

QString RestoreStore::instanceKey(const QString& display, const QString& configPath)
{
    // Short, and a valid file name whatever the path holds.
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(display.toUtf8());
    hash.addData(QByteArrayView("\0", 1));
    hash.addData(configPath.toUtf8());
    return QString::fromLatin1(hash.result().toHex().left(16));
}

bool RestoreStore::validPaneFile(const QString& name)
{
    static const QRegularExpression pattern(QStringLiteral("^pane-[0-9]{1,4}\\.state$"));
    return pattern.match(name).hasMatch();
}

QString RestoreStore::folder(const QString& key) const
{
    return QDir(m_root).filePath(key);
}

bool RestoreStore::hold(const QString& key, QString* error)
{
    if (m_locks.contains(key))
        return true;
    std::string why;
    const int fd = AfterglowProto::lockFile(QFile::encodeName(folder(key) + LockSuffix).toStdString(), &why);
    if (fd == AfterglowProto::LockHeld) {
        if (error)
            *error = QStringLiteral("another Afterglow of this display and configuration runs");
        return false;
    }
    if (fd < 0) {
        if (error)
            *error = QString::fromStdString(why);
        return false;
    }
    m_locks.insert(key, fd);
    return true;
}

QString RestoreStore::write(const QString& key, const RestoreSnapshot& snapshot)
{
    if (const QString why = invalid(snapshot); !why.isEmpty())
        return QStringLiteral("the snapshot is not saved: %1").arg(why);
    const QByteArray document = QJsonDocument(snapshot.document).toJson(QJsonDocument::Compact);
    if (document.size() > MaxDocumentBytes)
        return QStringLiteral("the snapshot is not saved: its windows are over %1 MiB").arg(MaxDocumentBytes >> 20);
    const QString pid = QString::number(QCoreApplication::applicationPid());
    const QString target = folder(key);
    const QString writing = target + WritingSuffix + pid;
    QDir(writing).removeRecursively();
    if (!ownerFolder(m_root) || !QDir().mkdir(writing) || !QFile::setPermissions(writing, OwnerFolder))
        return QStringLiteral("the snapshot is not saved: cannot make %1").arg(writing);
    bool written = writeOwnerFile(QDir(writing).filePath(DocumentFile), document);
    for (auto it = snapshot.panes.constBegin(); written && it != snapshot.panes.constEnd(); ++it)
        written = writeOwnerFile(QDir(writing).filePath(it.key()), it.value());
    if (!written) {
        QDir(writing).removeRecursively();
        return QStringLiteral("the snapshot is not saved: cannot write to %1").arg(writing);
    }
    // In place of an older one: that one goes aside first, and goes after.
    const QString old = target + OldSuffix + pid;
    const bool hadOld = QFileInfo::exists(target) && QDir().rename(target, old);
    if (!QDir().rename(writing, target)) {
        if (hadOld)
            QDir().rename(old, target);
        QDir(writing).removeRecursively();
        return QStringLiteral("the snapshot is not saved: cannot rename %1").arg(writing);
    }
    if (hadOld)
        QDir(old).removeRecursively();
    return {};
}

std::optional<RestoreSnapshot> RestoreStore::claim(const QString& key, QString* error)
{
    const QString target = folder(key);
    if (!QFileInfo(target).isDir())
        return std::nullopt;
    // A lock that this process holds is its own: another holder runs.
    if (!m_locks.contains(key) && AfterglowProto::lockFileHeld(QFile::encodeName(target + LockSuffix).toStdString()))
        return std::nullopt;
    const QString claimed = target + ClaimedSuffix + QString::number(QCoreApplication::applicationPid());
    QDir(claimed).removeRecursively();
    // Of two starts, the first rename takes it.
    if (!QDir().rename(target, claimed))
        return std::nullopt;
    const auto refuse = [&](const QString& why) -> std::optional<RestoreSnapshot> {
        if (error)
            *error = QStringLiteral("the saved windows do not restore: %1").arg(why);
        QDir(claimed).removeRecursively();
        return std::nullopt;
    };
    RestoreSnapshot snapshot;
    qint64 total = 0;
    for (const QFileInfo& entry : QDir(claimed).entryInfoList(QDir::Files | QDir::Hidden | QDir::System)) {
        if (entry.isSymLink())
            return refuse(QStringLiteral("%1 is a link").arg(entry.fileName()));
        const bool isDocument = entry.fileName() == DocumentFile;
        if (!isDocument && !validPaneFile(entry.fileName()))
            return refuse(QStringLiteral("it holds a file %1").arg(entry.fileName()));
        const qint64 limit = isDocument ? MaxDocumentBytes : MaxPaneBytes;
        if (entry.size() > limit)
            return refuse(QStringLiteral("%1 is over %2 MiB").arg(entry.fileName()).arg(limit >> 20));
        total += entry.size();
        if (total > MaxSnapshotBytes)
            return refuse(QStringLiteral("its text is over %1 MiB").arg(MaxSnapshotBytes >> 20));
        QFile file(entry.absoluteFilePath());
        if (!file.open(QIODevice::ReadOnly))
            return refuse(QStringLiteral("cannot read %1").arg(entry.fileName()));
        const QByteArray bytes = file.read(limit + 1);
        if (isDocument) {
            QJsonParseError parse;
            const QJsonDocument json = QJsonDocument::fromJson(bytes, &parse);
            if (!json.isObject())
                return refuse(QStringLiteral("its windows do not read: %1").arg(parse.errorString()));
            snapshot.document = json.object();
        } else {
            snapshot.panes.insert(entry.fileName(), bytes);
        }
    }
    if (snapshot.document.isEmpty())
        return refuse(QStringLiteral("it has no %1").arg(DocumentFile));
    if (const QString why = invalid(snapshot); !why.isEmpty())
        return refuse(why);
    return snapshot;
}

void RestoreStore::finish(const QString& key)
{
    QDir(folder(key) + ClaimedSuffix + QString::number(QCoreApplication::applicationPid())).removeRecursively();
}

void RestoreStore::discard(const QString& key)
{
    QDir(folder(key)).removeRecursively();
}

QByteArray encodePaneState(const AfterglowVt::Terminal& terminal, std::size_t historyRows, qsizetype maxBytes)
{
    // One frame at a time, until the writer has nothing that waits: the
    // first one holds everything but what past its budget waits.
    constexpr std::size_t FrameBytes = std::size_t(1) << 20;
    AfterglowVt::StateWriter writer;
    writer.setReplicaHistory(historyRows);
    QByteArray out;
    do {
        const std::string frame = writer.update(terminal, FrameBytes);
        if (frame.empty())
            break;
        const auto size = std::uint32_t(frame.size());
        if (out.size() + 4 + qsizetype(frame.size()) > maxBytes)
            return {};
        for (int shift = 0; shift < 32; shift += 8)
            out.append(char((size >> shift) & 0xff));
        out.append(frame.data(), qsizetype(frame.size()));
    } while (writer.pending());
    return out;
}

bool applyPaneState(AfterglowVt::Terminal& terminal, QByteArrayView state, QString* error)
{
    AfterglowVt::StateReader reader;
    qsizetype at = 0;
    while (at < state.size()) {
        if (state.size() - at < 4) {
            if (error)
                *error = QStringLiteral("the text of the pane ends in the middle of a frame");
            return false;
        }
        std::uint32_t size = 0;
        for (int i = 0; i < 4; ++i)
            size |= std::uint32_t(std::uint8_t(state[at + i])) << (8 * i);
        at += 4;
        if (qsizetype(size) > state.size() - at) {
            if (error)
                *error = QStringLiteral("the text of the pane ends in the middle of a frame");
            return false;
        }
        std::string why;
        if (!reader.apply(terminal, std::string_view(state.data() + at, size), &why)) {
            if (error)
                *error = QStringLiteral("the text of the pane does not read: %1").arg(QString::fromStdString(why));
            return false;
        }
        at += size;
    }
    return true;
}

} // namespace Afterglow
