// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#include <AfterglowRender/GraphCompiler.h>

#include <QMetaObject>
#include <QObject>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <set>

namespace AfterglowRender {

namespace {

struct Request
{
    std::uint64_t ticket = 0;
    QString script;
    std::uint64_t graph = 0;
    GraphSpec spec;
    GraphCompiler::Done done;
};

GraphCompileResult cancelled(const QString& why)
{
    GraphCompileResult result;
    result.status = GraphCompileResult::Status::Cancelled;
    result.error = why;
    return result;
}

} // namespace

struct GraphCompiler::State : std::enable_shared_from_this<GraphCompiler::State>
{
    using Clock = std::chrono::steady_clock;

    /// The request that the worker compiles. It ends before the compile
    /// returns when it passes the time limit or a cancel() comes: the
    /// result is then dropped.
    struct Running
    {
        std::uint64_t ticket = 0;
        QString script;
        std::uint64_t graph = 0;
        Done done;
        std::chrono::milliseconds limit{};
        bool ended = false;
    };

    QObject* context = nullptr;
    Compile compile;
    std::unique_ptr<QThread> thread;

    mutable std::mutex mutex;
    std::condition_variable wake;
    bool stopping = false;
    std::chrono::milliseconds limit = DefaultTimeLimit;
    std::uint64_t tickets = 0;
    /// The requests in flight that the worker has not started, in order: at
    /// most one for each script.
    std::deque<Request> queue;
    /// The requests of each script that wait for the one in flight, in
    /// order: at most MaxWaiting, and at most one for each graph.
    std::map<QString, std::deque<Request>> waiting;
    /// The scripts with a request in flight: in the queue, or running and not
    /// ended.
    std::set<QString> inFlight;
    std::optional<Running> running;

    /// Gives @p result to @p done on the thread of the context, from its
    /// event loop.
    void post(Done done, GraphCompileResult result) const
    {
        QMetaObject::invokeMethod(
            context,
            [done = std::move(done), result = std::move(result)] {
                done(result);
            },
            Qt::QueuedConnection);
    }

    /// With the lock held: the request in flight of @p script ended. The
    /// oldest request that waits takes its place.
    void release(const QString& script)
    {
        inFlight.erase(script);
        const auto next = waiting.find(script);
        if (next == waiting.end())
            return;
        queue.push_back(std::move(next->second.front()));
        next->second.pop_front();
        if (next->second.empty())
            waiting.erase(next);
        inFlight.insert(script);
        wake.notify_one();
    }

    /// The worker thread: one compile at a time, in the order of the queue.
    void run()
    {
        std::unique_lock lock(mutex);
        for (;;) {
            wake.wait(lock, [this] {
                return stopping || !queue.empty();
            });
            if (stopping)
                return;
            Request request = std::move(queue.front());
            queue.pop_front();
            running = Running{request.ticket, request.script, request.graph, std::move(request.done), limit, false};
            const Clock::time_point deadline = Clock::now() + limit;
            lock.unlock();
            // The time limit runs on the thread of the context: the worker
            // is inside the compiler until it returns.
            std::weak_ptr<State> weak = shared_from_this();
            QMetaObject::invokeMethod(
                context,
                [weak, ticket = request.ticket, deadline, context = context] {
                    const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
                    QTimer::singleShot(std::max(left, std::chrono::milliseconds(0)), context, [weak, ticket] {
                        if (const auto state = weak.lock())
                            state->expire(ticket);
                    });
                },
                Qt::QueuedConnection);
            QString error;
            const std::shared_ptr<ShaderProgram> program = compile(request.spec, request.graph, &error);
            lock.lock();
            if (!running->ended) {
                GraphCompileResult result;
                if (program) {
                    result.status = GraphCompileResult::Status::Compiled;
                    result.program = program;
                } else {
                    result.error = error;
                }
                post(std::move(running->done), std::move(result));
                release(running->script);
            }
            running.reset();
        }
    }

