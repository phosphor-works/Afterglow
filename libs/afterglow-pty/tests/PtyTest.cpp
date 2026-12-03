// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#include <AfterglowPty/CloseFrom.h>
#include <AfterglowPty/Pty.h>
#include <AfterglowPty/Scope.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#if defined(__linux__)
#include <sys/prctl.h>
#elif defined(__FreeBSD__)
#include <sys/sysctl.h>
#include <sys/user.h>
#endif
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace AfterglowPty;
using namespace std::chrono_literals;

namespace {

// What the child wrote to the terminal and to its stdout pipe, apart.
struct Listener : IPtyListener
{
    std::mutex mutex;
    std::condition_variable changed;
    std::string terminal;
    std::string output;
    bool closed = false;
    int status = -1;
    bool outputAfterClose = false;
    /// A slow reader: the child refills the pipe between two reads.
    std::chrono::microseconds outputDelay{0};

    void ptyData(std::string_view bytes) override
    {
        std::lock_guard lock(mutex);
        terminal.append(bytes);
        changed.notify_all();
    }
    void ptyOutput(std::string_view bytes) override
    {
        if (outputDelay.count() > 0)
            std::this_thread::sleep_for(outputDelay);
        std::lock_guard lock(mutex);
        outputAfterClose |= closed;
        output.append(bytes);
        changed.notify_all();
    }
    void ptyClosed(int exitStatus) override
    {
        std::lock_guard lock(mutex);
        closed = true;
        status = exitStatus;
        changed.notify_all();
    }
    void ptyWritable() override
    {
        std::lock_guard lock(mutex);
        ++writable;
        changed.notify_all();
    }
    int writable = 0;
    bool waitClosed()
    {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, 10s, [this] {
            return closed;
        });
    }
};

/// A variable of the test process, set for one test and put back after it,
/// also when an assertion ends the test early.
class Variable
{
public:
    Variable(const char* name, const char* value)
        : m_name(name)
    {
        if (const char* old = std::getenv(name))
            m_old = old;
        ::setenv(name, value, 1);
    }
    ~Variable()
    {
        if (m_old)
            ::setenv(m_name, m_old->c_str(), 1);
        else
            ::unsetenv(m_name);
    }
    Variable(const Variable&) = delete;
    Variable& operator=(const Variable&) = delete;

private:
    const char* m_name;
    std::optional<std::string> m_old;
};

SpawnOptions shell(const std::string& script)
{
    SpawnOptions options;
    options.argv = {"/bin/sh", "-c", script};
    return options;
}

/// Whether the kernel tells this user the working directory of another of
/// its processes. FreeBSD with security.bsd.unprivileged_proc_debug=0 does
/// not: a pane's directory then comes from its shell alone (OSC 7).
bool processDirectoriesShown()
{
    const pid_t child = ::fork();
    if (child < 0)
        return true;
    if (child == 0) {
        ::pause();
        ::_exit(0);
    }
    bool shown = false;
#if defined(__FreeBSD__)
    int name[] = {CTL_KERN, KERN_PROC, KERN_PROC_CWD, int(child)};
    kinfo_file file{};
    std::size_t size = sizeof file;
    shown = ::sysctl(name, 4, &file, &size, nullptr, 0) == 0 && file.kf_path[0] == '/';
#else
    std::error_code ignored;
    shown = !std::filesystem::read_symlink("/proc/" + std::to_string(child) + "/cwd", ignored).empty();
#endif
    ::kill(child, SIGKILL);
    ::waitpid(child, nullptr, 0);
    return shown;
}

int openDescriptors()
{
    int count = 0;
#if defined(__linux__)
    for ([[maybe_unused]] const auto& entry : std::filesystem::directory_iterator("/proc/self/fd"))
        ++count;
#else
    // No /proc: ask each descriptor that the process may have.
    for (int fd = 0, end = ::getdtablesize(); fd < end; ++fd)
        if (::fcntl(fd, F_GETFD) != -1)
            ++count;
#endif
    return count;
}

std::string numberedLines(std::size_t atLeast)
{
    std::string text;
    for (int i = 0; text.size() < atLeast; ++i)
        text += "line " + std::to_string(i) + '\n';
    return text;
}

} // namespace

TEST(Pty, PipedInputAndOutputStayApartFromTheTerminal)
{
    // fzf's way: the list on stdin, the interface on /dev/tty, the answer on stdout.
    SpawnOptions options = shell("read line; printf 'ui:%s\\n' \"$line\" > /dev/tty; printf 'answer:%s' \"$line\"");
    options.input = std::string("picked\nnot read\n");
    options.captureOutput = true;
    Listener listener;
    std::string error;
    auto pty = Pty::spawn(options, listener, &error);
    ASSERT_TRUE(pty) << error;
    ASSERT_TRUE(listener.waitClosed());
    std::lock_guard lock(listener.mutex);
    EXPECT_EQ(listener.output, "answer:picked");
    EXPECT_NE(listener.terminal.find("ui:picked"), std::string::npos) << listener.terminal;
    EXPECT_EQ(listener.terminal.find("answer:"), std::string::npos) << listener.terminal;
    EXPECT_EQ(listener.terminal.find("not read"), std::string::npos) << "the piped input is not echoed";
    EXPECT_FALSE(listener.outputAfterClose);
    ASSERT_TRUE(WIFEXITED(listener.status));
    EXPECT_EQ(WEXITSTATUS(listener.status), 0);
}

TEST(Pty, TheTerminalStaysTheControllingTerminalAndStandardError)
{
    SpawnOptions options = shell(
        "[ -t 0 ] && echo in-tty >&2; [ -t 1 ] && echo out-tty >&2; [ -t 2 ] && echo err-tty >&2;"
        " exec 3</dev/tty && echo has-tty >&2");
    options.input = std::string();
    options.captureOutput = true;
    Listener listener;
    auto pty = Pty::spawn(options, listener);
    ASSERT_TRUE(pty);
    ASSERT_TRUE(listener.waitClosed());
    std::lock_guard lock(listener.mutex);
    EXPECT_EQ(listener.terminal.find("in-tty"), std::string::npos) << listener.terminal;
    EXPECT_EQ(listener.terminal.find("out-tty"), std::string::npos) << listener.terminal;
    EXPECT_NE(listener.terminal.find("err-tty"), std::string::npos) << listener.terminal;
    EXPECT_NE(listener.terminal.find("has-tty"), std::string::npos) << listener.terminal;
    EXPECT_TRUE(listener.output.empty());
}

