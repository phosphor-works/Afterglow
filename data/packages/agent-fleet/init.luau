-- SPDX-FileCopyrightText: 2026 Phosphor Works Team
-- SPDX-License-Identifier: GPL-3.0-or-later

-- Agent Fleet shows the agents that run in panes and in mux sessions: a
-- sidebar, a top bar, a footer and a header on each pane. Key modes triage
-- the agents and drive the pane overview, dialogs start agents in Git
-- worktrees, and signals give each pane's state to the rim shader pack.
local st = require("state")
local sidebar = require("sidebar")
local topbar = require("topbar")
local footer = require("footer")
local paneHeader = require("pane_header")
local triageMod = require("triage")
local overviewMod = require("overview_mode")
local spawnMod = require("spawn")
local fleetMenu = require("fleet_menu")

local script = {
    metadata = {
        id = "agent-fleet",
        name = "Agent Fleet",
    },
}

-- The options and their defaults, as package.json gives them. A value of
-- the wrong type, or that is not finite, takes the default. A number goes
-- into its range.
local Defaults: { [string]: any } = {
    sidebar = true,
    sidebar_width = 30,
    topbar = true,
    footer = true,
    pane_headers = true,
    git = true,
    git_refresh_seconds = 15,
    ports = true,
    port_poll_seconds = 10,
    subagent_scan = true,
    subagent_scan_seconds = 3,
    pulses = true,
    leader_label = "",
    overview_hints = true,
    approve_text = "1\n",
    deny_text = "3\n",
    signal_channel = 6,
    agent_sessions = false,
}
local Ranges: { [string]: { number } } = {
    sidebar_width = { 18, 80 },
    git_refresh_seconds = { 5, 300 },
    port_poll_seconds = { 5, 120 },
    subagent_scan_seconds = { 2, 30 },
    signal_channel = { 0, 7 },
}
local MaxTextOption: { [string]: number } = { leader_label = 16, approve_text = 64, deny_text = 64 }

local function normalizeConfig(raw: any): { [string]: any }
    local source = type(raw) == "table" and raw or {}
    local out: { [string]: any } = {}
    for key, default in pairs(Defaults) do
        local v = source[key]
        if type(default) == "boolean" then
            out[key] = if type(v) == "boolean" then v else default
        elseif type(default) == "number" then
            local range = Ranges[key]
            if type(v) == "number" and v == v and v > -math.huge and v < math.huge then
                out[key] = math.clamp(math.floor(v), range[1], range[2])
            else
                out[key] = default
            end
        else
            local ok = type(v) == "string" and #v <= MaxTextOption[key]
            -- The label shows in a dock: no control characters.
            if ok and key == "leader_label" and string.find(v, "%c") then
                ok = false
            end
            out[key] = if ok then v else default
        end
    end
    return out
end

local config: { [string]: any } = normalizeConfig(nil)
local keybinds: { leader: string, commands: { [string]: { string } } } = { leader = "", commands = {} }
local persisted: { [string]: any } = {}
local stateRevision: number = 0
-- The tick at which a save or its read started, while its result waits. A
-- result that the host dropped never comes: after SaveLostTicks the save
-- counts as gone.
local saveInFlightTick: number? = nil
local SaveLostTicks = 5
local savePending = false
-- The reads and writes again after the failures of one save, at most
-- MaxSaveRetries: a failure other than a conflict fails again.
local saveRetries = 0
local MaxSaveRetries = 2
local tick: number = 0

local sidebarEnabled: boolean = true
local topbarEnabled: boolean = true
local footerEnabled: boolean = true
local headersEnabled: boolean = true

local panesMeta: { [number]: st.PaneMeta } = {}
local muxSessions: { st.MuxSession } = {}
local triage = triageMod.new()
local overviewState = overviewMod.new()
local menuState = fleetMenu.new()

-- The state of the docks of each window and pane. Not saved: window IDs
-- start again from 1 when Afterglow starts again.
local windowSidebar: { [number]: boolean } = {}
local windowTopbar: { [number]: boolean } = {}
local windowFooter: { [number]: boolean } = {}
local windowHeaders: { [number]: boolean } = {}
local sidebarWidths: { [number]: number } = {}
local topbarWidths: { [number]: number } = {}
local footerWidths: { [number]: number } = {}
local sidebarScroll: { [number]: number } = {}
local hovered: { [string]: string? } = {}

-- What each dock showed last, so that a dock goes again only when it changed,
-- and the signal value that each pane has. A pane that this instance has not
-- set yet has no value here: it gets one.
local lastDockKey: { [string]: string } = {}
local lastSignal: { [number]: number } = {}
local lastSignalChannel: number = config.signal_channel

------------------------------------------------------------------------------
-- The budgets of the host (ScriptHost): at most 64 effects in a handler's
-- list, 20 effects and 60 docks in each second. A longer list applies
-- nothing, and an effect past a budget is dropped. The fleet spends at most
-- EffectBudget and DockBudget in two ticks in a row, so that any second
-- stays within the host's budgets. Background work leaves ReserveEffects for
-- the keys and clicks of the user.
local MaxEffectsPerCall = 64
local EffectBudget = 18
local DockBudget = 56
local ReserveEffects = 6
-- The kinds outside the host's budget (budgetFree in ScriptHost).
local BudgetFree: { [string]: boolean } = {
    sleep = true,
    end_key_mode = true,
    cancel = true,
    undock = true,
    output = true,
    output_error = true,
    exit = true,
    release_shader = true,
}
local spentEffects = { 0, 0 } -- this tick, the tick before
local spentDocks = { 0, 0 }

local function hasRoom(kind: string, reserve: number?): boolean
    if BudgetFree[kind] then
        return true
    end
    if kind == "dock" then
        return spentDocks[1] + spentDocks[2] < DockBudget
    end
    return spentEffects[1] + spentEffects[2] + (reserve or 0) < EffectBudget
end

local function spend(effect: any)
    if BudgetFree[effect.kind] then
        return
    end
    if effect.kind == "dock" then
        spentDocks[1] += 1
    else
        spentEffects[1] += 1
    end
end

-- Appends an effect that the user asked for. Returns false when the list is full.
local function add(out: { any }, effect: any?): boolean
    if effect == nil then
        return true
    end
    if #out >= MaxEffectsPerCall then
        return false
    end
    table.insert(out, effect)
    spend(effect)
    return true
end

-- Appends background work, only within the budget and with the reserve left.
local function addBackground(out: { any }, effect: any, reserve: number?): boolean
    if #out >= MaxEffectsPerCall - 8 or not hasRoom(effect.kind, reserve or ReserveEffects) then
        return false
    end
    table.insert(out, effect)
    spend(effect)
    return true
end

-- Waits for an effect. Returns its data, its error and the terminal of its
-- result: the snapshot of the event is old after a wait.
local function awaitFresh(effect: any, terminal: any): (any?, any?, any)
    spend(effect)
    local data, err, res = afterglow.await(effect)
    return data, err, (res and res.terminal) or terminal
end

local function fail(ev: any, message: string, code: number?): { any }
    return { afterglow.output_error(ev, message .. "\n"), afterglow.exit(ev, code or 1) }
end

------------------------------------------------------------------------------
-- Docks

local function sidebarOn(winId: number): boolean
    if windowSidebar[winId] ~= nil then
        return windowSidebar[winId]
    end
    return sidebarEnabled
end

local function topbarOn(winId: number): boolean
    if windowTopbar[winId] ~= nil then
        return windowTopbar[winId]
    end
    return topbarEnabled
end

local function footerOn(winId: number): boolean
    if windowFooter[winId] ~= nil then
        return windowFooter[winId]
    end
    return footerEnabled
end

local function headersOn(winId: number): boolean
    if windowHeaders[winId] ~= nil then
        return windowHeaders[winId]
    end
    return headersEnabled
end

-- The draw timer fires DrawMs after the first change, then each DrawRepeatMs
-- while changes wait: a timer costs an effect of the budget, so a stream of
-- events must not start one for each flush. Its calls cost no budget.
local DrawMs = 150
local DrawRepeatMs = 250
-- Something changed that a flush has not sent yet.
local dirty: boolean = false
-- The tick at which the draw timer started or fired last, while it runs.
local drawArmedTick: number? = nil

-- Async caches: cwd -> { label, stat, tick }
local gitCache: { [string]: { label: string, stat: string, tick: number } } = {}
-- The background jobs that wait for a result, with the tick of their start.
local jobs: { [string]: number } = {}
-- The tick before which a job that failed does not start again, and its failures in a row.
local backoffUntil: { [string]: number } = {}
local failures: { [string]: number } = {}
local gitJobCwd: string? = nil
local lastPortPoll: number = -999
local subscanQueue: { number } = {}
local lastSubscan: number = -999

-- A job whose result never came (its list was lost to an error of the
-- handler that started it) counts as ended after this many ticks.
local JobTimeoutTicks = 30

local function jobRunning(name: string): boolean
    local started = jobs[name]
    if started == nil then
        return false
    end
    if tick - started > JobTimeoutTicks then
        jobs[name] = nil
        return false
    end
    return true
end

local function jobEnded(name: string, ok: boolean, baseSeconds: number)
    jobs[name] = nil
    if ok then
        failures[name] = nil
        backoffUntil[name] = nil
    else
        -- A job that fails (a program that is missing, a refusal of the host)
        -- waits longer after each failure, up to 10 minutes.
        local n = (failures[name] or 0) + 1
        failures[name] = n
        backoffUntil[name] = tick + math.min(600, baseSeconds * 2 ^ math.min(n, 8))
    end
