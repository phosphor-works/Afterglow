// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <AfterglowRender/GraphProgram.h>
#include <AfterglowRender/ShaderProgram.h>
#include <AfterglowRender/afterglowrender_export.h>

#include <QString>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

class QObject;

namespace AfterglowRender {

/// What one request to GraphCompiler gives.
struct GraphCompileResult
{
    enum class Status : std::uint8_t {
        Compiled, ///< program holds the graph
        Failed, ///< the compile refused the spec: error tells why
        TimedOut, ///< the compile passed the time limit: its result, when it comes, is dropped
        Cancelled ///< a newer request of the script took its place, or GraphCompiler::cancel()
    };
    Status status = Status::Failed;
    ShaderProgramPtr program;
    QString error;
};

/// Compiles the render graphs of scripts on a thread of its own, so that a
/// script that makes the compiler slow delays only its own graphs, not the
/// GUI thread, the packs of the configuration or push_shader. Packs still
/// compile where they did.
///
/// Each script has one request in flight and one that waits. A newer
/// request takes the place of the one that waits, which ends as Cancelled.
/// The compiler (glslang) cannot stop in the middle of a compile: past the
/// time limit, the request ends as TimedOut, and the worker stays busy until
/// the compiler returns. The script's next request then waits for the worker.
///
/// Each request ends one time, on the thread of the context object, from
/// its event loop: never inside submit() or cancel().
class AFTERGLOWRENDER_EXPORT GraphCompiler
{
public:
    using Done = std::function<void(GraphCompileResult)>;
    /// The compile of one graph, on the worker: ShaderProgram::compileGraph()
    /// unless a test gives another.
    using Compile = std::function<std::shared_ptr<ShaderProgram>(const GraphSpec&, std::uint64_t, QString*)>;
    static constexpr std::chrono::milliseconds DefaultTimeLimit{10'000};

    /// The results go to the thread of @p context, which must outlive this
    /// object. The worker thread starts at the first request.
    explicit GraphCompiler(QObject* context, Compile compile = {});
    /// Waits for the compile that runs, also one past its limit. The
    /// requests that wait end with no call.
    ~GraphCompiler();
    GraphCompiler(const GraphCompiler&) = delete;
    GraphCompiler& operator=(const GraphCompiler&) = delete;

    /// The time that one compile may take on the worker, from its start. A
    /// change applies to the compiles that start after it.
    void setTimeLimit(std::chrono::milliseconds limit);
    std::chrono::milliseconds timeLimit() const;

    /// Compiles @p spec as graph @p graph for @p script. @p done gets the
    /// result. Returns the number of the request, which grows from 1.
    std::uint64_t submit(const QString& script, std::uint64_t graph, GraphSpec spec, Done done);
    /// Ends the requests of @p script as Cancelled: the one that waits, and
    /// the one in flight, whose result is then dropped. With @p graph, only
    /// the requests for that graph. For a script that unloads, or a graph
    /// that ends before it compiled.
    void cancel(const QString& script, std::optional<std::uint64_t> graph = std::nullopt);
    /// The worker runs a compile, also one past its time limit.
    bool busy() const;

private:
    struct State;
    std::shared_ptr<State> m_state;
};

} // namespace AfterglowRender
