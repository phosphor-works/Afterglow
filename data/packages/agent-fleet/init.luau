-- SPDX-FileCopyrightText: 2026 Phosphor Works Team
-- SPDX-License-Identifier: GPL-3.0-or-later

-- Agent Fleet: multi-session agent sidebar, top attention bar, bottom hint/preview footer,
-- per-pane status headers, triage & overview key modes, worktree spawner, MCP commands,
-- and reactive Vulkan rim signals.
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

local config: { [string]: any } = {}
local keybinds: { leader: string, commands: { [string]: { string } } } = { leader = "", commands = {} }
local persisted: { [string]: any } = {}
local stateRevision: number = 0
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

-- Per-window / per-pane UI state
local windowSidebar: { [number]: boolean } = {}
local windowTopbar: { [number]: boolean } = {}
local windowFooter: { [number]: boolean } = {}
local windowHeaders: { [number]: boolean } = {}
local sidebarWidths: { [number]: number } = {}
local topbarWidths: { [number]: number } = {}
local footerWidths: { [number]: number } = {}
local sidebarScroll: { [number]: number } = {}
local hovered: { [string]: string? } = {}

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

local function encodeWinMap(map: { [number]: boolean }): { [string]: boolean }
    local out: { [string]: boolean } = {}
    for wid, v in pairs(map) do
        out[tostring(wid)] = v
    end
    return out
end

local function restoreWinMap(saved: any, liveWin: { [number]: boolean }): { [number]: boolean }
    local out: { [number]: boolean } = {}
    if type(saved) ~= "table" then
        return out
    end
    for k, v in pairs(saved) do
        local wid = tonumber(k)
        if wid and liveWin[wid] and type(v) == "boolean" then
            out[wid] = v
        end
    end
    return out
end

-- Deduplication keys so we only send dock effects when rendered content changes.
local lastDockKey: { [string]: string } = {}
local dirty: boolean = false
local drawTimerActive: boolean = false
local DrawMs = 150

-- Async caches: cwd -> { label, stat, tick }
local gitCache: { [string]: { label: string, stat: string, tick: number } } = {}
local gitJobActive: boolean = false
local gitJobCwd: string? = nil
local muxJobActive: boolean = false
local lastMuxPoll: number = -999
local portJobActive: boolean = false
local lastPortPoll: number = -999
local subscanActive: { [number]: boolean } = {}
local lastSubscan: number = -999

local function dockKey(spec: any?): string
    if not spec then
        return ""
    end
    local parts = { tostring(spec.size or 1) }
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

local function flushDocks(terminal: any): { any }
    local effects = {}
    st.prune(panesMeta, terminal)
    overviewMod.sync(overviewState, terminal)

    local liveWin: { [number]: boolean } = {}
    local livePane: { [number]: boolean } = {}

    for _, window in ipairs(terminal.windows) do
        liveWin[window.id] = true
        local anchor = windowPane(terminal, window)
        if anchor then
            local mode = activeModeFor(window)

            -- 1. Left Fleet Sidebar
            local sbSlot = "w:" .. tostring(window.id) .. ":fleet_sidebar"
            local sbHoverKey = "window:" .. tostring(window.id) .. ":fleet_sidebar"
            if sidebarOn(window.id) then
                local spec = sidebar.build(
                    terminal,
                    window,
                    panesMeta,
                    muxSessions,
                    gitCache,
                    config,
                    sidebarWidths[window.id] or config.sidebar_width or 30,
                    hovered[sbHoverKey],
                    sidebarScroll[window.id] or 0,
                    tick
                )
                local k = dockKey(spec)
                if k ~= lastDockKey[sbSlot] then
                    lastDockKey[sbSlot] = k
                    table.insert(effects, afterglow.dock(anchor, spec))
                end
            elseif lastDockKey[sbSlot] and lastDockKey[sbSlot] ~= "" then
                lastDockKey[sbSlot] = ""
                table.insert(effects, afterglow.undock(anchor, "fleet_sidebar"))
            end

            -- 2. Top Attention Bar (replaces tab bar)
            local tbSlot = "w:" .. tostring(window.id) .. ":fleet_topbar"
            if topbarOn(window.id) then
                local hKey = "window:" .. tostring(window.id) .. ":fleet_topbar"
                local spec = topbar.build(terminal, window, panesMeta, muxSessions, hovered[hKey], mode, topbarWidths[window.id])
                local k = dockKey(spec)
                if k ~= lastDockKey[tbSlot] then
                    lastDockKey[tbSlot] = k
                    table.insert(effects, afterglow.dock(anchor, spec))
                end
            elseif lastDockKey[tbSlot] and lastDockKey[tbSlot] ~= "" then
                lastDockKey[tbSlot] = ""
                table.insert(effects, afterglow.undock(anchor, "fleet_topbar"))
            end

            -- 3. Bottom Hint & Hover-Preview Footer
            local ftSlot = "w:" .. tostring(window.id) .. ":fleet_footer"
            if footerOn(window.id) then
                local fHoverKey = "window:" .. tostring(window.id) .. ":fleet_footer"
                local spec = footer.build(terminal, window, panesMeta, muxSessions, hovered[sbHoverKey], hovered[fHoverKey], mode, footerWidths[window.id], keybinds, config)
                local k = dockKey(spec)
                if k ~= lastDockKey[ftSlot] then
                    lastDockKey[ftSlot] = k
                    table.insert(effects, afterglow.dock(anchor, spec))
                end
            elseif lastDockKey[ftSlot] and lastDockKey[ftSlot] ~= "" then
                lastDockKey[ftSlot] = ""
                table.insert(effects, afterglow.undock(anchor, "fleet_footer"))
            end
        end
    end

    -- 4. Per-pane Agent Headers
    for _, pane in ipairs(terminal.panes) do
        livePane[pane.id] = true
        local pSlot = "p:" .. tostring(pane.id) .. ":fleet_pane"
        if headersOn(pane.window) then
            local hKey = "pane:" .. tostring(pane.id) .. ":fleet_pane"
            local g = gitCache[pane.cwd]
            local spec = paneHeader.build(terminal, pane, panesMeta[pane.id], g and g.label, hovered[hKey], tick)
            local k = dockKey(spec)
            if k ~= lastDockKey[pSlot] then
                lastDockKey[pSlot] = k
                table.insert(effects, afterglow.dock(pane, spec))
            end
        elseif lastDockKey[pSlot] and lastDockKey[pSlot] ~= "" then
            lastDockKey[pSlot] = ""
            table.insert(effects, afterglow.undock(pane, "fleet_pane", "pane"))
        end
    end

    -- Clean up closed windows/panes from dedup cache, width maps, and per-window toggles
    for slot in pairs(lastDockKey) do
        local kind, idStr = string.match(slot, "^([wp]):(%d+):")
        local id = tonumber(idStr)
        if kind == "w" and id and not liveWin[id] then
            lastDockKey[slot] = nil
        elseif kind == "p" and id and not livePane[id] then
            lastDockKey[slot] = nil
        end
    end
    for wid in pairs(sidebarWidths) do
        if not liveWin[wid] then
            sidebarWidths[wid] = nil
            topbarWidths[wid] = nil
            footerWidths[wid] = nil
            sidebarScroll[wid] = nil
        end
    end
    for wid in pairs(windowSidebar) do
        if not liveWin[wid] then
            windowSidebar[wid] = nil
        end
    end
    for wid in pairs(windowTopbar) do
        if not liveWin[wid] then
            windowTopbar[wid] = nil
        end
    end
    for wid in pairs(windowFooter) do
        if not liveWin[wid] then
            windowFooter[wid] = nil
        end
    end
    for wid in pairs(windowHeaders) do
        if not liveWin[wid] then
            windowHeaders[wid] = nil
        end
    end

    return effects