end

local function backedOff(name: string): boolean
    return backoffUntil[name] ~= nil and tick < backoffUntil[name]
end

-- A stable text of everything that a dock effect gives the host.
local function dockKey(spec: any?): string
    if not spec then
        return ""
    end
    local parts = {
        tostring(spec.id),
        tostring(spec.edge),
        tostring(spec.size or 1),
        tostring(spec.scope),
        tostring(spec.tab_bar),
        tostring(spec.hide_in_overview),
        tostring(spec.fill),
    }
    for _, line in ipairs(spec.lines or {}) do
        local lp = {}
        for _, run in ipairs(line) do
            table.insert(
                lp,
                table.concat({
                    run.text or "~",
                    tostring(run.fg),
                    tostring(run.bg),
                    tostring(run.bold),
                    tostring(run.italic),
                    tostring(run.underline),
                    tostring(run.spacer),
                    tostring(run.item),
                }, "\1")
            )
        end
        table.insert(parts, table.concat(lp, "\2"))
    end
    return table.concat(parts, "\3")
end

local function windowPane(terminal: any, window: any)
    local anyPane = nil
    for _, pane in ipairs(terminal.panes) do
        if pane.id == window.active_pane then
            return pane
        end
        if pane.window == window.id then
            anyPane = anyPane or pane
        end
    end
    return anyPane
end

local function activeModeFor(window: any): string?
    if menuState.active and menuState.window_id == window.id then
        return "menu"
    end
    if triage.active and triage.window_id == window.id then
        return "triage"
    end
    return nil
end

-- Sends the signal of each pane whose state changed, within the budget.
-- Returns whether some wait for a later flush.
local function flushSignals(out: { any }, terminal: any, limit: number): boolean
    if lastSignalChannel ~= config.signal_channel then
        -- The old channel goes back to 0 first: a pack that reads it must not
        -- keep a state that the fleet no longer sends there.
        for id, value in pairs(lastSignal) do
            if value ~= 0 then
                if #out >= limit or not hasRoom("signal", 2) then
                    return true
                end
                add(out, afterglow.signal(id, lastSignalChannel, 0))
                lastSignal[id] = 0
            end
        end
        lastSignalChannel = config.signal_channel
        lastSignal = {}
    end
    local left = false
    for _, pane in ipairs(terminal.panes) do
        local want = st.SIGNAL[st.paneState(pane, panesMeta[pane.id])] or 0
        if lastSignal[pane.id] ~= want then
            if #out < limit and hasRoom("signal", 2) then
                add(out, afterglow.signal(pane, config.signal_channel, want))
                lastSignal[pane.id] = want
            else
                left = true
            end
        end
    end
    return left
end

-- Sends what changed: signals, then docks, within the budgets and at most
-- @p limit effects in @p out. What does not fit stays dirty for the next flush.
-- @p terminal must be the snapshot of the current event, or of a result
-- after a wait: the panes that it does not list lose their state.
-- Returns how many effects it added.
local function flush(out: { any }, terminal: any, limit: number?): number
    local cap = math.min(limit or MaxEffectsPerCall, MaxEffectsPerCall)
    local before = #out
    st.prune(panesMeta, terminal)
    overviewMod.sync(overviewState, terminal)
    local left = flushSignals(out, terminal, cap)

    local liveWin: { [number]: boolean } = {}
    local livePane: { [number]: boolean } = {}
    -- Each dock whose text changed, in the order that it goes: the windows
    -- first, the focused one first, then the headers of the panes.
    local pending: { { slot: string, key: string, effect: any } } = {}
    local function want(slot: string, spec: any?, anchor: any, id: string, scope: string?)
        if spec then
            local k = dockKey(spec)
            if k ~= lastDockKey[slot] then
                table.insert(pending, { slot = slot, key = k, effect = afterglow.dock(anchor, spec) })
            end
        elseif lastDockKey[slot] and lastDockKey[slot] ~= "" then
            table.insert(pending, { slot = slot, key = "", effect = afterglow.undock(anchor, id, scope) })
        end
    end

    local windows = table.clone(terminal.windows or {})
    table.sort(windows, function(a, b)
        if a.id == terminal.active_window or b.id == terminal.active_window then
            return a.id == terminal.active_window and b.id ~= terminal.active_window
        end
        return a.id < b.id
    end)
    for _, window in ipairs(windows) do
        liveWin[window.id] = true
        local anchor = windowPane(terminal, window)
        if anchor then
            local mode = activeModeFor(window)
            local w = tostring(window.id)
            local sbHoverKey = "window:" .. w .. ":fleet_sidebar"
            local tbHoverKey = "window:" .. w .. ":fleet_topbar"
            local ftHoverKey = "window:" .. w .. ":fleet_footer"

            local tbSpec = topbarOn(window.id)
                and topbar.build(terminal, window, panesMeta, muxSessions, hovered[tbHoverKey], mode, topbarWidths[window.id])
            want("w:" .. w .. ":fleet_topbar", tbSpec or nil, anchor, "fleet_topbar")

            local ftSpec = footerOn(window.id)
                and footer.build(
                    terminal,
                    window,
                    panesMeta,
                    muxSessions,
                    hovered[sbHoverKey],
                    hovered[ftHoverKey],
                    mode,
                    footerWidths[window.id],
                    keybinds,
                    config
                )
            want("w:" .. w .. ":fleet_footer", ftSpec or nil, anchor, "fleet_footer")

            local sbSpec = nil
            if sidebarOn(window.id) then
                local offset
                sbSpec, offset = sidebar.build(
                    terminal,
                    window,
                    panesMeta,
                    muxSessions,
                    gitCache,
                    config.sidebar_width,
                    sidebarWidths[window.id],
                    hovered[sbHoverKey],
                    sidebarScroll[window.id] or 0,
                    tick
                )
                sidebarScroll[window.id] = offset
            end
            want("w:" .. w .. ":fleet_sidebar", sbSpec, anchor, "fleet_sidebar")
        end
    end

    local panes = table.clone(terminal.panes)
    table.sort(panes, function(a, b)
        if a.focused ~= b.focused then
            return a.focused
        end
        return a.id < b.id
    end)
    for _, pane in ipairs(panes) do
        livePane[pane.id] = true
        local spec = nil
        if headersOn(pane.window) then
            local g = gitCache[pane.cwd]
            local hKey = "pane:" .. tostring(pane.id) .. ":fleet_pane"
            spec = paneHeader.build(terminal, pane, panesMeta[pane.id], g and g.label, hovered[hKey], tick)
        end
        want("p:" .. tostring(pane.id) .. ":fleet_pane", spec, pane, "fleet_pane", "pane")
    end

    for _, entry in ipairs(pending) do
        local kind = entry.effect.kind
        if #out < cap and hasRoom(kind) then
            add(out, entry.effect)
            lastDockKey[entry.slot] = entry.key
        else
            left = true
        end
    end
    dirty = left

    -- What closed windows and panes leave behind
    for slot in pairs(lastDockKey) do
        local kind, idStr = string.match(slot, "^([wp]):(%d+):")
        local id = tonumber(idStr)
        if (kind == "w" and id and not liveWin[id]) or (kind == "p" and id and not livePane[id]) then
            lastDockKey[slot] = nil
        end
    end
    for key in pairs(hovered) do
        local kind, idStr = string.match(key, "^(%a+):(%d+):")
        local id = tonumber(idStr)
        if (kind == "window" and id and not liveWin[id]) or (kind == "pane" and id and not livePane[id]) then
            hovered[key] = nil
        end
    end
    for id in pairs(lastSignal) do
        if not livePane[id] then
            lastSignal[id] = nil
        end
    end
    for _, map in ipairs({ sidebarWidths, topbarWidths, footerWidths, sidebarScroll, windowSidebar, windowTopbar, windowFooter, windowHeaders }) do
        for wid in pairs(map) do
            if not liveWin[wid] then
                map[wid] = nil
            end
        end
    end
    return #out - before
end

-- Starts the draw timer, which flushes with the snapshot of its own event.
local function armDraw(out: { any })
    -- A timer that the host refused never fires: after two ticks it counts as gone.
    if drawArmedTick ~= nil and tick - drawArmedTick < 2 then
        return
    end
    if #out < MaxEffectsPerCall and hasRoom("timer") then
        add(out, afterglow.timer("draw", DrawMs, DrawRepeatMs))
        drawArmedTick = tick
    end
end

-- Stops the draw timer. A cancel costs no budget.
local function stopDraw(out: { any })
    drawArmedTick = nil
    add(out, afterglow.cancel("draw"))
end

-- Marks the docks as changed. Signals go at once. The docks go now with
-- @p immediate (an answer to the pointer or a key), else with the draw timer,
-- which gathers the changes of many events into one flush.
-- @p terminal: the snapshot of the event, or nil after a wait.
local function redraw(out: { any }, terminal: any?, immediate: boolean?): { any }
    dirty = true
    if terminal and immediate then
        flush(out, terminal)
    elseif terminal then
        flushSignals(out, terminal, MaxEffectsPerCall)
    end
    if dirty then
        armDraw(out)
    end
    return out
end