TEST(Pty, WithoutInheritanceTheChildGetsOnlyTheGivenEnvironment)
{
    const Variable parent("PTY_TEST_PARENT", "1");
    for (const bool inherit : {true, false}) {
        SCOPED_TRACE(inherit ? "inherited" : "not inherited");
        SpawnOptions options = shell("echo \"[$PTY_TEST_PARENT][$GIVEN]\"; env | wc -l");
        const char* path = std::getenv("PATH");
        options.environment = {{"GIVEN", "yes"}, {"PATH", path ? path : "/usr/bin:/bin"}};
        options.inheritEnvironment = inherit;
        options.captureOutput = true;
        Listener listener;
        auto pty = Pty::spawn(options, listener);
        // Not ASSERT: the other row still runs.
        EXPECT_TRUE(pty);
        if (!pty || !listener.waitClosed())
            continue;
        std::lock_guard lock(listener.mutex);
        const auto lineEnd = listener.output.find('\n');
        EXPECT_EQ(listener.output.substr(0, lineEnd), inherit ? "[1][yes]" : "[][yes]");
        if (!inherit) {
            // GIVEN and PATH, and what sh sets itself (PWD, SHLVL, _).
            int count = -1;
            const std::string rest = lineEnd == std::string::npos ? std::string() : listener.output.substr(lineEnd + 1);
            const auto digits = std::min(rest.find_first_not_of(' '), rest.size());
            const auto parsed = std::from_chars(rest.data() + digits, rest.data() + rest.size(), count);
            EXPECT_EQ(parsed.ec, std::errc()) << listener.output;
            EXPECT_LE(count, 5) << listener.output;
        }
    }
}

TEST(Pty, WithoutInheritanceOrPathTheProgramIsFoundInTheSystemDirectories)
{
    // No PATH at all: the search takes /bin:/usr/bin, as execvp's does.
    SpawnOptions options;
    options.argv = {"sh", "-c", "printf found"};
    options.inheritEnvironment = false;
    options.captureOutput = true;
    Listener listener;
    std::string error;
    auto pty = Pty::spawn(options, listener, &error);
    ASSERT_TRUE(pty) << error;
    ASSERT_TRUE(listener.waitClosed());
    std::lock_guard lock(listener.mutex);
    EXPECT_EQ(listener.output, "found");
}

TEST(Pty, WithoutInheritanceTheDefaultShellIsNotTheParentsShell)
{
    // The mux daemon's SHELL is not the session's: the account's shell is.
    const Variable parent("SHELL", "/nonexistent/parent-shell");
    SpawnOptions options;
    EXPECT_EQ(Pty::defaultShell(options), "/nonexistent/parent-shell");
    options.inheritEnvironment = false;
    EXPECT_NE(Pty::defaultShell(options), "/nonexistent/parent-shell");
    options.environment = {{"SHELL", "/nonexistent/given-shell"}};
    EXPECT_EQ(Pty::defaultShell(options), "/nonexistent/given-shell");
}

TEST(Pty, AProgramWithAnEmptyNameIsNotFound)
{
    SpawnOptions options;
    options.argv = {""};
    Listener listener;
    std::string error;
    EXPECT_EQ(Pty::spawn(options, listener, &error), nullptr);
    EXPECT_NE(error.find(std::strerror(ENOENT)), std::string::npos) << error;
}

TEST(Pty, ASetOrUnsetReplacesEveryEarlierOneOfTheName)
{
    SpawnOptions options;
    options.environment = {{"KEPT", "1"}, {"NAME", "a"}, {"NAME", "b"}};
    options.unsetEnvironment = {"NAME", "GONE"};
    setVariable(options, "NAME", "c");
    EXPECT_EQ(options.environment, (std::vector<std::pair<std::string, std::string>>{{"KEPT", "1"}, {"NAME", "c"}}));
    EXPECT_EQ(options.unsetEnvironment, std::vector<std::string>{"GONE"});
    unsetVariable(options, "NAME");
    unsetVariable(options, "GONE");
    EXPECT_EQ(options.environment, (std::vector<std::pair<std::string, std::string>>{{"KEPT", "1"}}));
    EXPECT_EQ(options.unsetEnvironment, (std::vector<std::string>{"NAME", "GONE"}));
}

TEST(Pty, TheChildGetsTheGivenMask)
{
    // The parent's own mask stays as it was.
    const mode_t parent = ::umask(022);
    for (const int mask : {-1, 077}) {
        SCOPED_TRACE(mask);
        SpawnOptions options = shell("umask");
        options.umask = mask;
        options.captureOutput = true;
        Listener listener;
        auto pty = Pty::spawn(options, listener);
        EXPECT_TRUE(pty);
        if (!pty || !listener.waitClosed())
            continue;
        std::lock_guard lock(listener.mutex);
        EXPECT_EQ(listener.output, mask < 0 ? "0022\n" : "0077\n");
    }
    EXPECT_EQ(::umask(parent), mode_t(022));
}

TEST(Pty, TheChildGetsTheGivenSoftFileLimit)
{
    rlimit parent{};
    ASSERT_EQ(getrlimit(RLIMIT_NOFILE, &parent), 0);
    // A limit under the parent's soft one, so that the test runs under any
    // hard limit; the hard limit stays.
    const rlim_t given = std::min<rlim_t>(parent.rlim_cur, 4096) / 2;
    ASSERT_GT(given, 3u);
    for (const long limit : {-1L, long(given)}) {
        SCOPED_TRACE(limit);
        SpawnOptions options = shell("echo \"$(ulimit -Sn) $(ulimit -Hn)\"");
        options.fileLimit = limit;
        options.captureOutput = true;
        Listener listener;
        auto pty = Pty::spawn(options, listener);
        EXPECT_TRUE(pty);
        if (!pty || !listener.waitClosed())
            continue;
        const auto shown = [](rlim_t value) {
            return value == RLIM_INFINITY ? std::string("unlimited") : std::to_string(value);
        };
        std::lock_guard lock(listener.mutex);
        EXPECT_EQ(listener.output, shown(limit < 0 ? parent.rlim_cur : given) + ' ' + shown(parent.rlim_max) + '\n');
    }
    rlimit after{};
    ASSERT_EQ(getrlimit(RLIMIT_NOFILE, &after), 0);
    EXPECT_EQ(after.rlim_cur, parent.rlim_cur);
}

