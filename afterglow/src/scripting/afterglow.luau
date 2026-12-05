-- SPDX-FileCopyrightText: 2026 Phosphor Works Team
-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- The afterglow prelude: installed before scripts load, then frozen.
-- Handlers return effects built here; afterglow checks and applies them.
-- See afterglow.d.luau for the full API.

local function paneId(pane)
    if type(pane) == "table" then
        return pane.id
    end
    return pane
end

-- A command run: its ID, or the run_command event that carries it.
local function runId(run)
    if type(run) == "table" then
        return run.run
    end
    return run
end

-- A missing value must fail the handler, not reach the shell or the clipboard as "nil".
local function required(value, helper, what)
    if value == nil then
        error(helper .. " needs " .. what, 3)
    end
    return tostring(value)
end

-- A command: nil or "" is the default shell, as the host reads a string.
local function list(value)
    if value == nil or value == "" then
        return {}
    end
    if type(value) == "string" then
        return { value }
    end
    return value
end

-- Await. Every handler runs as a coroutine. afterglow.await yields its effects
-- here; the handler returns them to afterglow tagged with a reserved request
-- ID, and their results resume the handler where it waited. Handlers that
-- never wait behave exactly as plain functions.
local AwaitPrefix = "afterglow.await:"
local MaxWaiting = 16 -- handlers waiting at once, per script
local MaxBatch = 16 -- effects in one await_all
-- Effects waited for at once, per script. Below the host's 128 pending results,
-- so waiting handlers alone cannot make it disable the script.
local MaxOutstanding = 48
local Yield = {} -- marks the runtime's own yields
local flows = {} -- waiting handlers by flow ID
local waiting = 0
local outstanding = 0
local nextFlow = 0
local current = nil -- the handler coroutine running now
-- The run of each run_command coroutine. Weak: a handler that fails leaves its
-- coroutine dead, and nothing else refers to it.
local commandRuns = setmetatable({}, { __mode = "k" })
-- The handler coroutines, which only the runtime resumes. A script can keep
-- one (coroutine.running), and its resume would return a result that the
-- script made up from afterglow.await. Weak, as commandRuns.
local handlers = setmetatable({}, { __mode = "k" })
local rawResume, rawClose = coroutine.resume, coroutine.close

local function newHandler(f)
    local co = coroutine.create(f)
    handlers[co] = true
    return co
end

-- The library that scripts get, frozen after this prelude: a handler's
-- coroutine is refused, any other one resumes and closes as usual.
coroutine.resume = function(co, ...)
    if handlers[co] then
        return false, "a handler resumes only with the results of afterglow.await"
    end
    return rawResume(co, ...)
end
coroutine.close = function(co)
    if handlers[co] then
        return false, "afterglow ends a handler itself"
    end
    return rawClose(co)
end

-- A run_command handler that returned: its effects, with the run that ended,
-- so afterglow ends the run once it has applied them.
local function finished(co, value)
    local run = commandRuns[co]
    if run == nil then
        return value
    end
    commandRuns[co] = nil
    return { __run_done = run, result = value }
end

local function checkEffect(effect, caller, level)
    if type(effect) ~= "table" or type(effect.kind) ~= "string" then
        error(caller, level)
    end
end

-- level: of the code that waits, as error() counts it from here.
local function inHandler(level)
    if current == nil or coroutine.running() ~= current then
        error("afterglow.await works only in a handler, not at load time or inside another coroutine", level)
    end
end

local function suspend(effects, many)
    inHandler(4)
    return coroutine.yield(Yield, effects, many)
end

local function resumeIn(co, ...)
    local previous = current
    current = co
    local results = table.pack(rawResume(co, ...))
    current = previous
    return results
end