-- The pulse of a state that a pane just took, when the budget has room.
local function pulseFor(out: { any }, pane: any, stateName: st.AgentState)
    if not config.pulses then
        return
    end
    local effect = nil
    if stateName == "blocked" then
        effect = afterglow.pulse(pane, "flash", { color = 3, duration_ms = 900 })
    elseif stateName == "error" then
        effect = afterglow.pulse(pane, "shake", { color = 1, duration_ms = 600 })
    elseif stateName == "done" then
        effect = afterglow.pulse(pane, "portal", { color = 2, duration_ms = 800 })
    end
    if effect then
        addBackground(out, effect, 2)
    end
end

------------------------------------------------------------------------------
-- Background jobs

local function parseShortStat(stdout: string?): string
    if not stdout or stdout == "" then
        return ""
    end
    local ins = string.match(stdout, "(%d+) insertion")
    local del = string.match(stdout, "(%d+) deletion")
    if ins and del then
        return "+" .. ins .. " -" .. del
    elseif ins then
        return "+" .. ins
    elseif del then
        return "-" .. del
    end
    return ""
end

local function gitCommand(cwd: string, args: { string }): { string }
    local command = { "git", "-c", "core.fsmonitor=false", "--no-optional-locks", "-C", cwd }
    for _, a in ipairs(args) do
        table.insert(command, a)
    end
    return command
end

local function maybeStartGit(out: { any }, terminal: any)
    if not config.git or jobRunning("git") or backedOff("git") then
        return
    end
    for _, pane in ipairs(terminal.panes) do
        if not triageMod.localDirectoryProblem(pane) and pane.cwd ~= "/" then
            local cached = gitCache[pane.cwd]
            -- A directory outside a repository is asked again less often.
            local ttl = (cached and cached.label == "") and math.max(config.git_refresh_seconds * 4, 60) or config.git_refresh_seconds
            if not cached or (tick - cached.tick) >= ttl then
                local effect = afterglow.exec(
                    "git-branch",
                    gitCommand(pane.cwd, { "rev-parse", "--abbrev-ref", "HEAD" }),
                    { timeout_ms = 1500, max_bytes = 4096 }
                )
                if addBackground(out, effect) then
                    jobs.git = tick
                    gitJobCwd = pane.cwd
                end
                return
            end
        end
    end
end

local function maybePollPorts(out: { any })
    if not config.ports or jobRunning("ports") or backedOff("ports") or (tick - lastPortPoll) < config.port_poll_seconds then
        return
    end
    if addBackground(out, afterglow.exec("ports-ss", { "ss", "-tlnHp" }, { timeout_ms = 1500, max_bytes = 16384 })) then
        jobs.ports = tick
        lastPortPoll = tick
    end
end

-- The listening TCP ports of `ss -tlnHp`, matched to panes by their command or title.
local function applyDetectedPorts(terminal: any, stdout: string?)
    for _, meta in pairs(panesMeta) do
        meta.detected_port = ""
    end
    if not stdout or stdout == "" then
        return
    end
    local listeners: { { port: string, proc: string } } = {}
    for line in string.gmatch(stdout, "[^\r\n]+") do
        local addr = string.match(line, "^%S+%s+%S+%s+%S+%s+(%S+)")
        local port = addr and string.match(addr, ":(%d+)$") or nil
        local proc = string.match(line, 'users:%(%("([^"]+)"')
        if port and proc then
            local pnum = tonumber(port) or 0
            -- Ports from 32768 are the kernel's ephemeral range: the RPC ports of agent programs, not servers.
            if (pnum >= 1024 and pnum < 32768) or pnum == 80 or pnum == 443 then
                table.insert(listeners, { port = port, proc = string.lower(proc) })
            end
        end
    end
    if #listeners == 0 then
        return
    end
    for _, pane in ipairs(terminal.panes) do
        local meta = panesMeta[pane.id]
        if meta and meta.port == "" and not st.isInteractiveCommand(pane.command) then
            local hay = string.lower((pane.command or "") .. " " .. (pane.title or ""))
            if hay ~= " " then
                for _, l in ipairs(listeners) do
                    if #l.proc >= 3 and string.find(hay, l.proc, 1, true) then
                        meta.detected_port = l.port
                        break
                    end
                end
            end
        end
    end
end

-- Whether Claude Code runs in the pane: its screen lists the subagents.
local function isClaudePane(pane: any): boolean
    if pane.shell == "prompt" then
        return false
    end
    local cmd = string.lower(pane.command or "")
    local title = string.lower(pane.title or "")
    return string.find(cmd, "claude", 1, true) ~= nil or string.find(title, "claude", 1, true) ~= nil
end

-- Reads the screen of the Claude Code panes, a few in each tick.
local function maybeScanSubagents(out: { any }, terminal: any, force: boolean?)
    if not config.subagent_scan or backedOff("subscan") then
        return
    end
    if #subscanQueue == 0 then
        if not force and (tick - lastSubscan) < config.subagent_scan_seconds then
            return
        end
        lastSubscan = tick
        for _, pane in ipairs(terminal.panes or {}) do
            if isClaudePane(pane) then
                table.insert(subscanQueue, pane.id)
            end
        end
    end
    local started = 0
    while #subscanQueue > 0 and started < 2 do
        local pid = subscanQueue[1]
        local name = "subscan:" .. tostring(pid)
        if jobRunning(name) then
            table.remove(subscanQueue, 1)
        elseif afterglow.panes(terminal, "pane", pid)[1] == nil then
            table.remove(subscanQueue, 1)
        elseif addBackground(out, afterglow.request(name, afterglow.read_text(pid, "screen", 16384))) then
            table.remove(subscanQueue, 1)
            jobs[name] = tick
            started += 1
        else
            return
        end
    end
end

------------------------------------------------------------------------------
-- Saved state

local ToggleNames = { "sidebar", "topbar", "footer", "pane_headers" }

local function togglesNow(): { [string]: boolean }
    return { sidebar = sidebarEnabled, topbar = topbarEnabled, footer = footerEnabled, pane_headers = headersEnabled }
end

-- Saves the toggles, with the options that they were made under: a later
-- change of an option wins over a toggle made before it.
-- @p again: a write after a failure or a conflict, not a new change.
local function saveToggles(out: { any }, again: boolean?)
    if not again then
        saveRetries = 0
    end
    persisted.toggles = togglesNow()
    local under: { [string]: boolean } = {}
    for _, name in ipairs(ToggleNames) do
        under[name] = config[name]
    end
    persisted.toggles_config = under
    if saveInFlightTick ~= nil and tick - saveInFlightTick < SaveLostTicks then
        savePending = true
        return
    end
    if add(out, afterglow.request("state-save", afterglow.state_write(persisted, stateRevision))) then
        saveInFlightTick = tick
    end
end

local function restoredToggle(name: string): boolean
    local saved = type(persisted.toggles) == "table" and persisted.toggles[name]
    local under = type(persisted.toggles_config) == "table" and persisted.toggles_config[name]
    if type(saved) == "boolean" and under == config[name] then
        return saved
    end
    return config[name]
end

------------------------------------------------------------------------------
-- Toggles and modes

local function toggle(map: { [number]: boolean }, current: (number) -> boolean, global: boolean, terminal: any, winId: number?, value: boolean?): (boolean, boolean)
    if winId and winId ~= 0 then
        local nextVal = if value ~= nil then value else not current(winId)
        map[winId] = nextVal
        if #(terminal.windows or {}) <= 1 then
            return nextVal, nextVal
        end
        return nextVal, global
    end
    local nextVal = if value ~= nil then value else not global
    return nextVal, nextVal
end

-- Shows or hides a dock in a window, or in every window without one.
-- Returns whether it shows now.
local function setDock(name: string, terminal: any, winId: number?, value: boolean?): boolean
    local on
    if name == "sidebar" then
        on, sidebarEnabled = toggle(windowSidebar, sidebarOn, sidebarEnabled, terminal, winId, value)
        if not winId or winId == 0 then
            windowSidebar = {}
        end
    elseif name == "topbar" then
        on, topbarEnabled = toggle(windowTopbar, topbarOn, topbarEnabled, terminal, winId, value)
        if not winId or winId == 0 then
            windowTopbar = {}
        end
    elseif name == "footer" then
        on, footerEnabled = toggle(windowFooter, footerOn, footerEnabled, terminal, winId, value)
        if not winId or winId == 0 then
            windowFooter = {}
        end
    else
        on, headersEnabled = toggle(windowHeaders, headersOn, headersEnabled, terminal, winId, value)
        if not winId or winId == 0 then
            windowHeaders = {}
        end
    end
    return on
end

-- Ends the menu, the triage and the fleet's overview mode. Returns whether one was active.
local function endModes(): boolean
    local was = menuState.active or triage.active or overviewState.active
    fleetMenu.close(menuState)
    triageMod.reset(triage)
    overviewMod.reset(overviewState)
    return was
end

local function firstDetachedAttention(): st.MuxSession?
    for _, sess in ipairs(muxSessions) do
        if not sess.attached and (sess.blocked > 0 or sess.error > 0) then
            return sess
        end
    end
    return nil
end

local function jumpAttentionOrAttach(terminal: any, enterKeyMode: boolean): ({ any }, boolean)
    if #st.attentionQueue(terminal, panesMeta) > 0 then
        return triageMod.jumpNext(triage, terminal, panesMeta, enterKeyMode)
    end
    local detached = firstDetachedAttention()
    if detached then
        return { afterglow.mux_attach(detached.name) }, true
    end
    return triageMod.jumpNext(triage, terminal, panesMeta, false)