TEST(Pty, TheLastValueOfANameWinsAndASetWinsOverAnUnset)
{
    const Variable parent("PTY_TEST_PARENT", "parent");
    SpawnOptions options = shell("echo \"[$PTY_TEST_PARENT][$TWICE][$GONE]\"");
    options.environment = {{"TWICE", "first"}, {"PTY_TEST_PARENT", "given"}, {"TWICE", "second"}};
    options.unsetEnvironment = {"PTY_TEST_PARENT", "GONE"};
    options.captureOutput = true;
    Listener listener;
    auto pty = Pty::spawn(options, listener);
    ASSERT_TRUE(pty);
    ASSERT_TRUE(listener.waitClosed());
    std::lock_guard lock(listener.mutex);
    EXPECT_EQ(listener.output, "[given][second][]\n");
}

TEST(Pty, WithoutPipesTheStandardStreamsAreTheTerminal)
{
    Listener listener;
    auto pty = Pty::spawn(shell("[ -t 0 ] && [ -t 1 ] && echo all-tty"), listener);
    ASSERT_TRUE(pty);
    ASSERT_TRUE(listener.waitClosed());
    std::lock_guard lock(listener.mutex);
    EXPECT_NE(listener.terminal.find("all-tty"), std::string::npos) << listener.terminal;
    EXPECT_TRUE(listener.output.empty());
}

TEST(Pty, LargeInputAndOutputPassThroughThePipes)
{
    // More than a pipe holds, both ways at once: the I/O thread feeds and
    // reads without blocking on either.
    std::string input;
    for (int i = 0; i < 200000; ++i)
        input += "line " + std::to_string(i) + '\n';
    SpawnOptions options = shell("cat");
    options.input = input;
    options.captureOutput = true;
    Listener listener;
    auto pty = Pty::spawn(options, listener);
    ASSERT_TRUE(pty);
    ASSERT_TRUE(listener.waitClosed());
    std::lock_guard lock(listener.mutex);
    EXPECT_EQ(listener.output.size(), input.size());
    EXPECT_TRUE(listener.output == input);
}

TEST(Pty, AChildThatClosesItsInputEarlyDoesNotStopThePty)
{
    // The rest of the input meets a closed pipe (EPIPE): no SIGPIPE ends
    // the test process, and the exit status still arrives.
    SpawnOptions options = shell("exec 0<&-; sleep 0.2; printf done");
    options.input = std::string(4 * 1024 * 1024, 'x');
    options.captureOutput = true;
    Listener listener;
    auto pty = Pty::spawn(options, listener);
    ASSERT_TRUE(pty);
    ASSERT_TRUE(listener.waitClosed());
    std::lock_guard lock(listener.mutex);
    EXPECT_EQ(listener.output, "done");
    ASSERT_TRUE(WIFEXITED(listener.status));
    EXPECT_EQ(WEXITSTATUS(listener.status), 0);
}

// A writer that the full queue refused hears when there is room again, and
// only then: the mux daemon holds the input of a window until it fits.
TEST(Pty, AWriteThatTheFullQueueRefusedHearsOfRoom)
{
    // The child reads nothing for a while, then everything.
    Listener listener;
    auto pty = Pty::spawn(shell("stty raw -echo; sleep 1; exec cat > /dev/null"), listener);
    ASSERT_TRUE(pty);
    const std::string part(64 * 1024, 'x');
    ASSERT_TRUE(pty->write(part));
    std::this_thread::sleep_for(100ms);
    {
        std::lock_guard lock(listener.mutex);
        EXPECT_EQ(listener.writable, 0) << "room without a refusal";
    }
    bool refused = false;
    for (std::size_t sent = 0; sent <= 2 * Pty::MaxPendingInput && !refused; sent += part.size())
        refused = !pty->write(part);
    ASSERT_TRUE(refused);
    std::unique_lock lock(listener.mutex);
    ASSERT_TRUE(listener.changed.wait_for(lock, 20s, [&] {
        return listener.writable > 0;
    }));
    lock.unlock();
    EXPECT_LE(pty->pendingInput(), Pty::MaxPendingInput / 2);
    EXPECT_TRUE(pty->write(part));
}

// A writer that waits for room hears too when the terminal takes no more
// input while the child runs on: it waits for nothing then.
TEST(Pty, AWriterThatWaitsHearsThatTheTerminalTakesNoMore)
{
    Listener listener;
    // The child reads nothing, closes its terminal, and lives on.
    auto pty = Pty::spawn(shell("stty raw -echo; sleep 1; exec sleep 10 0<&- 1>&- 2>&-"), listener);
    ASSERT_TRUE(pty);
    const std::string part(64 * 1024, 'x');
    bool refused = false;
    for (std::size_t sent = 0; sent <= 2 * Pty::MaxPendingInput && !refused; sent += part.size())
        refused = !pty->write(part);
    ASSERT_TRUE(refused);
    EXPECT_TRUE(pty->accepting());
    std::unique_lock lock(listener.mutex);
    ASSERT_TRUE(listener.changed.wait_for(lock, 20s, [&] {
        return listener.writable > 0;
    }));
    EXPECT_FALSE(listener.closed) << "the child still runs";
    lock.unlock();
    EXPECT_FALSE(pty->accepting());
}

TEST(Pty, TheExitStatusComesAfterTheOutput)
{
    SpawnOptions options = shell("printf partial; exit 3");
    options.captureOutput = true;
    Listener listener;
    auto pty = Pty::spawn(options, listener);
    ASSERT_TRUE(pty);
    ASSERT_TRUE(listener.waitClosed());
    std::lock_guard lock(listener.mutex);
    EXPECT_EQ(listener.output, "partial");
    ASSERT_TRUE(WIFEXITED(listener.status));
    EXPECT_EQ(WEXITSTATUS(listener.status), 3);
}

