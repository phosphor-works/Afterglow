-- SPDX-FileCopyrightText: 2026 Phosphor Works Team
-- SPDX-License-Identifier: GPL-3.0-or-later

-- Scripted Fleet Overview Key Mode:
--   hjkl / Arrows       : 2D spatial navigation across splits and tabs
--   Tab / Shift+Tab     : cycle cards
--   1-9                 : jump straight to numbered card
--   n / !               : highlight next blocked/errored card
--   v / d               : close overview and open git diff overlay for highlighted card
--   a                   : close overview and enter attention triage mode
--   g / s               : close overview and open spawn agent / worktree dialog
--   x                   : close highlighted pane
--   Enter / Space       : focus highlighted pane and close overview
--   Leader, <key>       : honors your configured Leader chords (e.g. Leader, D closes)
--   Esc / q             : close overview and keep previous focus
local st = require("state")
local triageMod = require("triage")

local M = {}

export type OverviewState = {
    active: boolean,
    window_id: number?,
    pane_id: number?,
    leader_pending: boolean,
}

function M.new(): OverviewState
    return {
        active = false,
        window_id = nil,
        pane_id = nil,
        leader_pending = false,
    }
end

local function windowOf(terminal: any, windowId: number?)
    for _, w in ipairs((terminal and terminal.windows) or {}) do
        if w.id == windowId then
            return w
        end
    end
    return nil
end

local KEY_ALIASES: { [string]: string } = {
    ["return"] = "enter",
    ["esc"] = "escape",
    ["pgup"] = "pageup",
    ["pgdown"] = "pagedown",
    ["del"] = "delete",
    ["ins"] = "insert",
    ["bs"] = "backspace",
    ["space"] = "space",
}

local function normalizeKeyName(raw: string): string
    local lower = string.lower(raw)
    return KEY_ALIASES[lower] or lower
end

-- Matches an on_key event against a Qt NativeText single-key chord such as
-- "Ctrl+Space", "Ctrl+Shift+D", "Alt+O", or "F".
function M.matchesKeySpec(ev: any, spec: string?): boolean
    if not ev or type(ev.key) ~= "string" or type(spec) ~= "string" or spec == "" then
        return false
    end
    local wantCtrl = false
    local wantShift = false
    local wantAlt = false
    local wantMeta = false
    local rest = spec
    while true do
        local prefix, tail = string.match(rest, "^(Ctrl)%+(.+)$")
        if not prefix then
            prefix, tail = string.match(rest, "^(Shift)%+(.+)$")
        end
        if not prefix then
            prefix, tail = string.match(rest, "^(Alt)%+(.+)$")
        end
        if not prefix then
            prefix, tail = string.match(rest, "^(Meta)%+(.+)$")
        end
        if not prefix or not tail then
            break
        end
        if prefix == "Ctrl" then
            wantCtrl = true
        elseif prefix == "Shift" then
            wantShift = true
        elseif prefix == "Alt" then
            wantAlt = true
        elseif prefix == "Meta" then
            wantMeta = true
        end
        rest = tail
    end

    local wantKey = normalizeKeyName(rest)
    local gotKey = normalizeKeyName(ev.key)
    if gotKey ~= wantKey then
        return false
    end
    if (ev.ctrl == true) ~= wantCtrl then
        return false
    end
    if (ev.alt == true) ~= wantAlt then
        return false
    end
    if (ev.meta == true) ~= wantMeta then
        return false
    end
    -- Letters and named keys check Shift explicitly; shifted punctuation like "!"
    -- already carries Shift in ev.key.
    local isWordOrDigit = string.match(wantKey, "^[a-z0-9]+$") ~= nil
    if isWordOrDigit or wantShift then
        if (ev.shift == true) ~= wantShift then
            return false
        end
    end
    return true
end

