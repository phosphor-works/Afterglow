// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#include <AfterglowPty/CloseFrom.h>
#include <AfterglowPty/Pty.h>
#include <AfterglowPty/Scope.h>

#include <algorithm>
#include <charconv>
#include <cerrno>
#include <cstdlib>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string_view>
#include <system_error>
#include <tuple>
#include <unordered_set>
#include <utility>

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#if defined(__FreeBSD__)
#include <sys/event.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#endif

extern char** environ;

namespace AfterglowPty {

void setVariable(SpawnOptions& options, std::string name, std::string value)
{
    std::erase_if(options.environment, [&name](const auto& entry) {
        return entry.first == name;
    });
    std::erase(options.unsetEnvironment, name);
    options.environment.emplace_back(std::move(name), std::move(value));
}

void unsetVariable(SpawnOptions& options, std::string name)
{
    std::erase_if(options.environment, [&name](const auto& entry) {
        return entry.first == name;
    });
    std::erase(options.unsetEnvironment, name);
    options.unsetEnvironment.push_back(std::move(name));
}

std::optional<ProcessStat> parseProcessStat(std::string_view stat)
{
    const std::size_t open = stat.find('(');
    const std::size_t close = stat.rfind(')');
    if (open == std::string_view::npos || close == std::string_view::npos || close < open)
        return std::nullopt;
    std::istringstream fields{std::string(stat.substr(close + 1))};
    ProcessStat parsed;
    if (!(fields >> parsed.state >> parsed.parent >> parsed.group >> parsed.session >> parsed.terminal
          >> parsed.foregroundGroup))
        return std::nullopt;
    return parsed;
}

#if defined(__FreeBSD__)

namespace {

// FreeBSD has no /proc by default: the kernel's process table, through
// sysctl(3), has the same records.

std::optional<kinfo_proc> processInfo(pid_t pid)
{
    int name[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, int(pid)};
    kinfo_proc info{};
    std::size_t size = sizeof info;
    if (::sysctl(name, 4, &info, &size, nullptr, 0) != 0 || size != sizeof info)
        return std::nullopt;
    return info;
}

/// The bytes of a sysctl of process @p pid (KERN_PROC_ARGS), at most @p max.
std::string processBytes(int what, pid_t pid, std::size_t max)
{
    int name[] = {CTL_KERN, KERN_PROC, what, int(pid)};
    std::size_t size = 0;
    if (::sysctl(name, 4, nullptr, &size, nullptr, 0) != 0 || size == 0)
        return {};
    std::string bytes(size, '\0');
    if (::sysctl(name, 4, bytes.data(), &size, nullptr, 0) != 0)
        return {};
    bytes.resize(std::min(size, max));
    return bytes;
}

} // namespace

std::optional<ProcessStat> processStat(pid_t pid)
{
    const auto info = processInfo(pid);
    if (!info)
        return std::nullopt;
    ProcessStat stat;
    // The letters of Linux: only 'Z' is read.
    switch (info->ki_stat) {
    case SRUN:
        stat.state = 'R';
        break;
    case SSTOP:
        stat.state = 'T';
        break;
    case SZOMB:
        stat.state = 'Z';
        break;
    default:
        stat.state = 'S';
        break;
    }
    stat.parent = info->ki_ppid;
    stat.group = info->ki_pgid;
    stat.session = info->ki_sid;
    stat.terminal = (long long)(info->ki_tdev);
    stat.foregroundGroup = info->ki_tpgid;
    return stat;
}

#else

std::optional<ProcessStat> processStat(pid_t pid)
{
    // The whole file: a line read would stop at a new line in the name.
    std::ifstream file("/proc/" + std::to_string(pid) + "/stat");
    if (!file)
        return std::nullopt;
    std::ostringstream whole;
    whole << file.rdbuf();
    return parseProcessStat(whole.str());
}

#endif

std::string Pty::defaultShell(const SpawnOptions& options)
{
    const auto set = std::find_if(options.environment.rbegin(), options.environment.rend(), [](const auto& kv) {
        return kv.first == "SHELL";
    });
    if (set != options.environment.rend()) {
        if (!set->second.empty())
            return set->second;
    } else if (options.inheritEnvironment
               && std::find(options.unsetEnvironment.begin(), options.unsetEnvironment.end(), "SHELL")
                   == options.unsetEnvironment.end()) {
        // The parent's SHELL only when the child gets the parent's environment:
        // the mux daemon's is not the session's.
        if (const char* s = std::getenv("SHELL"); s && *s)
            return s;
    }
    if (const passwd* pw = getpwuid(getuid()); pw && pw->pw_shell && *pw->pw_shell) {
        return pw->pw_shell;
    }
    return "/bin/sh";
}

namespace {

pid_t waitChild(pid_t child, int* status, int flags)
{
    pid_t result;
    do {
        result = waitpid(child, status, flags);
    } while (result < 0 && errno == EINTR);
    return result;
}

winsize makeWinsize(int cols, int rows, int pw, int ph)
{
    winsize ws{};
    ws.ws_col = static_cast<unsigned short>(std::clamp(cols, 1, 65535));
    ws.ws_row = static_cast<unsigned short>(std::clamp(rows, 1, 65535));
    ws.ws_xpixel = static_cast<unsigned short>(std::clamp(pw, 0, 65535));
    ws.ws_ypixel = static_cast<unsigned short>(std::clamp(ph, 0, 65535));
    return ws;
}

// What the child reports through the exec pipe before it gives up.
enum ExecStage : int {
    TakeTerminal,
    EnterDirectory,
    RunProgram
};

// How long spawn() waits for exec on the caller's thread. A child stuck in
// chdir or execve on a hung mount must not freeze the GUI.
constexpr int ExecWaitMs = 2000;

// How long spawn() waits for the systemd user manager to put the child in
// its scope, and how long the child waits for that before it goes on
// without the scope. Safety bounds, not settings: a manager that answers
// late must not hold a pane back.
constexpr int ScopeCallMs = 2000;
constexpr int ScopeWaitMs = 3000;

// Reaps the children of closed terminals off the owner's thread. A shell that
// saves its history on SIGHUP, or one stuck on a hung mount, must not freeze
// the GUI while its pane closes.
class Reaper
{
public:
    static Reaper& instance()
    {
        static Reaper reaper;
        return reaper;
    }