TEST(Pty, AFastProducerIsReadToItsEnd)
{
    // Every read of a batch finds the pipe refilled. A used-up batch is not
    // the pipe's end: closing the pipe there cut the output, and the child
    // died of SIGPIPE.
    constexpr std::size_t Size = 8u * 1024 * 1024;
    SpawnOptions options = shell("head -c " + std::to_string(Size) + " /dev/zero");
    options.captureOutput = true;
    Listener listener;
    listener.outputDelay = 500us;
    std::string error;
    auto pty = Pty::spawn(std::move(options), listener, &error);
    ASSERT_TRUE(pty) << error;
    ASSERT_TRUE(listener.waitClosed());
    std::lock_guard lock(listener.mutex);
    EXPECT_EQ(listener.output.size(), Size);
    EXPECT_TRUE(std::all_of(listener.output.begin(), listener.output.end(), [](char c) {
        return c == '\0';
    }));
    ASSERT_TRUE(WIFEXITED(listener.status)) << listener.status;
    EXPECT_EQ(WEXITSTATUS(listener.status), 0);
}

TEST(Pty, ThePipesOutliveTheTerminalWhileTheChildRuns)
{
    // Standard input and output are the pipes and standard error goes
    // elsewhere, so no fd of the child holds the terminal: the master hangs
    // up while the child still reads its input and writes its output.
    const std::string input = numberedLines(1024 * 1024);
    SpawnOptions options = shell("exec 2>/dev/null; cat");
    options.input = input;
    options.captureOutput = true;
    Listener listener;
    std::string error;
    auto pty = Pty::spawn(std::move(options), listener, &error);
    ASSERT_TRUE(pty) << error;
    ASSERT_TRUE(listener.waitClosed());
    std::lock_guard lock(listener.mutex);
    EXPECT_EQ(listener.output.size(), input.size());
    EXPECT_TRUE(listener.output == input);
    ASSERT_TRUE(WIFEXITED(listener.status)) << listener.status;
    EXPECT_EQ(WEXITSTATUS(listener.status), 0);
}

TEST(Pty, ADeferredStartFeedsAndReadsThePipes)
{
    SpawnOptions options = shell("cat");
    options.deferStart = true;
    options.input = std::string("deferred");
    options.captureOutput = true;
    Listener listener;
    std::string error;
    auto pty = Pty::spawn(std::move(options), listener, &error);
    ASSERT_TRUE(pty) << error;
    {
        // No callback before start(): a reader that ran before it would have
        // fed cat its input and read the echo by the end of this wait.
        std::unique_lock lock(listener.mutex);
        EXPECT_FALSE(listener.changed.wait_for(lock, 300ms, [&listener] {
            return !listener.output.empty() || listener.closed;
        }));
    }
    ASSERT_TRUE(pty->start(&error)) << error;
    ASSERT_TRUE(listener.waitClosed());
    std::lock_guard lock(listener.mutex);
    EXPECT_EQ(listener.output, "deferred");
    ASSERT_TRUE(WIFEXITED(listener.status)) << listener.status;
    EXPECT_EQ(WEXITSTATUS(listener.status), 0);
}

TEST(Pty, AFailedStartWithPipesReportsWhyAndLeavesNoDescriptor)
{
    const int before = openDescriptors();
    {
        SpawnOptions options;
        options.argv = {"/nonexistent/afterglow-pty-test"};
        options.input = std::string(1024 * 1024, 'x');
        options.captureOutput = true;
        Listener listener;
        std::string error;
        EXPECT_EQ(Pty::spawn(std::move(options), listener, &error), nullptr);
        EXPECT_NE(error.find("cannot run /nonexistent/afterglow-pty-test"), std::string::npos) << error;
    }
    {
        SpawnOptions options = shell("true");
        options.workingDirectory = "/nonexistent/afterglow-pty-test";
        options.input = std::string("x");
        options.captureOutput = true;
        Listener listener;
        std::string error;
        EXPECT_EQ(Pty::spawn(std::move(options), listener, &error), nullptr);
        EXPECT_NE(error.find("cannot enter directory /nonexistent/afterglow-pty-test"), std::string::npos) << error;
    }
    EXPECT_EQ(openDescriptors(), before);
}

TEST(Pty, PipedInputWithoutCaptureKeepsTheTerminalAsOutput)
{
    SpawnOptions options = shell("[ -t 0 ] || echo in-pipe; [ -t 1 ] && echo out-tty; read line; echo \"got:$line\"");
    options.input = std::string("from-pipe\n");
    Listener listener;
    std::string error;
    auto pty = Pty::spawn(std::move(options), listener, &error);
    ASSERT_TRUE(pty) << error;
    ASSERT_TRUE(listener.waitClosed());
    std::lock_guard lock(listener.mutex);
    EXPECT_NE(listener.terminal.find("in-pipe"), std::string::npos) << listener.terminal;
    EXPECT_NE(listener.terminal.find("out-tty"), std::string::npos) << listener.terminal;
    EXPECT_NE(listener.terminal.find("got:from-pipe"), std::string::npos) << listener.terminal;
    EXPECT_TRUE(listener.output.empty());
    ASSERT_TRUE(WIFEXITED(listener.status)) << listener.status;
    EXPECT_EQ(WEXITSTATUS(listener.status), 0);
}

TEST(Pty, TheChildGetsOnlyTheStandardStreams)
{
    // An fd of the parent without close-on-exec, which only the child's own
    // close keeps out, and the pipes' far ends, which it moved onto 0 and 1.
    struct Descriptor
    {
        int fd;
        ~Descriptor()
        {
            if (fd >= 0)
                ::close(fd);
        }
    } inherited{::open("/dev/null", O_RDONLY)};
    ASSERT_GE(inherited.fd, 3);
    const std::string probe =
        "leaks=; n=3; while [ $n -lt 256 ]; do [ -e /proc/self/fd/$n ] && leaks=\"$leaks $n\";"
        " n=$((n+1)); done; echo \"leaks:[$leaks]\" >&2";
    for (const bool pipes : {false, true}) {
        SCOPED_TRACE(pipes ? "with pipes" : "plain");
        SpawnOptions options = shell(probe);
        if (pipes) {
            options.input = std::string("x");
            options.captureOutput = true;
        }
        Listener listener;
        std::string error;
        auto pty = Pty::spawn(std::move(options), listener, &error);
        // Not ASSERT: the other row still runs.
        EXPECT_TRUE(pty) << error;
        if (!pty)
            continue;
        const bool closed = listener.waitClosed();
        EXPECT_TRUE(closed);
        if (!closed)
            continue;
        std::lock_guard lock(listener.mutex);
        EXPECT_NE(listener.terminal.find("leaks:[]"), std::string::npos) << listener.terminal;
    }
}