local function leaderSuffix(binding: string, leader: string): string?
    if leader == "" or #binding <= #leader + 2 then
        return nil
    end
    if string.sub(binding, 1, #leader) ~= leader or string.sub(binding, #leader + 1, #leader + 2) ~= ", " then
        return nil
    end
    local rest = string.sub(binding, #leader + 3)
    if string.find(rest, ", ", 1, true) then
        return nil
    end
    return rest
end

local function leaderChordFor(keybinds: any, cmdName: string): string?
    local leader = (keybinds and type(keybinds.leader) == "string") and keybinds.leader or ""
    local cmds = (keybinds and type(keybinds.commands) == "table") and keybinds.commands or nil
    local list = cmds and cmds[cmdName]
    if leader == "" or type(list) ~= "table" then
        return nil
    end
    for _, b in ipairs(list) do
        if type(b) == "string" then
            local suffix = leaderSuffix(b, leader)
            if suffix then
                return string.lower(suffix)
            end
        end
    end
    return nil
end

function M.badgeLabel(window: any, keybinds: any?, config: any?, leaderPending: boolean?): string
    local cols = (window and window.cols) or 100
    if leaderPending then
        local leader = (keybinds and type(keybinds.leader) == "string") and keybinds.leader or "Leader"
        local customLabel = (config and type(config.leader_label) == "string" and config.leader_label ~= "")
            and config.leader_label
            or nil
        local prefix = customLabel or string.gsub(leader, "Ctrl%+", "C-")
        local parts = { "Overview [" .. prefix .. " …]" }
        local items = {
            { cmd = "overview", label = "Close" },
            { cmd = "menu", label = "Menu" },
            { cmd = "triage", label = "Triage" },
            { cmd = "spawn", label = "Spawn" },
            { cmd = "toggle-sidebar", label = "Sidebar" },
        }
        for _, item in ipairs(items) do
            local k = leaderChordFor(keybinds, item.cmd)
            if k then
                table.insert(parts, k .. " " .. item.label)
            end
        end
        table.insert(parts, "Esc")
        return table.concat(parts, " · ")
    end

    if config and config.overview_hints == false then
        return "Overview · Esc"
    end
    if cols >= 104 then
        return "Overview · hjkl/1-9 · v Diff · n Next · a Triage · g Spawn · x Close · Enter · Esc"
    elseif cols >= 68 then
        return "Overview · hjkl/1-9 · v Diff · n Next · x Close · Esc"
    end
    return "Overview · 1-9 · Enter · Esc"
end

function M.sync(ov: OverviewState, terminal: any): boolean
    if not ov.active then
        return false
    end
    for _, w in ipairs(terminal.windows or {}) do
        if w.id == ov.window_id then
            if not (w.overview and w.overview.open) then
                ov.active = false
                ov.window_id = nil
                ov.pane_id = nil
                ov.leader_pending = false
                return true
            end
            return false
        end
    end
    ov.active = false
    ov.window_id = nil
    ov.pane_id = nil
    ov.leader_pending = false
    return true
end

function M.open(ov: OverviewState, pane: any, terminal: any?, keybinds: any?, config: any?): ({ any }, any?)
    if not pane then
        return {}, nil
    end
    -- Toggle closed if this window's overview is already open.
    if terminal and terminal.windows then
        for _, w in ipairs(terminal.windows) do
            if w.id == pane.window and w.overview and w.overview.open then
                ov.active = false
                ov.window_id = nil
                ov.pane_id = nil
                ov.leader_pending = false
                return { afterglow.overview(pane, "choose"), afterglow.end_key_mode() }, terminal
            end
        end
    end
    local data, err, res = afterglow.await(afterglow.overview(pane, "open"))
    if err or not (data and data.open) then
        ov.active = false
        ov.window_id = nil
        ov.pane_id = nil
        ov.leader_pending = false
        return {}, res and res.terminal or nil
    end
    ov.active = true
    ov.window_id = pane.window
    ov.pane_id = pane.id
    ov.leader_pending = false
    local freshTerm = res and res.terminal or terminal
    local win = windowOf(freshTerm, pane.window)
    return {
        afterglow.key_mode(pane, M.badgeLabel(win, keybinds, config, false)),
    }, freshTerm
end

local function nextAttentionCard(terminal: any, windowId: number?, highlighted: number?, panesMeta: { [number]: st.PaneMeta }): number?
    local queue = st.attentionQueue(terminal, panesMeta)
    local pick: number? = nil
    for _, entry in ipairs(queue) do
        if entry.pane.window == windowId then
            if not pick then
                pick = entry.pane.id
            end
            if entry.pane.id ~= highlighted then
                return entry.pane.id
            end
        end
    end
    return pick
end

-- Returns (effects, handled, followUpAction?) where followUpAction is an optional
-- fleet command ("menu", "triage", "spawn", "toggle-sidebar", etc.) handled by init.luau.
function M.handleKey(
    ov: OverviewState,
    ev: any,
    panesMeta: { [number]: st.PaneMeta },
    keybinds: any?,
    config: any?
): ({ any }, boolean, string?)
    local key = ev.key
    local pane = ev.pane or (ev.terminal.active_pane ~= 0 and { id = ev.terminal.active_pane } or nil)
    if not pane then
        ov.active = false
        ov.window_id = nil
        ov.pane_id = nil
        ov.leader_pending = false
        return { afterglow.end_key_mode() }, true, nil
    end

    local winId = ov.window_id or pane.window
    local win = windowOf(ev.terminal, winId)
    local ovInfo = win and win.overview or nil
    if not (ovInfo and ovInfo.open) then
        ov.active = false
        ov.window_id = nil
        ov.pane_id = nil
        ov.leader_pending = false
        return { afterglow.end_key_mode() }, true, nil
    end

    local cards = ovInfo.cards or {}
    local highlighted = ovInfo.highlighted or pane.id
    local leader = (keybinds and type(keybinds.leader) == "string") and keybinds.leader or ""
    local cmds = (keybinds and type(keybinds.commands) == "table") and keybinds.commands or {}

    local function closeCancel(): ({ any }, boolean, string?)
        ov.active = false
        ov.window_id = nil
        ov.pane_id = nil
        ov.leader_pending = false
        return { afterglow.overview(pane, "close"), afterglow.end_key_mode() }, true, nil
    end

    -- 1. If a Leader prefix is pending inside Overview, match configured "Leader, <key>" chords.
    if ov.leader_pending then
        ov.leader_pending = false
        if key == "Escape" then
            return { afterglow.key_mode(pane, M.badgeLabel(win, keybinds, config, false)) }, true, nil
        end
        for cmdName, list in pairs(cmds) do
            if type(list) == "table" then
                for _, binding in ipairs(list) do
                    if type(binding) == "string" then
                        local suffix = leaderSuffix(binding, leader)
                        if suffix and M.matchesKeySpec(ev, suffix) then
                            if cmdName == "overview" then
                                return closeCancel()
                            elseif cmdName == "menu" or cmdName == "triage" or cmdName == "spawn" then
                                ov.active = false
                                ov.window_id = nil
                                ov.pane_id = nil
                                return { afterglow.overview(pane, "close"), afterglow.end_key_mode() }, true, cmdName
                            elseif cmdName == "diff" then
                                local target = highlighted and afterglow.panes(ev.terminal, "pane", highlighted)[1] or nil
                                if target then
                                    ov.active = false
                                    ov.window_id = nil
                                    ov.pane_id = nil
                                    return {
                                        afterglow.overview(pane, "choose"),
                                        afterglow.end_key_mode(),
                                        triageMod.diffOverlay(target),
                                    }, true, nil
                                end
                            elseif cmdName == "next-attention" then
                                local pick = nextAttentionCard(ev.terminal, winId, highlighted, panesMeta)
                                local effects = { afterglow.key_mode(pane, M.badgeLabel(win, keybinds, config, false)) }
                                if pick then
                                    table.insert(effects, afterglow.overview_move(pane, 0, pick))
                                end
                                return effects, true, nil
                            elseif cmdName == "toggle-sidebar"
                                or cmdName == "toggle-footer"
                                or cmdName == "toggle-topbar"
                                or cmdName == "toggle-headers"
                            then
                                return { afterglow.key_mode(pane, M.badgeLabel(win, keybinds, config, false)) }, true, cmdName
                            end
                        end
                    end
                end
            end
        end
        return { afterglow.key_mode(pane, M.badgeLabel(win, keybinds, config, false)) }, true, nil
    end

    -- 2. Match configured single-key toggle binding for script:agent-fleet.overview.
    if type(cmds["overview"]) == "table" then
        for _, binding in ipairs(cmds["overview"]) do
            if type(binding) == "string" and not string.find(binding, ", ", 1, true) and M.matchesKeySpec(ev, binding) then
                return closeCancel()
            end
        end
    end

    -- 3. Start a Leader prefix when the user presses Keybinds.leader (e.g. Ctrl+Space).
    if leader ~= "" and M.matchesKeySpec(ev, leader) then
        ov.leader_pending = true
        return { afterglow.key_mode(pane, M.badgeLabel(win, keybinds, config, true)) }, true, nil
    end

    local noMods = not ev.ctrl and not ev.alt and not ev.meta

    -- Cancel / close
    if key == "Escape" or (noMods and (key == "q" or key == "Q")) then
        return closeCancel()
    end

    -- Choose highlighted pane (unmodified Enter or Space only so Ctrl+Space never misfires)
    if noMods and (key == "Enter" or key == "Space") then
        ov.active = false
        ov.window_id = nil
        ov.pane_id = nil
        ov.leader_pending = false
        return { afterglow.overview(pane, "choose"), afterglow.end_key_mode() }, true, nil
    end

    -- Cycle cards
    if noMods and key == "Tab" and ev.shift then
        return { afterglow.overview_move(pane, -1) }, true, nil
    end
    if noMods and key == "Tab" then
        return { afterglow.overview_move(pane, 1) }, true, nil
    end

    -- 2D spatial navigation (across splits inside a tab AND across tabs)
    if noMods and (key == "Right" or key == "l") then
        return { afterglow.overview_move(pane, "right") }, true, nil
    end
    if noMods and (key == "Left" or key == "h") then
        return { afterglow.overview_move(pane, "left") }, true, nil
    end
    if noMods and (key == "Down" or key == "j") then
        return { afterglow.overview_move(pane, "down") }, true, nil
    end
    if noMods and (key == "Up" or key == "k") then
        return { afterglow.overview_move(pane, "up") }, true, nil
    end
    if noMods and key == "Home" and cards[1] then
        return { afterglow.overview_move(pane, 0, cards[1]) }, true, nil
    end
    if noMods and key == "End" and cards[#cards] then
        return { afterglow.overview_move(pane, 0, cards[#cards]) }, true, nil
    end

    -- 1-9 direct card jump
    if noMods then
        local num = tonumber(key)
        if num and num >= 1 and num <= 9 and cards[num] then
            ov.active = false
            ov.window_id = nil
            ov.pane_id = nil
            ov.leader_pending = false
            return {
                afterglow.overview_move(pane, 0, cards[num]),
                afterglow.overview(pane, "choose"),
                afterglow.end_key_mode(),
            }, true, nil
        end
    end

    -- n / ! jumps highlight to next blocked or errored card in this window
    if noMods and (key == "!" or key == "n" or key == "N") then
        local pick = nextAttentionCard(ev.terminal, winId, highlighted, panesMeta)
        if pick then
            return { afterglow.overview_move(pane, 0, pick) }, true, nil
        end
        return {}, true, nil
    end

    -- v / d opens git diff overlay for the highlighted pane
    if noMods and (key == "v" or key == "V" or key == "d" or key == "D") then
        local target = highlighted and afterglow.panes(ev.terminal, "pane", highlighted)[1] or nil
        if target then
            ov.active = false
            ov.window_id = nil
            ov.pane_id = nil
            ov.leader_pending = false
            return {
                afterglow.overview(pane, "choose"),
                afterglow.end_key_mode(),
                triageMod.diffOverlay(target),
            }, true, nil
        end
        return {}, true, nil
    end

    -- a switches cleanly to Attention Triage mode
    if noMods and (key == "a" or key == "A") then
        ov.active = false
        ov.window_id = nil
        ov.pane_id = nil
        ov.leader_pending = false
        return { afterglow.overview(pane, "close"), afterglow.end_key_mode() }, true, "triage"
    end

    -- g / s closes overview and opens Spawn Agent / Worktree dialog
    if noMods and (key == "g" or key == "G" or key == "s" or key == "S") then
        ov.active = false
        ov.window_id = nil
        ov.pane_id = nil
        ov.leader_pending = false
        return { afterglow.overview(pane, "close"), afterglow.end_key_mode() }, true, "spawn"
    end

    -- x closes the highlighted pane
    if noMods and (key == "x" or key == "X") then
        if highlighted and highlighted ~= 0 then
            return { afterglow.close(highlighted) }, true, nil
        end
        return {}, true, nil
    end

    return {}, false, nil
end

return M