    void adopt(pid_t child)
    {
        kill(child, SIGHUP);
        std::unique_lock lock(m_mutex);
        m_children.push_back({child, Clock::now() + Grace});
        if (!m_thread.joinable()) {
            try {
                m_thread = std::thread([this] {
                    run();
                });
            } catch (const std::system_error&) {
                m_children.pop_back();
                lock.unlock();
                reapHere(child);
                return;
            }
        }
        m_wake.notify_one();
    }

    // At exit, children in their grace period get the rest of it, then
    // SIGKILL. None is waited for after that.
    ~Reaper()
    {
        {
            std::lock_guard lock(m_mutex);
            m_exiting = true;
        }
        m_wake.notify_one();
        if (m_thread.joinable())
            m_thread.join();
    }

private:
    using Clock = std::chrono::steady_clock;
    // A child's time to leave on SIGHUP before SIGKILL.
    static constexpr auto Grace = std::chrono::milliseconds(100);
    static constexpr auto Interval = std::chrono::milliseconds(5);

    struct Child
    {
        pid_t pid;
        Clock::time_point killAt;
        bool killed = false;
    };

    static void reapHere(pid_t child)
    {
        int status = 0;
        for (auto end = Clock::now() + Grace; Clock::now() < end;) {
            if (waitChild(child, &status, WNOHANG) != 0)
                return;
            std::this_thread::sleep_for(Interval);
        }
        kill(child, SIGKILL);
        waitChild(child, &status, 0);
    }