TEST(Pty, TheChildStartsWithNoBlockedOrIgnoredSignalAndTheCallerKeepsItsMask)
{
#if !defined(__linux__)
    GTEST_SKIP() << "reads the child's masks in /proc/self/status (Linux)";
#endif
    // A mask and a disposition of the caller: spawn() blocks every signal
    // around fork() and must put this mask back, and the child must not
    // inherit either of them across exec.
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR1);
    sigset_t before;
    ASSERT_EQ(pthread_sigmask(SIG_SETMASK, &blocked, &before), 0);
    struct sigaction ignore{};
    ignore.sa_handler = SIG_IGN;
    struct sigaction previous{};
    ASSERT_EQ(sigaction(SIGUSR2, &ignore, &previous), 0);

    SpawnOptions options;
    options.argv = {"grep", "-E", "^Sig(Blk|Ign):", "/proc/self/status"};
    options.captureOutput = true;
    Listener listener;
    std::string error;
    auto pty = Pty::spawn(std::move(options), listener, &error);

    sigset_t after;
    pthread_sigmask(SIG_SETMASK, &before, &after);
    sigaction(SIGUSR2, &previous, nullptr);
    ASSERT_TRUE(pty) << error;
    EXPECT_EQ(sigismember(&after, SIGUSR1), 1);
    EXPECT_EQ(sigismember(&after, SIGUSR2), 0);
    EXPECT_EQ(sigismember(&after, SIGTERM), 0);
    ASSERT_TRUE(listener.waitClosed());
    std::lock_guard lock(listener.mutex);
    EXPECT_EQ(listener.output, "SigBlk:\t0000000000000000\nSigIgn:\t0000000000000000\n");
}

namespace {

// Whether the effective capabilities of this process (CapEff in
// /proc/self/status) hold CAP_SYS_RESOURCE (24) or CAP_SYS_ADMIN (21).
bool exemptFromProcessLimit()
{
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line)) {
        if (!line.starts_with("CapEff:"))
            continue;
        const std::uint64_t caps = std::stoull(line.substr(7), nullptr, 16);
        return (caps >> 24 & 1) != 0 || (caps >> 21 & 1) != 0;
    }
    return false;
}

} // namespace

TEST(Pty, AFailedForkReportsWhyAndLeavesNoDescriptor)
{
    // In a process of its own: a soft RLIMIT_NPROC of 0 makes every fork()
    // of this user fail with EAGAIN, and the limit stays with the process.
    // The kernel does not apply the limit to root, nor to a process with
    // CAP_SYS_RESOURCE or CAP_SYS_ADMIN.
    if (geteuid() == 0)
        GTEST_SKIP() << "RLIMIT_NPROC does not limit root";
    if (exemptFromProcessLimit())
        GTEST_SKIP() << "RLIMIT_NPROC does not limit a process with CAP_SYS_RESOURCE or CAP_SYS_ADMIN";
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(
        {
            rlimit limit{};
            getrlimit(RLIMIT_NPROC, &limit);
            limit.rlim_cur = 0;
            if (setrlimit(RLIMIT_NPROC, &limit) != 0)
                std::_Exit(2);
            if (const pid_t probe = fork(); probe >= 0) {
                if (probe == 0)
                    std::_Exit(0);
                waitpid(probe, nullptr, 0);
                std::fprintf(stderr,
                             "[a fork works with RLIMIT_NPROC 0: the process has CAP_SYS_RESOURCE or CAP_SYS_ADMIN]\n");
                std::_Exit(3);
            }
            const int before = openDescriptors();
            Listener listener;
            std::string error;
            SpawnOptions options = shell("true");
            options.input = std::string("x");
            options.captureOutput = true;
            const bool spawned = Pty::spawn(std::move(options), listener, &error) != nullptr;
            std::fprintf(stderr, "[%s]\n", error.c_str());
            std::_Exit(!spawned && openDescriptors() == before ? 0 : 1);
        },
        ::testing::ExitedWithCode(0), "\\[fork failed: ");
}

TEST(Pty, TheProcessStatusNameCanHoldAnyByte)
{
    // A name with ')', spaces and a new line: the fields follow the last ')'.
    const auto stat = parseProcessStat("4242 (a) b\n(c)) S 1 4242 4200 34817 4300 4194560 0 0");
    ASSERT_TRUE(stat);
    EXPECT_EQ(stat->state, 'S');
    EXPECT_EQ(stat->parent, 1);
    EXPECT_EQ(stat->group, 4242);
    EXPECT_EQ(stat->session, 4200);
    EXPECT_EQ(stat->terminal, 34817);
    EXPECT_EQ(stat->foregroundGroup, 4300);

    EXPECT_FALSE(parseProcessStat(""));
    EXPECT_FALSE(parseProcessStat("4242 (name"));
    EXPECT_FALSE(parseProcessStat("4242 name) S 1 2 3 4 5"));
    EXPECT_FALSE(parseProcessStat("4242 (name) S 1 2"));
}

TEST(Pty, TheProcessStatusOfThisProcessIsReadWithANameThatHoldsANewLine)
{
    // The name of this thread, the main one, is the process's name in
    // /proc/PID/stat: a line read would end inside it.
#if !defined(__linux__)
    GTEST_SKIP() << "reads /proc/PID/stat (Linux)";
#else
    char name[16] = {};
    ASSERT_EQ(prctl(PR_GET_NAME, name), 0);
    ASSERT_EQ(prctl(PR_SET_NAME, "t)\n(x) Z 9 9"), 0);
    const auto stat = processStat(::getpid());
    prctl(PR_SET_NAME, name);
    ASSERT_TRUE(stat);
    EXPECT_NE(stat->state, 'Z');
    EXPECT_EQ(stat->parent, ::getppid());
    EXPECT_EQ(stat->group, ::getpgrp());
    EXPECT_EQ(stat->session, ::getsid(0));
#endif
}