end

local function scheduleRedraw(terminal: any, immediate: boolean?): { any }
    if immediate then
        dirty = false
        return flushDocks(terminal)
    end
    dirty = true
    if drawTimerActive then
        return {}
    end
    drawTimerActive = true
    return { afterglow.timer("draw", DrawMs, 0) }
end

local function signalForState(pane: any, stateName: st.AgentState, changed: boolean): { any }
    local out = { afterglow.signal(pane, 0, st.SIGNAL[stateName] or 0) }
    if changed and config.pulses ~= false then
        if stateName == "blocked" then
            table.insert(out, afterglow.pulse(pane, "flash", { color = 3, duration_ms = 900 }))
        elseif stateName == "error" then
            table.insert(out, afterglow.pulse(pane, "shake", { color = 1, duration_ms = 600 }))
        elseif stateName == "done" then
            table.insert(out, afterglow.pulse(pane, "portal", { color = 2, duration_ms = 800 }))
        end
    end
    return out
end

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

local function maybeStartGit(terminal: any): any?
    if config.git == false or gitJobActive then
        return nil
    end
    local refreshSec = math.max(5, math.min(300, config.git_refresh_seconds or 15))
    for _, pane in ipairs(terminal.panes) do
        if pane.cwd and pane.cwd ~= "" and pane.cwd ~= "/" and (pane.context or "") == "" then
            local cached = gitCache[pane.cwd]
            local ttl = (cached and cached.label == "") and math.max(refreshSec * 4, 60) or refreshSec
            if not cached or (tick - cached.tick) >= ttl then
                gitJobActive = true
                gitJobCwd = pane.cwd
                return afterglow.exec(
                    "git-branch",
                    { "git", "-c", "core.fsmonitor=false", "--no-optional-locks", "-C", pane.cwd, "rev-parse", "--abbrev-ref", "HEAD" },
                    { timeout_ms = 1500, max_bytes = 4096 }
                )
            end
        end
    end
    return nil
end

local function maybePollMux(): any?
    -- Push updates arrive immediately via on_mux_changed once connected;
    -- keep a low-frequency fallback poll to reconnect if the daemon starts later.
    local interval = math.max(5, math.min(60, config.mux_poll_seconds or 15))
    if muxJobActive or (tick - lastMuxPoll) < interval then
        return nil
    end
    muxJobActive = true
    lastMuxPoll = tick
    return afterglow.request("mux-sessions", afterglow.mux_sessions())
end

local function maybePollPorts(): any?
    if config.ports == false or portJobActive then
        return nil
    end
    local interval = math.max(5, math.min(120, config.port_poll_seconds or 10))
    if (tick - lastPortPoll) < interval then
        return nil
    end
    portJobActive = true
    lastPortPoll = tick
    return afterglow.exec("ports-ss", { "ss", "-tlnHp" }, { timeout_ms = 1500, max_bytes = 16384 })
end

-- Matches listening TCP ports from `ss -tlnHp` to panes by foreground command/title.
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
            -- Ignore Linux ephemeral/internal IPC ports (>= 32768) so agent CLIs don't surface random RPC ports.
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

local function isClaudePane(pane: any, meta: st.PaneMeta?): boolean
    local cmd = string.lower(pane.command or "")
    local title = string.lower(pane.title or "")
    if string.find(cmd, "claude", 1, true) ~= nil or string.find(title, "claude", 1, true) ~= nil then
        return true
    end
    if meta and meta.subagent_order and #meta.subagent_order > 0 then
        return true
    end
    return false
end

local function maybeScanSubagents(terminal: any, force: boolean?): { any }
    local out = {}
    if config.subagent_scan == false then
        return out
    end
    local interval = math.max(2, math.min(30, config.subagent_scan_seconds or 3))
    if not force and (tick - lastSubscan) < interval then
        return out
    end
    lastSubscan = tick
    for _, pane in ipairs(terminal.panes or {}) do
        if not subscanActive[pane.id] and isClaudePane(pane, panesMeta[pane.id]) then
            subscanActive[pane.id] = true
            table.insert(
                out,
                afterglow.request("subscan:" .. tostring(pane.id), afterglow.read_text(pane, "screen", 16384))
            )
        end
    end
    return out
end

local function saveToggleState()
    persisted.sidebar = sidebarEnabled
    persisted.topbar = topbarEnabled
    persisted.footer = footerEnabled
    persisted.pane_headers = headersEnabled
    persisted.window_sidebar = encodeWinMap(windowSidebar)
    persisted.window_topbar = encodeWinMap(windowTopbar)
    persisted.window_footer = encodeWinMap(windowFooter)
    persisted.window_headers = encodeWinMap(windowHeaders)
    local res = afterglow.await(afterglow.state_write(persisted, stateRevision))
    if res and res.revision then
        stateRevision = res.revision
    end
end

local function setWindowSidebar(terminal: any, winId: number?, value: boolean?): boolean
    if winId and winId ~= 0 then
        local nextVal = if value ~= nil then value else not sidebarOn(winId)
        windowSidebar[winId] = nextVal
        if #(terminal.windows or {}) <= 1 then
            sidebarEnabled = nextVal
        end
        return nextVal
    end
    sidebarEnabled = if value ~= nil then value else not sidebarEnabled
    return sidebarEnabled
end

local function setWindowTopbar(terminal: any, winId: number?, value: boolean?): boolean
    if winId and winId ~= 0 then
        local nextVal = if value ~= nil then value else not topbarOn(winId)
        windowTopbar[winId] = nextVal
        if #(terminal.windows or {}) <= 1 then
            topbarEnabled = nextVal
        end
        return nextVal
    end
    topbarEnabled = if value ~= nil then value else not topbarEnabled
    return topbarEnabled
end

local function setWindowFooter(terminal: any, winId: number?, value: boolean?): boolean
    if winId and winId ~= 0 then
        local nextVal = if value ~= nil then value else not footerOn(winId)
        windowFooter[winId] = nextVal
        if #(terminal.windows or {}) <= 1 then
            footerEnabled = nextVal
        end
        return nextVal
    end
    footerEnabled = if value ~= nil then value else not footerEnabled
    return footerEnabled
end

local function setWindowHeaders(terminal: any, winId: number?, value: boolean?): boolean
    if winId and winId ~= 0 then
        local nextVal = if value ~= nil then value else not headersOn(winId)
        windowHeaders[winId] = nextVal
        if #(terminal.windows or {}) <= 1 then
            headersEnabled = nextVal
        end
        return nextVal
    end
    headersEnabled = if value ~= nil then value else not headersEnabled
    return headersEnabled
end

local function firstDetachedAttention(): st.MuxSession?
    for _, sess in ipairs(muxSessions) do
        if not sess.attached and ((sess.blocked or 0) > 0 or (sess.error or 0) > 0) then
            return sess
        end
    end
    return nil
end

local function jumpAttentionOrAttach(terminal: any, enterKeyMode: boolean): ({ any }, boolean)
    local queue = st.attentionQueue(terminal, panesMeta)
    if #queue > 0 then
        return triageMod.jumpNext(triage, terminal, panesMeta, enterKeyMode)
    end
    local detached = firstDetachedAttention()
    if detached then
        return { afterglow.mux_attach(detached.name) }, true
    end
    return triageMod.jumpNext(triage, terminal, panesMeta, false)
end