    void run()
    {
        std::unique_lock lock(m_mutex);
        while (true) {
            const auto now = Clock::now();
            std::erase_if(m_children, [now](Child& c) {
                int status = 0;
                if (waitChild(c.pid, &status, WNOHANG) != 0)
                    return true;
                if (!c.killed && now >= c.killAt) {
                    kill(c.pid, SIGKILL);
                    c.killed = true;
                }
                return false;
            });
            const bool graceful = std::any_of(m_children.begin(), m_children.end(), [](const Child& c) {
                return !c.killed;
            });
            // A child that survives SIGKILL (stuck in the kernel) is left to init at exit.
            if (m_exiting && !graceful)
                return;
            if (m_children.empty()) {
                m_wake.wait(lock, [this] {
                    return m_exiting || !m_children.empty();
                });
            } else {
                m_wake.wait_for(lock, graceful ? Interval : Grace);
            }
        }
    }

    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::vector<Child> m_children;
    bool m_exiting = false;
    std::thread m_thread;
};

// /proc/PID/cwd unless the directory was removed: the kernel then reads it as
// "PATH (deleted)", and a new pane cannot start there. Only the link is read,
// from the kernel's own record: a stat of the path would wait as long as its
// file system does (a network mount that does not answer), and the mux
// daemon asks from the thread that runs every session. A live directory
// whose own name ends in " (deleted)" reads the same, and is refused too:
// only a stat could tell them apart.
#if defined(__FreeBSD__)
// The kernel's name of the directory, from its cache of names: empty when it
// has none (a removed directory). No stat of the path, as on Linux.
std::optional<std::string> directoryOf(pid_t pid)
{
    int name[] = {CTL_KERN, KERN_PROC, KERN_PROC_CWD, int(pid)};
    kinfo_file file{};
    std::size_t size = sizeof file;
    if (::sysctl(name, 4, &file, &size, nullptr, 0) != 0 || size == 0 || file.kf_path[0] != '/')
        return std::nullopt;
    return std::string(file.kf_path);
}

// Whether the process group GROUP has a member in SESSION: the kernel lists
// the members of a group, the leader too when it runs.
bool groupInSession(pid_t group, pid_t session)
{
    int name[] = {CTL_KERN, KERN_PROC, KERN_PROC_PGRP, int(group)};
    std::size_t size = 0;
    if (::sysctl(name, 4, nullptr, &size, nullptr, 0) != 0 || size == 0)
        return false;
    // Room for members that start between the two calls.
    std::vector<kinfo_proc> members(size / sizeof(kinfo_proc) + 4);
    size = members.size() * sizeof(kinfo_proc);
    if (::sysctl(name, 4, members.data(), &size, nullptr, 0) != 0 || size < sizeof(kinfo_proc))
        return false;
    return members.front().ki_sid == session;
}
#else
std::optional<std::string> directoryOf(pid_t pid)
{
    static constexpr std::string_view Deleted = " (deleted)";
    std::error_code ec;
    const auto link = std::filesystem::read_symlink("/proc/" + std::to_string(pid) + "/cwd", ec);
    if (ec)
        return std::nullopt;
    std::string path = link.string();
    if (path.empty() || path.ends_with(Deleted))
        return std::nullopt;
    return path;
}

// Whether the process group GROUP has a member in SESSION. The leader is
// asked first; it may have exited while the group runs on ("cmd | less" after
// cmd ended), so then any member answers. A group number that the terminal
// still names after its group ended may be another session's group now.
bool groupInSession(pid_t group, pid_t session)
{
    if (const auto leader = processStat(group); leader && leader->group == group)
        return leader->session == session;
    std::error_code ec;
    for (std::filesystem::directory_iterator it("/proc", ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        pid_t pid = 0;
        if (std::from_chars(name.data(), name.data() + name.size(), pid).ec != std::errc{})
            continue;
        if (const auto member = processStat(pid); member && member->group == group)
            return member->session == session;
    }
    return false;
}
#endif

} // namespace

std::unique_ptr<Pty> Pty::spawn(SpawnOptions options, IPtyListener& listener, std::string* error)
{
    // Everything the child needs is built before fork(): after fork() in a
    // threaded process only async-signal-safe calls are allowed.
    std::vector<std::string> args = std::move(options.argv);
    if (args.empty()) {
        args.push_back(defaultShell(options));
    }
    // The path search would try each directory itself, and execve on a
    // directory fails with EACCES: execvp's answer is ENOENT.
    if (args.front().empty()) {
        if (error)
            *error = std::string("cannot run a program with an empty name: ") + std::strerror(ENOENT);
        return nullptr;
    }
    std::vector<char*> argv;
    for (std::string& a : args) {
        argv.push_back(a.data());
    }
    argv.push_back(nullptr);

    // One entry per name, the last value given: programs disagree on which
    // of two entries counts (getenv takes the first, Bash the last). Sets,
    // not scans: a mux session's environment is the client's, whole.
    std::vector<const std::pair<std::string, std::string>*> overrides;
    std::unordered_set<std::string_view> replaced(options.unsetEnvironment.begin(), options.unsetEnvironment.end());
    {
        std::unordered_set<std::string_view> given;
        for (auto it = options.environment.rbegin(); it != options.environment.rend(); ++it) {
            if (given.insert(it->first).second)
                overrides.push_back(&*it);
        }
        replaced.insert(given.begin(), given.end());
    }
    std::reverse(overrides.begin(), overrides.end());

    std::vector<std::string> envStore;
    for (char** e = environ; options.inheritEnvironment && *e; ++e) {
        const std::string_view entry(*e);
        const auto eq = entry.find('=');
        if (!replaced.contains(entry.substr(0, eq))) {
            envStore.emplace_back(entry);
        }
    }
    for (const auto* kv : overrides) {
        envStore.push_back(kv->first + "=" + kv->second);
    }
    std::vector<char*> envp;
    for (std::string& e : envStore) {
        envp.push_back(e.data());
    }
    envp.push_back(nullptr);

    // execvpe would search the parent's PATH rather than the supplied envp.
    // Prepare candidates before fork; relative entries resolve after child chdir.
    std::vector<std::string> executables;
    if (args.front().find('/') != std::string::npos)
        executables.push_back(args.front());
    else {
        std::string path = "/bin:/usr/bin";
        for (const auto& entry : envStore)
            if (entry.starts_with("PATH="))
                path = entry.substr(5);
        std::size_t start = 0;
        do {
            const auto end = path.find(':', start);
            const auto directory = path.substr(start, end == std::string::npos ? end : end - start);
            executables.push_back((directory.empty() ? "." : directory) + '/' + args.front());
            if (end == std::string::npos)
                break;
            start = end + 1;
        } while (start <= path.size());
    }
    std::vector<char*> shellArgv{const_cast<char*>("/bin/sh"), nullptr};
    for (std::size_t i = 1; i < args.size(); ++i)
        shellArgv.push_back(args[i].data());
    shellArgv.push_back(nullptr);

    const std::string cwd = options.workingDirectory;
    const int childUmask = options.umask;
    // Worked out here: the child only calls setrlimit.
    std::optional<rlimit> childFileLimit;
    if (rlimit limit{}; options.fileLimit >= 0 && getrlimit(RLIMIT_NOFILE, &limit) == 0) {
        limit.rlim_cur = limit.rlim_max == RLIM_INFINITY ? rlim_t(options.fileLimit)
                                                         : std::min(rlim_t(options.fileLimit), limit.rlim_max);
        childFileLimit = limit;
    }
    const winsize ws = makeWinsize(options.cols, options.rows, options.pixelWidth, options.pixelHeight);

    const int wakeFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeFd < 0) {
        if (error)
            *error = std::string("eventfd failed: ") + std::strerror(errno);
        return nullptr;
    }
    int execPipe[2];
    if (pipe2(execPipe, O_CLOEXEC) != 0) {
        if (error)
            *error = std::string("exec pipe failed: ") + std::strerror(errno);
        close(wakeFd);
        return nullptr;
    }
    // The child's stdin and stdout pipes, when it has them: -1 otherwise.
    int inputPipe[2] = {-1, -1};
    int outputPipe[2] = {-1, -1};
    // The child waits on its read end until the parent closes the write
    // end, once the child is in its scope or the scope failed.
    int scopePipe[2] = {-1, -1};
    const bool scoped = !options.scope.empty() && scopesBuiltIn();
    std::string scopeWarning =
        options.scope.empty() || scoped ? std::string() : std::string("this build makes no systemd scopes");
    int master = -1;
    int slave = -1;
    auto closeAll = [&] {
        for (int fd : {execPipe[0], execPipe[1], inputPipe[0], inputPipe[1], outputPipe[0], outputPipe[1], scopePipe[0],
                       scopePipe[1], master, slave, wakeFd})
            if (fd >= 0)
                close(fd);
    };
    if ((options.input && pipe2(inputPipe, O_CLOEXEC) != 0)
        || (options.captureOutput && pipe2(outputPipe, O_CLOEXEC) != 0)
        || (scoped && pipe2(scopePipe, O_CLOEXEC) != 0)) {
        const int code = errno;
        closeAll();
        if (error)
            *error = std::string("stdio pipe failed: ") + std::strerror(code);
        return nullptr;
    }
    // Both ends close on exec from the start (forkpty's do not): a program
    // that another thread starts while this one waits for exec must not
    // hold the terminal open, or the shell gets no hangup when its pane closes.
    const bool opened = [&] {
        master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (master < 0 || grantpt(master) != 0 || unlockpt(master) != 0)
            return false;
        // TIOCGPTPEER opens this master's own peer. A path from ptsname can
        // name another terminal when /dev/pts is a different mount (a
        // container). Any failure falls back to the path, as glibc's openpty
        // does: an error that the path has too (EMFILE) comes from its open.
#ifdef TIOCGPTPEER
        slave = ioctl(master, TIOCGPTPEER, O_RDWR | O_NOCTTY | O_CLOEXEC);
#endif
        if (slave < 0) {
            char name[128];
            if (const int failure = ptsname_r(master, name, sizeof name); failure != 0) {
                errno = failure;
                return false;
            }
            slave = open(name, O_RDWR | O_NOCTTY | O_CLOEXEC);
        }
        return slave >= 0 && ioctl(slave, TIOCSWINSZ, &ws) == 0;
    }();
    if (!opened) {
        const int code = errno;
        closeAll();
        if (error)
            *error = std::string("cannot open a terminal: ") + std::strerror(code);
        return nullptr;
    }
    // Above the standard streams, which the child points at the terminal
    // before it takes its pipes. The terminal too: dup2 onto itself would
    // keep its close-on-exec.
    for (int* descriptor : {&execPipe[0], &execPipe[1], &inputPipe[0], &inputPipe[1], &outputPipe[0], &outputPipe[1],
                            &scopePipe[0], &scopePipe[1], &slave}) {
        if (*descriptor < 0 || *descriptor >= 3)
            continue;
        const int moved = fcntl(*descriptor, F_DUPFD_CLOEXEC, 3);
        if (moved < 0) {
            const int code = errno;
            closeAll();
            if (error)
                *error = std::string("pipe setup failed: ") + std::strerror(code);
            return nullptr;
        }
        close(*descriptor);
        *descriptor = moved;
    }
    // No handler of the parent may run in the child between fork and the
    // reset below: it would act on the parent's state (posix_spawn blocks
    // signals the same way). The child clears the mask itself.
    sigset_t blockAll;
    sigset_t parentMask;
    sigfillset(&blockAll);
    pthread_sigmask(SIG_SETMASK, &blockAll, &parentMask);
    const pid_t pid = fork();
    const int forkError = errno;
    if (pid != 0)
        pthread_sigmask(SIG_SETMASK, &parentMask, nullptr);
    if (pid < 0) {
        closeAll();
        if (error)
            *error = std::string("fork failed: ") + std::strerror(forkError);
        return nullptr;
    }