// closeListed(), the fallback of closeFrom() for a kernel without
// close_range(), in a child of its own: more descriptors than one read of
// /proc/self/fd lists. And closeRange(), which takes the system call here.
TEST(Pty, TheDescriptorsThatProcListsCloseFromTheFirst)
{
    rlimit files{};
    ASSERT_EQ(::getrlimit(RLIMIT_NOFILE, &files), 0);
    if (files.rlim_max != RLIM_INFINITY && files.rlim_max < 512)
        GTEST_SKIP() << "the hard limit of open files is below 512";
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        // Room for the descriptors below.
        if (files.rlim_cur != RLIM_INFINITY && files.rlim_cur < 512) {
            files.rlim_cur = files.rlim_max;
            ::setrlimit(RLIMIT_NOFILE, &files);
        }
        const int kept = ::open("/dev/null", O_RDONLY);
        if (kept < 0)
            ::_exit(10);
        int first = -1;
        int last = -1;
        for (int i = 0; i < 400; ++i) {
            const int fd = ::dup(kept);
            if (fd < 0)
                ::_exit(11);
            if (first < 0)
                first = fd;
            last = fd;
        }
#if defined(__FreeBSD__)
        // No /proc to list them: closeFrom() is a system call there.
        closeFrom(first);
#else
        if (!closeListed(first))
            ::_exit(12);
#endif
        if (::fcntl(kept, F_GETFD) < 0)
            ::_exit(13);
        for (int fd = first; fd <= last; ++fd) {
            if (::fcntl(fd, F_GETFD) >= 0)
                ::_exit(14);
        }
        // A range closes and leaves what is around it.
        const int a = ::dup(kept);
        const int b = ::dup(kept);
        const int c = ::dup(kept);
        closeRange(b, b);
        if (::fcntl(a, F_GETFD) < 0 || ::fcntl(b, F_GETFD) >= 0 || ::fcntl(c, F_GETFD) < 0)
            ::_exit(15);
        ::_exit(0);
    }
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
}

// The signals of afterglow ctl signal-program, by name or number.
TEST(Pty, SignalsByNameOrNumber)
{
    using AfterglowPty::signalNumber;
    EXPECT_EQ(signalNumber("INT"), SIGINT);
    EXPECT_EQ(signalNumber("SIGTERM"), SIGTERM);
    EXPECT_EQ(signalNumber("sigkill"), SIGKILL);
    EXPECT_EQ(signalNumber("winch"), SIGWINCH);
    EXPECT_EQ(signalNumber("CLD"), SIGCHLD);
    EXPECT_EQ(signalNumber("IOT"), SIGABRT);
    EXPECT_EQ(signalNumber("POLL"), SIGIO);
    EXPECT_EQ(signalNumber("9"), 9);
    EXPECT_EQ(signalNumber("31"), 31);
    EXPECT_EQ(signalNumber(std::to_string(SIGRTMIN)), SIGRTMIN);
    EXPECT_EQ(signalNumber(std::to_string(SIGRTMAX)), SIGRTMAX);
    EXPECT_EQ(signalNumber("RTMIN"), SIGRTMIN);
    EXPECT_EQ(signalNumber("SIGRTMIN+2"), SIGRTMIN + 2);
    EXPECT_EQ(signalNumber("rtmax-1"), SIGRTMAX - 1);
    EXPECT_EQ(signalNumber("RTMAX"), SIGRTMAX);
    // 32 and 33 are glibc's own, below SIGRTMIN.
    for (int reserved = 32; reserved < SIGRTMIN; ++reserved)
        EXPECT_FALSE(signalNumber(std::to_string(reserved))) << reserved;
    for (const std::string& bad :
         {std::string(""), std::string("0"), std::to_string(SIGRTMAX + 1), std::string("1000"), std::string("SIG"),
          std::string("SIGNOPE"), std::string("-9"), std::string("9x"), std::string("+9"), std::string("RTMIN-1"),
          std::string("RTMAX+1"), "RTMIN+" + std::to_string(SIGRTMAX - SIGRTMIN + 1), std::string("RTMIN+")}) {
        EXPECT_FALSE(signalNumber(bad)) << bad;
    }
}

// The leader of the foreground group with its arguments, without the NULs
// that pad rewritten ones; without them when they are not asked for.
TEST(Pty, ForegroundIsTheLeaderOfTheGroupWithItsArguments)
{
    SpawnOptions options;
    options.argv = {"/bin/sh", "-c", "sleep 30; :", "x", "", ""};
    Listener listener;
    auto pty = Pty::spawn(options, listener);
    ASSERT_TRUE(pty);
    std::optional<ForegroundProcess> process;
    for (int i = 0; i < 500; ++i) {
        process = pty->foreground();
        if (process && !process->cmdline.empty() && process->cmdline.front() == "/bin/sh")
            break;
        std::this_thread::sleep_for(10ms);
    }
    ASSERT_TRUE(process);
    EXPECT_EQ(process->pid, pty->pid());
    EXPECT_EQ(process->cmdline, (std::vector<std::string>{"/bin/sh", "-c", "sleep 30; :", "x"}));
    if (processDirectoriesShown()) {
        EXPECT_FALSE(process->cwd.empty());
    }
    const auto bare = pty->foreground(false);
    ASSERT_TRUE(bare);
    EXPECT_EQ(bare->pid, pty->pid());
    EXPECT_TRUE(bare->cmdline.empty());
}

// "true | sleep 30" with job control: the group's leader, true, ends at
// once, and the group runs on in the foreground. A signal still reaches it.
TEST(Pty, SignalsAForegroundGroupWhoseLeaderExited)
{
    if (::access("/bin/bash", X_OK) != 0)
        GTEST_SKIP() << "no /bin/bash";
    SpawnOptions options;
    options.argv = {"/bin/bash", "--norc", "--noprofile", "-c", "set -m; true | sleep 30; echo DONE $?"};
    Listener listener;
    auto pty = Pty::spawn(options, listener);
    ASSERT_TRUE(pty);
    // The sleep of the pipeline, in a group whose leader is gone.
    const auto groupOfSleep = [&]() -> pid_t {
        std::error_code ec;
        for (std::filesystem::directory_iterator it("/proc", ec), end; !ec && it != end; it.increment(ec)) {
            const std::string name = it->path().filename().string();
            pid_t pid = 0;
            if (std::from_chars(name.data(), name.data() + name.size(), pid).ec != std::errc{})
                continue;
            std::ifstream comm(it->path() / "comm");
            std::string command;
            std::getline(comm, command);
            const auto stat = processStat(pid);
            if (command == "sleep" && stat && stat->session == pty->pid() && stat->group != pid)
                return pid_t(stat->group);
        }
        return 0;
    };
    pid_t group = 0;
    for (int i = 0; i < 500; ++i) {
        group = groupOfSleep();
        if (group > 0 && ::kill(group, 0) != 0 && errno == ESRCH)
            break;
        group = 0;
        std::this_thread::sleep_for(10ms);
    }
    ASSERT_GT(group, 0) << "no foreground group without its leader";
    EXPECT_FALSE(pty->foreground());
    ASSERT_TRUE(pty->signalForeground(SIGTERM));
    ASSERT_TRUE(listener.waitClosed());
    std::lock_guard lock(listener.mutex);
    EXPECT_NE(listener.terminal.find("DONE 143"), std::string::npos) << listener.terminal;
}