end

local function appendAll(out: { any }, effects: { any }?)
    for _, eff in ipairs(effects or {}) do
        add(out, eff)
    end
end

-- Runs the spawn dialogs, and keeps what they made. The dialogs wait: the
-- snapshot of the event is old after them, so the docks go with the draw timer.
local function runSpawn(out: { any }, pane: any): string?
    local made, err = spawnMod.run(pane, muxSessions, config.agent_sessions)
    if made and made.pane_id then
        local meta = st.ensure(panesMeta, made.pane_id, tick)
        meta.agent = made.label
        st.setState(panesMeta, made.pane_id, made.working and "working" or "idle", nil, tick, true, "agent")
        add(out, afterglow.set_title(made.pane_id, made.label))
    elseif made and made.session then
        add(out, afterglow.notify("Agent Fleet", "Started the detached session " .. made.session, pane))
    elseif err then
        add(out, afterglow.notify("Agent Fleet", "Could not spawn the agent: " .. err, pane))
    end
    redraw(out, nil)
    return err
end

-- Asks before a click closes a pane or ends a session. Returns whether the
-- user agreed, and the terminal after the dialog.
local function confirm(anchor: any, title: string, yes: string, terminal: any): (boolean, any)
    local choice, _, fresh = awaitFresh(afterglow.select(anchor, title, {
        { id = "yes", title = yes },
        { id = "no", title = "Cancel" },
    }), terminal)
    return choice ~= nil and choice.id == "yes", fresh
end

------------------------------------------------------------------------------
-- Events

function script.on_load(ev)
    config = normalizeConfig(ev.config or (ev.package and ev.package.config))
    lastSignalChannel = config.signal_channel
    keybinds = (type(ev.keybinds) == "table" and ev.keybinds) or { leader = "", commands = {} }
    persisted = (ev.storage and type(ev.storage.value) == "table") and ev.storage.value or {}
    stateRevision = (ev.storage and ev.storage.revision) or 0

    sidebarEnabled = restoredToggle("sidebar")
    topbarEnabled = restoredToggle("topbar")
    footerEnabled = restoredToggle("footer")
    headersEnabled = restoredToggle("pane_headers")

    for _, pane in ipairs(ev.terminal.panes) do
        local initialState, initialText = st.initialPaneState(pane)
        st.setState(panesMeta, pane.id, initialState, initialText, tick, pane.focused, "agent")
    end
    st.restoreSubagents(panesMeta, persisted.subagents, ev.terminal, tick)

    -- The tick first: everything else waits for it.
    local out = {}
    add(out, afterglow.timer("tick", 1000, 1000))
    flush(out, ev.terminal)
    if dirty then
        armDraw(out)
    end
    maybeStartGit(out, ev.terminal)
    maybeScanSubagents(out, ev.terminal, true)
    return out
end

function script.on_unload(ev)
    persisted.toggles = togglesNow()
    local under: { [string]: boolean } = {}
    for _, name in ipairs(ToggleNames) do
        under[name] = config[name]
    end
    persisted.toggles_config = under
    persisted.subagents = st.serializeSubagents(panesMeta, ev.terminal)
    return afterglow.state_write(persisted, stateRevision)
end

function script.on_config_changed(ev)
    local prev = config
    if type(ev.config) == "table" then
        config = normalizeConfig(ev.config)
    end
    if type(ev.keybinds) == "table" then
        keybinds = ev.keybinds
    end
    -- A changed option wins over the toggles of the windows.
    if config.sidebar ~= prev.sidebar then
        setDock("sidebar", ev.terminal, nil, config.sidebar)
    end
    if config.topbar ~= prev.topbar then
        setDock("topbar", ev.terminal, nil, config.topbar)
    end
    if config.footer ~= prev.footer then
        setDock("footer", ev.terminal, nil, config.footer)
    end
    if config.pane_headers ~= prev.pane_headers then
        setDock("pane_headers", ev.terminal, nil, config.pane_headers)
    end
    if not config.subagent_scan then
        subscanQueue = {}
    end
    if config.git ~= prev.git or config.ports ~= prev.ports or config.subagent_scan ~= prev.subagent_scan then
        backoffUntil = {}
        failures = {}
    end
    local out = {}
    flush(out, ev.terminal)
    if overviewState.active then
        local anchor = overviewMod.anchor(overviewState, ev.terminal)
        local ovWin = nil
        for _, w in ipairs(ev.terminal.windows or {}) do
            if w.id == overviewState.window_id then
                ovWin = w
                break
            end
        end
        if anchor then
            add(out, afterglow.key_mode(anchor, overviewMod.badgeLabel(ovWin, keybinds, config, overviewState.leader_pending)))
        end
    end
    if dirty then
        armDraw(out)
    end
    return out
end

function script.on_mux_changed(ev)
    muxSessions = st.normalizeMuxSessions(ev.sessions)
    return redraw({}, ev.terminal)
end

function script.on_overview_changed(ev)
    -- Only the overview that the fleet's key mode drives is the fleet's.
    if not ev.open and overviewState.active and overviewState.window_id == ev.window then
        overviewMod.reset(overviewState)
    end
    return redraw({}, ev.terminal)
end

-- The key mode of the fleet ended without its own end_key_mode: the end key,
-- an error, the overview that closed, a key mode in another window, or the
-- window that closed. Each mode of that window ends.
function script.on_key_mode_ended(ev)
    if menuState.window_id == ev.window then
        fleetMenu.close(menuState)
    end
    if triage.window_id == ev.window then
        triageMod.reset(triage)
    end
    if overviewState.window_id == ev.window then
        overviewMod.reset(overviewState)
    end
    return redraw({}, ev.terminal, true)
end

function script.on_pane_created(ev)
    local initialState, initialText = st.initialPaneState(ev.pane)
    local _, resolved = st.setState(panesMeta, ev.pane.id, initialState, initialText, tick, ev.pane.focused, "agent")
    -- A new pane has no signal yet: it needs one only for a state other than idle.
    if resolved == "idle" then
        lastSignal[ev.pane.id] = 0
    end
    return redraw({}, ev.terminal)
end

function script.on_pane_closed(ev)
    local id = ev.pane.id
    panesMeta[id] = nil
    lastSignal[id] = nil
    jobs["subscan:" .. tostring(id)] = nil
    local out = {}
    if triage.current_pane == id then
        triage.current_pane = nil
    end
    -- The menu acts on its pane: it ends with it.
    if menuState.active and menuState.pane_id == id then
        fleetMenu.close(menuState)
        add(out, afterglow.end_key_mode())
    end
    return redraw(out, ev.terminal)
end

function script.on_pane_moved(ev)
    return redraw({}, ev.terminal)
end

function script.on_tab_switch(ev)
    return redraw({}, ev.terminal, true)
end

function script.on_focus(ev)
    local meta = panesMeta[ev.pane.id]
    if meta then
        meta.unread = false
        -- The user saw what a shell event said (an exit status, a bell).
        if meta.source == "shell" and (meta.state == "error" or meta.state == "blocked" or meta.state == "done") then
            st.setState(panesMeta, ev.pane.id, "idle", nil, tick, true, "shell")
        end
    end
    return redraw({}, ev.terminal, true)
end

function script.on_title(ev)
    return redraw({}, ev.terminal)
end

-- A new state of a pane: its pulse, its signal and its docks.
local function stateChanged(ev: any, changed: boolean, nextState: st.AgentState): { any }
    local out = {}
    if changed then
        pulseFor(out, ev.pane, nextState)
    end
    return redraw(out, ev.terminal)
end

function script.on_status(ev)
    local state = st.validState(ev.state)
    if not state then
        return nil
    end
    local changed, nextState = st.setState(panesMeta, ev.pane.id, state, ev.text, tick, ev.pane.focused, "agent")
    return stateChanged(ev, changed, nextState)
end

function script.on_command_started(ev)
    local entry = st.ensure(panesMeta, ev.pane.id, tick)
    -- An agent's own blocked or error state stays. An interactive program
    -- (an agent, a shell, an editor) does not make the pane "working".
    local agentAttention = entry.source == "agent" and (entry.state == "blocked" or entry.state == "error")
    if not agentAttention and not st.isInteractiveCommand(ev.command) then
        local changed, nextState = st.setState(panesMeta, ev.pane.id, "working", ev.command, tick, ev.pane.focused, "shell")
        return stateChanged(ev, changed, nextState)
    end
    return redraw({}, ev.terminal)
end

function script.on_command_finished(ev)
    if ev.pane.cwd and gitCache[ev.pane.cwd] then
        gitCache[ev.pane.cwd].tick = -999
    end
    -- The agent of the pane ended: its subagents end with it.
    if st.isInteractiveCommand(ev.command) then
        st.finishActiveSubagents(panesMeta, ev.pane.id, "idle", nil, tick)
        jobs["subscan:" .. tostring(ev.pane.id)] = nil
    end

    local nextRaw: st.AgentState = "idle"
    local msg = ""
    if ev.exit_code > 0 and ev.exit_code ~= 130 then
        nextRaw = "error"
        msg = "exit " .. tostring(ev.exit_code)
    elseif ev.exit_code == 0 and ev.duration_ms >= 5000 then
        nextRaw = "done"
        msg = string.format("ok (%ds)", math.floor(ev.duration_ms / 1000))
    end
    local changed, nextState = st.setState(panesMeta, ev.pane.id, nextRaw, msg, tick, ev.pane.focused, "shell")
    return stateChanged(ev, changed, nextState)