    if (pid == 0) {
        // Child. Signals the launcher ignored stay ignored across exec: give
        // the program the defaults it expects. The handlers go first: a
        // signal that waited in the mask would run the parent's handler here.
        struct sigaction fallback{};
        fallback.sa_handler = SIG_DFL;
        for (int sig = 1; sig < NSIG; ++sig) {
            if (sig == SIGKILL || sig == SIGSTOP)
                continue;
            // glibc refuses the real-time signals that it keeps for itself
            // (32 and 33), so a launcher that ignores them would pass that on.
            // The kernel takes an all-zero sigaction as SIG_DFL with no flags,
            // in the layout of every architecture.
            // FreeBSD's libc refuses no signal that the kernel takes.
#ifdef SYS_rt_sigaction
            if (sigaction(sig, &fallback, nullptr) != 0 && errno == EINVAL) {
                const unsigned long none[8] = {};
                ::syscall(SYS_rt_sigaction, sig, none, nullptr, NSIG / 8);
            }
#else
            sigaction(sig, &fallback, nullptr);
#endif
        }
        sigset_t all;
        sigemptyset(&all);
        sigprocmask(SIG_SETMASK, &all, nullptr);
        // Into the scope before anything runs: the parent closes its end
        // once the manager moved this process, or gave up. The wait has a
        // limit of its own, also when the parent never closes it.
        if (scopePipe[0] >= 0) {
            close(scopePipe[1]);
            pollfd moved{scopePipe[0], POLLIN, 0};
            while (poll(&moved, 1, ScopeWaitMs) < 0 && errno == EINTR) { }
            close(scopePipe[0]);
        }
        auto failed = [&](int stage) {
            const int report[2] = {stage, errno};
            ssize_t sent;
            do {
                sent = ::write(execPipe[1], report, sizeof report);
            } while (sent < 0 && errno == EINTR);
            _exit(127);
        };
        // A session of its own, with the terminal as its controlling
        // terminal and its standard streams (login_tty).
        if (setsid() < 0 || ioctl(slave, TIOCSCTTY, 0) != 0)
            failed(TakeTerminal);
        for (int stream : {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO}) {
            if (dup2(slave, stream) < 0)
                failed(TakeTerminal);
        }
        // Canonical-mode programs (cat, read, password prompts) erase whole
        // UTF-8 characters only with IUTF8, which a new pty lacks.
        if (termios t{}; tcgetattr(STDIN_FILENO, &t) == 0) {
            t.c_iflag |= IUTF8;
            tcsetattr(STDIN_FILENO, TCSANOW, &t);
        }
        close(execPipe[0]);
        // The pipes take the place of the terminal; it stays the controlling
        // terminal (/dev/tty) and standard error.
        if (inputPipe[0] >= 0)
            dup2(inputPipe[0], STDIN_FILENO);
        if (outputPipe[1] >= 0)
            dup2(outputPipe[1], STDOUT_FILENO);
        closeRange(3, execPipe[1] - 1);
        closeFrom(execPipe[1] + 1);
        if (childUmask >= 0)
            ::umask(mode_t(childUmask));
        if (childFileLimit)
            setrlimit(RLIMIT_NOFILE, &*childFileLimit);
        if (!cwd.empty() && chdir(cwd.c_str()) != 0)
            failed(EnterDirectory);
        bool denied = false;
        for (auto& executable : executables) {
            execve(executable.c_str(), argv.data(), envp.data());
            if (errno == ENOEXEC) {
                shellArgv[1] = executable.data();
                execve("/bin/sh", shellArgv.data(), envp.data());
                failed(RunProgram);
            }
            // The search goes on past these, as execvp's does.
            if (errno == EACCES)
                denied = true;
            else if (errno != ENOENT && errno != ENOTDIR && errno != ESTALE && errno != ENODEV && errno != ETIMEDOUT)
                failed(RunProgram);
        }
        if (denied)
            errno = EACCES;
        failed(RunProgram);
    }

