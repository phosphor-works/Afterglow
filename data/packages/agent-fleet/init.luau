-- SPDX-FileCopyrightText: 2026 Phosphor Works Team
-- SPDX-License-Identifier: GPL-3.0-or-later

-- Agent Fleet shows the agents that run in panes and in mux sessions: a
-- worktree-grouped left sidebar, a right Changes/PR/Worktrees inspector, a top
-- bar, a footer and a header on each pane. Key modes triage agents and drive
-- the pane overview, dialogs start agents (including agy and parallel fan-out)
-- in Git worktrees, an interactive diff overlay sends inline review comments
-- back to agents, and signals give each pane's state to the rim shader pack.
local st = require("state")
local gitMod = require("git")
local wtMod = require("worktree")
local sidebar = require("sidebar")
local inspector = require("inspector")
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
    sidebar_mode = "worktree",
    inspector = true,
    inspector_width = 32,
    inspector_tab = "changes",
    topbar = true,
    footer = true,
    pane_headers = true,
    git = true,
    git_refresh_seconds = 15,
    diff_base = "",
    diff_side_by_side = false,
    pr_status = true,
    pr_refresh_seconds = 60,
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
    default_agent = "",
    agents = {},
    worktree_dir = ".worktrees",
    worktree_setup_cmd = "",
    review_submit_mode = "ask",
}
local Ranges: { [string]: { number } } = {
    sidebar_width = { 18, 80 },
    inspector_width = { 20, 80 },
    git_refresh_seconds = { 5, 300 },
    pr_refresh_seconds = { 15, 600 },
    port_poll_seconds = { 5, 120 },
    subagent_scan_seconds = { 2, 30 },
    signal_channel = { 0, 7 },
}
local MaxTextOption: { [string]: number } = {
    leader_label = 16,
    approve_text = 64,
    deny_text = 64,
    diff_base = 64,
    default_agent = 64,
    worktree_dir = 128,
    worktree_setup_cmd = 256,
}
local EnumOptions: { [string]: { [string]: boolean } } = {
    sidebar_mode = { worktree = true, window = true },
    inspector_tab = { changes = true, pr = true, worktrees = true },
    review_submit_mode = { ask = true, submit = true, paste = true },
}
local NoControlText: { [string]: boolean } = {
    leader_label = true,
    diff_base = true,
    default_agent = true,
    worktree_dir = true,
    worktree_setup_cmd = true,
}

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
        elseif type(default) == "table" then
            out[key] = if type(v) == "table" then v else {}
        elseif EnumOptions[key] then
            out[key] = if type(v) == "string" and EnumOptions[key][v] then v else default
        else
            local ok = type(v) == "string" and #v <= (MaxTextOption[key] or 64)
            if ok and NoControlText[key] and string.find(v, "%c") then
                ok = false
            end
            out[key] = if ok then v else default
        end
    end
    return out
end

local config: { [string]: any } = normalizeConfig(nil)
local keybinds: { leader: string, commands: { [string]: { string } } } = { leader = "", commands = {} }
local packageAssets: { [string]: string } = {}
local packageHome: string = ""
local persisted: { [string]: any } = {}
local stateRevision: number = 0
local saveInFlightTick: number? = nil
local SaveLostTicks = 5
local savePending = false
local saveRetries = 0
local MaxSaveRetries = 2
local tick: number = 0

local sidebarEnabled: boolean = true
local sidebarMode: string = "worktree"
local inspectorEnabled: boolean = true
local topbarEnabled: boolean = true
local footerEnabled: boolean = true
local headersEnabled: boolean = true

local panesMeta: { [number]: st.PaneMeta } = {}
local muxSessions: { st.MuxSession } = {}
local triage = triageMod.new()
local overviewState = overviewMod.new()
local menuState = fleetMenu.new()

-- Per-window UI state (not saved: window IDs restart with Afterglow).
local windowSidebar: { [number]: boolean } = {}
local windowInspector: { [number]: boolean } = {}
local windowInspectorTab: { [number]: string } = {}
local windowInspectorScope: { [number]: string } = {}
local windowTopbar: { [number]: boolean } = {}
local windowFooter: { [number]: boolean } = {}
local windowHeaders: { [number]: boolean } = {}
local sidebarWidths: { [number]: number } = {}
local inspectorWidths: { [number]: number } = {}
local topbarWidths: { [number]: number } = {}
local footerWidths: { [number]: number } = {}
local sidebarScroll: { [number]: number } = {}
local inspectorScroll: { [number]: number } = {}
local sidebarRefsByWin: { [number]: sidebar.SidebarRefs } = {}
local inspectorRefsByWin: { [number]: inspector.InspectorRefs } = {}
local hovered: { [string]: string? } = {}

local lastDockKey: { [string]: string } = {}
local lastSignal: { [number]: number } = {}
local lastSignalChannel: number = config.signal_channel
local installedAgentsCache: { [string]: boolean }? = nil

------------------------------------------------------------------------------
-- Host effect and dock budgets
local MaxEffectsPerCall = 64
local EffectBudget = 18
local DockBudget = 56
local ReserveEffects = 6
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
local spentEffects = { 0, 0 }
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

local function addBackground(out: { any }, effect: any, reserve: number?): boolean
    if #out >= MaxEffectsPerCall - 8 or not hasRoom(effect.kind, reserve or ReserveEffects) then
        return false
    end
    table.insert(out, effect)
    spend(effect)
    return true
end

local function awaitFresh(effect: any, terminal: any): (any?, any?, any)
    spend(effect)
    local data, err, res = afterglow.await(effect)
    return data, err, (res and res.terminal) or terminal
end

local function fail(ev: any, message: string, code: number?): { any }
    return { afterglow.output_error(ev, message .. "\n"), afterglow.exit(ev, code or 1) }
end

------------------------------------------------------------------------------
-- Docks and caches

local function sidebarOn(winId: number): boolean
    if windowSidebar[winId] ~= nil then
        return windowSidebar[winId]
    end
    return sidebarEnabled
end

local function inspectorOn(winId: number): boolean
    if windowInspector[winId] ~= nil then
        return windowInspector[winId]
    end
    return inspectorEnabled
end

local function inspectorTabFor(winId: number): string
    return windowInspectorTab[winId] or config.inspector_tab or "changes"
end

local function inspectorScopeFor(winId: number): string
    return windowInspectorScope[winId] or "working"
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

local DrawMs = 150
local DrawRepeatMs = 250
local dirty: boolean = false
local drawArmedTick: number? = nil

-- Async caches: cwd -> GitInfo, "repo_root|branch" -> PrInfo
local gitCache: { [string]: gitMod.GitInfo } = {}
local prCache: { [string]: gitMod.PrInfo } = {}
local ghMissing: boolean = false
local jobs: { [string]: number } = {}
local backoffUntil: { [string]: number } = {}
local failures: { [string]: number } = {}
local gitJobCwd: string? = nil
local ghJobKey: string? = nil
local lastPortPoll: number = -999
local subscanQueue: { number } = {}
local lastSubscan: number = -999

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
        local n = (failures[name] or 0) + 1
        failures[name] = n
        backoffUntil[name] = tick + math.min(600, baseSeconds * 2 ^ math.min(n, 8))
    end
end

local function backedOff(name: string): boolean
    return backoffUntil[name] ~= nil and tick < backoffUntil[name]
end

local function prKeyFor(gitInfo: gitMod.GitInfo?): string?
    if not gitInfo or not gitInfo.is_repo or gitInfo.repo_root == "" or gitInfo.label == "" then
        return nil
    end
    if string.sub(gitInfo.label, 1, 1) == "(" then
        return nil
    end
    return gitInfo.repo_root .. "|" .. gitInfo.label
end