// While a listener waits with output paused, what the user types still
// reaches the program. The rest of the output, and the exit after it, come
// once output resumes.
TEST(Pty, PausedOutputStillWritesInput)
{
#if defined(__FreeBSD__)
    GTEST_SKIP() << "FreeBSD drops the output that the master did not read about a second after the last close of the "
                    "terminal: a pause over the exit loses it";
#endif
    std::string directory = (std::filesystem::temp_directory_path() / "afterglow-pause-XXXXXX").string();
    ASSERT_TRUE(::mkdtemp(directory.data()));
    // Also after an assertion that ends the test early.
    struct Remove
    {
        const char* path;
        ~Remove()
        {
            std::error_code ignored;
            std::filesystem::remove_all(path, ignored);
        }
    } removeDirectory{directory.c_str()};
    const std::string file = directory + "/typed";
    struct Pausing : Listener
    {
        Pty* pty = nullptr;
        std::atomic<int> empty{0};
        std::size_t emptyAt = 0; ///< the bytes that came before the empty call
        void ptyData(std::string_view bytes) override
        {
            if (bytes.empty()) {
                ++empty;
                std::lock_guard lock(mutex);
                emptyAt = terminal.size();
            }
            Listener::ptyData(bytes);
            if (bytes.find("READY") != std::string_view::npos)
                pty->pauseOutput(true);
        }
    } listener;
    SpawnOptions options = shell("printf READY; read x; printf '%s' \"$x\" > '" + file + "'; printf AFTER");
    options.deferStart = true;
    auto pty = Pty::spawn(options, listener);
    ASSERT_TRUE(pty);
    listener.pty = pty.get();
    ASSERT_TRUE(pty->start());
    {
        std::unique_lock lock(listener.mutex);
        ASSERT_TRUE(listener.changed.wait_for(lock, 10s, [&] {
            return listener.terminal.find("READY") != std::string::npos;
        }));
    }
    ASSERT_TRUE(pty->write("typed\n"));
    std::string typed;
    for (int i = 0; i < 500 && typed != "typed"; ++i) {
        std::this_thread::sleep_for(10ms);
        std::ifstream in(file);
        typed.assign(std::istreambuf_iterator<char>(in), {});
    }
    EXPECT_EQ(typed, "typed");
    // The program wrote AFTER and exited: a zombie, which the reader reaps
    // only once it reports the exit. Its pidfd woke the reader with the
    // exit; the reader then has a moment to act on it (wrongly).
    const pid_t child = pty->pid();
    bool zombie = false;
    for (int i = 0; i < 500 && !zombie; ++i) {
        const auto stat = processStat(child);
        zombie = stat && stat->state == 'Z';
        if (!zombie)
            std::this_thread::sleep_for(10ms);
    }
    EXPECT_TRUE(zombie);
    // Nothing tells when the reader has acted on the wake, so give it a
    // moment. A check that nothing came can only miss a fault on a slow run,
    // never fail on one.
    std::this_thread::sleep_for(50ms);
    {
        std::lock_guard lock(listener.mutex);
        EXPECT_EQ(listener.terminal.find("AFTER"), std::string::npos) << listener.terminal;
        EXPECT_FALSE(listener.closed);
    }
    EXPECT_EQ(listener.empty.load(), 0);
    pty->pauseOutput(false);
    ASSERT_TRUE(listener.waitClosed());
    {
        std::lock_guard lock(listener.mutex);
        EXPECT_NE(listener.terminal.find("AFTER"), std::string::npos) << listener.terminal;
        // The listener heard that output resumed, before the rest of it.
        EXPECT_EQ(listener.empty.load(), 1);
        EXPECT_GE(listener.terminal.find("AFTER"), listener.emptyAt);
        ASSERT_TRUE(WIFEXITED(listener.status));
        EXPECT_EQ(WEXITSTATUS(listener.status), 0);
    }
}

TEST(Pty, TheReadsOfOnePassEndWithOneCall)
{
    // The child fills the terminal while its output is paused, so that the
    // first pass after the pause has many reads to make.
    struct Passes : Listener
    {
        Pty* pty = nullptr;
        int reads = 0;
        int ends = 0;
        bool open = false; ///< a read since the last end
        bool stray = false; ///< an end with no read before it
        bool unended = false; ///< the exit came before the end of a read
        void ptyData(std::string_view bytes) override
        {
            {
                std::lock_guard lock(mutex);
                if (!bytes.empty())
                    ++reads;
                open = true;
            }
            Listener::ptyData(bytes);
            if (bytes.find("READY") != std::string_view::npos)
                pty->pauseOutput(true);
        }
        void ptyDataEnd() override
        {
            std::lock_guard lock(mutex);
            stray |= !open;
            open = false;
            ++ends;
        }
        void ptyClosed(int exitStatus) override
        {
            {
                std::lock_guard lock(mutex);
                unended |= open;
            }
            Listener::ptyClosed(exitStatus);
        }
    } listener;
    constexpr int Bytes = 256 * 1024;
    SpawnOptions options =
        shell("stty raw -echo; printf READY; read x; head -c " + std::to_string(Bytes) + " /dev/zero | tr '\\0' x");
    options.deferStart = true;
    auto pty = Pty::spawn(options, listener);
    ASSERT_TRUE(pty);
    listener.pty = pty.get();
    ASSERT_TRUE(pty->start());
    {
        std::unique_lock lock(listener.mutex);
        ASSERT_TRUE(listener.changed.wait_for(lock, 10s, [&] {
            return listener.terminal.find("READY") != std::string::npos;
        }));
    }
    ASSERT_TRUE(pty->write("go\n"));
    // The child writes until the terminal holds no more. Nothing tells when
    // it is full; a pass with fewer reads only makes the check below weaker.
    std::this_thread::sleep_for(200ms);
    pty->pauseOutput(false);
    ASSERT_TRUE(listener.waitClosed());
    std::lock_guard lock(listener.mutex);
    EXPECT_EQ(std::count(listener.terminal.begin(), listener.terminal.end(), 'x'), Bytes);
    EXPECT_FALSE(listener.stray);
    EXPECT_FALSE(listener.unended);
    EXPECT_GE(listener.ends, 1);
    // One end for each pass, not for each read.
    EXPECT_LT(listener.ends, listener.reads);
}