end

function script.on_bell(ev)
    if not ev.pane.focused then
        local changed, nextState = st.setState(panesMeta, ev.pane.id, "blocked", "bell", tick, false, "shell")
        return stateChanged(ev, changed, nextState)
    end
    return nil
end

function script.on_user_var(ev)
    local entry = st.ensure(panesMeta, ev.pane.id, tick)
    local value = st.cleanText(ev.value)
    if ev.name == "agent_name" then
        entry.agent = st.cleanText(value, 64)
    elseif ev.name == "agent_pr" then
        entry.pr = st.cleanText(value, 32)
    elseif ev.name == "agent_port" then
        entry.port = string.match(value, "^%d%d?%d?%d?%d?$") or ""
    elseif ev.name == "agent_progress" then
        entry.progress = st.cleanText(value, 16)
    elseif ev.name == "agent_task" then
        entry.text = value
    elseif ev.name == "agent_state" then
        local state = st.validState(value)
        if not state then
            return nil
        end
        local changed, nextState = st.setState(panesMeta, ev.pane.id, state, nil, tick, ev.pane.focused, "agent")
        return stateChanged(ev, changed, nextState)
    else
        return nil
    end
    return redraw({}, ev.terminal)
end

-- Removes the Git results of directories that no pane shows.
local function pruneGitCache(terminal: any)
    local used: { [string]: boolean } = {}
    for _, pane in ipairs(terminal.panes) do
        if pane.cwd then
            used[pane.cwd] = true
        end
    end
    for cwd in pairs(gitCache) do
        if not used[cwd] then
            gitCache[cwd] = nil
        end
    end
end

function script.on_timer(ev)
    if ev.name == "draw" then
        local out = {}
        -- No change in the last interval: the timer stops until the next one.
        if not dirty then
            stopDraw(out)
            return out
        end
        drawArmedTick = tick
        -- Docks that the budget holds back keep the timer: its calls cost no
        -- budget, and a later call sends them when the budget has room. A
        -- cancel now would need a new timer, an effect, at the next event.
        flush(out, ev.terminal)
        return out
    end

    if ev.name == "tick" then
        tick += 1
        spentEffects = { 0, spentEffects[1] }
        spentDocks = { 0, spentDocks[1] }
        st.expireSubagents(panesMeta, tick)
        pruneGitCache(ev.terminal)
        local out = {}
        -- A save whose result the host dropped: a change that waited for it saves now.
        if saveInFlightTick ~= nil and tick - saveInFlightTick >= SaveLostTicks then
            saveInFlightTick = nil
            if savePending then
                savePending = false
                saveToggles(out)
            end
        end
        flush(out, ev.terminal)
        maybeStartGit(out, ev.terminal)
        maybePollPorts(out)
        maybeScanSubagents(out, ev.terminal, false)
        if dirty then
            armDraw(out)
        end
        return out
    end
    return nil
end

function script.on_result(ev)
    local out = {}
    local id = ev.request_id or ""
    if id == "git-branch" then
        jobEnded("git", ev.ok or (ev.error and ev.error.code == "process_failed") or false, 15)
        local cwd = gitJobCwd
        gitJobCwd = nil
        if cwd then
            local branch = ""
            if ev.ok and ev.data and type(ev.data.stdout) == "string" then
                branch = st.cleanText(string.match(ev.data.stdout, "^%s*(.-)%s*$") or "", 128)
            end
            gitCache[cwd] = { label = branch, stat = "", tick = tick }
            -- The size of the change, for the +N -N of the sidebar. No external
            -- diff or text conversion that the repository's configuration names runs.
            if branch ~= "" then
                local effect = afterglow.exec(
                    "git-stat",
                    gitCommand(cwd, { "diff", "--no-ext-diff", "--no-textconv", "--shortstat" }),
                    { timeout_ms = 1500, max_bytes = 4096 }
                )
                if addBackground(out, effect) then
                    jobs.git = tick
                    gitJobCwd = cwd
                end
            end
        end
    elseif id == "git-stat" then
        jobEnded("git", true, 15)
        local cwd = gitJobCwd
        gitJobCwd = nil
        if cwd and gitCache[cwd] then
            gitCache[cwd].stat = (ev.ok and ev.data) and parseShortStat(ev.data.stdout) or ""
        end
    elseif id == "ports-ss" then
        jobEnded("ports", ev.ok, config.port_poll_seconds)
        applyDetectedPorts(ev.terminal, ev.ok and ev.data and ev.data.stdout or nil)
    elseif id == "state-save" then
        saveInFlightTick = nil
        if ev.ok and ev.data and type(ev.data.revision) == "number" then
            stateRevision = ev.data.revision
            saveRetries = 0
        elseif not ev.ok then
            -- Another write came first: read the revision, then write again.
            -- Another failure gives up after MaxSaveRetries, and the next
            -- change of a toggle saves again.
            if saveRetries < MaxSaveRetries and add(out, afterglow.request("state-read", afterglow.state_read())) then
                savePending = true
                saveRetries += 1
                saveInFlightTick = tick
            else
                savePending = false
            end
            return out
        end
        if savePending then
            savePending = false
            saveToggles(out)
        end
        return out
    elseif id == "state-read" then
        saveInFlightTick = nil
        if ev.ok and ev.data and type(ev.data.revision) == "number" then
            stateRevision = ev.data.revision
        end
        -- A read that failed gives the save up, as a write that failed does.
        if savePending and ev.ok then
            savePending = false
            saveToggles(out, true)
        else
            savePending = false
        end
        return out
    else
        local scanPaneStr = string.match(id, "^subscan:(%d+)$")
        local pid = tonumber(scanPaneStr or "")
        if not pid then
            return nil
        end
        jobEnded("subscan:" .. tostring(pid), true, 0)
        if not ev.ok then
            -- A refusal holds for every pane: all scans wait. A pane that closed refuses nothing.
            if not (ev.error and ev.error.code == "no_pane") then
                jobEnded("subscan", false, config.subagent_scan_seconds)
            end
            return nil
        end
        jobEnded("subscan", true, 0)
        local p = ev.data and type(ev.data.text) == "string" and afterglow.panes(ev.terminal, "pane", pid)[1]
        if not p then
            return nil
        end
        local hasFooter, rows = st.parseClaudeSubagents(ev.data.text)
        local changed, nextState = st.reconcileScreenSubagents(panesMeta, pid, hasFooter, rows, tick, p.focused)
        if changed then
            pulseFor(out, p, nextState)
        end
    end
    return redraw(out, ev.terminal)
end

function script.on_dock_layout(ev)
    if ev.scope == "window" and ev.shown and ev.cols > 0 then
        if ev.dock == "fleet_sidebar" and sidebarWidths[ev.window] ~= ev.cols then
            sidebarWidths[ev.window] = ev.cols
            return redraw({}, ev.terminal, true)
        elseif ev.dock == "fleet_topbar" and topbarWidths[ev.window] ~= ev.cols then
            topbarWidths[ev.window] = ev.cols
            return redraw({}, ev.terminal, true)
        elseif ev.dock == "fleet_footer" and footerWidths[ev.window] ~= ev.cols then
            footerWidths[ev.window] = ev.cols
            return redraw({}, ev.terminal, true)
        end
    end
    return nil
end

function script.on_dock_hover(ev)
    local key = ev.scope .. ":" .. tostring(ev.scope == "pane" and (ev.pane and ev.pane.id or 0) or ev.window) .. ":" .. ev.dock
    if hovered[key] ~= ev.item then
        hovered[key] = ev.item
        return redraw({}, ev.terminal, true)
    end
    return nil
end

function script.on_dock_wheel(ev)
    if ev.dock == "fleet_sidebar" and ev.scope == "window" then
        local cur = sidebarScroll[ev.window] or 0
        -- The sidebar's build keeps the offset within the rows that can scroll.
        if ev.direction == "down" then
            sidebarScroll[ev.window] = cur + ev.steps
        elseif ev.direction == "up" then
            sidebarScroll[ev.window] = math.max(0, cur - ev.steps)
        end
        return redraw({}, ev.terminal, true)
    end
    return nil
end

function script.on_dock_drag(ev)
    -- A pane row dropped on another pane row moves the pane beside that pane.
    if ev.dock == "fleet_sidebar" and ev.scope == "window" and ev.phase == "end" and ev.item and ev.over then
        local srcId = tonumber(string.match(ev.item, "^pane:(%d+)$") or "")
        local dstId = tonumber(string.match(ev.over, "^pane:(%d+)$") or "")
        if srcId and dstId and srcId ~= dstId then
            return afterglow.move_pane(srcId, dstId, "right")
        end
    end
    return nil
end

local function diffOrNotice(pane: any): any
    local overlay, problem = triageMod.diffOverlay(pane)
    return overlay or afterglow.notify("Agent Fleet", problem or "No diff", pane)
end

-- The first key chord of a command of the fleet, as the hint of its menu item.
local function commandKey(command: string): string?
    local chords = keybinds.commands[command]
    return if type(chords) == "table" and type(chords[1]) == "string" then chords[1] else nil
end