-- Runs a handler coroutine until it finishes or waits. A finished handler
-- returns its effects; a waiting one returns the effects it waits for.
local function drive(co, ...)
    local r = resumeIn(co, ...)
    while true do
        if not r[1] then
            error(r[2], 0)
        end
        if coroutine.status(co) == "dead" then
            return finished(co, r[2])
        end
        if r[2] ~= Yield then
            error("a handler can pause only through afterglow.await", 0)
        end
        local effects, many = r[3], r[4]
        local count = #effects
        if waiting < MaxWaiting and outstanding + count <= MaxOutstanding then
            local id = tostring(nextFlow + 1)
            local out, kinds = {}, {}
            for i, effect in ipairs(effects) do
                local tagged = table.clone(effect)
                tagged.request_id = AwaitPrefix .. id .. ":" .. i
                out[i] = tagged
                kinds[i] = effect.kind
            end
            -- Registered only once the effects are built: a time limit inside
            -- the loop must not leave a flow that no result resumes.
            nextFlow += 1
            waiting += 1
            outstanding += count
            flows[id] = { co = co, many = many, count = count, remaining = count, results = {}, kinds = kinds }
            return out
        end
        -- A new table for each effect, so changing one result changes no other.
        local function busy(effect)
            return { ok = false, kind = effect.kind, request_id = "", data = {},
                error = { code = "busy", message = "Too many handlers are waiting" } }
        end
        if many then
            local all = {}
            for i, effect in ipairs(effects) do
                all[i] = busy(effect)
            end
            r = resumeIn(co, all)
        else
            local event = busy(effects[1])
            r = resumeIn(co, nil, event.error, event)
        end
    end
end

-- Afterglow calls this with each result whose request ID the runtime tagged.
local function resume(ev)
    local id, index = string.match(ev.request_id or "", "^afterglow%.await:(%d+):(%d+)$")
    local flow = id and flows[id]
    index = tonumber(index)
    -- An index that the flow does not have, or has a result for already, is
    -- not its result. Afterglow refuses a request ID with the prefix that
    -- the runtime did not give in the same call, only afterglow holds the
    -- module whose __resume calls this, and coroutine.resume refuses a
    -- handler's coroutine, so a script cannot forge a result.
    if not flow or index < 1 or index > flow.count or flow.results[index] ~= nil then
        return nil
    end
    flow.results[index] = ev
    flow.remaining -= 1
    outstanding -= 1
    if flow.remaining > 0 then
        return nil
    end
    flows[id] = nil
    waiting -= 1
    if flow.many then
        return drive(flow.co, flow.results)
    end
    return drive(flow.co, if ev.ok then ev.data else nil, ev.error, ev)
end

-- Afterglow calls this to learn whether a handler that registered flows after
-- @since, up to @upto, still waits: an on_graph_frame that waits drops the
-- next one.
local function flowWaits(since, upto)
    if type(since) ~= "number" or type(upto) ~= "number" then
        return false
    end
    for id in pairs(flows) do
        local n = tonumber(id)
        if n > since and n <= upto then
            return true
        end
    end
    return false
end

-- Afterglow calls this when a call that registered a flow failed, for example
-- because its effects were too large to convert: none of those effects reached
-- the host, so no result will ever resume the flows after @since. Returns
-- whether it dropped any.
local function abandon(since)
    if type(since) ~= "number" then
        return false
    end
    local dropped = false
    -- The live flows, at most MaxWaiting: the range of ids since @since can
    -- be much longer, and this runs under the same time limit.
    for id, flow in pairs(flows) do
        if tonumber(id) > since then
            flows[id] = nil -- clearing a field that pairs visits is allowed
            waiting -= 1
            outstanding -= flow.remaining
            dropped = true
        end
    end
    return dropped
end

-- Afterglow calls this when it ends a run whose handler may still wait (a
-- cancel, a time limit, a client that went away). No result of what the
-- handler waits for resumes it after this: it resumes once here, with a
-- "cancelled" error for each effect it waits for that has no result yet, so
-- that its cleanup runs. The cleanup can wait again, as any handler can. The
-- run has ended, so Scripts.commandTimeout no longer bounds it, and its waits
-- count toward the script's limits on waiting handlers. A run has one
-- handler, which waits for one flow at most. context has the terminal and
-- the pane that a result event has.
local function cancelRun(run, message, context)
    local terminal = type(context) == "table" and context.terminal or nil
    local pane = type(context) == "table" and context.pane or nil
    for id, flow in pairs(flows) do
        if commandRuns[flow.co] == run then
            flows[id] = nil
            waiting -= 1
            outstanding -= flow.remaining
            local function cancelled(i)
                return { ok = false, kind = flow.kinds[i], request_id = AwaitPrefix .. id .. ":" .. i, data = {},
                    error = { code = "cancelled", message = message }, terminal = terminal, pane = pane }
            end
            if flow.many then
                local all = {}
                for i = 1, flow.count do
                    all[i] = flow.results[i] or cancelled(i)
                end
                return drive(flow.co, all)
            end
            local event = cancelled(1)
            return drive(flow.co, nil, event.error, event)
        end
    end
    return nil