    close(execPipe[1]);
    for (int fd : {inputPipe[0], outputPipe[1], slave})
        if (fd >= 0)
            close(fd);
    if (scoped) {
        close(scopePipe[0]);
        scopeWarning = startScope(pid, options.scope, options.scopeMemoryMax, ScopeCallMs);
        // The child goes on: in its scope, or as without one.
        close(scopePipe[1]);
    }
    int pidFd = -1;
#ifdef SYS_pidfd_open
    pidFd = int(syscall(SYS_pidfd_open, pid, 0));
#elif defined(__FreeBSD__)
    // A kqueue that waits for the child's exit: poll() shows it readable
    // then, as a pidfd.
    pidFd = ::kqueuex(KQUEUE_CLOEXEC);
    if (pidFd >= 0) {
        struct kevent change{};
        EV_SET(&change, uintptr_t(pid), EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, nullptr);
        if (::kevent(pidFd, &change, 1, nullptr, 0, nullptr) != 0) {
            ::close(pidFd);
            pidFd = -1;
        }
    }
#endif
    // The pipe closes at exec, or carries the stage and errno of a failure.
    pollfd execReport{execPipe[0], POLLIN, 0};
    int ready;
    do {
        ready = poll(&execReport, 1, ExecWaitMs);
    } while (ready < 0 && errno == EINTR);
    int report[2] = {0, 0};
    ssize_t received = 0;
    int readError = 0;
    if (ready != 0) {
        do {
            received = ::read(execPipe[0], report, sizeof report);
        } while (received < 0 && errno == EINTR);
        readError = errno;
        close(execPipe[0]);
        execPipe[0] = -1;
    }
    auto result = std::unique_ptr<Pty>(new Pty(master, wakeFd, pidFd, pid, listener));
    result->m_scopeWarning = std::move(scopeWarning);
    // Still in exec: the reader thread takes the report, and a failed child
    // reaches the owner as an exit with status 127.
    result->m_execFd = execPipe[0];
    result->m_outputFd = outputPipe[0];
    if (inputPipe[1] >= 0) {
        if (options.input->empty()) {
            close(inputPipe[1]); // at its end at once
        } else {
            result->m_inputFd = inputPipe[1];
            result->m_input = std::move(*options.input);
        }
    }
    for (int fd : {result->m_inputFd, result->m_outputFd}) {
        if (fd < 0)
            continue;
        const int pipeFlags = fcntl(fd, F_GETFL);
        if (pipeFlags < 0 || fcntl(fd, F_SETFL, pipeFlags | O_NONBLOCK) < 0) {
            if (error)
                *error = std::string("pipe setup failed: ") + std::strerror(errno);
            return nullptr;
        }
    }
    if (received != 0) {
        if (error) {
            const std::string reason = std::strerror(received == sizeof report ? report[1] : readError);
            const int stage = received == sizeof report ? report[0] : RunProgram;
            *error = stage == TakeTerminal ? "cannot open a terminal: " + reason
                : stage == EnterDirectory  ? "cannot enter directory " + cwd + ": " + reason
                                           : "cannot run " + args.front() + ": " + reason;
        }
        return nullptr;
    }
    const int flags = fcntl(master, F_GETFL);
    if (flags < 0 || fcntl(master, F_SETFL, flags | O_NONBLOCK) < 0) {
        if (error)
            *error = std::string("pty setup failed: ") + std::strerror(errno);
        return nullptr;
    }
    if (!options.deferStart && !result->start(error))
        return nullptr;
    return result;
}

Pty::Pty(int masterFd, int wakeFd, int pidFd, pid_t pid, IPtyListener& listener)
    : m_master(masterFd)
    , m_wakeFd(wakeFd)
    , m_pidFd(pidFd)
    , m_pid(pid)
    , m_listener(listener)
{
}

bool Pty::start(std::string* error)
{
    if (m_stop.load()) {
        if (error)
            *error = "PTY has been stopped";
        return false;
    }
    if (m_thread.joinable())
        return true;
    try {
        m_thread = std::thread([this] {
            run();
        });
    } catch (const std::system_error& e) {
        if (error)
            *error = e.what();
        stop();
        return false;
    }
    return true;
}

void Pty::stop()
{
    m_accepting.store(false);
    m_stop.store(true);
    wake();
    if (m_thread.joinable())
        m_thread.join();
    std::lock_guard lock(m_writeMutex);
    m_pending.clear();
    m_pendingBytes = m_pendingOffset = 0;
}

Pty::~Pty()
{
    stop();
    // Closing the master hangs up the terminal, which also sends the shell SIGHUP.
    close(m_master);
    close(m_wakeFd);
    if (m_pidFd >= 0)
        close(m_pidFd);
    if (m_execFd >= 0)
        close(m_execFd);
    if (m_inputFd >= 0)
        close(m_inputFd);
    if (m_outputFd >= 0)
        close(m_outputFd);
    if (const pid_t child = m_pid.load(); child > 0)
        Reaper::instance().adopt(child);
}

bool Pty::write(std::string_view bytes)
{
    {
        std::lock_guard lock(m_writeMutex);
        if (!m_accepting.load())
            return false;
        if (bytes.size() > MaxPendingInput - m_pendingBytes) {
            m_refused = true;
            return false;
        }
        if (bytes.empty())
            return true;
        if (!m_pending.empty() && m_pending.back().size() + bytes.size() <= 65536)
            m_pending.back().append(bytes);
        else
            m_pending.emplace_back(bytes);
        m_pendingBytes += bytes.size();
    }
    wake();
    return true;
}

std::size_t Pty::pendingInput() const
{
    std::lock_guard lock(m_writeMutex);
    return m_pendingBytes;
}

void Pty::resize(int cols, int rows, int pixelWidth, int pixelHeight)
{
    winsize ws = makeWinsize(cols, rows, pixelWidth, pixelHeight);
    ioctl(m_master, TIOCSWINSZ, &ws);
}

std::string Pty::currentWorkingDirectory() const
{
    // spawn() makes the child a session leader: its PID is the session ID.
    const pid_t child = m_pid.load();
    if (child <= 0)
        return {};
    if (const pid_t group = foregroundGroup(); group > 0 && group != child) {
        if (auto directory = directoryOf(group))
            return *directory;
    }
    return directoryOf(child).value_or(std::string());
}

std::optional<int> signalNumber(std::string_view name)
{
    // glibc keeps the signals below SIGRTMIN (32 and 33) for its threads.
    const auto valid = [](int number) {
        return (number >= 1 && number < 32) || (number >= SIGRTMIN && number <= SIGRTMAX) ? std::optional(number)
                                                                                          : std::nullopt;
    };
    const auto number = [](std::string_view digits) -> std::optional<int> {
        int value = 0;
        if (digits.empty() || digits.size() > 3
            || !std::all_of(digits.begin(), digits.end(),
                            [](char c) {
                                return c >= '0' && c <= '9';
                            })
            || std::from_chars(digits.data(), digits.data() + digits.size(), value).ec != std::errc{}) {
            return std::nullopt;
        }
        return value;
    };
    if (const auto n = number(name))
        return valid(*n);
    std::string upper;
    for (const char c : name)
        upper += (c >= 'a' && c <= 'z') ? char(c - 'a' + 'A') : c;
    if (upper.starts_with("SIG"))
        upper.erase(0, 3);
    // As kill -l names them: RTMIN, RTMIN+3, RTMAX-1, RTMAX.
    for (const auto& [base, sign, value] :
         {std::tuple{std::string_view("RTMIN"), '+', SIGRTMIN}, std::tuple{std::string_view("RTMAX"), '-', SIGRTMAX}}) {
        if (!std::string_view(upper).starts_with(base))
            continue;
        const std::string_view rest = std::string_view(upper).substr(base.size());
        if (rest.empty())
            return value;
        if (rest.front() != sign)
            return std::nullopt;
        const auto offset = number(rest.substr(1));
        if (!offset)
            return std::nullopt;
        const int signal = sign == '+' ? value + *offset : value - *offset;
        return signal >= SIGRTMIN && signal <= SIGRTMAX ? std::optional(signal) : std::nullopt;
    }
    static constexpr std::pair<std::string_view, int> Names[] = {
        {"HUP", SIGHUP},       {"INT", SIGINT},   {"QUIT", SIGQUIT},   {"ILL", SIGILL},   {"TRAP", SIGTRAP},
        {"ABRT", SIGABRT},     {"IOT", SIGIOT},   {"BUS", SIGBUS},     {"FPE", SIGFPE},   {"KILL", SIGKILL},
        {"USR1", SIGUSR1},     {"SEGV", SIGSEGV}, {"USR2", SIGUSR2},   {"PIPE", SIGPIPE}, {"ALRM", SIGALRM},
        {"TERM", SIGTERM},
#ifdef SIGSTKFLT
        {"STKFLT", SIGSTKFLT},
#endif
        {"CHLD", SIGCHLD},     {"CLD", SIGCHLD},  {"CONT", SIGCONT},   {"STOP", SIGSTOP}, {"TSTP", SIGTSTP},
        {"TTIN", SIGTTIN},     {"TTOU", SIGTTOU}, {"URG", SIGURG},     {"XCPU", SIGXCPU}, {"XFSZ", SIGXFSZ},
        {"VTALRM", SIGVTALRM}, {"PROF", SIGPROF}, {"WINCH", SIGWINCH}, {"IO", SIGIO},     {"SYS", SIGSYS},
#ifdef SIGPOLL
        {"POLL", SIGPOLL},
#else
        {"POLL", SIGIO}, // SIGPOLL, where the system names it, is SIGIO
#endif
#ifdef SIGPWR
        {"PWR", SIGPWR},
#endif
#ifdef SIGINFO
        {"INFO", SIGINFO},
#endif
#ifdef SIGEMT
        {"EMT", SIGEMT},
#endif
    };
    for (const auto& [n, value] : Names) {
        if (upper == n)
            return value;
    }
    return std::nullopt;
}

pid_t Pty::foregroundGroup() const
{
    const pid_t child = m_pid.load();
    if (child <= 0)
        return -1;
    const pid_t group = tcgetpgrp(m_master);
    // Only a group of the pane's session: a stale number could name another.
    if (group <= 0 || (group != child && !groupInSession(group, child)))
        return -1;
    return group;
}

bool Pty::signalForeground(int signal) const
{
    const pid_t group = foregroundGroup();
    if (group <= 0) {
        // tcgetpgrp() or /proc may have set it: only kill() speaks for the
        // signal.
        errno = 0;
        return false;
    }
    return ::kill(-group, signal) == 0;
}

std::optional<ForegroundProcess> Pty::foreground(bool withCmdline) const
{
    const pid_t child = m_pid.load();
    const pid_t group = child > 0 ? tcgetpgrp(m_master) : -1;
    if (group <= 0)
        return std::nullopt;
    // The leader itself: not once it exited, a zombie or gone, while its
    // group runs on. Asked alone, of the pane's session as foregroundGroup()
    // checks: without a leader no other member answers, and none of /proc
    // is read for one.
    const auto leader = processStat(group);
    if (!leader || leader->group != group || leader->state == 'Z' || (group != child && leader->session != child))
        return std::nullopt;
    ForegroundProcess out;
    out.pid = group;
    if (withCmdline) {
        // The arguments end with a NUL each. A process can rewrite them, so the
        // last one may not end. A list of every pane must fit in one answer.
#if defined(__FreeBSD__)
        std::string bytes = processBytes(KERN_PROC_ARGS, group, ForegroundProcess::MaxCmdlineBytes);
#else
        std::ifstream file("/proc/" + std::to_string(group) + "/cmdline", std::ios::binary);
        std::string bytes(ForegroundProcess::MaxCmdlineBytes, '\0');
        file.read(bytes.data(), std::streamsize(bytes.size()));
        bytes.resize(std::size_t(file.gcount()));
#endif
        // A process that rewrote its arguments pads them with NULs (postgres,
        // setproctitle): they are no arguments.
        bytes.erase(bytes.find_last_not_of('\0') + 1);
        std::size_t at = 0;
        while (at < bytes.size()) {
            const std::size_t end = std::min(bytes.find('\0', at), bytes.size());
            out.cmdline.push_back(bytes.substr(at, end - at));
            at = end + 1;
        }
    }
    out.cwd = directoryOf(group).value_or(std::string());
    return out;
}

std::string Pty::foregroundProcess() const
{
    const pid_t group = foregroundGroup();
    if (group <= 0 || group == m_pid.load()) {
        return {};
    }
#if defined(__FreeBSD__)
    const auto info = processInfo(group);
    const std::string name = info ? std::string(info->ki_comm) : std::string();
#else
    std::ifstream comm("/proc/" + std::to_string(group) + "/comm");
    std::string name;
    std::getline(comm, name);
#endif
    return name.empty() ? std::string("a program") : name;
}

void Pty::pauseOutput(bool paused)
{
    if (paused) {
        m_paused.store(true);
    } else if (m_paused.exchange(false)) {
        m_resumed.store(true);
    }
    wake();
}

void Pty::wake()
{
    const std::uint64_t one = 1;
    [[maybe_unused]] const auto n = ::write(m_wakeFd, &one, sizeof one);
}

bool Pty::flushPending()
{
    bool pending = false;
    bool room = false;
    {
        std::lock_guard lock(m_writeMutex);
        // Bound work per poll tick so shutdown and output remain responsive.
        for (int attempts = 0; attempts < 16 && !m_pending.empty() && !m_stop.load(); ++attempts) {
            const auto& front = m_pending.front();
            const std::size_t amount = std::min<std::size_t>(65536, front.size() - m_pendingOffset);
            const ssize_t n = ::write(m_master, front.data() + m_pendingOffset, amount);
            if (n > 0) {
                m_pendingOffset += std::size_t(n);
                m_pendingBytes -= std::size_t(n);
                if (m_pendingOffset == front.size()) {
                    m_pending.pop_front();
                    m_pendingOffset = 0;
                }
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                    // The child side is gone (EIO). Input stops here; output the
                    // child wrote before it left can still be read.
                    m_accepting.store(false);
                    m_pending.clear();
                    m_pendingBytes = m_pendingOffset = 0;
                }
                break;
            }
        }
        pending = !m_pending.empty();
        // Half the queue, not one byte: a writer that waits for room sends
        // its next part into a queue that can take it. A queue that takes
        // nothing more (EIO above) says so too: the writer stops waiting.
        if (m_refused && (!m_accepting.load() || m_pendingBytes <= MaxPendingInput / 2)) {
            m_refused = false;
            room = true;
        }
    }
    if (room)
        m_listener.ptyWritable();
    return pending;
}