-- The menu of a pane's row: the host's context menu, at the click.
local function paneContextMenu(anchor: any, targetPane: any, terminal: any): { any }?
    local items = {
        { id = "focus", title = "Focus Pane" },
        { id = "diff", title = "Show Git Diff", shortcut = commandKey("diff") },
        { separator = true },
        { id = "interrupt", title = "Interrupt the Agent (Ctrl+C)…" },
        { id = "new-tab", title = "Move to a New Tab" },
        { id = "new-window", title = "Move to a New Window" },
    }
    if #st.visibleSubagents(panesMeta[targetPane.id]) > 0 then
        table.insert(items, { id = "clear-subagents", title = "Clear Subagents" })
    end
    table.insert(items, { separator = true })
    table.insert(items, { id = "close", title = "Close Pane…" })

    local label = st.truncate(st.paneLabel(targetPane, panesMeta[targetPane.id], terminal), 48)
    local choice, _, fresh = awaitFresh(afterglow.menu(anchor, items), terminal)
    if not choice then
        return nil
    end
    -- The pane can have closed while the menu was open.
    local target = afterglow.panes(fresh, "pane", targetPane.id)[1]
    if not target then
        return nil
    end
    local out = {}
    if choice.id == "focus" then
        add(out, afterglow.focus(target))
    elseif choice.id == "diff" then
        add(out, diffOrNotice(target))
    elseif choice.id == "interrupt" then
        -- Ctrl+C stops the agent's work: as a close, it asks first.
        local agreed, after = confirm(anchor, "Interrupt the agent in " .. label .. "?", "Interrupt", fresh)
        if agreed and afterglow.panes(after, "pane", target.id)[1] then
            add(out, afterglow.send_text(target, "\x03"))
        end
    elseif choice.id == "new-tab" then
        add(out, afterglow.move_pane(target, nil, "new-tab"))
    elseif choice.id == "new-window" then
        add(out, afterglow.move_pane(target, nil, "new-window"))
    elseif choice.id == "clear-subagents" then
        st.clearSubagents(panesMeta, target.id, false)
        redraw(out, fresh, true)
    elseif choice.id == "close" then
        -- As a middle click: the pane's program ends with it.
        local agreed, after = confirm(anchor, "Close the pane " .. label .. "?", "Close pane", fresh)
        -- The pane can have closed while the dialog was open.
        if agreed and afterglow.panes(after, "pane", target.id)[1] then
            add(out, afterglow.close(target.id))
        end
    end
    return out
end

local function muxContextMenu(anchor: any, sessName: string, terminal: any): any?
    local name = st.truncate(sessName, 48)
    local choice, _, fresh = awaitFresh(afterglow.menu(anchor, {
        { id = "attach", title = "Attach in a Window" },
        { id = "rename", title = "Rename Session…" },
        { separator = true },
        { id = "kill", title = "End Session…" },
    }), terminal)
    if not choice then
        return nil
    end
    if choice.id == "attach" then
        return afterglow.mux_attach(sessName)
    elseif choice.id == "rename" then
        local answer = afterglow.await(afterglow.prompt(anchor, "New name of the session " .. name, sessName))
        local newName = answer and type(answer.text) == "string" and (string.match(answer.text, "^%s*(.-)%s*$") or "") or ""
        if newName ~= "" and newName ~= sessName then
            return afterglow.mux_rename(sessName, newName)
        end
    elseif choice.id == "kill" then
        -- As a middle click: the programs of the session end with it.
        if confirm(anchor, "End the session " .. name .. "?", "End session", fresh) then
            return afterglow.mux_kill(sessName)
        end
    end
    return nil
end

function script.on_dock_click(ev)
    local item = ev.item
    if not item then
        return nil
    end

    -- The items of a pane's header
    if ev.dock == "fleet_pane" and ev.scope == "pane" and ev.pane then
        if item == "focus" then
            return afterglow.focus(ev.pane)
        elseif item == "diff" then
            return diffOrNotice(ev.pane)
        elseif item == "close" then
            return afterglow.close(ev.pane)
        end
        return nil
    end

    -- The items of the window docks: the sidebar, the top bar and the footer
    local out = {}
    local function leaveModes()
        if endModes() then
            add(out, afterglow.end_key_mode())
        end
    end
    if item == "open_menu" and ev.pane then
        leaveModes()
        appendAll(out, fleetMenu.open(menuState, ev.pane))
        return redraw(out, ev.terminal, true)
    elseif item == "open_diff" and ev.pane then
        leaveModes()
        add(out, diffOrNotice(ev.pane))
        return redraw(out, ev.terminal, true)
    elseif item == "toggle_sidebar" or item == "hide_sidebar" or item == "hide_footer" then
        leaveModes()
        if item == "toggle_sidebar" then
            setDock("sidebar", ev.terminal, ev.window, nil)
        elseif item == "hide_sidebar" then
            setDock("sidebar", ev.terminal, ev.window, false)
        else
            setDock("footer", ev.terminal, ev.window, false)
        end
        saveToggles(out)
        return redraw(out, ev.terminal, true)
    elseif item == "new_tab" and ev.pane then
        return afterglow.new_tab(ev.pane)
    elseif item == "spawn_agent" and ev.pane then
        if endModes() then
            afterglow.await(afterglow.end_key_mode())
        end
        runSpawn(out, ev.pane)
        return out
    elseif item == "next_attention" then
        leaveModes()
        appendAll(out, (jumpAttentionOrAttach(ev.terminal, false)))
        return redraw(out, ev.terminal, true)
    elseif item == "open_triage" then
        local wasMenu = menuState.active
        fleetMenu.close(menuState)
        local effects, jumped = jumpAttentionOrAttach(ev.terminal, true)
        -- The triage takes over the menu's key mode, else the menu's ends.
        if wasMenu and not (jumped and triage.active) then
            add(out, afterglow.end_key_mode())
        end
        appendAll(out, effects)
        return redraw(out, ev.terminal, true)
    elseif item == "end_mode" then
        local overviewWasOpen = overviewState.active
        endModes()
        add(out, afterglow.end_key_mode())
        if overviewWasOpen and ev.pane then
            add(out, afterglow.overview(ev.pane, "close"))
        end
        return redraw(out, ev.terminal, true)
    elseif item == "open_overview" and ev.pane then
        local terminal = ev.terminal
        if endModes() then
            local _, _, fresh = awaitFresh(afterglow.end_key_mode(), terminal)
            terminal = fresh
        end
        local effects, freshTerm = overviewMod.open(overviewState, ev.pane, terminal, keybinds, config)
        appendAll(out, effects)
        return redraw(out, freshTerm, true)
    end

    -- A pane or a subagent in the sidebar: "pane:<id>" or "sub:<pane id>:<handle>"
    local paneIdStr = string.match(item, "^pane:(%d+)$") or string.match(item, "^sub:(%d+):%d+$")
    if paneIdStr then
        local paneId = tonumber(paneIdStr)
        local target = paneId and afterglow.panes(ev.terminal, "pane", paneId)[1]
        if not target then
            return nil
        end
        if ev.button == "middle" and string.sub(item, 1, 5) == "pane:" then
            if not ev.pane then
                return nil
            end
            local label = st.truncate(st.paneLabel(target, panesMeta[target.id], ev.terminal), 48)
            local agreed, fresh = confirm(ev.pane, "Close the pane " .. label .. "?", "Close pane", ev.terminal)
            -- The pane can have closed while the dialog was open.
            if agreed and afterglow.panes(fresh, "pane", target.id)[1] then
                return afterglow.close(target.id)
            end
            return nil
        elseif ev.button == "right" and ev.pane then
            return paneContextMenu(ev.pane, target, ev.terminal)
        end
        if overviewState.active then
            overviewMod.reset(overviewState)
            return {
                afterglow.overview(target, "close"),
                afterglow.end_key_mode(),
                afterglow.focus(target),
            }
        end
        return afterglow.focus(target)
    end

    -- A tab in the top bar: "tab:<tab id>"
    local tabId = tonumber(string.match(item, "^tab:(%d+)$") or "")
    if tabId then
        for _, tab in ipairs(ev.terminal.tabs) do
            if tab.id == tabId and tab.active_pane ~= 0 then
                if ev.button == "right" then
                    return afterglow.tab_menu(tab.active_pane)
                elseif ev.button == "middle" then
                    return afterglow.action(tab.active_pane, "close_tab")
                end
                if overviewState.active then
                    overviewMod.reset(overviewState)
                    return {
                        afterglow.overview(tab.active_pane, "close"),
                        afterglow.end_key_mode(),
                        afterglow.focus(tab.active_pane),
                    }
                end
                return afterglow.focus(tab.active_pane)
            end
        end
        return nil
    end

    -- A detached mux session in the sidebar: "mux:<handle>"
    local sess = st.muxByHandle(muxSessions, tonumber(string.match(item, "^mux:(%d+)$") or ""))
    if sess then
        local name = sess.name
        if ev.button == "middle" then
            if ev.pane and (confirm(ev.pane, "End the session " .. st.truncate(name, 48) .. "?", "End session", ev.terminal)) then
                return afterglow.mux_kill(name)
            end
            return nil
        elseif ev.button == "right" and ev.pane then
            return muxContextMenu(ev.pane, name, ev.terminal)
        end
        return afterglow.mux_attach(name)
    end

    return nil
end