end

-- Afterglow starts each command run through this, as a handler of its own.
local function runCommand(module, run, name, ev)
    local handler = rawget(module, "run_command")
    if type(handler) ~= "function" then
        error("run_command is not a function", 0)
    end
    local co = newHandler(handler)
    commandRuns[co] = run
    return drive(co, name, ev)
end

-- Handlers that must return at once: a migration returns state, and
-- on_unload returns its last state writes and logs, after which nothing of
-- the instance waits.
local direct = { migrate = true, on_unload = true }

-- Afterglow loads every script through this, once: the module's functions run
-- as handler coroutines, and its other fields read through unchanged. The
-- runtime's hooks (__resume, __cancel_run...) are fields of the module that it
-- returns, which only afterglow holds. A table that a script wrapped itself
-- would run flows that afterglow does not know of: effects that the script
-- drops never come back to free their waiting slots, and its hooks would
-- resume a handler with a result that the script made up. The script's own
-- code runs before afterglow wraps it, so a script that calls this does not load.
local wrapped = false
local function wrap(module)
    if wrapped then
        error("afterglow.__wrap belongs to afterglow, which loads each script through it once", 2)
    end
    wrapped = true
    if type(module) ~= "table" then
        return module -- the engine refuses such a module; nothing to wrap
    end
    local cache = {}
    return setmetatable({}, {
        __index = function(_, key)
            if key == "__resume" then
                return resume
            elseif key == "__waiting" then
                return waiting
            elseif key == "__abandon" then
                return abandon
            elseif key == "__flows" then
                return nextFlow
            elseif key == "__flow_waits" then
                return flowWaits
            elseif key == "__command" then
                return function(run, name, ev) return runCommand(module, run, name, ev) end
            elseif key == "__cancel_run" then
                return cancelRun
            end
            -- rawget: the host's lookups must never run the script's own
            -- __index, which has no time limit outside a handler call.
            local value = rawget(module, key)
            if type(value) ~= "function" or direct[key] then
                return value
            end
            local entry = cache[key]
            if entry == nil or entry.handler ~= value then
                entry = { handler = value, call = function(...) return drive(newHandler(value), ...) end }
                cache[key] = entry
            end
            return entry.call
        end,
    })
end

