-- SPDX-FileCopyrightText: 2026 Phosphor Works Team
-- SPDX-License-Identifier: GPL-3.0-or-later

-- Attention triage mode + diff popup overlay.
local st = require("state")

local M = {}

export type TriageState = {
    active: boolean,
    return_pane: number?,
    current_pane: number?,
    window_id: number?,
}

function M.new(): TriageState
    return {
        active = false,
        return_pane = nil,
        current_pane = nil,
        window_id = nil,
    }
end

function M.diffOverlay(pane: any)
    local cwd = (pane and pane.cwd and pane.cwd ~= "") and pane.cwd or "~"
    local title = "Git Diff · " .. st.basename(cwd)
    -- Use delta if installed, else fall back to less -R over colorized git diff.
    local shCmd = "if command -v delta >/dev/null 2>&1; then git diff --color=always | delta --paging=always; else git diff --color=always | less -R; fi"
    return afterglow.overlay(pane, { "sh", "-c", shCmd }, {
        cwd = cwd,
        title = title,
        width = "85%",
        height = "80%",
        position = "center",
        border = true,
        capture = "none",
    })
end

function M.jumpNext(triage: TriageState, terminal: any, panesMeta: { [number]: st.PaneMeta }, enterKeyMode: boolean): ({ any }, boolean)
    local queue = st.attentionQueue(terminal, panesMeta)
    if #queue == 0 then
        local target = terminal.active_pane ~= 0 and terminal.active_pane or nil
        if target then
            return { afterglow.notify("Agent Fleet", "No agents currently need attention", target) }, false
        end
        return {}, false
    end

    -- Pick the first queued pane that isn't already focused (or wrap to #1).
    local chosen = queue[1].pane
    if #queue > 1 and chosen.id == terminal.active_pane then
        chosen = queue[2].pane
    end

    if not triage.active and terminal.active_pane ~= 0 then
        triage.return_pane = terminal.active_pane
    end
    triage.current_pane = chosen.id
    triage.window_id = chosen.window

    local effects = { afterglow.focus(chosen) }
    if enterKeyMode then
        triage.active = true
        table.insert(effects, afterglow.key_mode(chosen, "Triage · Enter Focus · y/n Reply · v Diff · Tab Next · Esc Back"))
    end
    return effects, true
end

function M.handleKey(triage: TriageState, ev: any, panesMeta: { [number]: st.PaneMeta }, config: any): ({ any }, boolean)
    local key = ev.key
    local noMods = not ev.ctrl and not ev.alt and not ev.meta
    local pane = ev.pane or (ev.terminal.active_pane ~= 0 and { id = ev.terminal.active_pane } or nil)

    if key == "Escape" or (noMods and (key == "q" or key == "Q")) then
        triage.active = false
        local effects = { afterglow.end_key_mode() }
        if triage.return_pane and triage.return_pane ~= (pane and pane.id) then
            local back = afterglow.panes(ev.terminal, "pane", triage.return_pane)[1]
            if back then
                table.insert(effects, afterglow.focus(back))
            end
        end
        triage.return_pane = nil
        triage.current_pane = nil
        return effects, true
    end

    if noMods and (key == "Enter" or key == "Space") then
        triage.active = false
        triage.return_pane = nil
        return { afterglow.end_key_mode() }, true
    end

    if noMods and (key == "Tab" or key == "j" or key == "Down") then
        local effects = M.jumpNext(triage, ev.terminal, panesMeta, false)
        return effects, true
    end

    if noMods and (key == "y" or key == "Y") and pane then
        local text = config.approve_text or "1\n"
        local meta = panesMeta[pane.id]
        if meta then
            meta.state = "working"
            meta.unread = false
            meta.text = "approved"
        end
        local effects = {
            afterglow.send_text(pane, text),
            afterglow.signal(pane, 0, st.SIGNAL.working),
        }
        -- Advance to next blocked pane if another exists, else exit triage mode.
        local remaining = st.attentionQueue(ev.terminal, panesMeta)
        if #remaining > 0 then
            local nextEffects = M.jumpNext(triage, ev.terminal, panesMeta, false)
            for _, eff in ipairs(nextEffects) do
                table.insert(effects, eff)
            end
        else
            triage.active = false
            table.insert(effects, afterglow.end_key_mode())
        end
        return effects, true
    end

    if noMods and (key == "n" or key == "N") and pane then
        local text = config.deny_text or "3\n"
        local meta = panesMeta[pane.id]
        if meta then
            meta.state = "idle"
            meta.unread = false
            meta.text = "denied"
        end
        triage.active = false
        return {
            afterglow.send_text(pane, text),
            afterglow.signal(pane, 0, st.SIGNAL.idle),
            afterglow.end_key_mode(),
        }, true
    end

    if noMods and (key == "d" or key == "D" or key == "v" or key == "V") and pane then
        local fullPane = afterglow.panes(ev.terminal, "pane", pane)[1]
        if fullPane then
            triage.active = false
            return {
                afterglow.end_key_mode(),
                M.diffOverlay(fullPane),
            }, true
        end
    end

    return {}, false
end

return M