    /// The time limit of request @p ticket passed: it ends, if it still runs.
    void expire(std::uint64_t ticket)
    {
        std::lock_guard lock(mutex);
        if (!running || running->ticket != ticket || running->ended)
            return;
        running->ended = true;
        GraphCompileResult result;
        result.status = GraphCompileResult::Status::TimedOut;
        result.error = QStringLiteral("The compile of the graph took more than %1 ms").arg(running->limit.count());
        post(std::move(running->done), std::move(result));
        release(running->script);
    }
};

GraphCompiler::GraphCompiler(QObject* context, Compile compile)
    : m_state(std::make_shared<State>())
{
    m_state->context = context;
    m_state->compile = compile ? std::move(compile) : [](const GraphSpec& spec, std::uint64_t graph, QString* error) {
        return ShaderProgram::compileGraph(spec, graph, error);
    };
}

GraphCompiler::~GraphCompiler()
{
    {
        std::lock_guard lock(m_state->mutex);
        m_state->stopping = true;
        m_state->queue.clear();
        m_state->waiting.clear();
        if (m_state->running)
            m_state->running->ended = true;
    }
    m_state->wake.notify_all();
    if (m_state->thread)
        m_state->thread->wait();
}

void GraphCompiler::setTimeLimit(std::chrono::milliseconds limit)
{
    std::lock_guard lock(m_state->mutex);
    m_state->limit = std::max(limit, std::chrono::milliseconds(1));
}

std::chrono::milliseconds GraphCompiler::timeLimit() const
{
    std::lock_guard lock(m_state->mutex);
    return m_state->limit;
}

std::uint64_t GraphCompiler::submit(const QString& script, std::uint64_t graph, GraphSpec spec, Done done)
{
    State& state = *m_state;
    std::lock_guard lock(state.mutex);
    if (!state.thread) {
        // The thread ends before the state: the destructor waits for it.
        state.thread.reset(QThread::create([raw = &state] {
            raw->run();
        }));
        state.thread->setObjectName(QStringLiteral("GraphCompiler"));
        state.thread->start();
    }
    Request request{++state.tickets, script, graph, std::move(spec), std::move(done)};
    const std::uint64_t ticket = request.ticket;
    if (!state.inFlight.contains(script)) {
        state.inFlight.insert(script);
        state.queue.push_back(std::move(request));
        state.wake.notify_one();
        return ticket;
    }
    std::deque<Request>& waiting = state.waiting[script];
    const auto same = std::find_if(waiting.begin(), waiting.end(), [graph](const Request& other) {
        return other.graph == graph;
    });
    if (same != waiting.end()) {
        // The newer spec of the graph takes the place of the older one.
        state.post(std::move(same->done), cancelled(QStringLiteral("A newer compile of the graph replaced it")));
        *same = std::move(request);
        return ticket;
    }
    if (waiting.size() >= MaxWaiting) {
        GraphCompileResult refused;
        refused.status = GraphCompileResult::Status::Refused;
        refused.error =
            QStringLiteral("The script has %1 graph compiles that wait: await some of them first").arg(MaxWaiting);
        state.post(std::move(request.done), std::move(refused));
        return ticket;
    }
    waiting.push_back(std::move(request));
    return ticket;
}

void GraphCompiler::cancel(const QString& script, std::optional<std::uint64_t> graph)
{
    State& state = *m_state;
    std::lock_guard lock(state.mutex);
    const auto matches = [&](std::uint64_t id) {
        return !graph || *graph == id;
    };
    const QString why = QStringLiteral("The compile was cancelled");
    if (const auto waiting = state.waiting.find(script); waiting != state.waiting.end()) {
        std::erase_if(waiting->second, [&](Request& request) {
            if (!matches(request.graph))
                return false;
            state.post(std::move(request.done), cancelled(why));
            return true;
        });
        if (waiting->second.empty())
            state.waiting.erase(waiting);
    }
    const auto queued = std::find_if(state.queue.begin(), state.queue.end(), [&](const Request& request) {
        return request.script == script;
    });
    if (queued != state.queue.end() && matches(queued->graph)) {
        state.post(std::move(queued->done), cancelled(why));
        state.queue.erase(queued);
        state.release(script);
    }
    if (state.running && state.running->script == script && !state.running->ended && matches(state.running->graph)) {
        state.running->ended = true;
        state.post(std::move(state.running->done), cancelled(why));
        state.release(script);
    }
}

bool GraphCompiler::busy() const
{
    std::lock_guard lock(m_state->mutex);
    return m_state->running.has_value();
}

} // namespace AfterglowRender