afterglow = {
    __wrap = wrap,
    -- Waits for one effect. Returns its data, or nil and the error, then the result event.
    await = function(effect)
        checkEffect(effect, "afterglow.await expects an effect, such as afterglow.select(...)", 3)
        return suspend({ effect }, false)
    end,
    -- Waits for several effects, applied in order. Returns their result events in that order.
    await_all = function(effects)
        local usage = "afterglow.await_all expects a list of at most " .. MaxBatch .. " effects"
        if type(effects) ~= "table" or #effects > MaxBatch then
            error(usage, 2)
        end
        local count = 0
        for _, effect in ipairs(effects) do
            checkEffect(effect, usage, 3)
            count += 1
        end
        -- Every key, not only #effects: when the array part is full, # stops
        -- at its end and misses an entry after a hole, which ipairs never reaches.
        local keys = 0
        for _ in pairs(effects) do
            keys += 1
        end
        if keys ~= count then
            error(usage .. ", with no holes or other keys", 2)
        end
        if count == 0 then
            inHandler(3) -- the same rule as for a wait, also with nothing to wait for
            return {}
        end
        return suspend(effects, true)
    end,
    -- Waits ms milliseconds, at most 600000.
    sleep = function(ms)
        if type(ms) ~= "number" then
            error("afterglow.sleep expects a number of milliseconds", 2)
        end
        return suspend({ { kind = "sleep", delay_ms = ms } }, false)
    end,
    open_directory = function(cwd, layout) return {kind="open_directory", cwd=cwd, layout=layout or ""} end,
    state_read = function() return {kind="state_read"} end,
    state_write = function(value, revision) return {kind="state_write", value=value, revision=revision} end,
    save_project = function(pane, name, overwrite)
        return {kind="save_project", pane=paneId(pane), name=name, overwrite=overwrite or false}
    end,
    open_project = function(name, newInstance)
        return {kind="open_project", name=name, new_instance=newInstance or false}
    end,
    list_projects = function() return {kind="list_projects"} end,
    move_pane = function(pane, target, placement)
        return {kind="move_pane", pane=paneId(pane), target=target and paneId(target) or 0, placement=placement or "right"}
    end,
    detach_tab = function(pane) return {kind="detach_tab", pane=paneId(pane)} end,
    timer = function(name, delay_ms, repeat_ms)
        if type(delay_ms) ~= "number" then
            error("afterglow.timer expects a delay in milliseconds", 2)
        end
        return {kind="timer", name=name, delay_ms=delay_ms, repeat_ms=repeat_ms or 0}
    end,
    cancel = function(name) return {kind="cancel", name=name} end,
    exec = function(name, command, options)
        local o = options or {}
        return {kind="exec", name=name, request_id=name, command=list(command), cwd=o.cwd or "",
            timeout_ms=o.timeout_ms or 30000, max_bytes=o.max_bytes or 65536, env=o.env}
    end,
    read_file = function(name, path, options)
        local o = options or {}
        return {kind="read_file", name=name, request_id=name, path=path,
            timeout_ms=o.timeout_ms or 30000, max_bytes=o.max_bytes or 65536}
    end,
    read_bytes = function(name, path, options)
        local o = options or {}
        return {kind="read_bytes", name=name, request_id=name, path=path, offset=o.offset, length=o.length,
            inflate=o.inflate, records=o.records, max_output=o.max_output, timeout_ms=o.timeout_ms or 30000}
    end,
    watch_file = function(name, path) return {kind="watch_file", name=name, path=path} end,
    -- Commands that the script adds at runtime, beside those of its manifest:
    -- a table of command names to their fields, as in the manifest.
    set_commands = function(commands) return {kind="set_commands", commands=commands} end,
    -- The output of a command run (ev.run, or the event itself): stdout and stderr of
    -- `aglow run`. Can be awaited.
    output = function(run, text)
        return { kind = "output", run = runId(run), text = required(text, "afterglow.output", "text") }
    end,
    output_error = function(run, text)
        return { kind = "output_error", run = runId(run), text = required(text, "afterglow.output_error", "text") }
    end,
    -- The run's exit status, 0 to 255. A run that sets none exits with 0. The
    -- run ends when its handler does.
    exit = function(run, code) return { kind = "exit", run = runId(run), code = code } end,
    select = function(pane, title, items) return {kind="select", pane=paneId(pane), title=title, items=items} end,
    prompt = function(pane, title, text) return {kind="prompt", pane=paneId(pane), title=title, text=text or ""} end,
    -- A menu as the context menu, at the pointer or at the pane's cursor. Await it: the
    -- result is the {id, title} of the chosen item. The host checks the items whole.
    menu = function(pane, items, options)
        if options ~= nil and type(options) ~= "table" then
            error("afterglow.menu expects a table of options", 2)
        end
        return { kind = "menu", pane = paneId(pane), items = items, at = options and options.at }
    end,
    -- Runs command over the pane, with the input focus, until it exits: in the pane's place,
    -- or as a popup over a part of it. Await it: the result is {exit_code, stdout, truncated}.
    -- options: stdin (text for its stdin), capture ("stdout", the default, "file" or "none"),
    -- cwd, env, title. width and height (whole cells, or "80%") make it a popup, at position
    -- ("center" and the other anchors), with a border unless border = false; border = true
    -- alone makes one that fills the pane. They pass through whole, so a misspelled option is
    -- refused rather than dropped.
    overlay = function(pane, command, options)
        return { kind = "overlay", pane = paneId(pane), command = list(command), options = options }
    end,
    status = function(pane, text, tab_title) return {kind="status", pane=paneId(pane), text=text or "", tab_title=tab_title or ""} end,
    override = function(pane, values) return {kind="override", pane=paneId(pane), values=values} end,
    -- Lines of styled text at an edge of the pane's window, or of the pane with scope = "pane".
    -- The panes, or the pane's text, get what is left.
    -- The spec goes through whole, so that afterglow refuses a misspelled field.
    dock = function(pane, spec)
        local out = if type(spec) == "table" then table.clone(spec) else {}
        out.kind = "dock"
        out.pane = paneId(pane)
        return out
    end,
    undock = function(pane, id, scope) return {kind="undock", pane=paneId(pane), id=id, scope=scope or "window"} end,
    semantic_regions = function(pane) return {kind="semantic_regions", pane=paneId(pane)} end,
    read_region = function(pane, region, max_bytes)
        return {kind="read_region", pane=paneId(pane), region=region, max_bytes=max_bytes or 65536}
    end,
    read_text = function(pane, scope, max_bytes)
        return {kind="read_text", pane=paneId(pane), scope=scope or "last-output", max_bytes=max_bytes or 65536}
    end,
    -- Scope is relative to the anchor, or the globally active objects when
    -- omitted. This only reads the detached snapshot provided with the event.
    panes = function(state, scope, anchor)
        if scope ~= nil and scope ~= "all" and scope ~= "pane" and scope ~= "tab" and scope ~= "window" then
            error("afterglow.panes scope must be all, pane, tab or window", 2)
        end
        local out = {}
        local id = anchor == nil and state.active_pane or paneId(anchor)
        local tab, window = state.active_tab, state.active_window
        if anchor ~= nil then
            local found = false
            for _, pane in ipairs(state.panes) do
                if pane.id == id then tab, window, found = pane.tab_id, pane.window, true; break end
            end
            if not found then
                return out -- a stale anchor must not fall back to the active objects
            end
        end
        for _, pane in ipairs(state.panes) do
            if scope == nil or scope == "all" or (scope == "pane" and pane.id == id)
                or (scope == "tab" and pane.tab_id == tab) or (scope == "window" and pane.window == window) then
                table.insert(out, pane)
            end
        end
        return out
    end,
    request = function(id, effect)
        checkEffect(effect, "afterglow.request expects an effect, such as afterglow.select(...)", 3)
        local out = table.clone(effect)
        out.request_id = id
        return out
    end,
    send_text = function(pane, text)
        return { kind = "send_text", pane = paneId(pane), text = required(text, "afterglow.send_text", "text") }
    end,
    notify = function(title, body, pane)
        return { kind = "notify", title = required(title, "afterglow.notify", "a title"), body = body and tostring(body) or "", pane = paneId(pane) }
    end,
    split = function(pane, direction, command, options)
        return { kind = "split", pane = paneId(pane), direction = direction or "right", command = list(command), options = options or {} }
    end,
    new_tab = function(pane, cwd, command, options)
        return { kind = "new_tab", pane = paneId(pane), cwd = cwd or "", command = list(command), options = options or {} }
    end,
    new_window = function(cwd, command, options)
        return { kind = "new_window", cwd = cwd or "", command = list(command), options = options or {} }
    end,
    focus = function(pane)
        return { kind = "focus", pane = paneId(pane) }
    end,
    close = function(pane)
        return { kind = "close", pane = paneId(pane) }
    end,
    set_title = function(pane, title)
        return { kind = "set_title", pane = paneId(pane), title = tostring(title or "") }
    end,
    set_window_title = function(pane, title)
        return { kind = "set_window_title", pane = paneId(pane), title = tostring(title or "") }
    end,
    copy = function(text)
        return { kind = "copy", text = required(text, "afterglow.copy", "text") }
    end,
    open_url = function(url)
        return { kind = "open_url", url = required(url, "afterglow.open_url", "a URL") }
    end,
    action = function(pane, name)
        return { kind = "action", pane = paneId(pane), name = required(name, "afterglow.action", "an action name") }
    end,
    scene_state = function(pane) return {kind="scene_state", pane=paneId(pane)} end,
    shader_presets = function(pane, instance) return {kind="shader_presets", pane=paneId(pane), instance=instance} end,
    shader_preset = function(pane, instance, preset, scope, transition)
        return {kind="shader_preset", pane=paneId(pane), instance=instance, preset=preset, scope=scope or "pane", transition=transition}
    end,
    save_shader_preset = function(pane, instance, name) return {kind="save_shader_preset", pane=paneId(pane), instance=instance, name=name} end,
    shaders = function(pane)
        return { kind = "shaders", pane = paneId(pane) }
    end,
    shader_parameters = function(pane, instance, values, scope, transition)
        return { kind = "shader_parameters", pane = paneId(pane), instance = instance, values = values, scope = scope or "pane", transition = transition }
    end,
    push_shader = function(pane, pack, values, chain)
        return { kind = "push_shader", pane = paneId(pane), pack = pack, values = values or {}, chain = chain or "text" }
    end,
    release_shader = function(pane, instance)
        return { kind = "release_shader", pane = paneId(pane), instance = instance }
    end,
    -- A render graph of the script on one pane. The spec is checked by the
    -- host, so a wrong field gives an invalid_effect result, not an error here.
    graph = function(pane, spec, options)
        if options ~= nil and type(options) ~= "table" then
            error("afterglow.graph expects a table of options", 2)
        end
        return { kind = "graph", pane = paneId(pane), spec = spec, lifetime = options and options.lifetime }
    end,
    graph_update = function(graph, spec)
        return { kind = "graph_update", graph = graph, spec = spec }
    end,
    -- Uniform values and buffer writes for the next frame that the graph runs. It gives no result.
    graph_frame = function(graph, frame)
        if type(frame) ~= "table" then
            error("afterglow.graph_frame expects a table with uniforms and writes", 2)
        end
        return { kind = "graph_frame", graph = graph, uniforms = frame.uniforms, writes = frame.writes }
    end,
    graph_release = function(graph)
        return { kind = "graph_release", graph = graph }
    end,
    graph_caps = function(pane)
        return { kind = "graph_caps", pane = paneId(pane) }
    end,
    -- The inputs of a graph pass, for its inputs table.
    graph_input = table.freeze({
        terminal = function() return table.freeze({ kind = "terminal" }) end,
        target = function(name) return table.freeze({ kind = "target", name = name }) end,
        previous = function(name) return table.freeze({ kind = "target", name = name, previous = true }) end,
    }),
    signal = function(pane, channel, value)
        return { kind = "signal", pane = paneId(pane), channel = channel, value = value or 1 }
    end,
    signals = function(pane, values, scope)
        return { kind = "signals", pane = paneId(pane), values = values, scope = scope or "tab" }
    end,
    log = function(message)
        return { kind = "log", message = tostring(message) }
    end,
    -- Sends the window's keys to on_key until end_key_mode. label shows in the window.
    key_mode = function(pane, label) return { kind = "key_mode", pane = paneId(pane), label = label or "" } end,
    end_key_mode = function() return { kind = "end_key_mode" } end,
    -- The tab menu of the pane's tab, where the dock click before it was.
    tab_menu = function(pane) return { kind = "tab_menu", pane = paneId(pane) } end,
    -- Moves the pane's tab to index (Tab.index, from 0) in its window.
    move_tab = function(pane, index) return { kind = "move_tab", pane = paneId(pane), index = index } end,
    -- operation: "open", "close" (back to where it was) or "choose" (the highlighted pane).
    overview = function(pane, operation) return { kind = "overview", pane = paneId(pane), operation = operation or "open" } end,
    -- Moves the highlight to target, by step cards, or toward a direction: "left", "right", "up" or
    -- "down". The host refuses a direction with a target.
    overview_move = function(pane, step_or_dir, target)
        if type(step_or_dir) == "string" then
            return { kind = "overview_move", pane = paneId(pane), direction = step_or_dir, target = target and paneId(target) }
        end
        return { kind = "overview_move", pane = paneId(pane), step = step_or_dir or 0, target = target and paneId(target) or 0 }
    end,
    -- effect: "portal", "flash", "shake", or a number a pack defines (4-255).
    pulse = function(pane, effect, options)
        local o = options or {}
        -- nil would reach afterglow as "nil", which a package can name a pulse.
        return { kind = "pulse", pane = paneId(pane), effect = required(effect, "afterglow.pulse", "an effect"),
            duration_ms = o.duration_ms or 600, color = o.color or 4 }
    end,
    -- The sessions of the mux daemon of this computer. mux_new passes its options on as they are, so
    -- that the host refuses one of the wrong type. A nil option takes its default.
    mux_sessions = function() return { kind = "mux_sessions" } end,
    mux_new = function(options)
        -- A string would read as no options, and start an unnamed session.
        if options ~= nil and type(options) ~= "table" then
            error("afterglow.mux_new expects a table of options", 2)
        end
        local o = options or {}
        return {
            kind = "mux_new",
            name = o.name,
            cwd = o.cwd,
            command = list(o.command),
            agent = o.agent,
            detach = o.detach,
        }
    end,
    mux_attach = function(name) return { kind = "mux_attach", name = name } end,
    mux_detach = function(name) return { kind = "mux_detach", name = name } end,
    mux_rename = function(name, new_name) return { kind = "mux_rename", name = name, new_name = new_name } end,
    mux_kill = function(name) return { kind = "mux_kill", name = name } end,
}