namespace {

/// A scope name of this test run: the tests make their own units in the
/// user's manager, and no other.
std::string testScope(const char* what)
{
    return "afterglow-test-" + std::to_string(::getpid()) + "-" + what + ".scope";
}

/// The lines of the output that name @p scope as their cgroup.
int linesInScope(const std::string& output, const std::string& scope)
{
    int count = 0;
    for (std::size_t at = output.find(scope); at != std::string::npos; at = output.find(scope, at + scope.size()))
        ++count;
    return count;
}

} // namespace

TEST(PtyScope, AProgramAndTheProgramThatItStartsAtOnceAreInTheScope)
{
    if (!scopesBuiltIn())
        GTEST_SKIP() << "this build makes no systemd scopes (no libsystemd)";
    // The shell and a child that it starts before anything else: the move
    // comes before the exec, so the child is in the scope from its start.
    SpawnOptions options = shell("cat /proc/self/cgroup; sh -c 'cat /proc/self/cgroup'");
    options.captureOutput = true;
    options.scope = testScope("start");
    Listener listener;
    std::string error;
    auto pty = Pty::spawn(options, listener, &error);
    ASSERT_TRUE(pty) << error;
    if (!pty->scopeWarning().empty())
        GTEST_SKIP() << "no scope here: " << pty->scopeWarning();
    ASSERT_TRUE(listener.waitClosed());
    std::lock_guard lock(listener.mutex);
    EXPECT_EQ(linesInScope(listener.output, options.scope), 2) << listener.output;
}

TEST(PtyScope, WithoutTheManagerSocketTheScopeComesThroughTheUserBus)
{
    if (!scopesBuiltIn())
        GTEST_SKIP() << "this build makes no systemd scopes (no libsystemd)";
    if (!std::getenv("DBUS_SESSION_BUS_ADDRESS"))
        GTEST_SKIP() << "no DBUS_SESSION_BUS_ADDRESS, so no user bus to test";
    // As a mux daemon of a test, whose XDG_RUNTIME_DIR is its own: the
    // manager's socket is not there, and the user bus reaches the manager.
    const Variable runtime("XDG_RUNTIME_DIR", "/nonexistent/afterglow-test-runtime");
    SpawnOptions options = shell("cat /proc/self/cgroup");
    options.captureOutput = true;
    options.scope = testScope("bus");
    Listener listener;
    std::string error;
    auto pty = Pty::spawn(options, listener, &error);
    ASSERT_TRUE(pty) << error;
    if (!pty->scopeWarning().empty())
        GTEST_SKIP() << "no scope through the user bus here: " << pty->scopeWarning();
    ASSERT_TRUE(listener.waitClosed());
    std::lock_guard lock(listener.mutex);
    EXPECT_EQ(linesInScope(listener.output, options.scope), 1) << listener.output;
}

TEST(PtyScope, AProgramPastTheMemoryLimitOfItsScopeEndsOnlyItsPane)
{
    if (!scopesBuiltIn())
        GTEST_SKIP() << "this build makes no systemd scopes (no libsystemd)";
    // tail keeps its last lines, and zeros have no line end: it holds all
    // that comes, 256 MiB, in a scope of 32 MiB. The kernel ends it in its
    // scope. A tail that finished exits 0: then the limit did nothing. The
    // other pane, with no limit, and this test run on.
    SpawnOptions other = shell("sleep 30");
    other.scope = testScope("other");
    Listener otherListener;
    std::string error;
    auto stays = Pty::spawn(other, otherListener, &error);
    ASSERT_TRUE(stays) << error;
    if (!stays->scopeWarning().empty())
        GTEST_SKIP() << "no scope here: " << stays->scopeWarning();
    SpawnOptions options = shell("head -c 268435456 /dev/zero | tail > /dev/null && exit 0; exit 3");
    options.scope = testScope("limit");
    options.scopeMemoryMax = std::uint64_t(32) << 20;
    Listener listener;
    auto pty = Pty::spawn(options, listener, &error);
    ASSERT_TRUE(pty) << error;
    ASSERT_EQ(pty->scopeWarning(), "");
    ASSERT_TRUE(listener.waitClosed()) << "the program past the limit did not end";
    {
        // The kernel ended tail, and the shell ran on (OOMPolicy=continue),
        // which gives 3. Before tail's memory is free, the kernel can end
        // head or the shell too: a signal. A tail that finished gives 0.
        std::lock_guard lock(listener.mutex);
        EXPECT_FALSE(WIFEXITED(listener.status) && WEXITSTATUS(listener.status) == 0) << listener.status;
    }
    EXPECT_EQ(::kill(stays->pid(), 0), 0) << "the other pane ended too";
    std::lock_guard lock(otherListener.mutex);
    EXPECT_FALSE(otherListener.closed);
}

TEST(PtyScope, WithNoUserManagerTheProgramStartsWithAWarning)
{
    // No manager socket and no bus to reach: the call fails at once, and the
    // child does not wait for its own limit. A build with no scopes says so.
    const Variable runtime("XDG_RUNTIME_DIR", "/nonexistent/afterglow-test-runtime");
    const Variable bus("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent/afterglow-test-bus");
    SpawnOptions options = shell("echo started");
    options.captureOutput = true;
    options.scope = testScope("none");
    Listener listener;
    std::string error;
    const auto started = std::chrono::steady_clock::now();
    auto pty = Pty::spawn(options, listener, &error);
    ASSERT_TRUE(pty) << error;
    EXPECT_NE(pty->scopeWarning(), "");
    ASSERT_TRUE(listener.waitClosed());
    EXPECT_LT(std::chrono::steady_clock::now() - started, 2s);
    std::lock_guard lock(listener.mutex);
    EXPECT_EQ(listener.output, "started\n");
    ASSERT_TRUE(WIFEXITED(listener.status));
    EXPECT_EQ(WEXITSTATUS(listener.status), 0);
}
