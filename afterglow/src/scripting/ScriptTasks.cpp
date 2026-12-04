// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ScriptTasks.h"
#include "ScriptFiles.h"
#include "OverlaySpec.h"
#include <QDir>
#include <QFileInfo>
#include <QFile>
#include <PhosphorFsLoader/WatchedFileSet.h>
#include <AfterglowProto/Zlib.h>

#include <QFutureWatcher>
#include <QProcess>
#include <QProcessEnvironment>
#include <QStandardPaths>
#include <QThreadPool>
#include <QTimer>
#include <QtEndian>
#include <QtConcurrentRun>
#include <QMutex>
#include <QSemaphore>
#include <atomic>
#include <cmath>
#include <optional>
#include <string_view>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

namespace Afterglow {
using Result = ScriptHost::EffectResult;
namespace {
Result failure(const char* code, const QString& text)
{
    return {text, {}, QString::fromLatin1(code)};
}
// read_file, read_bytes and watch_file accept the same paths.
bool validPath(const QString& path)
{
    // Not QDir::isAbsolutePath: it takes ":file" for a Qt resource.
    return path.size() <= 4096 && !path.contains(QChar(0)) && path.startsWith(QLatin1Char('/'));
}
int bounded(const QVariantMap& effect, const char* key, int fallback, int low, int high)
{
    const double value = effect.value(QLatin1String(key), fallback).toDouble();
    return std::isfinite(value) && value == std::floor(value) && value >= low && value <= high ? int(value) : -1;
}
/// The most bytes that read_bytes reads, and the most that it inflates to.
constexpr int MaxReadBytes = 1024 * 1024;
/// The options of a read_bytes effect, checked on the GUI thread.
struct ByteRead
{
    qint64 offset = 0;
    int length = 65536;
    bool inflate = false, records = false;
    int maxOutput = MaxReadBytes;
};
std::optional<ByteRead> byteRead(const QVariantMap& effect, QString& error)
{
    ByteRead read;
    // A Luau number holds every integer up to 2^53 exactly.
    const double offset = effect.value(QStringLiteral("offset"), 0).toDouble();
    if (!std::isfinite(offset) || offset != std::floor(offset) || offset < 0 || offset >= 9007199254740992.0) {
        error = QStringLiteral("offset must be a whole number of bytes from 0 to 2^53 - 1");
        return std::nullopt;
    }
    read.offset = qint64(offset);
    read.length = bounded(effect, "length", 65536, 1, MaxReadBytes);
    if (read.length < 0) {
        error = QStringLiteral("length must be a whole number of bytes from 1 to %1").arg(MaxReadBytes);
        return std::nullopt;
    }
    const QString inflate = effect.value(QStringLiteral("inflate")).toString();
    const QString records = effect.value(QStringLiteral("records")).toString();
    if (!inflate.isEmpty() && inflate != QLatin1String("zlib")) {
        error = QStringLiteral("inflate must be \"zlib\"");
        return std::nullopt;
    }
    if (!records.isEmpty() && records != QLatin1String("u32le")) {
        error = QStringLiteral("records must be \"u32le\"");
        return std::nullopt;
    }
    read.inflate = !inflate.isEmpty();
    read.records = !records.isEmpty();
    const bool limited = effect.contains(QStringLiteral("max_output"));
    if (!read.inflate && (read.records || limited)) {
        error = QStringLiteral("records and max_output need inflate = \"zlib\"");
        return std::nullopt;
    }
    read.maxOutput = bounded(effect, "max_output", MaxReadBytes, 1, MaxReadBytes);
    if (read.maxOutput < 0) {
        error = QStringLiteral("max_output must be a whole number of bytes from 1 to %1").arg(MaxReadBytes);
        return std::nullopt;
    }
    return read;
}
enum class Inflated : std::uint8_t {
    Done,
    Limit, ///< the output would pass the limit
    Invalid,
    Incomplete, ///< the input ends inside the stream
};
/// Inflates the one zlib stream at the start of @p in onto @p out, at most
/// @p limit bytes. @p used is the input of the stream. @p out is as it was
/// unless the result is Done.
Inflated inflateOnto(std::string_view in, QByteArray& out, qsizetype limit, std::size_t& used,
                     const std::atomic<bool>& cancelled)
{
    AfterglowProto::ZlibStream stream(AfterglowProto::ZlibStream::Mode::Inflate);
    if (!stream.valid())
        return Inflated::Invalid;
    stream.setInput(in);
    const qsizetype start = out.size();
    auto result = AfterglowProto::ZlibStream::Result::Ok;
    while (result == AfterglowProto::ZlibStream::Result::Ok && !cancelled) {
        // One byte past the limit shows that the data passes it.
        const qsizetype room = std::min<qsizetype>(65536, limit - (out.size() - start) + 1);
        const qsizetype at = out.size();
        out.resize(at + room);
        std::size_t produced = 0;
        result = stream.step(out.data() + at, std::size_t(room), produced);
        out.resize(at + qsizetype(produced));
        if (out.size() - start > limit) {
            out.resize(start);
            return Inflated::Limit;
        }
    }
    if (result != AfterglowProto::ZlibStream::Result::End) {
        out.resize(start);
        // No input left on a stream that has not ended: the data stops early.
        return result == AfterglowProto::ZlibStream::Result::Error && stream.inputLeft() == 0 ? Inflated::Incomplete
                                                                                              : Inflated::Invalid;
    }
    used = in.size() - stream.inputLeft();
    return Inflated::Done;
}
/// The result of read_bytes from the bytes @p raw at @p read.offset of a file
/// of @p size bytes.
Result byteResult(const QByteArray& raw, const ByteRead& read, qint64 size, const std::atomic<bool>& cancelled)
{
    const bool atEnd = read.offset + raw.size() >= size;
    QVariantMap data{{QStringLiteral("size"), size}};
    if (!read.inflate) {
        data.insert(QStringLiteral("bytes"), raw);
        data.insert(QStringLiteral("next"), read.offset + raw.size());
        return {{}, data, {}};
    }
    QByteArray out;
    const std::string_view in(raw.constData(), std::size_t(raw.size()));
    if (!read.records) {
        std::size_t used = 0;
        switch (inflateOnto(in, out, read.maxOutput, used, cancelled)) {
        case Inflated::Done:
            break;
        case Inflated::Limit:
            return failure("output_limit", QStringLiteral("The zlib data inflates to more than max_output bytes"));
        case Inflated::Incomplete:
            return failure("operation_failed",
                           atEnd ? QStringLiteral("The file ends inside the zlib data")
                                 : QStringLiteral("The zlib data is longer than length bytes"));
        case Inflated::Invalid:
            return failure("operation_failed", QStringLiteral("The bytes are not valid zlib data"));
        }
        data.insert(QStringLiteral("bytes"), out);
        data.insert(QStringLiteral("next"), read.offset + qint64(used));
        return {{}, data, {}};
    }
    std::size_t at = 0;
    int count = 0;
    while (at < in.size() && !cancelled) {
        // A record that does not end within the bytes read waits for the next read.
        if (in.size() - at < 4)
            break;
        const std::size_t length = qFromLittleEndian<quint32>(in.data() + at);
        if (length > in.size() - at - 4)
            break;
        std::size_t used = 0;
        const auto inflated = inflateOnto(in.substr(at + 4, length), out, read.maxOutput - out.size(), used, cancelled);
        if (inflated == Inflated::Limit) {
            if (count == 0)
                return failure("output_limit",
                               QStringLiteral("The record at offset %1 inflates to more than max_output bytes")
                                   .arg(read.offset + qint64(at)));
            break;
        }
        // Each record is one zlib stream and nothing more.
        if (inflated != Inflated::Done || used != length)
            return failure(
                "operation_failed",
                QStringLiteral("The record at offset %1 is not valid zlib data").arg(read.offset + qint64(at)));
        at += 4 + length;
        ++count;
    }
    // No whole record, and the bytes were not empty: the next read would stop at the same place.
    if (count == 0 && !in.empty() && !cancelled)
        return failure("operation_failed",
                       atEnd ? QStringLiteral("The file ends inside the record at offset %1").arg(read.offset)
                             : QStringLiteral("The record at offset %1 is longer than length bytes").arg(read.offset));
    data.insert(QStringLiteral("bytes"), out);
    data.insert(QStringLiteral("records"), count);
    data.insert(QStringLiteral("next"), read.offset + qint64(at));
    return {{}, data, {}};
}
constexpr int FileWorkers = 8;
QSemaphore fileSlots(FileWorkers);
/// The slots that one script can hold: a script that reads from a mount
/// that does not answer must leave reads for the others. By script id, not
/// instance: a read that blocks keeps its slot after a reload too.
constexpr int FileWorkersPerScript = FileWorkers / 2;
QMutex readersLock;
QHash<QString, int> readers;
QString scriptOf(const QString& owner)
{
    return owner.left(owner.lastIndexOf(QLatin1Char('@')));
}
// Reads that block in the kernel (a stalled network mount) keep their thread,
// so they get their own pool and never starve the global one.
QThreadPool* filePool()
{
    static QThreadPool* pool = [] {
        auto* p = new QThreadPool;
        p->setMaxThreadCount(FileWorkers);
        return p;
    }();
    return pool;
}
}
struct ScriptTasks::Task : QObject
{
    QString owner, id;
    QString request; ///< the effect's request ID
    Completion complete;
    Event event;
    QProcess* process = nullptr;
    qint64 group = 0; ///< the process group of a started job, which outlives its leader
    QByteArray output, errors;
    quint64 key = 0; ///< of a timer or a watcher
    bool done = false, truncated = false;
    bool fired = false; ///< a one-shot timer whose call has not been claimed
    std::shared_ptr<std::atomic<bool>> cancelled = std::make_shared<std::atomic<bool>>(false);
    explicit Task(QObject* parent)
        : QObject(parent)
    {
    }
};
ScriptTasks::~ScriptTasks()
{
    const auto owners = m_tasks.keys();
    for (const auto& owner : owners)
        clear(owner);
}
void ScriptTasks::finish(Task* task, Result result, bool deliver)
{
    if (task->done)
        return;
    task->done = true;
    *task->cancelled = true;
    m_tasks[task->owner].remove(task->id);
    if (m_tasks[task->owner].isEmpty())
        m_tasks.remove(task->owner);
    if (task->key)
        m_keyed.remove(task->key);
    // Children the job left behind stay in its group after a normal exit.
    if (task->group > 0)
        ::kill(-pid_t(task->group), SIGKILL);
    if (auto* process = task->process; process && process->state() != QProcess::NotRunning) {
        // Deleting a running QProcess waits for it on this thread. Let it
        // reap the killed process in the background instead.
        process->disconnect(task);
        process->setParent(nullptr);
        connect(process, &QProcess::finished, process, &QObject::deleteLater);
        process->kill();
    }
    result.data.insert(QStringLiteral("name"), task->id);
    auto complete = std::move(task->complete);
    task->deleteLater();
    if (deliver && complete)
        complete(std::move(result));
}
void ScriptTasks::clear(const QString& owner)
{
    const auto tasks = m_tasks.value(owner).values();
    for (auto* task : tasks)
        finish(task, {}, false);
}
void ScriptTasks::cancel(const QString& owner, const QString& prefix)
{
    const auto tasks = m_tasks.value(owner).values();
    // Only a task with a result is waited for: a timer or a watcher started by an awaited effect is the script's.
    for (auto* task : tasks) {
        if (task->complete && task->request.startsWith(prefix))
            finish(task, {}, false);
    }
}
bool ScriptTasks::claim(quint64 key)
{
    auto* task = m_keyed.value(key);
    if (!task)
        return false;
    if (task->fired)
        finish(task, {}, false);
    return true;
}
Result ScriptTasks::apply(const QString& owner, const QVariantMap& e, Completion complete, Event event)
{
    const QString kind = e.value(QStringLiteral("kind")).toString();
    const QString id = e.value(QStringLiteral("name")).toString();
    if (id.isEmpty() || id.size() > 64)
        return failure("invalid_effect", QStringLiteral("task name must contain 1 to 64 characters"));
    if (kind == QLatin1String("cancel")) {
        if (auto* task = m_tasks.value(owner).value(id))
            finish(task, failure("cancelled", QStringLiteral("Operation canceled")));
        return {};
    }
    if (m_tasks.value(owner).contains(id))
        return failure("busy", QStringLiteral("A task with this name already exists"));
    if (m_tasks.value(owner).size() >= 16)
        return failure("rate_limited", QStringLiteral("At most 16 active tasks per script"));
    int total = 0;
    for (const auto& tasks : m_tasks)
        total += tasks.size();
    if (total >= 128)
        return failure("rate_limited", QStringLiteral("Global task limit reached"));
    const int timeout = bounded(e, "timeout_ms", 30000, 1, 600000);
    const int maxBytes = bounded(e, "max_bytes", 65536, 1, 1024 * 1024);
    if (timeout < 0 || maxBytes < 0)
        return failure("invalid_effect", QStringLiteral("Invalid timeout_ms or max_bytes"));
    auto* task = new Task(this);
    task->owner = owner;
    task->id = id;
    task->event = std::move(event);
    task->request = e.value(QStringLiteral("request_id")).toString();
    m_tasks[owner].insert(id, task);
    auto reject = [&](const QString& message) {
        finish(task, {}, false);
        return failure("invalid_effect", message);
    };
    if (kind == QLatin1String("timer")) {
        const int delay = bounded(e, "delay_ms", 1000, 1, 3600000);
        const int repeat = bounded(e, "repeat_ms", 0, 0, 3600000);
        if (delay < 0 || repeat < 0 || (repeat && repeat < 250))
            return reject(QStringLiteral("Timers require delay_ms >= 1 and repeat_ms = 0 or >= 250"));
        auto* timer = new QTimer(task);
        timer->setSingleShot(true);
        task->key = ++m_lastKey;
        m_keyed.insert(task->key, task);
        connect(timer, &QTimer::timeout, task, [this, task, timer, repeat] {
            if (task->done)
                return;
            // A copy: the call can end the task.
            const auto event = task->event;
            if (!repeat)
                task->fired = true;
            if (event)
                event(QStringLiteral("on_timer"), {{QStringLiteral("name"), task->id}}, task->key);
            else if (!repeat)
                finish(task, {}, false);
            if (repeat && !task->done)
                timer->start(repeat);
        });
        timer->start(delay);
        return {};
    }
    if (kind == QLatin1String("watch_file")) {
        const QString path = e.value(QStringLiteral("path")).toString();
        if (!validPath(path))
            return reject(QStringLiteral("watch_file needs an absolute path of at most 4096 characters"));
        if (!QFileInfo(path).isFile())
            return reject(QStringLiteral("watch_file requires an existing regular file"));
        auto* watcher = new PhosphorFsLoader::WatchedFileSet(task);
        watcher->setDebounceInterval(250);
        watcher->setPaths({path});
        task->key = ++m_lastKey;
        m_keyed.insert(task->key, task);
        connect(watcher, &PhosphorFsLoader::WatchedFileSet::filesChanged, task, [task, path] {
            if (task->done)
                return;
            task->event(QStringLiteral("on_file_changed"),
                        {{QStringLiteral("name"), task->id},
                         {QStringLiteral("path"), path},
                         {QStringLiteral("exists"), QFileInfo::exists(path)}},
                        task->key);
        });
        return {};
    }
    task->complete = std::move(complete);
    auto* timer = new QTimer(task);
    timer->setSingleShot(true);
    connect(timer, &QTimer::timeout, task, [this, task] {
        finish(task, failure("timeout", QStringLiteral("Operation timed out")));
    });
    timer->start(timeout);
    if (kind == QLatin1String("read_file") || kind == QLatin1String("read_bytes")) {
        const QString path = e.value(QStringLiteral("path")).toString();
        if (!validPath(path))
            return reject(QStringLiteral("%1 needs an absolute path of at most 4096 characters").arg(kind));
        std::optional<ByteRead> bytes;
        if (kind == QLatin1String("read_bytes")) {
            QString error;
            bytes = byteRead(e, error);
            if (!bytes)
                return reject(error);
        }
        const QString script = scriptOf(owner);
        {
            const QMutexLocker lock(&readersLock);
            if (readers.value(script) >= FileWorkersPerScript || !fileSlots.tryAcquire()) {
                finish(task, {}, false);
                return failure("busy", QStringLiteral("Too many file reads in flight"));
            }
            ++readers[script];
        }
        auto* watcher = new QFutureWatcher<Result>(task);
        connect(watcher, &QFutureWatcherBase::finished, task, [this, task, watcher] {
            finish(task, watcher->result());
        });
        watcher->setFuture(QtConcurrent::run(filePool(), [path, maxBytes, bytes, script, cancelled = task->cancelled] {
            struct Release
            {
                QString script;
                ~Release()
                {
                    const QMutexLocker lock(&readersLock);
                    if (--readers[script] == 0)
                        readers.remove(script);
                    fileSlots.release();
                }
            } release{script};
            if (*cancelled)
                return failure("cancelled", QStringLiteral("Operation canceled"));
            const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
            if (fd < 0)
                return failure("io_error", QStringLiteral("Cannot open file"));
            struct Close
            {
                int fd;
                ~Close()
                {
                    ::close(fd);
                }
            } close{fd};
            struct stat info{};
            if (::fstat(fd, &info) || !S_ISREG(info.st_mode))
                return failure("io_error", QStringLiteral("Only regular files can be read"));
            if (bytes) {
                QByteArray raw(bytes->length, Qt::Uninitialized);
                qsizetype got = 0;
                while (got < raw.size() && !*cancelled) {
                    const auto count =
                        ::pread(fd, raw.data() + got, std::size_t(raw.size() - got), off_t(bytes->offset + got));
                    if (count < 0 && errno == EINTR)
                        continue;
                    if (count < 0)
                        return failure("io_error", QStringLiteral("Cannot read file"));
                    if (count == 0)
                        break;
                    got += qsizetype(count);
                }
                raw.truncate(got);
                return byteResult(raw, *bytes, qint64(info.st_size), *cancelled);
            }
            QByteArray text;
            while (text.size() <= maxBytes && !*cancelled) {
                char chunk[8192];
                const auto count =
                    ::read(fd, chunk, std::size_t(std::min(qsizetype(sizeof chunk), maxBytes + 1 - text.size())));
                if (count < 0 && errno == EINTR)
                    continue;
                if (count < 0)
                    return failure("io_error", QStringLiteral("Cannot read file"));
                if (count == 0)
                    break;
                text.append(chunk, qsizetype(count));
            }
            const bool truncated = text.size() > maxBytes;
            if (truncated)
                text = utf8Prefix(std::move(text), maxBytes);
            return Result{{},
                          {{QStringLiteral("text"), QString::fromUtf8(text)}, {QStringLiteral("truncated"), truncated}},
                          {}};
        }));
        return {{}, {}, {}, true};
    }
    if (kind != QLatin1String("exec"))
        return reject(QStringLiteral("Unknown task kind"));
    auto command = e.value(QStringLiteral("command")).toStringList();
    // The limits of an overlay's command, which is an exec's too.
    if (command.isEmpty() || command.size() > OverlaySpec::MaxArguments)
        return reject(QStringLiteral("exec needs an argv list of 1 to %1 strings").arg(OverlaySpec::MaxArguments));
    for (const auto& arg : command) {
        if (arg.size() > OverlaySpec::MaxArgument || arg.contains(QChar(0)))
            return reject(QStringLiteral("A command argument is over %1 characters or has a NUL character")
                              .arg(OverlaySpec::MaxArgument));
    }
    const QString cwd = e.value(QStringLiteral("cwd")).toString();
    if (!cwd.isEmpty() && (cwd.contains(QChar(0)) || !cwd.startsWith(QLatin1Char('/'))))
        return reject(QStringLiteral("exec cwd must be an absolute path"));
    auto* process = new QProcess(task);
    task->process = process;
    process->setUnixProcessParameters(QProcess::UnixProcessFlag::CreateNewSession);
    process->setWorkingDirectory(cwd);
    auto environment = QProcessEnvironment::systemEnvironment();
    const auto overrides = e.value(QStringLiteral("env")).toMap();
    for (auto it = overrides.begin(); it != overrides.end(); ++it) {
        if (it.value().typeId() == QMetaType::Bool)
            environment.remove(it.key());
        else
            environment.insert(it.key(), it.value().toString());
    }
    process->setProcessEnvironment(environment);
    if (!command.front().contains(QLatin1Char('/'))) {
        const QDir working(cwd.isEmpty() ? QDir::currentPath() : cwd);
        QStringList paths;
        const auto path = environment.contains(QStringLiteral("PATH")) ? environment.value(QStringLiteral("PATH"))
                                                                       : QStringLiteral("/bin:/usr/bin");
        for (const auto& entry : path.split(QLatin1Char(':'), Qt::KeepEmptyParts))
            paths.append(working.absoluteFilePath(entry.isEmpty() ? QStringLiteral(".") : entry));
        const auto executable = QStandardPaths::findExecutable(command.front(), paths);
        if (executable.isEmpty()) {
            QTimer::singleShot(0, task, [this, task] {
                finish(task, failure("spawn_failed", QStringLiteral("Executable not found in child PATH")));
            });
            return {{}, {}, {}, true};
        }
        command.front() = executable;
    }
    auto read = [this, task, maxBytes](bool stderrChannel) {
        if (task->done)
            return;
        auto* process = task->process;
        process->setReadChannel(stderrChannel ? QProcess::StandardError : QProcess::StandardOutput);
        const auto left = maxBytes - task->output.size() - task->errors.size();
        const auto bytes = process->read(left + 1);
        auto& target = stderrChannel ? task->errors : task->output;
        if (bytes.size() > left) {
            task->truncated = true;
            const auto cut = target.size() + left;
            target += bytes;
            const auto& other = stderrChannel ? task->output : task->errors;
            const QString kept = QString::fromUtf8(utf8Prefix(target, cut));
            const QString out = stderrChannel ? QString::fromUtf8(other) : kept;
            const QString err = stderrChannel ? kept : QString::fromUtf8(other);
            finish(task,
                   {QStringLiteral("Process output limit reached"),
                    {{QStringLiteral("stdout"), out},
                     {QStringLiteral("stderr"), err},
                     {QStringLiteral("truncated"), true}},
                    QStringLiteral("output_limit")});
            return;
        }
        target += bytes;
    };
    connect(process, &QProcess::readyReadStandardOutput, task, [read] {
        read(false);
    });
    connect(process, &QProcess::readyReadStandardError, task, [read] {
        read(true);
    });
    connect(process, &QProcess::errorOccurred, task, [this, task](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            finish(task, failure("spawn_failed", task->process->errorString()));
    });
    connect(process, &QProcess::finished, task, [this, task, read](int code, QProcess::ExitStatus status) {
        read(false);
        read(true);
        if (task->done)
            return;
        const bool ok = status == QProcess::NormalExit && code == 0;
        finish(task,
               {ok ? QString() : QStringLiteral("Process exited unsuccessfully"),
                {{QStringLiteral("stdout"), QString::fromUtf8(task->output)},
                 {QStringLiteral("stderr"), QString::fromUtf8(task->errors)},
                 {QStringLiteral("exit_code"), code},
                 {QStringLiteral("truncated"), false}},
                ok ? QString() : QStringLiteral("process_failed")});
    });
    connect(process, &QProcess::started, task, [task] {
        task->group = task->process->processId();
    });
    process->setProgram(command.takeFirst());
    process->setArguments(command);
    process->start();
    process->closeWriteChannel();
    return {{}, {}, {}, true};
}
}