void Pty::feedInput()
{
    // Bound work per poll tick, as flushPending does: a child that reads as
    // fast as it is fed must not starve stop() or its own output.
    for (int writes = 0; writes < 16 && m_inputOffset < m_input.size() && !m_stop.load(); ++writes) {
        const std::size_t amount = std::min<std::size_t>(65536, m_input.size() - m_inputOffset);
        const ssize_t n = ::write(m_inputFd, m_input.data() + m_inputOffset, amount);
        if (n > 0) {
            m_inputOffset += std::size_t(n);
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        if (n < 0 && errno == EPIPE) {
            // The child closed its stdin before it read everything: what is
            // left goes nowhere. This thread blocks SIGPIPE, so the signal
            // waits for it alone: take it.
            sigset_t broken;
            sigemptyset(&broken);
            sigaddset(&broken, SIGPIPE);
            const timespec now{0, 0};
            while (sigtimedwait(&broken, nullptr, &now) < 0 && errno == EINTR) { }
        }
        closeInput();
        return;
    }
    if (m_inputOffset == m_input.size())
        closeInput();
}

void Pty::closeInput()
{
    if (m_inputFd < 0)
        return;
    close(m_inputFd);
    m_inputFd = -1;
    std::string().swap(m_input);
    m_inputOffset = 0;
}

bool Pty::readOutput(std::vector<char>& buffer)
{
    // A finite batch, as for the terminal: a child that writes without end
    // must not starve stop(). A full batch means more may wait, not the end:
    // closing the pipe then would cut the output and end the child with SIGPIPE.
    for (int reads = 0; reads < 16 && !m_stop.load(); ++reads) {
        const ssize_t n = ::read(m_outputFd, buffer.data(), buffer.size());
        if (n > 0) {
            m_listener.ptyOutput(std::string_view(buffer.data(), std::size_t(n)));
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return true;
        // Its end, or an error.
        close(m_outputFd);
        m_outputFd = -1;
        return false;
    }
    return true;
}

void Pty::run()
{
    // A child that closes its stdin pipe early makes the write fail with
    // EPIPE: the signal must not end the process (feedInput takes it).
    sigset_t pipeSignal;
    sigemptyset(&pipeSignal);
    sigaddset(&pipeSignal, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipeSignal, nullptr);
    std::vector<char> buf(std::size_t(1) << 16);
    bool wantWrite = false;
    bool closed = false; // nothing more is read from the terminal
    bool exited = false; // the child has exited (pidfd)
    // What the child wrote to its stdout before it exited is in the pipe
    // now, at most the pipe's capacity: a write past it would have waited
    // for this thread. Read it to the pipe's end. A background job that kept
    // the pipe is not waited for: the drain stops once the pipe is empty, or
    // after a bounded number of batches while the job writes on.
    auto drainOutput = [&] {
        for (int batches = 0; m_outputFd >= 0 && batches < 64 && !m_stop.load(); ++batches) {
            pollfd ready{m_outputFd, POLLIN, 0};
            if (poll(&ready, 1, 0) <= 0 || !readOutput(buf))
                break;
        }
    };

    while (!m_stop.load()) {
        // While output is paused, the terminal is in the set only to write
        // input: a hung-up terminal would report POLLHUP at once.
        const bool paused = m_paused.load();
        pollfd fds[6] = {
            // A hung-up fd reports POLLHUP even with no events requested, so
            // drop it from the set once closed instead of spinning on it.
            {closed || (paused && !wantWrite) ? -1 : m_master, short((paused ? 0 : POLLIN) | (wantWrite ? POLLOUT : 0)),
             0},
            {m_wakeFd, POLLIN, 0},
            {exited ? -1 : m_pidFd, POLLIN, 0},
            {m_execFd, POLLIN, 0},
            // The pipes stay in the set until the child is reaped: a child
            // whose standard streams are the pipes can drop its last terminal
            // fd (the master hangs up) and still read and write them. Their
            // own end or error closes them, so they cannot spin.
            {m_inputFd, POLLOUT, 0},
            {m_outputFd, POLLIN, 0},
        };
        // Without a pidfd, look for the child's exit every 100 ms once the
        // terminal hung up. So too once the pidfd fired but the child could not
        // be reaped yet (a tracer such as gdb or strace waits for it first):
        // the pidfd stays readable and is out of the set.
        const int timeout = closed && (m_pidFd < 0 || exited) ? 100 : -1;
        if (poll(fds, 6, timeout) < 0) {
            if (errno == EINTR) {
                continue;
            }
            // The thread cannot wait on the terminal any more: report it
            // closed, so the pane does not stay on a dead terminal.
            m_accepting.store(false);
            int status = 0;
            const pid_t child = m_pid.load();
            const bool reaped = waitChild(child, &status, WNOHANG) == child;
            if (reaped)
                m_pid = -1;
            drainOutput();
            closeInput();
            m_listener.ptyClosed(reaped ? status : -1);
            return;
        }
        if (fds[4].revents)
            feedInput(); // POLLOUT, or POLLERR once the child closed its end
        if (fds[5].revents)
            readOutput(buf);

        if (fds[3].revents) {
            // A late exec failure: the child exits with 127, which the reap reports.
            int report[2];
            ssize_t n;
            do {
                n = ::read(m_execFd, report, sizeof report);
            } while (n < 0 && errno == EINTR);
            close(m_execFd);
            m_execFd = -1;
        }
        if (fds[1].revents & POLLIN) {
            std::uint64_t v;
            [[maybe_unused]] const auto n = ::read(m_wakeFd, &v, sizeof v);
            if (!closed) {
                wantWrite = flushPending();
            }
        }
        if (fds[2].revents & POLLIN) {
            exited = true;
        }

        // The listener goes on with what it holds before new output comes.
        if (!closed && !m_paused.load() && m_resumed.exchange(false)) {
            m_listener.ptyData({});
            m_listener.ptyDataEnd();
        }
        // Paused at the poll, or by the listener since (a feed of another
        // fd, the GUI thread): a hangup then is no exit to report before the
        // output that the listener holds. One that resumed since was not
        // polled for its output: the next pass reads it.
        if (!closed && (paused || m_paused.load())) {
            // Input only: what the child writes waits in the terminal, and
            // its exit is reported after that output, once output resumes.
            if (fds[0].revents & (POLLOUT | POLLHUP | POLLERR))
                wantWrite = flushPending();
        } else if (!closed) {
            if (fds[0].revents & POLLOUT) {
                wantWrite = flushPending();
            }
            // After the child exits, take what it wrote before it left. A
            // background job may still hold the terminal open: its later
            // output is not waited for.
            if (fds[0].revents & POLLIN || exited) {
                // A finite batch prevents continuous output starving stop().
                bool data = false;
                for (int reads = 0; reads < 16 && !m_stop.load() && !m_paused.load(); ++reads) {
                    const ssize_t n = ::read(m_master, buf.data(), buf.size());
                    if (n > 0) {
                        m_listener.ptyData(std::string_view(buf.data(), std::size_t(n)));
                        data = true;
                        continue;
                    }
                    if (n < 0 && errno == EINTR) {
                        continue;
                    }
                    if (n < 0 && errno == EAGAIN) {
                        break;
                    }
                    closed = true; // EIO or EOF: the child side is gone
                    break;
                }
                if (data)
                    m_listener.ptyDataEnd();
            } else if (fds[0].revents & (POLLHUP | POLLERR | POLLNVAL)) {
                closed = true;
            }
            // A listener that paused output gets the rest of it first.
            if (exited && !m_paused.load())
                closed = true;
        }

        if (closed) {
            m_accepting.store(false);
            // A writer that waits for room waits no more: the child side is
            // gone, while the child may run on for long.
            bool refused = false;
            {
                std::lock_guard lock(m_writeMutex);
                refused = std::exchange(m_refused, false);
            }
            if (refused)
                m_listener.ptyWritable();
            int status = 0;
            const pid_t child = m_pid.load();
            const pid_t reaped = waitChild(child, &status, WNOHANG);
            if (reaped == child || (reaped < 0 && errno == ECHILD)) {
                m_pid = -1;
                drainOutput();
                // A background job that holds the stdin pipe sees its end.
                closeInput();
                m_listener.ptyClosed(reaped == child ? status : -1);
                return;
            }
        }
    }
    m_accepting.store(false);
}

} // namespace AfterglowPty