-- The keys of the fleet menu.
local function menuKey(ev: any): { any }
    local action, paneNum = fleetMenu.resolveAction(ev)
    local targetWin = menuState.window_id
        or (ev.pane and ev.pane.window)
        or (ev.terminal.active_window ~= 0 and ev.terminal.active_window or nil)
    local target = (ev.pane and afterglow.panes(ev.terminal, "pane", ev.pane)[1])
        or (menuState.pane_id and afterglow.panes(ev.terminal, "pane", menuState.pane_id)[1])
        or nil
    fleetMenu.close(menuState)
    local out = {}

    if action == "triage" then
        local effects, jumped = jumpAttentionOrAttach(ev.terminal, true)
        if not (jumped and triage.active) then
            add(out, afterglow.end_key_mode())
        end
        appendAll(out, effects)
        return redraw(out, ev.terminal, true)
    elseif action == "overview" and target then
        local _, _, fresh = awaitFresh(afterglow.end_key_mode(), ev.terminal)
        local pane = afterglow.panes(fresh, "pane", target.id)[1]
        if not pane then
            return redraw(out, fresh, true)
        end
        local effects, freshTerm = overviewMod.open(overviewState, pane, fresh, keybinds, config)
        appendAll(out, effects)
        return redraw(out, freshTerm or fresh, true)
    elseif action == "spawn" and target then
        local _, _, fresh = awaitFresh(afterglow.end_key_mode(), ev.terminal)
        -- The docks lose the menu before the dialogs open.
        local pre = {}
        flush(pre, fresh, 16)
        if #pre > 0 then
            afterglow.await_all(pre)
        end
        local pane = afterglow.panes(fresh, "pane", target.id)[1]
        if pane then
            runSpawn(out, pane)
        end
        return out
    elseif action == "toggle-sidebar" or action == "toggle-footer" or action == "toggle-topbar" or action == "toggle-headers" then
        local dockName = ({ ["toggle-sidebar"] = "sidebar", ["toggle-footer"] = "footer", ["toggle-topbar"] = "topbar", ["toggle-headers"] = "pane_headers" })[action]
        setDock(dockName, ev.terminal, targetWin, nil)
        add(out, afterglow.end_key_mode())
        saveToggles(out)
        return redraw(out, ev.terminal, true)
    elseif action == "diff" and target then
        add(out, afterglow.end_key_mode())
        add(out, diffOrNotice(target))
        return redraw(out, ev.terminal, true)
    elseif action == "next-attention" then
        add(out, afterglow.end_key_mode())
        appendAll(out, (jumpAttentionOrAttach(ev.terminal, false)))
        return redraw(out, ev.terminal, true)
    elseif action == "focus-pane" and paneNum and targetWin then
        local chosen = fleetMenu.windowPanesOrdered(ev.terminal, targetWin)[paneNum]
        add(out, afterglow.end_key_mode())
        if chosen then
            add(out, afterglow.focus(chosen))
        end
        return redraw(out, ev.terminal, true)
    end

    add(out, afterglow.end_key_mode())
    return redraw(out, ev.terminal, true)
end