function script.on_load(ev)
    config = ev.config or (ev.package and ev.package.config) or {}
    keybinds = (type(ev.keybinds) == "table" and ev.keybinds) or { leader = "", commands = {} }
    persisted = ev.storage.value or {}
    stateRevision = ev.storage.revision or 0

    sidebarEnabled = if persisted.sidebar ~= nil then persisted.sidebar else (config.sidebar ~= false)
    topbarEnabled = if persisted.topbar ~= nil then persisted.topbar else (config.topbar ~= false)
    footerEnabled = if persisted.footer ~= nil then persisted.footer else (config.footer ~= false)
    headersEnabled = if persisted.pane_headers ~= nil then persisted.pane_headers else (config.pane_headers ~= false)
    local liveWin: { [number]: boolean } = {}
    for _, w in ipairs(ev.terminal.windows or {}) do
        liveWin[w.id] = true
    end
    windowSidebar = restoreWinMap(persisted.window_sidebar, liveWin)
    windowTopbar = restoreWinMap(persisted.window_topbar, liveWin)
    windowFooter = restoreWinMap(persisted.window_footer, liveWin)
    windowHeaders = restoreWinMap(persisted.window_headers, liveWin)

    local effects = {}
    for _, pane in ipairs(ev.terminal.panes) do
        local initialState, initialText = st.initialPaneState(pane)
        st.setState(panesMeta, pane.id, initialState, initialText, tick, pane.focused)
    end
    st.restoreSubagents(panesMeta, persisted.subagents, ev.terminal, tick)
    for _, pane in ipairs(ev.terminal.panes) do
        local resolved = st.paneState(pane, panesMeta[pane.id])
        if resolved ~= "idle" then
            table.insert(effects, afterglow.signal(pane, 0, st.SIGNAL[resolved] or 0))
        end
    end

    for _, eff in ipairs(flushDocks(ev.terminal)) do
        table.insert(effects, eff)
    end
    table.insert(effects, afterglow.timer("tick", 1000, 1000))
    local muxEff = maybePollMux()
    if muxEff then
        table.insert(effects, muxEff)
    end
    local gitEff = maybeStartGit(ev.terminal)
    if gitEff then
        table.insert(effects, gitEff)
    end
    for _, scanEff in ipairs(maybeScanSubagents(ev.terminal, true)) do
        table.insert(effects, scanEff)
    end
    return effects
end

function script.on_unload(_ev)
    persisted.sidebar = sidebarEnabled
    persisted.topbar = topbarEnabled
    persisted.footer = footerEnabled
    persisted.pane_headers = headersEnabled
    persisted.window_sidebar = encodeWinMap(windowSidebar)
    persisted.window_topbar = encodeWinMap(windowTopbar)
    persisted.window_footer = encodeWinMap(windowFooter)
    persisted.window_headers = encodeWinMap(windowHeaders)
    persisted.subagents = st.serializeSubagents(panesMeta)
    return afterglow.state_write(persisted, stateRevision)
end

function script.on_config_changed(ev)
    local prev = config
    if ev and type(ev.config) == "table" then
        config = ev.config
    end
    if ev and type(ev.keybinds) == "table" then
        keybinds = ev.keybinds
    end
    if config.sidebar ~= prev.sidebar and type(config.sidebar) == "boolean" then
        sidebarEnabled = config.sidebar
        windowSidebar = {}
    end
    if config.topbar ~= prev.topbar and type(config.topbar) == "boolean" then
        topbarEnabled = config.topbar
        windowTopbar = {}
    end
    if config.footer ~= prev.footer and type(config.footer) == "boolean" then
        footerEnabled = config.footer
        windowFooter = {}
    end
    if config.pane_headers ~= prev.pane_headers and type(config.pane_headers) == "boolean" then
        headersEnabled = config.pane_headers
        windowHeaders = {}
    end
    if config.sidebar_width ~= prev.sidebar_width then
        sidebarWidths = {}
    end
    if ev and ev.terminal then
        local effects = flushDocks(ev.terminal)
        if overviewState.active and overviewState.pane_id then
            local ovWin = nil
            for _, w in ipairs(ev.terminal.windows or {}) do
                if w.id == overviewState.window_id then
                    ovWin = w
                    break
                end
            end
            table.insert(
                effects,
                afterglow.key_mode(
                    overviewState.pane_id,
                    overviewMod.badgeLabel(ovWin, keybinds, config, overviewState.leader_pending)
                )
            )
        end
        return effects
    end
    return nil
end

function script.on_mux_changed(ev)
    if ev and ev.sessions then
        muxSessions = st.normalizeMuxSessions(ev.sessions)
        return scheduleRedraw(ev.terminal, true)
    end
    return nil
end

function script.on_overview_changed(ev)
    if not ev then
        return nil
    end
    if ev.open then
        overviewState.window_id = ev.window
    else
        if overviewState.window_id == nil or overviewState.window_id == ev.window then
            overviewState.active = false
            overviewState.window_id = nil
            overviewState.pane_id = nil
            overviewState.leader_pending = false
        end
    end
    if ev.terminal then
        return scheduleRedraw(ev.terminal, true)
    end
    return nil
end

function script.on_pane_created(ev)
    local initialState, initialText = st.initialPaneState(ev.pane)
    local _, resolved = st.setState(panesMeta, ev.pane.id, initialState, initialText, tick, ev.pane.focused)
    local effects = scheduleRedraw(ev.terminal)
    if resolved ~= "idle" then
        table.insert(effects, afterglow.signal(ev.pane, 0, st.SIGNAL[resolved] or 0))
    end
    return effects
end

function script.on_pane_closed(ev)
    panesMeta[ev.pane.id] = nil
    subscanActive[ev.pane.id] = nil
    if triage.current_pane == ev.pane.id then
        triage.current_pane = nil
    end
    if menuState.active and menuState.pane_id == ev.pane.id then
        fleetMenu.close(menuState)
    end
    return scheduleRedraw(ev.terminal)
end

function script.on_pane_moved(ev)
    return scheduleRedraw(ev.terminal)
end

function script.on_tab_switch(ev)
    return scheduleRedraw(ev.terminal, true)
end

function script.on_focus(ev)
    local meta = panesMeta[ev.pane.id]
    if meta then
        meta.unread = false
    end
    return scheduleRedraw(ev.terminal, true)
end

function script.on_title(ev)
    return scheduleRedraw(ev.terminal)
end

function script.on_status(ev)
    local changed, nextState = st.setState(panesMeta, ev.pane.id, ev.state, ev.text, tick, ev.pane.focused)
    local effects = signalForState(ev.pane, nextState, changed)
    for _, eff in ipairs(scheduleRedraw(ev.terminal)) do
        table.insert(effects, eff)
    end
    return effects
end

function script.on_command_started(ev)
    local entry = st.ensure(panesMeta, ev.pane.id, tick)
    -- Don't override explicit blocked/error states or mark interactive TUIs/shells as working forever.
    if entry.state ~= "blocked" and entry.state ~= "error" and not st.isInteractiveCommand(ev.command) then
        local changed, nextState = st.setState(panesMeta, ev.pane.id, "working", ev.command, tick, ev.pane.focused)
        local effects = signalForState(ev.pane, nextState, changed)
        for _, eff in ipairs(scheduleRedraw(ev.terminal)) do
            table.insert(effects, eff)
        end
        return effects
    end
    return scheduleRedraw(ev.terminal)
end