local function lookupPr(gitInfo: gitMod.GitInfo?): gitMod.PrInfo?
    local key = prKeyFor(gitInfo)
    return key and prCache[key] or nil
end

local function invalidateGit(cwd: string?, includePr: boolean?)
    if not cwd or cwd == "" then
        return
    end
    local g = gitCache[cwd]
    if g then
        g.tick = -999
        if includePr then
            local key = prKeyFor(g)
            if key and prCache[key] then
                prCache[key].tick = -999
            end
        end
    end
end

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

local function flushSignals(out: { any }, terminal: any, limit: number): boolean
    if lastSignalChannel ~= config.signal_channel then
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

local function flush(out: { any }, terminal: any, limit: number?): number
    local cap = math.min(limit or MaxEffectsPerCall, MaxEffectsPerCall)
    local before = #out
    st.prune(panesMeta, terminal)
    overviewMod.sync(overviewState, terminal)
    local left = flushSignals(out, terminal, cap)

    local liveWin: { [number]: boolean } = {}
    local livePane: { [number]: boolean } = {}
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
            local inspHoverKey = "window:" .. w .. ":fleet_inspector"
            local tbHoverKey = "window:" .. w .. ":fleet_topbar"
            local ftHoverKey = "window:" .. w .. ":fleet_footer"

            local sbSpec = nil
            if sidebarOn(window.id) then
                local offset, refs
                sbSpec, offset, refs = sidebar.build(
                    terminal,
                    window,
                    panesMeta,
                    muxSessions,
                    gitCache,
                    config.sidebar_width,
                    sidebarWidths[window.id],
                    hovered[sbHoverKey],
                    sidebarScroll[window.id] or 0,
                    tick,
                    sidebarMode,
                    prCache
                )
                sidebarScroll[window.id] = offset
                sidebarRefsByWin[window.id] = refs
            else
                sidebarRefsByWin[window.id] = nil
            end

            local inspSpec = nil
            if inspectorOn(window.id) then
                local offset, irefs
                inspSpec, offset, irefs = inspector.build(
                    terminal,
                    window,
                    panesMeta,
                    gitCache,
                    prCache,
                    inspectorTabFor(window.id),
                    inspectorScopeFor(window.id),
                    config.inspector_width,
                    inspectorWidths[window.id],
                    hovered[inspHoverKey],
                    inspectorScroll[window.id] or 0
                )
                inspectorScroll[window.id] = offset
                inspectorRefsByWin[window.id] = irefs
            else
                inspectorRefsByWin[window.id] = nil
            end

            local tbSpec = topbarOn(window.id)
                and topbar.build(
                    terminal,
                    window,
                    panesMeta,
                    muxSessions,
                    hovered[tbHoverKey],
                    mode,
                    topbarWidths[window.id],
                    inspectorOn(window.id)
                )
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
                    config,
                    hovered[inspHoverKey],
                    sidebarRefsByWin[window.id],
                    inspectorRefsByWin[window.id]
                )
            want("w:" .. w .. ":fleet_footer", ftSpec or nil, anchor, "fleet_footer")
            want("w:" .. w .. ":fleet_sidebar", sbSpec, anchor, "fleet_sidebar")
            want("w:" .. w .. ":fleet_inspector", inspSpec, anchor, "fleet_inspector")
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
            local g = pane.cwd and gitCache[pane.cwd] or nil
            local pr = lookupPr(g)
            local hKey = "pane:" .. tostring(pane.id) .. ":fleet_pane"
            spec = paneHeader.build(terminal, pane, panesMeta[pane.id], g, pr, hovered[hKey], tick)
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

    -- Clean up closed windows and panes.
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
    for _, map in ipairs({
        sidebarWidths,
        inspectorWidths,
        topbarWidths,
        footerWidths,
        sidebarScroll,
        inspectorScroll,
        sidebarRefsByWin,
        inspectorRefsByWin,
        windowSidebar,
        windowInspector,
        windowInspectorTab,
        windowInspectorScope,
        windowTopbar,
        windowFooter,
        windowHeaders,
    }) do
        for wid in pairs(map) do
            if not liveWin[wid] then
                map[wid] = nil
            end
        end
    end
    return #out - before
end

local function armDraw(out: { any })
    if drawArmedTick ~= nil and tick - drawArmedTick < 2 then
        return
    end
    if #out < MaxEffectsPerCall and hasRoom("timer") then
        add(out, afterglow.timer("draw", DrawMs, DrawRepeatMs))
        drawArmedTick = tick
    end
end

local function stopDraw(out: { any })
    drawArmedTick = nil
    add(out, afterglow.cancel("draw"))
end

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
-- Background jobs: Git/worktrees, GitHub PR/CI, listening ports, subagents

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

local function maybeStartGit(out: { any }, terminal: any)
    if not config.git or jobRunning("git") or backedOff("git") then
        return
    end
    -- Focused pane first so active worktree changes appear immediately.
    local ordered = table.clone(terminal.panes or {})
    table.sort(ordered, function(a, b)
        if a.focused ~= b.focused then
            return a.focused
        end
        return a.id < b.id
    end)
    for _, pane in ipairs(ordered) do
        if not triageMod.localDirectoryProblem(pane) and pane.cwd ~= "/" then
            local cached = gitCache[pane.cwd]
            local ttl = (cached and not cached.is_repo) and math.max(config.git_refresh_seconds * 4, 60) or config.git_refresh_seconds
            if not cached or (tick - cached.tick) >= ttl then
                local effect = gitMod.probeEffect(packageAssets.git_probe, pane.cwd, config.diff_base)
                if addBackground(out, effect) then
                    jobs.git = tick
                    gitJobCwd = pane.cwd
                end
                return
            end
        end
    end
end

local function maybeStartGh(out: { any }, terminal: any)
    if not config.git or not config.pr_status or ghMissing or not packageAssets.gh_probe then
        return
    end
    if jobRunning("gh") or backedOff("gh") then
        return
    end
    local ordered = table.clone(terminal.panes or {})
    table.sort(ordered, function(a, b)
        if a.focused ~= b.focused then
            return a.focused
        end
        return a.id < b.id
    end)
    for _, pane in ipairs(ordered) do
        local g = pane.cwd and gitCache[pane.cwd] or nil
        local key = prKeyFor(g)
        if g and key then
            local cached = prCache[key]
            local ttl = config.pr_refresh_seconds
            if cached and cached.status == "unavailable" then
                ttl = math.max(ttl * 3, 180)
            end
            if not cached or (tick - cached.tick) >= ttl then
                local cwd = g.wt_root ~= "" and g.wt_root or pane.cwd
                local effect = gitMod.ghStatusEffect(packageAssets.gh_probe, cwd, g.label)
                if addBackground(out, effect) then
                    jobs.gh = tick
                    ghJobKey = key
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

local function isClaudePane(pane: any): boolean
    if pane.shell == "prompt" then
        return false
    end
    local cmd = string.lower(pane.command or "")
    local title = string.lower(pane.title or "")
    return string.find(cmd, "claude", 1, true) ~= nil or string.find(title, "claude", 1, true) ~= nil
end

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

local ToggleNames = { "sidebar", "inspector", "topbar", "footer", "pane_headers" }

local function togglesNow(): { [string]: boolean }
    return {
        sidebar = sidebarEnabled,
        inspector = inspectorEnabled,
        topbar = topbarEnabled,
        footer = footerEnabled,
        pane_headers = headersEnabled,
    }
end

local function saveToggles(out: { any }, again: boolean?)
    if not again then
        saveRetries = 0
    end
    persisted.toggles = togglesNow()
    persisted.sidebar_mode = sidebarMode
    persisted.sidebar_mode_config = config.sidebar_mode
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

