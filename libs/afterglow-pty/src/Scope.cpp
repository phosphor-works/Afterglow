// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#include <AfterglowPty/Scope.h>

#include <atomic>

#include <unistd.h>

#ifdef AFTERGLOW_PTY_SYSTEMD
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>

#include <systemd/sd-bus.h>
#include <systemd/sd-login.h>
#endif

namespace AfterglowPty {

std::string newScopeName(const std::string& prefix)
{
    static std::atomic<unsigned long long> next{0};
    return prefix + "-" + std::to_string(::getpid()) + "-" + std::to_string(++next) + ".scope";
}

#ifndef AFTERGLOW_PTY_SYSTEMD

bool scopesBuiltIn()
{
    return false;
}

std::string startScope(pid_t, const std::string&, std::uint64_t, int)
{
    return "this build makes no systemd scopes";
}

#else

bool scopesBuiltIn()
{
    return true;
}

namespace {

struct BusUnref
{
    void operator()(sd_bus* bus) const
    {
        sd_bus_flush_close_unref(bus);
    }
};
struct MessageUnref
{
    void operator()(sd_bus_message* message) const
    {
        sd_bus_message_unref(message);
    }
};
struct SlotUnref
{
    void operator()(sd_bus_slot* slot) const
    {
        sd_bus_slot_unref(slot);
    }
};

/// The end of the job that StartTransientUnit gave: JobRemoved names it.
struct Job
{
    std::string path;
    std::string result; ///< empty until it ended
};

int jobRemoved(sd_bus_message* message, void* data, sd_bus_error*)
{
    auto& job = *static_cast<Job*>(data);
    std::uint32_t id = 0;
    const char* path = nullptr;
    const char* unit = nullptr;
    const char* result = nullptr;
    if (sd_bus_message_read(message, "uoss", &id, &path, &unit, &result) < 0)
        return 0;
    // A signal of another job, or one that came before the call answered.
    if (!job.path.empty() && job.path == path)
        job.result = result;
    return 0;
}

std::string failure(const char* what, int code)
{
    return std::string(what) + ": " + std::strerror(-code);
}

/// A connection to the systemd user manager, as systemctl --user makes one:
/// its own socket in XDG_RUNTIME_DIR first, then the user bus. The socket
/// does not need the session bus, which a nested desktop may replace with a
/// bus of its own that has no manager.
int connectToManager(sd_bus** out)
{
    if (const char* runtime = std::getenv("XDG_RUNTIME_DIR"); runtime && *runtime == '/') {
        // A D-Bus address escapes these: a path with them takes the bus.
        const std::string path = std::string(runtime) + "/systemd/private";
        if (path.find_first_of(",;=%") == std::string::npos && ::access(path.c_str(), F_OK) == 0) {
            sd_bus* direct = nullptr;
            if (sd_bus_new(&direct) >= 0) {
                if (sd_bus_set_address(direct, ("unix:path=" + path).c_str()) >= 0 && sd_bus_start(direct) >= 0) {
                    *out = direct;
                    return 0;
                }
                sd_bus_unref(direct);
            }
        }
    }
    return sd_bus_open_user(out);
}

} // namespace

std::string startScope(pid_t pid, const std::string& unit, std::uint64_t memoryMax, int timeoutMs)
{
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    const auto leftUsec = [&deadline] {
        const auto left = std::chrono::duration_cast<std::chrono::microseconds>(deadline - Clock::now()).count();
        return std::uint64_t(left > 1 ? left : 1);
    };

    sd_bus* opened = nullptr;
    if (const int r = connectToManager(&opened); r < 0)
        return failure("no systemd user manager to reach", r);
    const std::unique_ptr<sd_bus, BusUnref> bus(opened);

    // The match first: the job can end before the call's answer is read.
    Job job;
    sd_bus_slot* matched = nullptr;
    if (const int r = sd_bus_match_signal(bus.get(), &matched, "org.freedesktop.systemd1", "/org/freedesktop/systemd1",
                                          "org.freedesktop.systemd1.Manager", "JobRemoved", jobRemoved, &job);
        r < 0)
        return failure("cannot watch the jobs of the systemd user manager", r);
    const std::unique_ptr<sd_bus_slot, SlotUnref> slot(matched);
    // The manager sends JobRemoved only to the clients that subscribed.
    sd_bus_error subscribeError{};
    const int subscribed =
        sd_bus_call_method(bus.get(), "org.freedesktop.systemd1", "/org/freedesktop/systemd1",
                           "org.freedesktop.systemd1.Manager", "Subscribe", &subscribeError, nullptr, "");
    sd_bus_error_free(&subscribeError);
    if (subscribed < 0)
        return failure("the systemd user manager does not answer", subscribed);

    // The slice of this process, as VTE takes it: the programs of a terminal
    // go where the terminal is.
    std::string slice = "app.slice";
    if (char* own = nullptr; sd_pid_get_user_slice(getpid(), &own) >= 0 && own) {
        slice = own;
        std::free(own);
    }
    const std::string description = "Afterglow pane: process " + std::to_string(pid);

    // The call, with OOMPolicy or without it: a manager older than systemd
    // 253 does not take it for a scope.
    const auto start = [&](bool oomPolicy, sd_bus_error* error, sd_bus_message** answered) {
        sd_bus_message* built = nullptr;
        int r =
            sd_bus_message_new_method_call(bus.get(), &built, "org.freedesktop.systemd1", "/org/freedesktop/systemd1",
                                           "org.freedesktop.systemd1.Manager", "StartTransientUnit");
        const std::unique_ptr<sd_bus_message, MessageUnref> call(built);
        if (r >= 0)
            r = sd_bus_message_append(call.get(), "ss", unit.c_str(), "fail");
        if (r >= 0)
            r = sd_bus_message_open_container(call.get(), 'a', "(sv)");
        if (r >= 0)
            r = sd_bus_message_append(call.get(), "(sv)", "PIDs", "au", 1, std::uint32_t(pid));
        if (r >= 0)
            r = sd_bus_message_append(call.get(), "(sv)", "Slice", "s", slice.c_str());
        if (r >= 0)
            r = sd_bus_message_append(call.get(), "(sv)", "Description", "s", description.c_str());
        // A scope that failed (its memory limit) goes too, not only one that
        // ended: the names of closed panes do not pile up.
        if (r >= 0)
            r = sd_bus_message_append(call.get(), "(sv)", "CollectMode", "s", "inactive-or-failed");
        // When the kernel ends a program of the pane for its memory, the
        // other programs go on: the shell shows that the program was killed,
        // as without a scope. systemd's default stops the whole scope.
        if (r >= 0 && oomPolicy)
            r = sd_bus_message_append(call.get(), "(sv)", "OOMPolicy", "s", "continue");
        // With no swap past the limit: a pane over it ends, and does not
        // slow the computer down while it swaps.
        if (r >= 0 && memoryMax != 0)
            r = sd_bus_message_append(call.get(), "(sv)", "MemoryMax", "t", memoryMax);
        if (r >= 0 && memoryMax != 0)
            r = sd_bus_message_append(call.get(), "(sv)", "MemorySwapMax", "t", std::uint64_t(0));
        if (r >= 0)
            r = sd_bus_message_close_container(call.get());
        if (r >= 0)
            r = sd_bus_message_append(call.get(), "a(sa(sv))", 0);
        if (r < 0)
            return r;
        return sd_bus_call(bus.get(), call.get(), leftUsec(), error, answered);
    };
    // Zero, as SD_BUS_ERROR_NULL, which is a compound literal of C.
    sd_bus_error error{};
    sd_bus_message* answered = nullptr;
    int r = start(true, &error, &answered);
    if (r < 0 && sd_bus_error_has_name(&error, SD_BUS_ERROR_INVALID_ARGS)) {
        sd_bus_error_free(&error);
        r = start(false, &error, &answered);
    }
    const std::unique_ptr<sd_bus_message, MessageUnref> reply(answered);
    if (r < 0) {
        std::string why = "the systemd user manager made no scope " + unit + ": "
            + (error.message ? error.message : std::strerror(-r));
        sd_bus_error_free(&error);
        return why;
    }
    const char* path = nullptr;
    if (sd_bus_message_read(reply.get(), "o", &path) < 0 || !path)
        return "the systemd user manager gave no job for the scope " + unit;
    job.path = path;

    // The scope holds the process once its job is done.
    while (job.result.empty()) {
        if (Clock::now() >= deadline)
            return "the systemd user manager did not finish the scope " + unit + " in " + std::to_string(timeoutMs)
                + " ms";
        r = sd_bus_process(bus.get(), nullptr);
        if (r < 0)
            return failure("lost the systemd user manager", r);
        if (r == 0 && job.result.empty()) {
            r = sd_bus_wait(bus.get(), leftUsec());
            if (r < 0)
                return failure("lost the systemd user manager", r);
        }
    }
    if (job.result != "done")
        return "the scope " + unit + " did not start: " + job.result;
    return {};
}

#endif

} // namespace AfterglowPty