-- The keys of the fleet's overview mode.
local function overviewKey(ev: any): { any }?
    local targetWin = overviewState.window_id or (ev.pane and ev.pane.window) or ev.terminal.active_window
    local target = ev.pane and afterglow.panes(ev.terminal, "pane", ev.pane)[1]
    local effects, handled, followUp = overviewMod.handleKey(overviewState, ev, panesMeta, keybinds, config)
    if not handled then
        return nil
    end
    local out = {}
    if followUp == "menu" or followUp == "triage" or followUp == "spawn" then
        -- The overview closes first: the next mode starts in the window as it is then.
        local res = afterglow.await_all(effects)
        local fresh = (res and res[#res] and res[#res].terminal) or ev.terminal
        local pane = target and afterglow.panes(fresh, "pane", target.id)[1]
        if followUp == "menu" and pane then
            appendAll(out, fleetMenu.open(menuState, pane))
        elseif followUp == "triage" then
            appendAll(out, (jumpAttentionOrAttach(fresh, true)))
        elseif followUp == "spawn" and pane then
            runSpawn(out, pane)
            return out
        end
        return redraw(out, fresh, true)
    end
    appendAll(out, effects)
    if followUp == "toggle-sidebar" then
        setDock("sidebar", ev.terminal, targetWin, nil)
        saveToggles(out)
    elseif followUp == "toggle-footer" then
        setDock("footer", ev.terminal, targetWin, nil)
        saveToggles(out)
    elseif followUp == "toggle-topbar" then
        setDock("topbar", ev.terminal, targetWin, nil)
        saveToggles(out)
    elseif followUp == "toggle-headers" then
        setDock("pane_headers", ev.terminal, targetWin, nil)
        saveToggles(out)
    end
    return redraw(out, ev.terminal, true)
end

function script.on_key(ev)
    if menuState.active then
        return menuKey(ev)
    end
    if overviewState.active then
        return overviewKey(ev)
    end
    if triage.active then
        local effects, handled = triageMod.handleKey(triage, ev, panesMeta, config)
        if not handled then
            return nil
        end
        local out = {}
        appendAll(out, effects)
        return redraw(out, ev.terminal, true)
    end
    -- A key mode that no mode of the fleet holds any more.
    return afterglow.end_key_mode()
end

------------------------------------------------------------------------------
-- Commands

-- The sources whose run acts on the focused pane when it names none.
local FocusSources: { [string]: boolean } = { palette = true, key = true, menu = true }

-- The pane that a command acts on: the pane of the run, else the focused
-- pane for a run from the palette, a key or the menu. A run from a shell or
-- a control client that names no pane gets nil, and so does a run whose pane
-- has closed.
local function commandPane(ev: any): any?
    if ev.pane then
        return afterglow.panes(ev.terminal, "pane", ev.pane)[1]
    end
    if FocusSources[ev.source] and ev.terminal.active_pane ~= 0 then
        return afterglow.panes(ev.terminal, "pane", ev.terminal.active_pane)[1]
    end
    return nil
end

local NoPane = "no pane: run the command in a pane of Afterglow"

local function argsFrom(args: { string }, first: number): string
    local parts = {}
    for i = first, #args do
        table.insert(parts, args[i])
    end
    return table.concat(parts, " ")
end

local function toggleCommand(ev: any, target: any?, dockName: string, label: string): { any }
    local winId = target and target.window or nil
    local on = setDock(dockName, ev.terminal, winId, nil)
    local out = {}
    saveToggles(out)
    add(out, afterglow.output(ev, label .. (on and ": on\n" or ": off\n")))
    return redraw(out, ev.terminal, true)
end

local function subagentCommand(ev: any, target: any): { any }
    local action = ev.args[1]
    local out = {}
    local changed = false
    local nextEff: st.AgentState = st.paneState(target, panesMeta[target.id])
    local notifySub: { name: string, text: string }? = nil
    local function subOf(id: string): st.SubagentMeta?
        local meta = panesMeta[target.id]
        return meta and meta.subagents[id]
    end

    if action == "start" then
        local subId = st.cleanSubagentId(ev.args[2])
        if not subId then
            return fail(ev, "usage: subagent start ID [NAME] [TEXT...]", 2)
        end
        local name = (ev.args[3] and ev.args[3] ~= "") and ev.args[3] or subId
        local msg = argsFrom(ev.args, 4)
        changed, nextEff = st.upsertSubagent(panesMeta, target.id, subId, name, "working", msg ~= "" and msg or "Starting…", tick, target.focused)
    elseif action == "update" then
        local subId = st.cleanSubagentId(ev.args[2])
        local state = st.validState(ev.args[3])
        if not subId or not state then
            return fail(ev, "usage: subagent update ID STATE [--name NAME] [TEXT...]", 2)
        end
        local name: string? = nil
        local msgParts = {}
        local i = 4
        while i <= #ev.args do
            if ev.args[i] == "--name" and ev.args[i + 1] then
                name = ev.args[i + 1]
                i += 2
            else
                table.insert(msgParts, ev.args[i])
                i += 1
            end
        end
        local msg = #msgParts > 0 and table.concat(msgParts, " ") or nil
        local prev = subOf(subId)
        local prevState = prev and prev.state or ""
        changed, nextEff = st.upsertSubagent(panesMeta, target.id, subId, name, state, msg, tick, target.focused)
        if not target.focused and (state == "blocked" or state == "error") and prevState ~= state then
            local cur = subOf(subId)
            notifySub = {
                name = cur and cur.name or (name or subId),
                text = msg or (state == "blocked" and "Needs approval" or "Subagent error"),
            }
        end
    elseif action == "stop" then
        local subId = st.cleanSubagentId(ev.args[2])
        local state = st.validState((ev.args[3] and ev.args[3] ~= "") and ev.args[3] or "done")
        if not subId or not (state == "done" or state == "error" or state == "idle") then
            return fail(ev, "usage: subagent stop ID [done|error|idle] [TEXT...]", 2)
        end
        local msg = argsFrom(ev.args, 4)
        changed, nextEff = st.upsertSubagent(panesMeta, target.id, subId, nil, state, msg ~= "" and msg or nil, tick, target.focused)
        if not target.focused and state == "error" then
            local cur = subOf(subId)
            notifySub = { name = cur and cur.name or subId, text = msg ~= "" and msg or "Subagent failed" }
        end
    elseif action == "finish-all" then
        local state = st.validState((ev.args[2] and ev.args[2] ~= "") and ev.args[2] or "done")
        if not (state == "done" or state == "error" or state == "idle") then
            return fail(ev, "usage: subagent finish-all [done|error|idle] [TEXT...]", 2)
        end
        local msg = argsFrom(ev.args, 3)
        changed, nextEff = st.finishActiveSubagents(panesMeta, target.id, state, msg ~= "" and msg or nil, tick)
    elseif action == "clear" then
        changed, nextEff = st.clearSubagents(panesMeta, target.id, false)
    elseif action == "clear-finished" then
        changed, nextEff = st.clearSubagents(panesMeta, target.id, true)
    else
        return fail(ev, "usage: subagent <start|update|stop|finish-all|clear|clear-finished> [ARGS...]", 2)
    end

    if changed then
        pulseFor(out, target, nextEff)
    end
    if notifySub then
        add(
            out,
            afterglow.notify(
                st.truncate(st.paneLabel(target, panesMeta[target.id], ev.terminal), 32) .. " › " .. st.truncate(notifySub.name, 48),
                notifySub.text,
                target
            )
        )
    end
    add(out, afterglow.output(ev, nextEff .. "\n"))
    return redraw(out, ev.terminal, true)
end

local function spawnWorker(ev: any, target: any?): { any }
    local usage = "usage: spawn-worker NAME [--detach] [--cwd DIR] [--] [COMMAND...]"
    local name = ev.args[1]
    if not name or name == "" then
        return fail(ev, usage, 2)
    end
    name = st.cleanText(name, 64)
    local detach = false
    -- The client's directory, else the pane's.
    local cwd = ev.cwd or ""
    -- The options come before the command. The first word that is not one starts it.
    local i = 2
    while i <= #ev.args do
        local a = ev.args[i]
        if a == "--" then
            i += 1
            break
        elseif a == "--detach" then
            detach = true
        elseif a == "--cwd" then
            if not ev.args[i + 1] then
                return fail(ev, usage, 2)
            end
            cwd = ev.args[i + 1]
            i += 1
        elseif string.sub(a, 1, 2) == "--" then
            return fail(ev, "unknown option " .. a .. "\n" .. usage, 2)
        else
            break
        end
        i += 1
    end
    local argv: { string } = {}
    for j = i, #ev.args do
        table.insert(argv, ev.args[j])
    end
    if cwd ~= "" and string.sub(cwd, 1, 1) ~= "/" then
        return fail(ev, "--cwd needs an absolute directory", 2)
    end

    if detach then
        local created, err = afterglow.await(afterglow.mux_new({
            name = name,
            cwd = cwd ~= "" and cwd or nil,
            command = argv,
            agent = config.agent_sessions,
            detach = true,
        }))
        if not created then
            return fail(ev, err and err.message or "could not start the session")
        end
        return { afterglow.output(ev, "session=" .. tostring(created.name) .. " session_pane=" .. tostring(created.session_pane) .. "\n") }
    end
    if not target then
        return fail(ev, NoPane)
    end
    local created, err, fresh = awaitFresh(afterglow.split(target, "right", argv, {
        cwd = cwd ~= "" and cwd or nil,
        env = { AFTERGLOW_AGENT_NAME = name },
    }), ev.terminal)
    if not created or not created.pane_id then
        return fail(ev, err and err.message or "could not split the pane")
    end
    local meta = st.ensure(panesMeta, created.pane_id, tick)
    meta.agent = name
    st.setState(panesMeta, created.pane_id, #argv > 0 and "working" or "idle", nil, tick, false, "agent")
    local out = {}
    add(out, afterglow.set_title(created.pane_id, name))
    add(out, afterglow.output(ev, "pane=" .. tostring(created.pane_id) .. "\n"))
    return redraw(out, fresh)
end

local function renderPreview(ev: any, target: any?): { any }
    local src = ev.args[1]
    if not src or src == "" then
        return fail(ev, "usage: render-preview PATH_OR_URL", 2)
    end
    if not target then
        return fail(ev, NoPane)
    end
    local isUrl = string.match(src, "^https?://") ~= nil
    local cwd = (type(ev.cwd) == "string" and string.sub(ev.cwd, 1, 1) == "/") and ev.cwd or nil
    if not isUrl then
        if string.sub(src, 1, 1) ~= "/" and not cwd then
            return fail(ev, "a relative path needs the directory of the client", 2)
        end
        -- A path that starts with "-" would read as an option of aglow icat.
        if string.sub(src, 1, 1) == "-" then
            src = "./" .. src
        end
    end
    local sh = isUrl
            and 'dir=$(mktemp -d) || exit 1; trap \'rm -rf "$dir"\' EXIT; shot="$dir/shot.png"; '
                .. 'if command -v chromium >/dev/null 2>&1; then chromium --headless --disable-gpu --window-size=1280,720 --screenshot="$shot" "$1" >/dev/null 2>&1; '
                .. 'elif command -v google-chrome >/dev/null 2>&1; then google-chrome --headless --disable-gpu --window-size=1280,720 --screenshot="$shot" "$1" >/dev/null 2>&1; '
                .. 'else echo "No headless browser (chromium or google-chrome) found" >&2; exit 1; fi; '
                .. 'aglow icat "$shot"; echo ""; printf "Preview of %s. Press Enter to close." "$1"; read -r _'
        or 'aglow icat "$1"; echo ""; printf "Preview of %s. Press Enter to close." "$1"; read -r _'
    return {
        afterglow.overlay(target, { "sh", "-c", sh, "_", src }, {
            cwd = cwd,
            title = "Preview · " .. st.truncate(src, 48),
            width = "85%",
            height = "85%",
            position = "center",
            border = true,
            capture = "none",
        }),
    }
end

function script.run_command(command, ev)
    local target = commandPane(ev)
    local out = {}

    if command == "menu" then
        if not target then
            return fail(ev, NoPane)
        end
        endModes()
        appendAll(out, fleetMenu.open(menuState, target))
        return redraw(out, ev.terminal, true)
    elseif command == "toggle-sidebar" then
        return toggleCommand(ev, target, "sidebar", "sidebar")
    elseif command == "toggle-topbar" then
        return toggleCommand(ev, target, "topbar", "top bar")
    elseif command == "toggle-footer" then
        return toggleCommand(ev, target, "footer", "footer")
    elseif command == "toggle-headers" then
        return toggleCommand(ev, target, "pane_headers", "pane headers")
    elseif command == "next-attention" then
        appendAll(out, (jumpAttentionOrAttach(ev.terminal, false)))
        return redraw(out, ev.terminal, true)
    elseif command == "triage" then
        fleetMenu.close(menuState)
        appendAll(out, (jumpAttentionOrAttach(ev.terminal, true)))
        return redraw(out, ev.terminal, true)
    elseif command == "overview" then
        if not target then
            return fail(ev, NoPane)
        end
        fleetMenu.close(menuState)
        local effects, freshTerm = overviewMod.open(overviewState, target, ev.terminal, keybinds, config)
        appendAll(out, effects)
        -- Without a result, the overview did not open: the draw timer brings a new snapshot.
        return redraw(out, freshTerm, true)
    elseif command == "diff" then
        if not target then
            return fail(ev, NoPane)
        end
        local overlay, problem = triageMod.diffOverlay(target)
        if not overlay then
            return fail(ev, problem or "no diff")
        end
        return overlay
    elseif command == "spawn" then
        if not target then
            return fail(ev, NoPane)
        end
        local err = runSpawn(out, target)
        if err then
            appendAll(out, fail(ev, err))
        end
        return out
    elseif command == "spawn-worker" then
        return spawnWorker(ev, target)
    elseif command == "render-preview" then
        return renderPreview(ev, target)
    elseif command == "notify-done" then
        if not target then
            return fail(ev, NoPane)
        end
        local msg = #ev.args > 0 and table.concat(ev.args, " ") or "Ready for review"
        local changed, nextState = st.setState(panesMeta, target.id, "done", msg, tick, target.focused, "agent")
        if changed then
            pulseFor(out, target, nextState)
        end
        add(out, afterglow.notify(st.truncate(st.paneLabel(target, panesMeta[target.id], ev.terminal), 48), st.cleanText(msg), target))
        add(out, afterglow.output(ev, "done\n"))
        return redraw(out, ev.terminal, true)
    elseif command == "report" then
        local state = st.validState(ev.args[1])
        if not state then
            return fail(ev, "usage: report <working|blocked|done|error|idle> [MESSAGE]", 2)
        end
        if not target then
            return fail(ev, NoPane)
        end
        local msg = argsFrom(ev.args, 2)
        local changed, nextState = st.setState(panesMeta, target.id, state, msg ~= "" and msg or nil, tick, target.focused, "agent")
        if changed then
            pulseFor(out, target, nextState)
        end
        add(out, afterglow.output(ev, nextState .. "\n"))
        return redraw(out, ev.terminal, true)
    elseif command == "subagent" then
        if not target then
            return fail(ev, NoPane)
        end
        return subagentCommand(ev, target)
    elseif command == "attach" then
        local sessName = ev.args[1]
        if not sessName or sessName == "" then
            return fail(ev, "usage: attach SESSION", 2)
        end
        local _, err = afterglow.await(afterglow.mux_attach(sessName))
        if err then
            return fail(ev, err.message or "could not attach the session")
        end
        return nil
    elseif command == "use-shaders" then
        if not target then
            return fail(ev, NoPane)
        end
        return afterglow.action(target, "use_package_shaders")
    end

    return fail(ev, "unknown command: " .. tostring(command), 2)
end

return script