function script.on_command_finished(ev)
    local entry = st.ensure(panesMeta, ev.pane.id, tick)
    entry.last_exit = ev.exit_code
    entry.duration_ms = ev.duration_ms
    if ev.pane.cwd and gitCache[ev.pane.cwd] then
        gitCache[ev.pane.cwd].tick = -999
    end

    local nextRaw = "idle"
    local msg = ""
    if ev.exit_code > 0 and ev.exit_code ~= 130 then
        nextRaw = "error"
        msg = "exit " .. tostring(ev.exit_code)
    elseif ev.exit_code == 0 and ev.duration_ms >= 5000 then
        nextRaw = "done"
        msg = string.format("ok (%ds)", math.floor(ev.duration_ms / 1000))
    end
    local changed, nextState = st.setState(panesMeta, ev.pane.id, nextRaw, msg, tick, ev.pane.focused)
    local effects = signalForState(ev.pane, nextState, changed)
    for _, eff in ipairs(scheduleRedraw(ev.terminal)) do
        table.insert(effects, eff)
    end
    return effects
end

function script.on_bell(ev)
    if not ev.pane.focused then
        local changed, nextState = st.setState(panesMeta, ev.pane.id, "blocked", "bell", tick, false)
        local effects = signalForState(ev.pane, nextState, changed)
        for _, eff in ipairs(scheduleRedraw(ev.terminal)) do
            table.insert(effects, eff)
        end
        return effects
    end
    return nil
end

function script.on_user_var(ev)
    local entry = st.ensure(panesMeta, ev.pane.id, tick)
    if ev.name == "agent_name" then
        entry.agent = ev.value
        return scheduleRedraw(ev.terminal)
    elseif ev.name == "agent_role" then
        entry.role = ev.value
        return scheduleRedraw(ev.terminal)
    elseif ev.name == "agent_pr" then
        entry.pr = ev.value
        return scheduleRedraw(ev.terminal)
    elseif ev.name == "agent_port" then
        entry.port = ev.value
        return scheduleRedraw(ev.terminal)
    elseif ev.name == "agent_progress" then
        entry.progress = ev.value
        return scheduleRedraw(ev.terminal)
    elseif ev.name == "agent_state" then
        local changed, nextState = st.setState(panesMeta, ev.pane.id, ev.value, nil, tick, ev.pane.focused)
        local effects = signalForState(ev.pane, nextState, changed)
        for _, eff in ipairs(scheduleRedraw(ev.terminal)) do
            table.insert(effects, eff)
        end
        return effects
    elseif ev.name == "agent_task" then
        entry.text = ev.value
        return scheduleRedraw(ev.terminal)
    end
    return nil
end

function script.on_timer(ev)
    if ev.name == "draw" then
        drawTimerActive = false
        if dirty then
            dirty = false
            return flushDocks(ev.terminal)
        end
        return nil
    end

    if ev.name == "tick" then
        tick += 1
        local expiredPanes = st.expireSubagents(panesMeta, tick)
        local effects = flushDocks(ev.terminal)
        for _, pid in ipairs(expiredPanes) do
            local p = afterglow.panes(ev.terminal, "pane", pid)[1]
            if p then
                local effState = st.paneState(p, panesMeta[pid])
                table.insert(effects, afterglow.signal(p, 0, st.SIGNAL[effState] or 0))
            end
        end
        local muxEff = maybePollMux()
        if muxEff then
            table.insert(effects, muxEff)
        end
        local gitEff = maybeStartGit(ev.terminal)
        if gitEff then
            table.insert(effects, gitEff)
        end
        local portEff = maybePollPorts()
        if portEff then
            table.insert(effects, portEff)
        end
        for _, scanEff in ipairs(maybeScanSubagents(ev.terminal, false)) do
            table.insert(effects, scanEff)
        end
        return effects
    end
    return nil
end

function script.on_result(ev)
    if ev.request_id == "git-branch" then
        if gitJobCwd then
            local branch = ""
            if ev.ok and ev.data and ev.data.stdout then
                branch = string.match(ev.data.stdout, "^%s*(.-)%s*$") or ""
            end
            gitCache[gitJobCwd] = { label = branch, stat = "", tick = tick }
            if branch ~= "" then
                -- Follow up with a fast local diff --shortstat for +ins -del badges.
                return afterglow.exec(
                    "git-stat",
                    { "git", "-c", "core.fsmonitor=false", "--no-optional-locks", "-C", gitJobCwd, "diff", "--shortstat" },
                    { timeout_ms = 1500, max_bytes = 4096 }
                )
            end
            gitJobCwd = nil
        end
        gitJobActive = false
        if ev.terminal then
            return scheduleRedraw(ev.terminal)
        end
    elseif ev.request_id == "git-stat" then
        gitJobActive = false
        if gitJobCwd and gitCache[gitJobCwd] then
            gitCache[gitJobCwd].stat = (ev.ok and ev.data) and parseShortStat(ev.data.stdout) or ""
        end
        gitJobCwd = nil
        if ev.terminal then
            return scheduleRedraw(ev.terminal)
        end
    elseif ev.request_id == "ports-ss" then
        portJobActive = false
        if ev.ok and ev.data and ev.terminal then
            applyDetectedPorts(ev.terminal, ev.data.stdout)
            return scheduleRedraw(ev.terminal)
        end
    elseif ev.request_id == "mux-sessions" then
        muxJobActive = false
        if ev.ok and ev.data then
            muxSessions = st.normalizeMuxSessions(ev.data.sessions)
        else
            muxSessions = {}
        end
        if ev.terminal then
            return scheduleRedraw(ev.terminal)
        end
    else
        local scanPaneStr = string.match(ev.request_id or "", "^subscan:(%d+)$")
        if scanPaneStr then
            local pid = tonumber(scanPaneStr)
            if pid then
                subscanActive[pid] = nil
                if ev.ok and ev.data and ev.data.text and ev.terminal then
                    local p = afterglow.panes(ev.terminal, "pane", pid)[1]
                    if p then
                        local hasFooter, rows = st.parseClaudeSubagents(ev.data.text)
                        local changed, nextEff = st.reconcileScreenSubagents(panesMeta, pid, hasFooter, rows, tick, p.focused)
                        local effects = {}
                        if changed then
                            for _, eff in ipairs(signalForState(p, nextEff, true)) do
                                table.insert(effects, eff)
                            end
                        end
                        for _, eff in ipairs(scheduleRedraw(ev.terminal)) do
                            table.insert(effects, eff)
                        end
                        return effects
                    end
                end
            end
        end
    end
    return nil
end

function script.on_dock_layout(ev)
    if ev.scope == "window" and ev.shown and ev.cols > 0 then
        if ev.dock == "fleet_sidebar" and sidebarWidths[ev.window] ~= ev.cols then
            sidebarWidths[ev.window] = ev.cols
            return scheduleRedraw(ev.terminal, true)
        elseif ev.dock == "fleet_topbar" and topbarWidths[ev.window] ~= ev.cols then
            topbarWidths[ev.window] = ev.cols
            return scheduleRedraw(ev.terminal, true)
        elseif ev.dock == "fleet_footer" and footerWidths[ev.window] ~= ev.cols then
            footerWidths[ev.window] = ev.cols
            return scheduleRedraw(ev.terminal, true)
        end
    end
    return nil
end

function script.on_dock_hover(ev)
    local key = ev.scope .. ":" .. tostring(ev.scope == "pane" and (ev.pane and ev.pane.id or 0) or ev.window) .. ":" .. ev.dock
    if hovered[key] ~= ev.item then
        hovered[key] = ev.item
        return scheduleRedraw(ev.terminal, true)
    end
    return nil
end

function script.on_dock_wheel(ev)
    if ev.dock == "fleet_sidebar" and ev.scope == "window" then
        local cur = sidebarScroll[ev.window] or 0
        if ev.direction == "down" then
            sidebarScroll[ev.window] = cur + ev.steps
        elseif ev.direction == "up" then
            sidebarScroll[ev.window] = math.max(0, cur - ev.steps)
        end
        return scheduleRedraw(ev.terminal, true)
    end
    return nil