local function restoredSidebarMode(): string
    if (persisted.sidebar_mode == "worktree" or persisted.sidebar_mode == "window")
        and persisted.sidebar_mode_config == config.sidebar_mode
    then
        return persisted.sidebar_mode
    end
    return config.sidebar_mode
end

------------------------------------------------------------------------------
-- Toggles, modes, and workflows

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

local function setDock(name: string, terminal: any, winId: number?, value: boolean?): boolean
    local on
    if name == "sidebar" then
        on, sidebarEnabled = toggle(windowSidebar, sidebarOn, sidebarEnabled, terminal, winId, value)
        if not winId or winId == 0 then
            windowSidebar = {}
        end
    elseif name == "inspector" then
        on, inspectorEnabled = toggle(windowInspector, inspectorOn, inspectorEnabled, terminal, winId, value)
        if not winId or winId == 0 then
            windowInspector = {}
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

local function recordSpawned(out: { any }, pane: any, madeList: { spawnMod.Spawned }, err: string?)
    local sessionsStarted = {}
    for _, made in ipairs(madeList or {}) do
        if made.pane_id then
            local meta = st.ensure(panesMeta, made.pane_id, tick)
            meta.agent = made.label
            st.setState(panesMeta, made.pane_id, made.working and "working" or "idle", nil, tick, true, "agent")
            add(out, afterglow.set_title(made.pane_id, made.label))
        elseif made.session then
            table.insert(sessionsStarted, made.session)
        end
    end
    if #sessionsStarted == 1 then
        add(out, afterglow.notify("Agent Fleet", "Started detached session " .. sessionsStarted[1], pane))
    elseif #sessionsStarted > 1 then
        add(out, afterglow.notify("Agent Fleet", "Started detached sessions: " .. table.concat(sessionsStarted, ", "), pane))
    elseif #madeList > 1 then
        add(out, afterglow.notify("Agent Fleet", string.format("Started %d parallel agents in worktrees", #madeList), pane))
    end
    if err then
        add(out, afterglow.notify("Agent Fleet", "Spawn notice: " .. err, pane))
    end
end

local function getInstalledAgents(): { [string]: boolean }
    if not installedAgentsCache then
        installedAgentsCache = spawnMod.detectInstalled(spawnMod.resolveHarnesses(config))
    end
    return installedAgentsCache :: { [string]: boolean }
end

local function runSpawn(out: { any }, pane: any): string?
    local madeList, err = spawnMod.run(pane, muxSessions, config, packageHome, getInstalledAgents())
    recordSpawned(out, pane, madeList, err)
    invalidateGit(pane and pane.cwd, false)
    redraw(out, nil)
    return err
end

local function runSpawnFanout(out: { any }, pane: any): string?
    local madeList, err = spawnMod.runFanout(pane, muxSessions, config, packageHome, getInstalledAgents())
    recordSpawned(out, pane, madeList, err)
    invalidateGit(pane and pane.cwd, false)
    redraw(out, nil)
    return err
end

local function runSpawnInDir(out: { any }, pane: any, dir: string, branchLabel: string?): string?
    local made, err = spawnMod.runInDirectory(pane, dir, branchLabel, muxSessions, config, getInstalledAgents())
    if made then
        recordSpawned(out, pane, { made }, err)
    elseif err then
        add(out, afterglow.notify("Agent Fleet", "Could not spawn agent: " .. err, pane))
    end
    invalidateGit(pane and pane.cwd, false)
    redraw(out, nil)
    return err
end

local function runOpenOrCreatePr(out: { any }, pane: any, cwd: string, prInfo: gitMod.PrInfo?)
    local effects, created = gitMod.openOrCreatePr(pane, cwd, prInfo)
    appendAll(out, effects)
    if created then
        invalidateGit(cwd, true)
    end
end

-- Opens the interactive Diff & Review TUI and handles any returned review
-- comments or PR action.
local function runDiff(
    out: { any },
    pane: any,
    terminal: any,
    modeOverride: string?,
    fileOverride: string?
): string?
    local mode = modeOverride or (pane and inspectorScopeFor(pane.window)) or "working"
    local opts: triageMod.DiffOptions = {
        script_path = packageAssets.diff_review,
        mode = mode,
        file = fileOverride,
        base = config.diff_base,
        side_by_side = config.diff_side_by_side,
        submit_mode = config.review_submit_mode,
        pane_label = pane and st.paneLabel(pane, panesMeta[pane.id], terminal) or nil,
    }
    local overlay, problem = triageMod.diffOverlay(pane, opts)
    if not overlay then
        add(out, afterglow.notify("Agent Fleet", problem or "No diff", pane))
        return problem or "No diff"
    end
    local data, _, fresh = awaitFresh(overlay, terminal)
    invalidateGit(pane and pane.cwd, false)
    local resultEffects, followUp = triageMod.applyDiffResult(pane.id, data and data.stdout, fresh)
    appendAll(out, resultEffects)
    if followUp == "open_pr" then
        local target = afterglow.panes(fresh, "pane", pane.id)[1] or pane
        local g = target.cwd and gitCache[target.cwd] or nil
        runOpenOrCreatePr(out, target, target.cwd, lookupPr(g))
    end
    redraw(out, fresh, true)
    return nil
end

local function createWorktreeAndSpawn(out: { any }, anchor: any, sampleCwd: string)
    local branchRes = afterglow.await(afterglow.prompt(anchor, "Branch of the new worktree", "feat/"))
    local branch = branchRes and type(branchRes.text) == "string" and (string.match(branchRes.text, "^%s*(.-)%s*$") or "") or ""
    if branch == "" then
        return
    end
    local baseBranches = wtMod.listBaseBranches(sampleCwd)
    local baseBranch: string? = nil
    if #baseBranches > 1 then
        local baseItems = {}
        for _, b in ipairs(baseBranches) do
            table.insert(baseItems, { id = b, title = b == "HEAD" and "HEAD (current commit)" or b })
        end
        local picked = afterglow.await(afterglow.select(anchor, "Base branch for " .. st.truncate(branch, 32), baseItems))
        if not picked then
            return
        end
        baseBranch = picked.id
    end
    local wtPath, wtErr = wtMod.create(
        sampleCwd,
        branch,
        baseBranch,
        config.worktree_dir,
        config.worktree_setup_cmd,
        packageHome
    )
    if not wtPath then
        add(out, afterglow.notify("Agent Fleet", "Could not create worktree: " .. (wtErr or "git failed"), anchor))
        return
    end
    if wtErr then
        add(out, afterglow.notify("Agent Fleet", wtErr, anchor))
    end
    invalidateGit(sampleCwd, false)
    runSpawnInDir(out, anchor, wtPath, branch)
end

local function worktreeContextMenu(
    out: { any },
    anchor: any,
    wtPath: string,
    branch: string,
    isMain: boolean,
    paneId: number?,
    terminal: any
)
    local items = {}
    if paneId then
        table.insert(items, { id = "focus", title = "Focus Pane" })
    end
    table.insert(items, { id = "spawn", title = "Spawn Agent Here…" })
    table.insert(items, { id = "shell", title = "Open Shell Tab Here" })
    table.insert(items, { id = "diff", title = "Show Git Diff" })
    if not isMain then
        table.insert(items, { separator = true })
        table.insert(items, { id = "remove", title = "Remove Worktree…" })
    end
    local choice, _, fresh = awaitFresh(afterglow.menu(anchor, items), terminal)
    if not choice then
        return
    end
    if choice.id == "focus" and paneId then
        local target = afterglow.panes(fresh, "pane", paneId)[1]
        if target then
            add(out, afterglow.focus(target))
        end
    elseif choice.id == "spawn" then
        runSpawnInDir(out, anchor, wtPath, branch)
    elseif choice.id == "shell" then
        add(out, afterglow.new_tab(anchor, wtPath))
    elseif choice.id == "diff" then
        local fakePane = table.clone(anchor)
        fakePane.cwd = wtPath
        runDiff(out, fakePane, fresh)
    elseif choice.id == "remove" then
        local ok, msg, closeEffs = wtMod.remove(anchor, wtPath, branch, fresh)
        appendAll(out, closeEffs)
        if msg then
            add(out, afterglow.notify("Agent Fleet", msg, anchor))
        end
        if ok then
            invalidateGit(anchor.cwd, false)
            redraw(out, nil)
        end
    end
end

local function runWorktreeManager(out: { any }, pane: any, terminal: any): string?
    local problem = triageMod.localDirectoryProblem(pane)
    if problem then
        add(out, afterglow.notify("Agent Fleet", problem, pane))
        return problem
    end
    local wts, err = wtMod.listWorktrees(pane.cwd)
    if err then
        add(out, afterglow.notify("Agent Fleet", err, pane))
        return err
    end
    local items = {
        { id = "__new__", title = "+ Create new worktree…" },
        { id = "__fanout__", title = "⚡ Parallel fan-out across worktrees…" },
    }
    for idx, wt in ipairs(wts) do
        if not wt.bare then
            local openPanes = wtMod.panesInWorktree(terminal, wt.path)
            local status = #openPanes > 0 and string.format("%d pane%s", #openPanes, #openPanes == 1 and "" or "s") or "idle"
            local mainTag = wt.is_main and " [main]" or ""
            table.insert(items, {
                id = "wt:" .. tostring(idx),
                title = "⎇ " .. wt.branch .. mainTag .. " · " .. status .. " · " .. st.truncate(st.basename(wt.path), 24),
            })
        end
    end
    local picked, _, fresh = awaitFresh(afterglow.select(pane, "Git Worktrees", items), terminal)
    if not picked then
        return nil
    end
    if picked.id == "__new__" then
        createWorktreeAndSpawn(out, pane, pane.cwd)
        return nil
    elseif picked.id == "__fanout__" then
        return runSpawnFanout(out, pane)
    end
    local idx = tonumber(string.match(picked.id, "^wt:(%d+)$") or "")
    local wt = idx and wts[idx]
    if not wt then
        return nil
    end
    local openPanes = wtMod.panesInWorktree(fresh, wt.path)
    local actItems = {}
    if #openPanes > 0 then
        table.insert(actItems, { id = "focus", title = "Focus active pane in " .. wt.branch })
    end
    table.insert(actItems, { id = "spawn", title = "Spawn agent in " .. wt.branch .. "…" })
    table.insert(actItems, { id = "shell", title = "Open shell tab in " .. wt.branch })
    table.insert(actItems, { id = "diff", title = "Review Git diff of " .. wt.branch })
    if not wt.is_main then
        table.insert(actItems, { id = "remove", title = "Remove worktree " .. wt.branch .. "…" })
    end
    local act, _, after = awaitFresh(afterglow.select(pane, "Worktree · " .. wt.branch, actItems), fresh)
    if not act then
        return nil
    end
    if act.id == "focus" and openPanes[1] then
        add(out, afterglow.focus(openPanes[1]))
    elseif act.id == "spawn" then
        runSpawnInDir(out, pane, wt.path, wt.branch)
    elseif act.id == "shell" then
        add(out, afterglow.new_tab(pane, wt.path))
    elseif act.id == "diff" then
        local fake = table.clone(pane)
        fake.cwd = wt.path
        runDiff(out, fake, after)
    elseif act.id == "remove" then
        local ok, msg, closeEffs = wtMod.remove(pane, wt.path, wt.branch, after)
        appendAll(out, closeEffs)
        if msg then
            add(out, afterglow.notify("Agent Fleet", msg, pane))
        end
        if ok then
            invalidateGit(pane.cwd, false)
            redraw(out, nil)
        end
    end
    return nil
end

local function runGitActions(out: { any }, pane: any, terminal: any): string?
    local problem = triageMod.localDirectoryProblem(pane)
    if problem then
        add(out, afterglow.notify("Agent Fleet", problem, pane))
        return problem
    end
    local g = gitCache[pane.cwd]
    local pr = lookupPr(g)
    local items = {
        { id = "diff", title = "Open interactive Diff & Review…" },
        { id = "stage-all", title = "Stage all changes (git add -A)" },
        { id = "unstage-all", title = "Unstage all changes (git reset HEAD)" },
        { id = "commit", title = "Commit staged changes…" },
        { id = "push", title = "Push branch to origin" },
        { id = "pr", title = (pr and pr.status == "ok") and ("Open PR #" .. tostring(pr.number) .. " in browser") or "Create Pull Request…" },
        { id = "send-ci", title = "Send failing CI logs to agent…" },
        { id = "send-comments", title = "Send unresolved PR comments to agent…" },
    }
    local choice, _, fresh = awaitFresh(afterglow.select(pane, "Git & PR Actions", items), terminal)
    if not choice then
        return nil
    end
    local cwd = (g and g.wt_root ~= "" and g.wt_root) or pane.cwd
    local branch = g and g.label or nil
    if choice.id == "diff" then
        return runDiff(out, pane, fresh)
    elseif choice.id == "stage-all" then
        local ok, msg = gitMod.stageAll(cwd)
        add(out, afterglow.notify("Agent Fleet", ok and "Staged all changes" or ("Stage failed: " .. msg), pane))
        invalidateGit(pane.cwd, false)
    elseif choice.id == "unstage-all" then
        local ok, msg = gitMod.unstageAll(cwd)
        add(out, afterglow.notify("Agent Fleet", ok and "Unstaged all changes" or ("Unstage failed: " .. msg), pane))
        invalidateGit(pane.cwd, false)
    elseif choice.id == "commit" then
        local ok, msg = gitMod.commitPrompt(pane, cwd)
        if msg then
            add(out, afterglow.notify("Agent Fleet", ok and ("Committed: " .. msg) or ("Commit failed: " .. msg), pane))
        end
        if ok then
            invalidateGit(pane.cwd, true)
        end
    elseif choice.id == "push" then
        local ok, msg = gitMod.pushBranch(cwd)
        add(out, afterglow.notify("Agent Fleet", ok and "Pushed branch to origin" or ("Push failed: " .. msg), pane))
        invalidateGit(pane.cwd, true)
    elseif choice.id == "pr" then
        runOpenOrCreatePr(out, pane, cwd, pr)
    elseif choice.id == "send-ci" then
        local effs, err = gitMod.sendGhFeedbackToPane(pane, packageAssets.gh_probe, "failed-logs", cwd, branch, nil, config.review_submit_mode)
        appendAll(out, effs)
        if err then
            add(out, afterglow.notify("Agent Fleet", err, pane))
        end
    elseif choice.id == "send-comments" then
        local effs, err = gitMod.sendGhFeedbackToPane(pane, packageAssets.gh_probe, "pr-comments", cwd, branch, nil, config.review_submit_mode)
        appendAll(out, effs)
        if err then
            add(out, afterglow.notify("Agent Fleet", err, pane))
        end
    end
    redraw(out, nil)
    return nil
end

local function runPrFeedback(out: { any }, pane: any, terminal: any): string?
    local problem = triageMod.localDirectoryProblem(pane)
    if problem then
        add(out, afterglow.notify("Agent Fleet", problem, pane))
        return problem
    end
    local g = gitCache[pane.cwd]
    local cwd = (g and g.wt_root ~= "" and g.wt_root) or pane.cwd
    local branch = g and g.label or nil
    local choice = afterglow.await(afterglow.select(pane, "Send GitHub PR feedback to agent", {
        { id = "failed-logs", title = "Send failing CI check logs to agent" },
        { id = "pr-comments", title = "Send unresolved PR review comments to agent" },
    }))
    if not choice then
        return nil
    end
    local effs, err = gitMod.sendGhFeedbackToPane(pane, packageAssets.gh_probe, choice.id, cwd, branch, nil, config.review_submit_mode)
    appendAll(out, effs)
    if err then
        add(out, afterglow.notify("Agent Fleet", err, pane))
        return err
    end
    return nil
end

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
    packageAssets = (ev.package and type(ev.package.assets) == "table") and ev.package.assets or {}
    packageHome = (ev.package and type(ev.package.home) == "string") and ev.package.home or ""
    persisted = (ev.storage and type(ev.storage.value) == "table") and ev.storage.value or {}
    stateRevision = (ev.storage and ev.storage.revision) or 0

    sidebarEnabled = restoredToggle("sidebar")
    sidebarMode = restoredSidebarMode()
    inspectorEnabled = restoredToggle("inspector")
    topbarEnabled = restoredToggle("topbar")
    footerEnabled = restoredToggle("footer")
    headersEnabled = restoredToggle("pane_headers")

    for _, pane in ipairs(ev.terminal.panes) do
        local initialState, initialText = st.initialPaneState(pane)
        st.setState(panesMeta, pane.id, initialState, initialText, tick, pane.focused, "agent")
    end
    st.restoreSubagents(panesMeta, persisted.subagents, ev.terminal, tick)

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
    persisted.sidebar_mode = sidebarMode
    persisted.sidebar_mode_config = config.sidebar_mode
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
        installedAgentsCache = nil
    end
    if type(ev.keybinds) == "table" then
        keybinds = ev.keybinds
    end
    if config.sidebar ~= prev.sidebar then
        setDock("sidebar", ev.terminal, nil, config.sidebar)
    end
    if config.sidebar_mode ~= prev.sidebar_mode then
        sidebarMode = config.sidebar_mode
    end
    if config.inspector ~= prev.inspector then
        setDock("inspector", ev.terminal, nil, config.inspector)
    end
    if config.inspector_tab ~= prev.inspector_tab then
        windowInspectorTab = {}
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
    if config.git ~= prev.git or config.ports ~= prev.ports or config.subagent_scan ~= prev.subagent_scan or config.pr_status ~= prev.pr_status then
        backoffUntil = {}
        failures = {}
        ghMissing = false
    end
    if config.diff_base ~= prev.diff_base then
        for _, g in pairs(gitCache) do
            g.tick = -999
        end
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
    if not ev.open and overviewState.active and overviewState.window_id == ev.window then
        overviewMod.reset(overviewState)
    end
    return redraw({}, ev.terminal)
end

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
        if meta.source == "shell" and (meta.state == "error" or meta.state == "blocked" or meta.state == "done") then
            st.setState(panesMeta, ev.pane.id, "idle", nil, tick, true, "shell")
        end
    end
    -- Reset inspector scroll when switching to a pane with a different cwd.
    if ev.pane and ev.pane.window then
        inspectorScroll[ev.pane.window] = 0
    end
    return redraw({}, ev.terminal, true)
end

function script.on_title(ev)
    return redraw({}, ev.terminal)
end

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
    if state == "done" and ev.pane and ev.pane.cwd then
        invalidateGit(ev.pane.cwd, false)
    end
    return stateChanged(ev, changed, nextState)
end

function script.on_command_started(ev)
    local entry = st.ensure(panesMeta, ev.pane.id, tick)
    local agentAttention = entry.source == "agent" and (entry.state == "blocked" or entry.state == "error")
    if not agentAttention and not st.isInteractiveCommand(ev.command) then
        local changed, nextState = st.setState(panesMeta, ev.pane.id, "working", ev.command, tick, ev.pane.focused, "shell")
        return stateChanged(ev, changed, nextState)
    end
    return redraw({}, ev.terminal)
end

function script.on_command_finished(ev)
    if ev.pane.cwd then
        local cmd = string.lower(ev.command or "")
        local touchPr = string.find(cmd, "gh%s+pr") ~= nil or string.find(cmd, "git%s+push") ~= nil
        invalidateGit(ev.pane.cwd, touchPr)
    end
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
        if ev.pane and ev.pane.cwd then
            invalidateGit(ev.pane.cwd, true)
        end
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

local function pruneGitAndPrCache(terminal: any)
    local usedCwd: { [string]: boolean } = {}
    local usedPr: { [string]: boolean } = {}
    for _, pane in ipairs(terminal.panes) do
        if pane.cwd then
            usedCwd[pane.cwd] = true
            local g = gitCache[pane.cwd]
            if g then
                if g.wt_root ~= "" then
                    usedCwd[g.wt_root] = true
                end
                local key = prKeyFor(g)
                if key then
                    usedPr[key] = true
                end
            end
        end
    end
    for cwd in pairs(gitCache) do
        if not usedCwd[cwd] then
            gitCache[cwd] = nil
        end
    end
    for key in pairs(prCache) do
        if not usedPr[key] then
            prCache[key] = nil
        end
    end
end

function script.on_timer(ev)
    if ev.name == "draw" then
        local out = {}
        if not dirty then
            stopDraw(out)
            return out
        end
        drawArmedTick = tick
        flush(out, ev.terminal)
        return out
    end

    if ev.name == "tick" then
        tick += 1
        spentEffects = { 0, spentEffects[1] }
        spentDocks = { 0, spentDocks[1] }
        st.expireSubagents(panesMeta, tick)
        pruneGitAndPrCache(ev.terminal)
        local out = {}
        if saveInFlightTick ~= nil and tick - saveInFlightTick >= SaveLostTicks then
            saveInFlightTick = nil
            if savePending then
                savePending = false
                saveToggles(out)
            end
        end
        flush(out, ev.terminal)
        maybeStartGit(out, ev.terminal)
        maybeStartGh(out, ev.terminal)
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
    if id == "git-probe" then
        jobEnded("git", ev.ok, config.git_refresh_seconds)
        local cwd = gitJobCwd
        gitJobCwd = nil
        if cwd then
            if ev.ok and ev.data and type(ev.data.stdout) == "string" then
                local parsed = gitMod.parseGitProbe(ev.data.stdout, tick)
                gitCache[cwd] = parsed
                if parsed.is_repo and parsed.wt_root ~= "" and parsed.wt_root ~= cwd then
                    gitCache[parsed.wt_root] = parsed
                end
            else
                gitCache[cwd] = gitMod.emptyGitInfo(tick)
            end
        end
    elseif id == "git-branch" then
        jobEnded("git", ev.ok or (ev.error and ev.error.code == "process_failed") or false, 15)
        local cwd = gitJobCwd
        gitJobCwd = nil
        if cwd then
            local branch = ""
            if ev.ok and ev.data and type(ev.data.stdout) == "string" then
                branch = st.cleanText(string.match(ev.data.stdout, "^%s*(.-)%s*$") or "", 128)
            end
            local info = gitMod.emptyGitInfo(tick)
            info.is_repo = branch ~= ""
            info.label = branch
            info.wt_root = cwd
            info.repo_root = cwd
            info.repo_name = st.basename(cwd)
            gitCache[cwd] = info
            if branch ~= "" then
                local effect = afterglow.exec(
                    "git-stat",
                    gitMod.gitCommand(cwd, { "diff", "--no-ext-diff", "--no-textconv", "--shortstat" }),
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
    elseif id == "gh-status" then
        jobEnded("gh", ev.ok, config.pr_refresh_seconds)
        local key = ghJobKey
        ghJobKey = nil
        if key and ev.ok and ev.data and type(ev.data.stdout) == "string" then
            local parsed = gitMod.parseGhProbe(ev.data.stdout, tick)
            if parsed.status == "nogh" then
                ghMissing = true
            end
            prCache[key] = parsed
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
        elseif ev.dock == "fleet_inspector" and inspectorWidths[ev.window] ~= ev.cols then
            inspectorWidths[ev.window] = ev.cols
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
    if ev.scope == "window" and ev.dock == "fleet_sidebar" then
        local cur = sidebarScroll[ev.window] or 0
        if ev.direction == "down" then
            sidebarScroll[ev.window] = cur + ev.steps
        elseif ev.direction == "up" then
            sidebarScroll[ev.window] = math.max(0, cur - ev.steps)
        end
        return redraw({}, ev.terminal, true)
    elseif ev.scope == "window" and ev.dock == "fleet_inspector" then
        local cur = inspectorScroll[ev.window] or 0
        if ev.direction == "down" then
            inspectorScroll[ev.window] = cur + ev.steps
        elseif ev.direction == "up" then
            inspectorScroll[ev.window] = math.max(0, cur - ev.steps)
        end
        return redraw({}, ev.terminal, true)
    end
    return nil
end

function script.on_dock_drag(ev)
    if ev.dock == "fleet_sidebar" and ev.scope == "window" and ev.phase == "end" and ev.item and ev.over then
        local srcId = tonumber(string.match(ev.item, "^pane:(%d+)$") or "")
        local dstId = tonumber(string.match(ev.over, "^pane:(%d+)$") or "")
        if srcId and dstId and srcId ~= dstId then
            return afterglow.move_pane(srcId, dstId, "right")
        end
    end
    return nil
end

local function commandKey(command: string): string?
    local chords = keybinds.commands[command]
    return if type(chords) == "table" and type(chords[1]) == "string" then chords[1] else nil
end

local function paneContextMenu(anchor: any, targetPane: any, terminal: any): { any }?
    local items = {
        { id = "focus", title = "Focus Pane" },
        { id = "diff", title = "Show Git Diff & Review", shortcut = commandKey("diff") },
        { id = "git-actions", title = "Git & PR Actions…" },
        { id = "worktrees", title = "Manage Git Worktrees…" },
        { id = "pr-feedback", title = "Send PR / CI Feedback to Agent…" },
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
    local target = afterglow.panes(fresh, "pane", targetPane.id)[1]
    if not target then
        return nil
    end
    local out = {}
    if choice.id == "focus" then
        add(out, afterglow.focus(target))
    elseif choice.id == "diff" then
        runDiff(out, target, fresh)
    elseif choice.id == "git-actions" then
        runGitActions(out, target, fresh)
    elseif choice.id == "worktrees" then
        runWorktreeManager(out, target, fresh)
    elseif choice.id == "pr-feedback" then
        runPrFeedback(out, target, fresh)
    elseif choice.id == "interrupt" then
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
        local agreed, after = confirm(anchor, "Close the pane " .. label .. "?", "Close pane", fresh)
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
        if confirm(anchor, "End the session " .. name .. "?", "End session", fresh) then
            return afterglow.mux_kill(sessName)
        end
    end
    return nil
end

local function inspectorFileContextMenu(
    out: { any },
    anchor: any,
    fileRef: { entry: gitMod.FileEntry, scope: string, cwd: string },
    terminal: any
)
    local entry = fileRef.entry
    local items = {
        { id = "diff", title = "Open Diff for " .. st.truncate(st.basename(entry.path), 36) },
    }
    if entry.stage == "S" then
        table.insert(items, { id = "unstage", title = "Unstage File" })
    elseif entry.stage == "U" or entry.stage == "?" then
        table.insert(items, { id = "stage", title = "Stage File" })
        table.insert(items, { id = "discard", title = entry.stage == "?" and "Delete Untracked File…" or "Discard Unstaged Changes…" })
    end
    table.insert(items, { separator = true })
    table.insert(items, { id = "copy", title = "Copy Relative Path" })

    local choice, _, fresh = awaitFresh(afterglow.menu(anchor, items), terminal)
    if not choice then
        return
    end
    if choice.id == "diff" then
        runDiff(out, anchor, fresh, fileRef.scope, entry.path)
    elseif choice.id == "stage" then
        local ok, msg = gitMod.stageFile(fileRef.cwd, entry.path)
        add(out, afterglow.notify("Agent Fleet", ok and ("Staged " .. entry.path) or ("Stage failed: " .. msg), anchor))
        invalidateGit(anchor.cwd, false)
        redraw(out, nil)
    elseif choice.id == "unstage" then
        local ok, msg = gitMod.unstageFile(fileRef.cwd, entry.path)
        add(out, afterglow.notify("Agent Fleet", ok and ("Unstaged " .. entry.path) or ("Unstage failed: " .. msg), anchor))
        invalidateGit(anchor.cwd, false)
        redraw(out, nil)
    elseif choice.id == "discard" then
        local ok, msg = gitMod.discardFile(anchor, fileRef.cwd, entry.path, entry.stage == "?")
        if msg then
            add(out, afterglow.notify("Agent Fleet", ok and ("Updated " .. entry.path) or msg, anchor))
        end
        if ok then
            invalidateGit(anchor.cwd, false)
            redraw(out, nil)
        end
    elseif choice.id == "copy" then
        add(out, afterglow.copy(entry.path))
    end
end

function script.on_dock_click(ev)
    local item = ev.item
    if not item then
        return nil
    end

    -- Pane header clicks
    if ev.dock == "fleet_pane" and ev.scope == "pane" and ev.pane then
        if item == "focus" then
            return afterglow.focus(ev.pane)
        elseif item == "diff" then
            local out = {}
            runDiff(out, ev.pane, ev.terminal)
            return out
        elseif item == "close" then
            return afterglow.close(ev.pane)
        end
        return nil
    end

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
        if endModes() then
            afterglow.await(afterglow.end_key_mode())
        end
        runDiff(out, ev.pane, ev.terminal)
        return out
    elseif item == "open_worktrees" and ev.pane then
        if endModes() then
            afterglow.await(afterglow.end_key_mode())
        end
        runWorktreeManager(out, ev.pane, ev.terminal)
        return out
    elseif item == "open_git_actions" and ev.pane then
        if endModes() then
            afterglow.await(afterglow.end_key_mode())
        end
        runGitActions(out, ev.pane, ev.terminal)
        return out
    elseif item == "open_pr_feedback" and ev.pane then
        if endModes() then
            afterglow.await(afterglow.end_key_mode())
        end
        runPrFeedback(out, ev.pane, ev.terminal)
        return out
    elseif item == "toggle_sidebar" or item == "hide_sidebar" or item == "toggle_inspector" or item == "hide_inspector" or item == "hide_footer" then
        leaveModes()
        if item == "toggle_sidebar" then
            setDock("sidebar", ev.terminal, ev.window, nil)
        elseif item == "hide_sidebar" then
            setDock("sidebar", ev.terminal, ev.window, false)
        elseif item == "toggle_inspector" then
            setDock("inspector", ev.terminal, ev.window, nil)
        elseif item == "hide_inspector" then
            setDock("inspector", ev.terminal, ev.window, false)
        else
            setDock("footer", ev.terminal, ev.window, false)
        end
        saveToggles(out)
        return redraw(out, ev.terminal, true)
    elseif item == "toggle_sidebar_mode" then
        leaveModes()
        sidebarMode = sidebarMode == "worktree" and "window" or "worktree"
        sidebarScroll[ev.window] = 0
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
    elseif item == "spawn_fanout" and ev.pane then
        if endModes() then
            afterglow.await(afterglow.end_key_mode())
        end
        runSpawnFanout(out, ev.pane)
        return out
    elseif item == "next_attention" then
        leaveModes()
        appendAll(out, (jumpAttentionOrAttach(ev.terminal, false)))
        return redraw(out, ev.terminal, true)
    elseif item == "open_triage" then
        local wasMenu = menuState.active
        fleetMenu.close(menuState)
        local effects, jumped = jumpAttentionOrAttach(ev.terminal, true)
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

    -- Right inspector actions
    local inspTab = string.match(item, "^insp_tab:(%a+)$")
    if inspTab and (inspTab == "changes" or inspTab == "pr" or inspTab == "worktrees") then
        windowInspectorTab[ev.window] = inspTab
        inspectorScroll[ev.window] = 0
        if inspTab == "pr" and ev.pane and ev.pane.cwd then
            maybeStartGh(out, ev.terminal)
        end
        return redraw(out, ev.terminal, true)
    end
    local inspScope = string.match(item, "^insp_scope:(%a+)$")
    if inspScope and (inspScope == "working" or inspScope == "branch") then
        windowInspectorScope[ev.window] = inspScope
        inspectorScroll[ev.window] = 0
        return redraw(out, ev.terminal, true)
    end
    if item == "insp_refresh" then
        ghMissing = false
        backoffUntil = {}
        failures = {}
        if ev.pane and ev.pane.cwd then
            invalidateGit(ev.pane.cwd, true)
        end
        maybeStartGit(out, ev.terminal)
        maybeStartGh(out, ev.terminal)
        return redraw(out, ev.terminal, true)
    elseif item == "git_stage_all" and ev.pane and ev.pane.cwd then
        local ok, msg = gitMod.stageAll(ev.pane.cwd)
        add(out, afterglow.notify("Agent Fleet", ok and "Staged all changes" or ("Stage failed: " .. msg), ev.pane))
        invalidateGit(ev.pane.cwd, false)
        return redraw(out, nil)
    elseif item == "git_commit" and ev.pane and ev.pane.cwd then
        local ok, msg = gitMod.commitPrompt(ev.pane, ev.pane.cwd)
        if msg then
            add(out, afterglow.notify("Agent Fleet", ok and ("Committed: " .. msg) or ("Commit failed: " .. msg), ev.pane))
        end
        if ok then
            invalidateGit(ev.pane.cwd, true)
        end
        return redraw(out, nil)
    elseif item == "git_push" and ev.pane and ev.pane.cwd then
        local ok, msg = gitMod.pushBranch(ev.pane.cwd)
        add(out, afterglow.notify("Agent Fleet", ok and "Pushed branch to origin" or ("Push failed: " .. msg), ev.pane))
        invalidateGit(ev.pane.cwd, true)
        return redraw(out, nil)
    elseif (item == "insp_pr_open" or item == "insp_pr_create") and ev.pane and ev.pane.cwd then
        local g = gitCache[ev.pane.cwd]
        local cwd = (g and g.wt_root ~= "" and g.wt_root) or ev.pane.cwd
        runOpenOrCreatePr(out, ev.pane, cwd, lookupPr(g))
        return redraw(out, nil)
    elseif item == "insp_send_ci" and ev.pane and ev.pane.cwd then
        local g = gitCache[ev.pane.cwd]
        local cwd = (g and g.wt_root ~= "" and g.wt_root) or ev.pane.cwd
        local effs, err = gitMod.sendGhFeedbackToPane(ev.pane, packageAssets.gh_probe, "failed-logs", cwd, g and g.label or nil, nil, config.review_submit_mode)
        appendAll(out, effs)
        if err then
            add(out, afterglow.notify("Agent Fleet", err, ev.pane))
        end
        return out
    elseif item == "insp_send_comments" and ev.pane and ev.pane.cwd then
        local g = gitCache[ev.pane.cwd]
        local cwd = (g and g.wt_root ~= "" and g.wt_root) or ev.pane.cwd
        local effs, err = gitMod.sendGhFeedbackToPane(ev.pane, packageAssets.gh_probe, "pr-comments", cwd, g and g.label or nil, nil, config.review_submit_mode)
        appendAll(out, effs)
        if err then
            add(out, afterglow.notify("Agent Fleet", err, ev.pane))
        end
        return out
    elseif item == "insp_wt_new" and ev.pane and ev.pane.cwd then
        createWorktreeAndSpawn(out, ev.pane, ev.pane.cwd)
        return out
    end

    -- Inspector file, check, and worktree rows
    local irefs = inspectorRefsByWin[ev.window]
    if irefs and ev.pane then
        local fIdx = tonumber(string.match(item, "^ifile:(%d+)$") or "")
        if fIdx and irefs.files[fIdx] then
            local fref = irefs.files[fIdx]
            if ev.button == "right" then
                inspectorFileContextMenu(out, ev.pane, fref, ev.terminal)
                return out
            end
            runDiff(out, ev.pane, ev.terminal, fref.scope, fref.entry.path)
            return out
        end
        local cIdx = tonumber(string.match(item, "^ichk:(%d+)$") or "")
        if cIdx and irefs.checks[cIdx] then
            local chk = irefs.checks[cIdx]
            local g = ev.pane.cwd and gitCache[ev.pane.cwd] or nil
            local cwd = (g and g.wt_root ~= "" and g.wt_root) or ev.pane.cwd
            if ev.button == "right" then
                local mItems = {}
                if chk.bucket == "fail" then
                    table.insert(mItems, { id = "send-logs", title = "Send Failure Logs to Agent" })
                end
                if chk.url ~= "" then
                    table.insert(mItems, { id = "open", title = "Open Check in Browser" })
                end
                if #mItems > 0 then
                    local ch = afterglow.await(afterglow.menu(ev.pane, mItems))
                    if ch and ch.id == "send-logs" then
                        local effs, err = gitMod.sendGhFeedbackToPane(ev.pane, packageAssets.gh_probe, "failed-logs", cwd, g and g.label or nil, chk.name, config.review_submit_mode)
                        appendAll(out, effs)
                        if err then
                            add(out, afterglow.notify("Agent Fleet", err, ev.pane))
                        end
                    elseif ch and ch.id == "open" then
                        add(out, afterglow.open_url(chk.url))
                    end
                end
                return out
            end
            if chk.bucket == "fail" then
                local effs, err = gitMod.sendGhFeedbackToPane(ev.pane, packageAssets.gh_probe, "failed-logs", cwd, g and g.label or nil, chk.name, config.review_submit_mode)
                appendAll(out, effs)
                if err then
                    add(out, afterglow.notify("Agent Fleet", err, ev.pane))
                end
                return out
            elseif chk.url ~= "" then
                return afterglow.open_url(chk.url)
            end
            return nil
        end
        local wIdx = tonumber(string.match(item, "^iwt:(%d+)$") or "")
        if wIdx and irefs.worktrees[wIdx] then
            local wref = irefs.worktrees[wIdx]
            if ev.button == "right" then
                worktreeContextMenu(out, ev.pane, wref.entry.path, wref.entry.branch, wref.entry.is_main, wref.pane_id, ev.terminal)
                return out
            end
            if wref.pane_id then
                local target = afterglow.panes(ev.terminal, "pane", wref.pane_id)[1]
                if target then
                    return afterglow.focus(target)
                end
            end
            runSpawnInDir(out, ev.pane, wref.entry.path, wref.entry.branch)
            return out
        end
    end

    -- Left sidebar worktree and repo-add rows
    local srefs = sidebarRefsByWin[ev.window]
    if srefs and ev.pane then
        local wtH = tonumber(string.match(item, "^wt:(%d+)$") or "")
        if wtH and srefs.worktrees[wtH] then
            local w = srefs.worktrees[wtH]
            if ev.button == "right" then
                worktreeContextMenu(out, ev.pane, w.path, w.branch, w.is_main, w.pane_id, ev.terminal)
                return out
            end
            if w.pane_id then
                local target = afterglow.panes(ev.terminal, "pane", w.pane_id)[1]
                if target then
                    return afterglow.focus(target)
                end
            end
            runSpawnInDir(out, ev.pane, w.path, w.branch)
            return out
        end
        local repoH = tonumber(string.match(item, "^repo_wt:(%d+)$") or "")
        if repoH and srefs.repos[repoH] then
            createWorktreeAndSpawn(out, ev.pane, srefs.repos[repoH].sample_cwd)
            return out
        end
    end

    -- A pane or a subagent in the sidebar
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

    -- A tab in the top bar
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

    -- A detached mux session in the sidebar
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

    local function leaveAndFlush(freshTerm: any): any
        local pre = {}
        flush(pre, freshTerm, 16)
        if #pre > 0 then
            afterglow.await_all(pre)
        end
        return freshTerm
    end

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
    elseif (action == "spawn" or action == "spawn-fanout" or action == "worktrees" or action == "git-actions" or action == "pr-feedback" or action == "diff") and target then
        local _, _, fresh = awaitFresh(afterglow.end_key_mode(), ev.terminal)
        leaveAndFlush(fresh)
        local pane = afterglow.panes(fresh, "pane", target.id)[1]
        if pane then
            if action == "spawn" then
                runSpawn(out, pane)
            elseif action == "spawn-fanout" then
                runSpawnFanout(out, pane)
            elseif action == "worktrees" then
                runWorktreeManager(out, pane, fresh)
            elseif action == "git-actions" then
                runGitActions(out, pane, fresh)
            elseif action == "pr-feedback" then
                runPrFeedback(out, pane, fresh)
            elseif action == "diff" then
                runDiff(out, pane, fresh)
            end
        end
        return out
    elseif action == "toggle-sidebar" or action == "toggle-inspector" or action == "toggle-footer" or action == "toggle-topbar" or action == "toggle-headers" then
        local dockName = ({
            ["toggle-sidebar"] = "sidebar",
            ["toggle-inspector"] = "inspector",
            ["toggle-footer"] = "footer",
            ["toggle-topbar"] = "topbar",
            ["toggle-headers"] = "pane_headers",
        })[action]
        setDock(dockName, ev.terminal, targetWin, nil)
        add(out, afterglow.end_key_mode())
        saveToggles(out)
        return redraw(out, ev.terminal, true)
    elseif action == "toggle-sidebar-mode" then
        sidebarMode = sidebarMode == "worktree" and "window" or "worktree"
        if targetWin then
            sidebarScroll[targetWin] = 0
        end
        add(out, afterglow.end_key_mode())
        saveToggles(out)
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

local function overviewKey(ev: any): { any }?
    local targetWin = overviewState.window_id or (ev.pane and ev.pane.window) or ev.terminal.active_window
    local target = ev.pane and afterglow.panes(ev.terminal, "pane", ev.pane)[1]
    local effects, handled, followUp = overviewMod.handleKey(overviewState, ev, panesMeta, keybinds, config)
    if not handled then
        return nil
    end
    local out = {}
    if followUp == "menu" or followUp == "triage" or followUp == "spawn" or followUp == "diff" then
        local res = afterglow.await_all(effects)
        local fresh = (res and res[#res] and res[#res].terminal) or ev.terminal
        local activeId = fresh.active_pane ~= 0 and fresh.active_pane or (target and target.id)
        local pane = activeId and afterglow.panes(fresh, "pane", activeId)[1]
        if followUp == "menu" and pane then
            appendAll(out, fleetMenu.open(menuState, pane))
        elseif followUp == "triage" then
            appendAll(out, (jumpAttentionOrAttach(fresh, true)))
        elseif followUp == "spawn" and pane then
            runSpawn(out, pane)
            return out
        elseif followUp == "diff" and pane then
            runDiff(out, pane, fresh)
            return out
        end
        return redraw(out, fresh, true)
    end
    appendAll(out, effects)
    if followUp == "toggle-sidebar" then
        setDock("sidebar", ev.terminal, targetWin, nil)
        saveToggles(out)
    elseif followUp == "toggle-inspector" then
        setDock("inspector", ev.terminal, targetWin, nil)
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
        local effects, handled, followUp = triageMod.handleKey(triage, ev, panesMeta, config)
        if not handled then
            return nil
        end
        local out = {}
        if followUp == "diff" then
            local res = afterglow.await_all(effects)
            local fresh = (res and res[#res] and res[#res].terminal) or ev.terminal
            local target = ev.pane and afterglow.panes(fresh, "pane", ev.pane)[1]
            if target then
                runDiff(out, target, fresh)
            end
            return out
        end
        appendAll(out, effects)
        return redraw(out, ev.terminal, true)
    end
    return afterglow.end_key_mode()
end

------------------------------------------------------------------------------
-- Commands

local FocusSources: { [string]: boolean } = { palette = true, key = true, menu = true }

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
    local cwd = ev.cwd or ""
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
    elseif command == "toggle-inspector" then
        return toggleCommand(ev, target, "inspector", "inspector")
    elseif command == "toggle-sidebar-mode" then
        sidebarMode = sidebarMode == "worktree" and "window" or "worktree"
        if target and target.window then
            sidebarScroll[target.window] = 0
        end
        saveToggles(out)
        add(out, afterglow.output(ev, "sidebar_mode: " .. sidebarMode .. "\n"))
        return redraw(out, ev.terminal, true)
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
        return redraw(out, freshTerm, true)
    elseif command == "diff" then
        if not target then
            return fail(ev, NoPane)
        end
        local modeArg: string? = nil
        local fileArg: string? = nil
        for _, a in ipairs(ev.args or {}) do
            if a == "--working" then
                modeArg = "working"
            elseif a == "--staged" then
                modeArg = "staged"
            elseif a == "--branch" then
                modeArg = "branch"
            elseif string.sub(a, 1, 2) == "--" then
                return fail(ev, "usage: diff [--working|--staged|--branch] [FILE]", 2)
            elseif not fileArg then
                fileArg = a
            end
        end
        local err = runDiff(out, target, ev.terminal, modeArg, fileArg)
        if err then
            appendAll(out, fail(ev, err))
        end
        return out
    elseif command == "spawn" then
        if not target then
            return fail(ev, NoPane)
        end
        local err = runSpawn(out, target)
        if err then
            appendAll(out, fail(ev, err))
        end
        return out
    elseif command == "spawn-fanout" then
        if not target then
            return fail(ev, NoPane)
        end
        local err = runSpawnFanout(out, target)
        if err then
            appendAll(out, fail(ev, err))
        end
        return out
    elseif command == "worktrees" then
        if not target then
            return fail(ev, NoPane)
        end
        local err = runWorktreeManager(out, target, ev.terminal)
        if err then
            appendAll(out, fail(ev, err))
        end
        return out
    elseif command == "git-actions" then
        if not target then
            return fail(ev, NoPane)
        end
        local err = runGitActions(out, target, ev.terminal)
        if err then
            appendAll(out, fail(ev, err))
        end
        return out
    elseif command == "pr-feedback" then
        if not target then
            return fail(ev, NoPane)
        end
        local err = runPrFeedback(out, target, ev.terminal)
        if err then
            appendAll(out, fail(ev, err))
        end
        return out
    elseif command == "refresh" then
        ghMissing = false
        backoffUntil = {}
        failures = {}
        for _, g in pairs(gitCache) do
            g.tick = -999
        end
        for _, p in pairs(prCache) do
            p.tick = -999
        end
        maybeStartGit(out, ev.terminal)
        maybeStartGh(out, ev.terminal)
        add(out, afterglow.output(ev, "refreshed\n"))
        return redraw(out, ev.terminal, true)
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
