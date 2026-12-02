-- SPDX-FileCopyrightText: 2026 Phosphor Works Team
-- SPDX-License-Identifier: GPL-3.0-or-later

-- The triage key mode, which goes through the panes that need attention, and
-- the overlay that shows the Git diff of a pane.
local st = require("state")

local M = {}

export type TriageState = {
    active: boolean,
    return_pane: number?,
    current_pane: number?,
    window_id: number?,
}

M.LABEL = "Triage · Enter Focus · y/n Reply · v Diff · Tab Next · Esc Back"

function M.new(): TriageState
    return {
        active = false,
        return_pane = nil,
        current_pane = nil,
        window_id = nil,
    }
end

function M.reset(triage: TriageState)
    triage.active = false
    triage.return_pane = nil
    triage.current_pane = nil
    triage.window_id = nil
end

-- Why the Git commands of the fleet cannot run for the pane, or nil. They run
-- on this computer: the directory of a pane on another host, or of another
-- user, is not a directory here.
function M.localDirectoryProblem(pane: any): string?
    if not pane then
        return "The pane is gone"
    end
    if (pane.context or "") ~= "" or (pane.session_host or "") ~= "" then
        return "The pane runs on another host or as another user"
    end
    if type(pane.cwd) ~= "string" or string.sub(pane.cwd, 1, 1) ~= "/" then
        return "The directory of the pane is not known"
    end
    return nil
end

-- The overlay with the Git diff of the pane's directory, or nil and why not.
function M.diffOverlay(pane: any): (any?, string?)
    local problem = M.localDirectoryProblem(pane)
    if problem then
        return nil, problem
    end
    -- delta when it is installed, else less -R. No external diff or text
    -- conversion that the repository's configuration names runs.
    local shCmd = "if command -v delta >/dev/null 2>&1; then git diff --no-ext-diff --no-textconv --color=always | delta --paging=always; "
        .. "else git diff --no-ext-diff --no-textconv --color=always | less -R; fi"
    return afterglow.overlay(pane, { "sh", "-c", shCmd }, {
        cwd = pane.cwd,
        title = "Git diff · " .. st.truncate(st.basename(pane.cwd), 48),
        width = "85%",
        height = "80%",
        position = "center",
        border = true,
        capture = "none",
    }),
        nil
end

-- Focuses the next pane that needs attention. With @p enterKeyMode, or while
-- triage runs, the key mode goes to the window of that pane.
-- Returns the effects, and whether a pane was chosen.
function M.jumpNext(triage: TriageState, terminal: any, panesMeta: { [number]: st.PaneMeta }, enterKeyMode: boolean): ({ any }, boolean)
    local queue = st.attentionQueue(terminal, panesMeta)
    if #queue == 0 then
        local target = terminal.active_pane ~= 0 and terminal.active_pane or nil
        if target then
            return { afterglow.notify("Agent Fleet", "No agent needs attention", target) }, false
        end
        return {}, false
    end

    -- The first pane of the queue that does not have the focus, else the first.
    local chosen = queue[1].pane
    if #queue > 1 and chosen.id == terminal.active_pane then
        chosen = queue[2].pane
    end

    if not triage.active and terminal.active_pane ~= 0 then
        triage.return_pane = terminal.active_pane
    end
    local moved = triage.active and triage.window_id ~= chosen.window
    triage.current_pane = chosen.id
    triage.window_id = chosen.window

    local effects = { afterglow.focus(chosen) }
    -- A key mode belongs to one window: the keys of the chosen pane's window
    -- go to the triage only when the mode moves there.
    if enterKeyMode or moved then
        triage.active = true
        table.insert(effects, afterglow.key_mode(chosen, M.LABEL))
    end
    return effects, true
end

local function backToStart(triage: TriageState, terminal: any, effects: { any })
    if triage.return_pane and triage.return_pane ~= triage.current_pane then
        local back = afterglow.panes(terminal, "pane", triage.return_pane)[1]
        if back then
            table.insert(effects, afterglow.focus(back))
        end
    end
end

-- Answers the prompt of the pane that triage shows, when that pane waits for
-- it. @p text: what the answer types. Returns nil for another pane.
local function answer(triage: TriageState, ev: any, panesMeta: { [number]: st.PaneMeta }, text: string, nextState: st.AgentState, note: string): { any }?
    local paneId = ev.pane and ev.pane.id
    local meta = paneId and panesMeta[paneId]
    if not paneId or paneId ~= triage.current_pane or st.effectiveState(meta) ~= "blocked" then
        return nil
    end
    meta.state = nextState
    meta.source = "agent"
    meta.unread = false
    meta.text = note
    -- The answer goes to the prompt that the pane shows, which is the prompt
    -- of a blocked subagent when one waits. The subagent goes on either way.
    for _, sid in ipairs(meta.subagent_order) do
        local sub = meta.subagents[sid]
        if sub and sub.state == "blocked" then
            sub.state = "working"
        end
    end
    return { afterglow.send_text(ev.pane, text) }
end

-- Returns the effects of a key, and whether triage took it.
function M.handleKey(triage: TriageState, ev: any, panesMeta: { [number]: st.PaneMeta }, config: any): ({ any }, boolean)
    local key = ev.key
    local noMods = not ev.ctrl and not ev.alt and not ev.meta

    if key == "Escape" or (noMods and (key == "q" or key == "Q")) then
        local effects = { afterglow.end_key_mode() }
        backToStart(triage, ev.terminal, effects)
        M.reset(triage)
        return effects, true
    end

    if noMods and (key == "Enter" or key == "Space") then
        M.reset(triage)
        return { afterglow.end_key_mode() }, true
    end

    if noMods and (key == "Tab" or key == "j" or key == "Down") then
        local effects = M.jumpNext(triage, ev.terminal, panesMeta, false)
        return effects, true
    end

    if noMods and (key == "y" or key == "Y") then
        local effects = answer(triage, ev, panesMeta, config.approve_text, "working", "Approved")
        if not effects then
            return {}, true
        end
        -- The next pane that waits, else the end of triage.
        if #st.attentionQueue(ev.terminal, panesMeta) > 0 then
            for _, eff in ipairs(M.jumpNext(triage, ev.terminal, panesMeta, false)) do
                table.insert(effects, eff)
            end
        else
            M.reset(triage)
            table.insert(effects, afterglow.end_key_mode())
        end
        return effects, true
    end

    if noMods and (key == "n" or key == "N") then
        local effects = answer(triage, ev, panesMeta, config.deny_text, "idle", "Denied")
        if not effects then
            return {}, true
        end
        M.reset(triage)
        table.insert(effects, afterglow.end_key_mode())
        return effects, true
    end

    if noMods and (key == "d" or key == "D" or key == "v" or key == "V") then
        local fullPane = ev.pane and afterglow.panes(ev.terminal, "pane", ev.pane)[1]
        local overlay, problem = M.diffOverlay(fullPane)
        M.reset(triage)
        if overlay then
            return { afterglow.end_key_mode(), overlay }, true
        end
        return { afterglow.end_key_mode(), afterglow.notify("Agent Fleet", problem or "No diff", ev.pane) }, true
    end

    return {}, false
end

return M