end

function script.on_dock_drag(ev)
    -- Dragging one pane row onto another in the Fleet Sidebar moves it beside the target pane.
    if ev.dock == "fleet_sidebar" and ev.scope == "window" and ev.phase == "end" and ev.item and ev.over then
        local srcId = tonumber(string.match(ev.item, "^pane:(%d+)$") or "")
        local dstId = tonumber(string.match(ev.over, "^pane:(%d+)$") or "")
        if srcId and dstId and srcId ~= dstId then
            return afterglow.move_pane(srcId, dstId, "right")
        end
    end
    return nil
end

local function paneContextMenu(anchor: any, targetPane: any, terminal: any?)
    local items = {
        { id = "focus", title = "Focus Pane" },
        { id = "diff", title = "View Git Diff Overlay" },
        { id = "interrupt", title = "Send Ctrl+C" },
        { id = "new-tab", title = "Move to New Tab" },
        { id = "new-window", title = "Move to New Window" },
    }
    if #st.visibleSubagents(panesMeta[targetPane.id]) > 0 then
        table.insert(items, { id = "clear-subagents", title = "Clear Subagents" })
    end
    table.insert(items, { id = "close", title = "Close Pane" })

    local choice = afterglow.await(afterglow.select(anchor, "Agent · " .. st.paneLabel(targetPane, panesMeta[targetPane.id], terminal), items))
    if not choice then
        return nil
    end
    if choice.id == "focus" then
        return afterglow.focus(targetPane)
    elseif choice.id == "diff" then
        return triageMod.diffOverlay(targetPane)
    elseif choice.id == "interrupt" then
        return afterglow.send_text(targetPane, "\x03")
    elseif choice.id == "new-tab" then
        return afterglow.move_pane(targetPane, nil, "new-tab")
    elseif choice.id == "new-window" then
        return afterglow.move_pane(targetPane, nil, "new-window")
    elseif choice.id == "clear-subagents" then
        local changed, nextEff = st.clearSubagents(panesMeta, targetPane.id, false)
        local effects = signalForState(targetPane, nextEff, changed)
        if terminal then
            for _, eff in ipairs(flushDocks(terminal)) do
                table.insert(effects, eff)
            end
        end
        return effects
    elseif choice.id == "close" then
        return afterglow.close(targetPane)
    end
    return nil
end

local function muxContextMenu(anchor: any, sessName: string)
    local choice = afterglow.await(afterglow.select(anchor, "Mux Session · " .. sessName, {
        { id = "attach", title = "Attach in Window" },
        { id = "kill", title = "Kill Session" },
    }))
    if not choice then
        return nil
    end
    if choice.id == "attach" then
        return afterglow.mux_attach(sessName)
    elseif choice.id == "kill" then
        return afterglow.mux_kill(sessName)
    end
    return nil
end

function script.on_dock_click(ev)
    local item = ev.item
    if not item then
        return nil
    end

    -- Per-pane header clicks
    if ev.dock == "fleet_pane" and ev.scope == "pane" and ev.pane then
        if item == "focus" then
            return afterglow.focus(ev.pane)
        elseif item == "diff" then
            return triageMod.diffOverlay(ev.pane)
        elseif item == "close" then
            return afterglow.close(ev.pane)
        end
        return nil
    end

    -- Window docks (sidebar, topbar, footer) — scoped per window
    local wasMenu = menuState.active
    if item == "open_menu" and ev.pane then
        triage.active = false
        overviewState.active = false
        local effects = fleetMenu.open(menuState, ev.pane)
        for _, eff in ipairs(flushDocks(ev.terminal)) do
            table.insert(effects, eff)
        end
        return effects
    elseif item == "open_diff" and ev.pane then
        fleetMenu.close(menuState)
        local effects = {}
        if wasMenu then
            table.insert(effects, afterglow.end_key_mode())
        end
        table.insert(effects, triageMod.diffOverlay(ev.pane))
        if wasMenu then
            for _, eff in ipairs(flushDocks(ev.terminal)) do
                table.insert(effects, eff)
            end
        end
        return effects
    elseif item == "toggle_sidebar" then
        fleetMenu.close(menuState)
        setWindowSidebar(ev.terminal, ev.window, nil)
        saveToggleState()
        local effects = flushDocks(ev.terminal)
        if wasMenu then
            table.insert(effects, 1, afterglow.end_key_mode())
        end
        return effects
    elseif item == "hide_sidebar" then
        fleetMenu.close(menuState)
        setWindowSidebar(ev.terminal, ev.window, false)
        saveToggleState()
        local effects = flushDocks(ev.terminal)
        if wasMenu then
            table.insert(effects, 1, afterglow.end_key_mode())
        end
        return effects
    elseif item == "hide_footer" then
        fleetMenu.close(menuState)
        setWindowFooter(ev.terminal, ev.window, false)
        saveToggleState()
        local effects = flushDocks(ev.terminal)
        if wasMenu then
            table.insert(effects, 1, afterglow.end_key_mode())
        end
        return effects
    elseif item == "new_tab" and ev.pane then
        return afterglow.new_tab(ev.pane)
    elseif item == "spawn_agent" and ev.pane then
        if wasMenu then
            fleetMenu.close(menuState)
            afterglow.await(afterglow.end_key_mode())
        end
        local effects = spawnMod.run(ev.pane, panesMeta, tick)
        if effects then
            for _, eff in ipairs(scheduleRedraw(ev.terminal)) do
                table.insert(effects, eff)
            end
            return effects
        end
        return wasMenu and flushDocks(ev.terminal) or nil
    elseif item == "next_attention" then
        fleetMenu.close(menuState)
        local effects = jumpAttentionOrAttach(ev.terminal, false)
        if wasMenu then
            table.insert(effects, 1, afterglow.end_key_mode())
            for _, eff in ipairs(flushDocks(ev.terminal)) do
                table.insert(effects, eff)
            end
        end
        return effects
    elseif item == "open_triage" then
        fleetMenu.close(menuState)
        local effects, jumped = jumpAttentionOrAttach(ev.terminal, true)
        if wasMenu and not (jumped and triage.active) then
            table.insert(effects, 1, afterglow.end_key_mode())
        end
        if jumped or wasMenu then
            for _, eff in ipairs(flushDocks(ev.terminal)) do
                table.insert(effects, eff)
            end
        end
        return effects
    elseif item == "end_mode" then
        fleetMenu.close(menuState)
        triage.active = false
        overviewState.active = false
        local effects = { afterglow.end_key_mode() }
        if ev.pane then
            table.insert(effects, afterglow.overview(ev.pane, "close"))
        end
        for _, eff in ipairs(flushDocks(ev.terminal)) do
            table.insert(effects, eff)
        end
        return effects
    elseif item == "open_overview" and ev.pane then
        if wasMenu then
            fleetMenu.close(menuState)
            afterglow.await(afterglow.end_key_mode())
        end
        local effects, freshTerm = overviewMod.open(overviewState, ev.pane, ev.terminal, keybinds, config)
        if freshTerm or wasMenu then
            for _, eff in ipairs(flushDocks(freshTerm or ev.terminal)) do
                table.insert(effects, eff)
            end
        end
        return effects
    end

    -- Pane or nested subagent selection in sidebar: "pane:<id>" or "subagent:<pane_id>:<sub_id>"
    local paneIdStr = string.match(item, "^pane:(%d+)$") or string.match(item, "^subagent:(%d+):")
    local isSubagentClick = string.match(item, "^subagent:") ~= nil
    if paneIdStr then
        local paneId = tonumber(paneIdStr)
        if paneId then
            if ev.button == "middle" and not isSubagentClick then
                return afterglow.close(paneId)
            elseif ev.button == "right" and ev.pane then
                local target = afterglow.panes(ev.terminal, "pane", paneId)[1]
                if target then
                    return paneContextMenu(ev.pane, target, ev.terminal)
                end
            else
                if overviewState.active then
                    overviewState.active = false
                    overviewState.window_id = nil
                    return {
                        afterglow.overview(paneId, "close"),
                        afterglow.end_key_mode(),
                        afterglow.focus(paneId),
                    }
                end
                return afterglow.focus(paneId)
            end
        end
    end

    -- Tab selection in topbar: "tab:<tab_id>"
    local tabIdStr = string.match(item, "^tab:(%d+)$")
    if tabIdStr then
        local tabId = tonumber(tabIdStr)
        for _, tab in ipairs(ev.terminal.tabs) do
            if tab.id == tabId and tab.active_pane ~= 0 then
                if ev.button == "right" then
                    return afterglow.tab_menu(tab.active_pane)
                elseif ev.button == "middle" then
                    return afterglow.action(tab.active_pane, "close_tab")
                else
                    if overviewState.active then
                        overviewState.active = false
                        overviewState.window_id = nil
                        return {
                            afterglow.overview(tab.active_pane, "close"),
                            afterglow.end_key_mode(),
                            afterglow.focus(tab.active_pane),
                        }
                    end
                    return afterglow.focus(tab.active_pane)
                end
            end
        end
    end

    -- Detached mux session in sidebar: "mux:<name>"
    local sessName = string.match(item, "^mux:(.+)$")
    if sessName then
        if ev.button == "middle" then
            return afterglow.mux_kill(sessName)
        elseif ev.button == "right" and ev.pane then
            return muxContextMenu(ev.pane, sessName)
        end
        return afterglow.mux_attach(sessName)
    end

    return nil
end

function script.on_key(ev)
    if menuState.active then
        local action, paneNum = fleetMenu.resolveAction(ev)
        local targetWin = menuState.window_id
            or (ev.pane and ev.pane.window)
            or (ev.terminal.active_window ~= 0 and ev.terminal.active_window or nil)
        local target = (ev.pane and afterglow.panes(ev.terminal, "pane", ev.pane)[1])
            or (menuState.pane_id and afterglow.panes(ev.terminal, "pane", menuState.pane_id)[1])
            or (ev.terminal.active_pane ~= 0 and afterglow.panes(ev.terminal, "pane", ev.terminal.active_pane)[1] or nil)
        fleetMenu.close(menuState)

        if action == "triage" then
            local effects, jumped = jumpAttentionOrAttach(ev.terminal, true)
            if not (jumped and triage.active) then
                table.insert(effects, 1, afterglow.end_key_mode())
            end
            for _, eff in ipairs(flushDocks(ev.terminal)) do
                table.insert(effects, eff)
            end
            return effects
        elseif action == "overview" and target then
            afterglow.await(afterglow.end_key_mode())
            local effects, freshTerm = overviewMod.open(overviewState, target, ev.terminal, keybinds, config)
            for _, eff in ipairs(flushDocks(freshTerm or ev.terminal)) do
                table.insert(effects, eff)
            end
            return effects
        elseif action == "spawn" and target then
            afterglow.await(afterglow.end_key_mode())
            local preEffects = flushDocks(ev.terminal)
            if #preEffects > 0 and #preEffects <= 16 then
                afterglow.await_all(preEffects)
            end
            local effects = spawnMod.run(target, panesMeta, tick)
            if effects then
                for _, eff in ipairs(scheduleRedraw(ev.terminal)) do
                    table.insert(effects, eff)
                end
                return effects
            end
            return nil
        elseif action == "toggle-sidebar" then
            setWindowSidebar(ev.terminal, targetWin, nil)
            saveToggleState()
            local effects = { afterglow.end_key_mode() }
            for _, eff in ipairs(flushDocks(ev.terminal)) do
                table.insert(effects, eff)
            end
            return effects
        elseif action == "toggle-footer" then
            setWindowFooter(ev.terminal, targetWin, nil)
            saveToggleState()
            local effects = { afterglow.end_key_mode() }
            for _, eff in ipairs(flushDocks(ev.terminal)) do
                table.insert(effects, eff)
            end
            return effects
        elseif action == "toggle-topbar" then
            setWindowTopbar(ev.terminal, targetWin, nil)
            saveToggleState()
            local effects = { afterglow.end_key_mode() }
            for _, eff in ipairs(flushDocks(ev.terminal)) do
                table.insert(effects, eff)
            end
            return effects
        elseif action == "toggle-headers" then
            setWindowHeaders(ev.terminal, targetWin, nil)
            saveToggleState()
            local effects = { afterglow.end_key_mode() }
            for _, eff in ipairs(flushDocks(ev.terminal)) do
                table.insert(effects, eff)
            end
            return effects
        elseif action == "diff" and target then
            local effects = { afterglow.end_key_mode(), triageMod.diffOverlay(target) }
            for _, eff in ipairs(flushDocks(ev.terminal)) do
                table.insert(effects, eff)
            end
            return effects
        elseif action == "next-attention" then
            local effects = { afterglow.end_key_mode() }
            for _, eff in ipairs(jumpAttentionOrAttach(ev.terminal, false)) do
                table.insert(effects, eff)
            end
            for _, eff in ipairs(flushDocks(ev.terminal)) do
                table.insert(effects, eff)
            end
            return effects
        elseif action == "focus-pane" and paneNum and targetWin then
            local ordered = fleetMenu.windowPanesOrdered(ev.terminal, targetWin)
            local chosen = ordered[paneNum]
            local effects = { afterglow.end_key_mode() }
            if chosen then
                table.insert(effects, afterglow.focus(chosen))
            end
            for _, eff in ipairs(flushDocks(ev.terminal)) do
                table.insert(effects, eff)
            end
            return effects
        end

        local effects = { afterglow.end_key_mode() }
        for _, eff in ipairs(flushDocks(ev.terminal)) do
            table.insert(effects, eff)
        end
        return effects
    end
    if overviewState.active then
        local targetWin = overviewState.window_id or (ev.pane and ev.pane.window) or ev.terminal.active_window
        local target = (ev.pane and afterglow.panes(ev.terminal, "pane", ev.pane)[1])
            or (ev.terminal.active_pane ~= 0 and afterglow.panes(ev.terminal, "pane", ev.terminal.active_pane)[1] or nil)
        local effects, handled, followUp = overviewMod.handleKey(overviewState, ev, panesMeta, keybinds, config)
        if handled then
            if followUp == "menu" and target then
                local res = afterglow.await_all(effects)
                local freshTerm = (res and res[#res] and res[#res].terminal) or ev.terminal
                local mEffects = fleetMenu.open(menuState, target)
                for _, eff in ipairs(flushDocks(freshTerm)) do
                    table.insert(mEffects, eff)
                end
                return mEffects
            elseif followUp == "triage" then
                local res = afterglow.await_all(effects)
                local freshTerm = (res and res[#res] and res[#res].terminal) or ev.terminal
                local tEffects = jumpAttentionOrAttach(freshTerm, true)
                for _, eff in ipairs(flushDocks(freshTerm)) do
                    table.insert(tEffects, eff)
                end
                return tEffects
            elseif followUp == "spawn" and target then
                local res = afterglow.await_all(effects)
                local freshTerm = (res and res[#res] and res[#res].terminal) or ev.terminal
                local sEffects = spawnMod.run(target, panesMeta, tick)
                if sEffects then
                    for _, eff in ipairs(scheduleRedraw(freshTerm)) do
                        table.insert(sEffects, eff)
                    end
                    return sEffects
                end
                return flushDocks(freshTerm)
            elseif followUp == "toggle-sidebar" then
                setWindowSidebar(ev.terminal, targetWin, nil)
                saveToggleState()
            elseif followUp == "toggle-footer" then
                setWindowFooter(ev.terminal, targetWin, nil)
                saveToggleState()
            elseif followUp == "toggle-topbar" then
                setWindowTopbar(ev.terminal, targetWin, nil)
                saveToggleState()
            elseif followUp == "toggle-headers" then
                setWindowHeaders(ev.terminal, targetWin, nil)
                saveToggleState()
            end
            for _, eff in ipairs(flushDocks(ev.terminal)) do
                table.insert(effects, eff)
            end
            return effects
        end
        return nil
    end
    if triage.active then
        local effects, handled = triageMod.handleKey(triage, ev, panesMeta, config)
        if handled then
            for _, eff in ipairs(flushDocks(ev.terminal)) do
                table.insert(effects, eff)
            end
            return effects
        end
        return nil
    end
    return afterglow.end_key_mode()
end

function script.run_command(command, ev)
    local target = ev.pane and afterglow.panes(ev.terminal, "pane", ev.pane)[1]
        or (ev.terminal.active_pane ~= 0 and afterglow.panes(ev.terminal, "pane", ev.terminal.active_pane)[1] or nil)

    local targetWin = (target and target.window) or (ev.terminal.active_window ~= 0 and ev.terminal.active_window or nil)

    if command == "menu" then
        if not target then
            return { afterglow.output_error(ev, "no active pane\n"), afterglow.exit(ev, 1) }
        end
        triage.active = false
        overviewState.active = false
        local effects = fleetMenu.open(menuState, target)
        for _, eff in ipairs(flushDocks(ev.terminal)) do
            table.insert(effects, eff)
        end
        return effects
    elseif command == "toggle-sidebar" then
        local on = setWindowSidebar(ev.terminal, targetWin, nil)
        saveToggleState()
        local effects = flushDocks(ev.terminal)
        table.insert(effects, afterglow.output(ev, on and "sidebar: on\n" or "sidebar: off\n"))
        return effects
    elseif command == "toggle-topbar" then
        local on = setWindowTopbar(ev.terminal, targetWin, nil)
        saveToggleState()
        local effects = flushDocks(ev.terminal)
        table.insert(effects, afterglow.output(ev, on and "topbar: on\n" or "topbar: off\n"))
        return effects
    elseif command == "toggle-footer" then
        local on = setWindowFooter(ev.terminal, targetWin, nil)
        saveToggleState()
        local effects = flushDocks(ev.terminal)
        table.insert(effects, afterglow.output(ev, on and "footer: on\n" or "footer: off\n"))
        return effects
    elseif command == "toggle-headers" then
        local on = setWindowHeaders(ev.terminal, targetWin, nil)
        saveToggleState()
        local effects = flushDocks(ev.terminal)
        table.insert(effects, afterglow.output(ev, on and "pane headers: on\n" or "pane headers: off\n"))
        return effects
    elseif command == "next-attention" then
        local effects = jumpAttentionOrAttach(ev.terminal, false)
        return effects
    elseif command == "triage" then
        fleetMenu.close(menuState)
        local effects, jumped = jumpAttentionOrAttach(ev.terminal, true)
        if jumped then
            for _, eff in ipairs(flushDocks(ev.terminal)) do
                table.insert(effects, eff)
            end
        end
        return effects
    elseif command == "overview" then
        fleetMenu.close(menuState)
        if not target then
            return { afterglow.output_error(ev, "no active pane\n"), afterglow.exit(ev, 1) }
        end
        local effects, freshTerm = overviewMod.open(overviewState, target, ev.terminal, keybinds, config)
        if freshTerm then
            for _, eff in ipairs(flushDocks(freshTerm)) do
                table.insert(effects, eff)
            end
        end
        return effects
    elseif command == "diff" then
        if not target then
            return { afterglow.output_error(ev, "no active pane\n"), afterglow.exit(ev, 1) }
        end
        return triageMod.diffOverlay(target)
    elseif command == "spawn" then
        if not target then
            return { afterglow.output_error(ev, "no active pane\n"), afterglow.exit(ev, 1) }
        end
        local effects, err = spawnMod.run(target, panesMeta, tick)
        if err then
            local out = effects or {}
            table.insert(out, afterglow.output_error(ev, err .. "\n"))
            table.insert(out, afterglow.exit(ev, 1))
            return out
        end
        if effects then
            for _, eff in ipairs(scheduleRedraw(ev.terminal)) do
                table.insert(effects, eff)
            end
            return effects
        end
        return nil
    elseif command == "spawn-worker" then
        local name = ev.args[1]
        if not name or name == "" then
            return { afterglow.output_error(ev, "usage: spawn-worker NAME [--detach] [--cwd DIR] [--] [COMMAND...]\n"), afterglow.exit(ev, 2) }
        end
        local detach = false
        local cwd = target and target.cwd or ""
        local argv: { string } = {}
        local i = 2
        while i <= #ev.args do
            local a = ev.args[i]
            if a == "--" then
                for j = i + 1, #ev.args do
                    table.insert(argv, ev.args[j])
                end
                break
            elseif a == "--detach" then
                detach = true
            elseif a == "--cwd" and ev.args[i + 1] then
                cwd = ev.args[i + 1]
                i += 1
            else
                table.insert(argv, a)
            end
            i += 1
        end
        if detach then
            local created, err = afterglow.await(afterglow.mux_new({
                name = name,
                cwd = cwd,
                command = argv,
                agent = true,
                detach = true,
            }))
            if not created then
                return { afterglow.output_error(ev, (err and err.message or "mux_new failed") .. "\n"), afterglow.exit(ev, 1) }
            end
            return {
                afterglow.request("mux-sessions", afterglow.mux_sessions()),
                afterglow.output(ev, "session=" .. tostring(created.name) .. " session_pane=" .. tostring(created.session_pane) .. "\n"),
            }
        end
        if not target then
            return { afterglow.output_error(ev, "no active pane for split\n"), afterglow.exit(ev, 1) }
        end
        local created, err = afterglow.await(afterglow.split(target, "right", argv, {
            cwd = cwd ~= "" and cwd or nil,
            env = { AFTERGLOW_AGENT_NAME = name },
        }))
        if not created or not created.pane_id then
            return { afterglow.output_error(ev, (err and err.message or "split failed") .. "\n"), afterglow.exit(ev, 1) }
        end
        local meta = st.ensure(panesMeta, created.pane_id, tick)
        meta.agent = name
        meta.state = #argv > 0 and "working" or "idle"
        return {
            afterglow.set_title(created.pane_id, name),
            afterglow.signal(created.pane_id, 0, st.SIGNAL[meta.state] or 0),
            afterglow.output(ev, "pane=" .. tostring(created.pane_id) .. "\n"),
        }
    elseif command == "render-preview" then
        local src = ev.args[1]
        if not src or src == "" then
            return { afterglow.output_error(ev, "usage: render-preview PATH_OR_URL\n"), afterglow.exit(ev, 2) }
        end
        if not target then
            return { afterglow.output_error(ev, "no active pane\n"), afterglow.exit(ev, 1) }
        end
        local isUrl = string.match(src, "^https?://") ~= nil
        local sh = isUrl
            and 'tmp=$(mktemp /tmp/aglow-preview-XXXXXX.png); trap "rm -f $tmp" EXIT; '
                .. 'if command -v chromium >/dev/null 2>&1; then chromium --headless --disable-gpu --window-size=1280,720 --screenshot="$tmp" "$1" >/dev/null 2>&1; '
                .. 'elif command -v google-chrome >/dev/null 2>&1; then google-chrome --headless --disable-gpu --window-size=1280,720 --screenshot="$tmp" "$1" >/dev/null 2>&1; '
                .. 'else echo "No headless browser (chromium/google-chrome) found" >&2; exit 1; fi; '
                .. 'aglow icat "$tmp"; echo ""; printf "Preview: %s (press Enter to close)" "$1"; read -r _'
            or 'aglow icat "$1"; echo ""; printf "Preview: %s (press Enter to close)" "$1"; read -r _'
        return afterglow.overlay(target, { "sh", "-c", sh, "_", src }, {
            title = "Preview · " .. st.truncate(src, 48),
            width = "85%",
            height = "85%",
            position = "center",
            border = true,
            capture = "none",
        })
    elseif command == "notify-done" then
        if not target then
            return { afterglow.output_error(ev, "no target pane\n"), afterglow.exit(ev, 1) }
        end
        local msg = #ev.args > 0 and table.concat(ev.args, " ") or "Ready for review"
        local changed, nextState = st.setState(panesMeta, target.id, "done", msg, tick, target.focused)
        local effects = signalForState(target, nextState, true)
        table.insert(effects, afterglow.notify(st.paneLabel(target, panesMeta[target.id]), msg, target))
        for _, eff in ipairs(flushDocks(ev.terminal)) do
            table.insert(effects, eff)
        end
        table.insert(effects, afterglow.output(ev, "done\n"))
        return effects
    elseif command == "report" then
        local rawState = ev.args[1]
        if not rawState or rawState == "" then
            return { afterglow.output_error(ev, "usage: report STATE [MESSAGE]\n"), afterglow.exit(ev, 2) }
        end
        if not target then
            return { afterglow.output_error(ev, "no target pane\n"), afterglow.exit(ev, 1) }
        end
        local msgParts = {}
        for i = 2, #ev.args do
            table.insert(msgParts, ev.args[i])
        end
        local msg = table.concat(msgParts, " ")
        local changed, nextState = st.setState(panesMeta, target.id, rawState, msg ~= "" and msg or nil, tick, target.focused)
        local effects = signalForState(target, nextState, changed)
        for _, eff in ipairs(flushDocks(ev.terminal)) do
            table.insert(effects, eff)
        end
        table.insert(effects, afterglow.output(ev, nextState .. "\n"))
        return effects
    elseif command == "subagent" then
        local action = ev.args[1]
        if not action or action == "" then
            return {
                afterglow.output_error(ev, "usage: subagent <start|update|stop|finish-all|clear|clear-finished> [ARGS...]\n"),
                afterglow.exit(ev, 2),
            }
        end
        if not target then
            return { afterglow.output_error(ev, "no target pane\n"), afterglow.exit(ev, 1) }
        end

        local changed = false
        local nextEff: st.AgentState = st.paneState(target, panesMeta[target.id])
        local notifySub: { name: string, state: string, text: string }? = nil

        if action == "start" then
            local subId = ev.args[2]
            if not subId or subId == "" then
                return { afterglow.output_error(ev, "usage: subagent start ID [NAME] [TEXT...]\n"), afterglow.exit(ev, 2) }
            end
            local name = (ev.args[3] and ev.args[3] ~= "") and ev.args[3] or subId
            local msgParts = {}
            for i = 4, #ev.args do
                table.insert(msgParts, ev.args[i])
            end
            local msg = #msgParts > 0 and table.concat(msgParts, " ") or "Starting…"
            changed, nextEff = st.upsertSubagent(panesMeta, target.id, subId, name, "working", msg, tick, target.focused)
        elseif action == "update" then
            local subId = ev.args[2]
            local rawState = ev.args[3]
            if not subId or subId == "" or not rawState or rawState == "" then
                return { afterglow.output_error(ev, "usage: subagent update ID STATE [--name NAME] [TEXT...]\n"), afterglow.exit(ev, 2) }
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
            local prevSub = panesMeta[target.id] and panesMeta[target.id].subagents and panesMeta[target.id].subagents[subId]
            local prevSubState = prevSub and prevSub.state or ""
            changed, nextEff = st.upsertSubagent(panesMeta, target.id, subId, name, rawState, msg, tick, target.focused)
            local normSub = st.normalize(rawState)
            if not target.focused and (normSub == "blocked" or normSub == "error") and prevSubState ~= normSub then
                local cur = panesMeta[target.id] and panesMeta[target.id].subagents and panesMeta[target.id].subagents[subId]
                notifySub = {
                    name = cur and cur.name or (name or subId),
                    state = normSub,
                    text = msg or (normSub == "blocked" and "Needs approval" or "Subagent error"),
                }
            end
        elseif action == "stop" then
            local subId = ev.args[2]
            if not subId or subId == "" then
                return { afterglow.output_error(ev, "usage: subagent stop ID [done|error|idle] [TEXT...]\n"), afterglow.exit(ev, 2) }
            end
            local rawState = (ev.args[3] and ev.args[3] ~= "") and ev.args[3] or "done"
            local msgParts = {}
            for i = 4, #ev.args do
                table.insert(msgParts, ev.args[i])
            end
            local msg = #msgParts > 0 and table.concat(msgParts, " ") or nil
            changed, nextEff = st.upsertSubagent(panesMeta, target.id, subId, nil, rawState, msg, tick, target.focused)
            local normSub = st.normalize(rawState)
            if not target.focused and normSub == "error" then
                local cur = panesMeta[target.id] and panesMeta[target.id].subagents and panesMeta[target.id].subagents[subId]
                notifySub = {
                    name = cur and cur.name or subId,
                    state = "error",
                    text = msg or "Subagent failed",
                }
            end
        elseif action == "finish-all" then
            local rawState = (ev.args[2] and ev.args[2] ~= "") and ev.args[2] or "done"
            local msgParts = {}
            for i = 3, #ev.args do
                table.insert(msgParts, ev.args[i])
            end
            local msg = #msgParts > 0 and table.concat(msgParts, " ") or nil
            changed, nextEff = st.finishActiveSubagents(panesMeta, target.id, rawState, msg, tick)
        elseif action == "clear" then
            changed, nextEff = st.clearSubagents(panesMeta, target.id, false)
        elseif action == "clear-finished" then
            changed, nextEff = st.clearSubagents(panesMeta, target.id, true)
        else
            return { afterglow.output_error(ev, "unknown subagent action: " .. tostring(action) .. "\n"), afterglow.exit(ev, 2) }
        end

        local effects = signalForState(target, nextEff, changed)
        if notifySub then
            table.insert(
                effects,
                afterglow.notify(
                    st.paneLabel(target, panesMeta[target.id], ev.terminal) .. " › " .. notifySub.name,
                    notifySub.text,
                    target
                )
            )
        end
        for _, eff in ipairs(flushDocks(ev.terminal)) do
            table.insert(effects, eff)
        end
        table.insert(effects, afterglow.output(ev, nextEff .. "\n"))
        return effects
    elseif command == "attach" then
        local sessName = ev.args[1]
        if not sessName or sessName == "" then
            return { afterglow.output_error(ev, "usage: attach SESSION\n"), afterglow.exit(ev, 2) }
        end
        return afterglow.mux_attach(sessName)
    elseif command == "use-shaders" then
        if not target then
            return { afterglow.output_error(ev, "no active pane\n"), afterglow.exit(ev, 1) }
        end
        return afterglow.action(target, "use_package_shaders")
    end

    return { afterglow.output_error(ev, "unknown command: " .. tostring(command) .. "\n"), afterglow.exit(ev, 2) }
end

return script
