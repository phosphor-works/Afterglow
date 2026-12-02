-- SPDX-FileCopyrightText: 2026 Phosphor Works Team
-- SPDX-License-Identifier: GPL-3.0-or-later

-- Semantic state model, cohesive truecolor palette, UTF-8 display-width helpers,
-- and smart label formatting for panes and detached aglow-mux sessions.
local M = {}

export type AgentState = "blocked" | "error" | "working" | "done" | "idle"

export type SubagentMeta = {
    id: string,
    name: string,
    state: AgentState,
    text: string,
    since: number,
    finished_at: number?,
    source: string?,
    age_label: string?,
    screen_key: string?,
}

export type ScreenSubagent = {
    agent_type: string,
    name: string,
    text: string,
    age: string,
    raw: string,
}

export type PaneMeta = {
    state: AgentState,
    text: string,
    agent: string,
    role: string,
    pr: string,
    port: string,
    detected_port: string,
    progress: string,
    since: number,
    unread: boolean,
    last_exit: number?,
    duration_ms: number?,
    subagents: { [string]: SubagentMeta },
    subagent_order: { string },
}

export type MuxSession = {
    name: string,
    attached: boolean,
    panes: number,
    agent: boolean,
    bound: number,
    blocked: number,
    working: number,
    done: number,
    error: number,
    attention_text: string,
}

M.PRIORITY = {
    blocked = 4,
    error = 3,
    working = 2,
    done = 1,
    idle = 0,
}

-- Encoded into shader uSignal[0] for agent-fleet.rim.
M.SIGNAL = {
    idle = 0,
    working = 1,
    blocked = 2,
    done = 3,
    error = 4,
}

M.ICON = {
    blocked = "▲",
    error = "✕",
    working = "●",
    done = "✓",
    idle = "○",
}

M.LABEL = {
    blocked = "BLOCKED",
    error = "ERROR",
    working = "WORKING",
    done = "DONE",
    idle = "IDLE",
}

-- Cohesive dark obsidian/navy chrome palette harmonized with afterglow-dark + phosphor-depths.
M.THEME = {
    bar_bg = "#11141D",
    sidebar_bg = "#10131C",
    header_bg = "#141824",
    surface = "#1B2131",
    surface_hi = "#232B3E",
    focused_bg = "#1B2438",
    hover_bg = "#2A344D",
    border = "#242C40",
    rule = "#1F2638",
    text = "#D8E0EE",
    text_strong = "#F8FAFC",
    text_muted = "#8B96AE",
    text_subtle = "#5E6982",
    accent = "#38BDF8",
    accent_dim = "#25455C",
    accent_bg = "#152838",
    mux_fg = "#C084FC",
    mux_bg = "#251936",
    danger_bg = "#E11D48",
    danger_fg = "#FFFFFF",
}

-- Semantic state styles: refined tinted badges for normal chrome, high-contrast solids for alerts.
M.COLORS = {
    blocked = { fg = "#FBBF24", bg = "#342610", solid_fg = "#11141D", solid_bg = "#F59E0B", text = "#FBBF24" },
    error = { fg = "#FB7185", bg = "#361622", solid_fg = "#FFFFFF", solid_bg = "#E11D48", text = "#FB7185" },
    working = { fg = "#38BDF8", bg = "#14293A", solid_fg = "#11141D", solid_bg = "#38BDF8", text = "#38BDF8" },
    done = { fg = "#34D399", bg = "#122E25", solid_fg = "#11141D", solid_bg = "#10B981", text = "#34D399" },
    idle = { fg = "#94A3B8", bg = "#1B2131", solid_fg = "#E2E8F0", solid_bg = "#334155", text = "#6B768F" },
}

-- Interactive TUIs and shells that report status via OSC 7501/hooks or stay idle at a prompt;
-- launching them should not pin the pane permanently into "working".
local INTERACTIVE_PROCS: { [string]: boolean } = {
    claude = true,
    agy = true,
    codex = true,
    aider = true,
    opencode = true,
    fish = true,
    bash = true,
    zsh = true,
    sh = true,
    nu = true,
    vim = true,
    nvim = true,
    hx = true,
    helix = true,
    less = true,
    man = true,
    htop = true,
    btop = true,
    top = true,
    tmux = true,
    lazygit = true,
}

function M.isInteractiveCommand(cmd: string?): boolean
    if not cmd or cmd == "" then
        return false
    end
    local first = string.match(cmd, "^%s*(%S+)") or ""
    -- Strip leading env assignments or path components.
    local base = string.match(first, "([^/]+)$") or first
    return INTERACTIVE_PROCS[string.lower(base)] == true
end

local function normalizeState(raw: string?): AgentState
    if not raw or raw == "" then
        return "idle"
    end
    local s = string.lower(raw)
    if s == "blocked" or s == "waiting" or s == "input" or s == "attention" or s == "approval" or s == "needs_input" then
        return "blocked"
    end
    if s == "error" or s == "failed" or s == "fail" then
        return "error"
    end
    if s == "working" or s == "running" or s == "busy" or s == "thinking" or s == "active" then
        return "working"
    end
    if s == "done" or s == "finished" or s == "complete" or s == "completed" or s == "ready" then
        return "done"
    end
    return "idle"
end

M.normalize = normalizeState

function M.initialPaneState(pane: any): (AgentState, string?)
    local raw = pane.status
    if raw and raw ~= "" and raw ~= "idle" then
        local txt = (pane.status_text and pane.status_text ~= "") and pane.status_text or nil
        return normalizeState(raw), txt
    end
    if pane.command and pane.command ~= "" and not M.isInteractiveCommand(pane.command) then
        return "working", nil
    end
    return "idle", nil
end

function M.ensure(panesMeta: { [number]: PaneMeta }, paneId: number, tick: number): PaneMeta
    local entry = panesMeta[paneId]
    if not entry then
        entry = {
            state = "idle",
            text = "",
            agent = "",
            role = "",
            pr = "",
            port = "",
            detected_port = "",
            progress = "",
            since = tick,
            unread = false,
            last_exit = nil,
            duration_ms = nil,
            subagents = {},
            subagent_order = {},
        }
        panesMeta[paneId] = entry
    else
        if not entry.subagents then
            entry.subagents = {}
        end
        if not entry.subagent_order then
            entry.subagent_order = {}
        end
    end
    return entry
end

local SUBAGENT_DONE_TTL = 20
local SUBAGENT_ERROR_TTL = 45

local function removeSubagentKey(entry: PaneMeta, subId: string)
    entry.subagents[subId] = nil
    for i = #entry.subagent_order, 1, -1 do
        if entry.subagent_order[i] == subId then
            table.remove(entry.subagent_order, i)
        end
    end
end

local function isGenericAgentName(name: string?): boolean
    if not name or name == "" then
        return true
    end
    local low = string.lower(name)
    return low == "general-purpose" or low == "subagent" or low == "agent" or string.match(low, "^sub%-") ~= nil
end

local function trimStr(s: string?): string
    return string.match(s or "", "^%s*(.-)%s*$") or ""
end

local function stringsOverlap(a: string?, b: string?): boolean
    local la = string.lower(trimStr(a))
    local lb = string.lower(trimStr(b))
    if #la < 4 or #lb < 4 then
        return false
    end
    return string.find(la, lb, 1, true) ~= nil or string.find(lb, la, 1, true) ~= nil
end

function M.upsertSubagent(
    panesMeta: { [number]: PaneMeta },
    paneId: number,
    subId: string,
    name: string?,
    rawState: string?,
    text: string?,
    tick: number,
    focused: boolean
): (boolean, AgentState)
    local entry = M.ensure(panesMeta, paneId, tick)
    local prevEff = M.effectiveState(entry)
    local cleanId = string.gsub(subId or "", "[\r\n\t]+", "")
    if cleanId == "" then
        return false, prevEff
    end

    local nextState = normalizeState(rawState or "working")
    local existing = entry.subagents[cleanId]
    if nextState == "idle" then
        if existing then
            removeSubagentKey(entry, cleanId)
        end
        local nextEff = M.effectiveState(entry)
        return nextEff ~= prevEff, nextEff
    end

    -- Promote a matching screen-discovered entry in place when a real hook agent_id arrives.
    if not existing then
        local promoteId: string? = nil
        for _, sid in ipairs(entry.subagent_order) do
            local cand = entry.subagents[sid]
            if cand and cand.source == "screen" and cand.finished_at == nil then
                if stringsOverlap(cand.name, name) or stringsOverlap(cand.text, text) or stringsOverlap(cand.name, text) then
                    promoteId = sid
                    break
                end
            end
        end
        if promoteId then
            local promoted = entry.subagents[promoteId]
            entry.subagents[promoteId] = nil
            promoted.id = cleanId
            promoted.source = "hook"
            entry.subagents[cleanId] = promoted
            for i, sid in ipairs(entry.subagent_order) do
                if sid == promoteId then
                    entry.subagent_order[i] = cleanId
                    break
                end
            end
            existing = promoted
        end
    end

    if not existing then
        local cleanName = (name and name ~= "") and string.gsub(name, "[\r\n\t]+", " ") or cleanId
        existing = {
            id = cleanId,
            name = cleanName,
            state = nextState,
            text = text and string.gsub(text, "[\r\n\t]+", " ") or "",
            since = tick,
            finished_at = (nextState == "done" or nextState == "error") and tick or nil,
            source = "hook",
            age_label = nil,
            screen_key = nil,
        }
        entry.subagents[cleanId] = existing
        table.insert(entry.subagent_order, cleanId)
    else
        existing.source = "hook"
        if name and name ~= "" then
            -- Never overwrite a descriptive name with a generic fallback like "general-purpose".
            if not isGenericAgentName(name) or isGenericAgentName(existing.name) then
                existing.name = string.gsub(name, "[\r\n\t]+", " ")
            end
        end
        if existing.state ~= nextState then
            existing.state = nextState
            existing.since = tick
        end
        if text ~= nil then
            existing.text = string.gsub(text, "[\r\n\t]+", " ")
        end
        if nextState == "done" or nextState == "error" then
            existing.finished_at = tick
        else
            existing.finished_at = nil
        end
    end

    local nextEff = M.effectiveState(entry)
    if (nextState == "blocked" or nextState == "error") and not focused then
        entry.unread = true
    end
    return nextEff ~= prevEff, nextEff
end

local function compactElapsed(raw: string?): string
    if not raw or raw == "" then
        return ""
    end
    local h, m = string.match(raw, "(%d+)h%s*(%d+)m")
    if h and m then
        return string.format("%dh%02d", tonumber(h) or 0, tonumber(m) or 0)
    end
    local mins = string.match(raw, "(%d+)m")
    if mins then
        return mins .. "m"
    end
    local secs = string.match(raw, "(%d+)s")
    if secs then
        return secs .. "s"
    end
    return ""
end

-- Parses Claude Code's bottom live subagent switcher:
--   ● main
--   ◯ general-purpose  waiting on 1 shell · Afterglow usability gaps 3 · since 10:40 AM
--   ◯ general-purpose  Waiting for Lambent gate to finish     2h 33m 49s · ↓ 300.9k tokens
-- Returns (hasFooter, rows). hasFooter is true only when Claude's prompt/footer is visible.
function M.parseClaudeSubagents(screenText: string?): (boolean, { ScreenSubagent })
    if not screenText or screenText == "" then
        return false, {}
    end
    local lines: { string } = {}
    for line in string.gmatch(screenText .. "\n", "(.-)\n") do
        table.insert(lines, (string.gsub(line, "\r$", "")))
    end

    -- Scan from the bottom for Claude Code's `● main` / `◯ main` switcher anchor.
    local mainIdx: number? = nil
    local hasClaudeFooter = false
    local startScan = math.max(1, #lines - 28)
    for i = #lines, startScan, -1 do
        local ln = lines[i]
        if string.match(ln, "^%s*●%s+main%s*$")
            or string.match(ln, "^%s*◯%s+main%s*$")
            or string.match(ln, "^%s*◉%s+main%s*$")
        then
            mainIdx = i
            hasClaudeFooter = true
            break
        end
        if string.find(ln, "↓ to manage", 1, true)
            or string.find(ln, "shift+tab to cycle", 1, true)
            or string.find(ln, "auto mode", 1, true)
            or string.match(ln, "^❯")
        then
            hasClaudeFooter = true
        end
    end

    local rows: { ScreenSubagent } = {}
    if not mainIdx then
        return hasClaudeFooter, rows
    end

    for i = mainIdx + 1, #lines do
        local ln = lines[i]
        if trimStr(ln) == "" then
            break
        end
        local rest = string.match(ln, "^%s*◯%s+(.+)$")
            or string.match(ln, "^%s*●%s+(.+)$")
            or string.match(ln, "^%s*◉%s+(.+)$")
            or string.match(ln, "^%s*◐%s+(.+)$")
        if not rest then
            break
        end
        local agentType, body = string.match(rest, "^(%S+)%s*(.*)$")
        if agentType and agentType ~= "" then
            local clean = trimStr(body)
            local age = ""
            -- Strip trailing `· ↓ 300.9k tokens` / `↓ 300.9k tokens`
            clean = trimStr((string.gsub(clean, "%s*·?%s*↓[^·]*tokens.*$", "")))
            -- Strip trailing `· since 10:40 AM`
            clean = trimStr((string.gsub(clean, "%s*·%s*since%s+.*$", "")))
            -- Extract and strip trailing elapsed duration (`2h 33m 49s`, `11m 55s`, `45s`)
            local dur = string.match(clean, "%s+(%d+h%s+%d+m%s+%d+s)%s*$")
                or string.match(clean, "%s+(%d+h%s+%d+m)%s*$")
                or string.match(clean, "%s+(%d+m%s+%d+s)%s*$")
                or string.match(clean, "%s+(%d+[hms])%s*$")
            if dur then
                age = compactElapsed(dur)
                local idx = string.find(clean, dur, 1, true)
                if idx then
                    clean = trimStr(string.sub(clean, 1, idx - 1))
                end
            end

            local name = agentType
            local detail = clean
            -- Pattern: `waiting on 1 shell · Afterglow usability gaps 3` -> title is after ` · `
            local waitPart, titlePart = string.match(clean, "^(waiting on .- )·%s*(.+)$")
            if not waitPart then
                waitPart, titlePart = string.match(clean, "^(waiting on .-)%s+·%s+(.+)$")
            end
            if waitPart and titlePart and trimStr(titlePart) ~= "" then
                name = trimStr(titlePart)
                detail = trimStr(waitPart)
            elseif isGenericAgentName(agentType) and clean ~= "" then
                name = clean
                detail = clean
            end

            table.insert(rows, {
                agent_type = agentType,
                name = name,
                text = detail,
                age = age,
                raw = clean,
            })
        end
    end

    return hasClaudeFooter, rows
end

-- Reconciles Claude Code's live screen subagent list with hook-tracked subagents without duplicates.
function M.reconcileScreenSubagents(
    panesMeta: { [number]: PaneMeta },
    paneId: number,
    hasFooter: boolean,
    rows: { ScreenSubagent },
    tick: number,
    focused: boolean
): (boolean, AgentState)
    if not hasFooter then
        local existing = panesMeta[paneId]
        return false, M.effectiveState(existing)
    end

    local entry = M.ensure(panesMeta, paneId, tick)
    local prevEff = M.effectiveState(entry)
    local matchedRow: { [number]: boolean } = {}
    local matchedSub: { [string]: boolean } = {}

    local activeHookIds: { string } = {}
    local activeScreenIds: { string } = {}
    for _, sid in ipairs(entry.subagent_order) do
        local sub = entry.subagents[sid]
        if sub and sub.finished_at == nil then
            if sub.source == "screen" then
                table.insert(activeScreenIds, sid)
            else
                table.insert(activeHookIds, sid)
            end
        end
    end

    local function applyRowToSub(sub: SubagentMeta, row: ScreenSubagent)
        if isGenericAgentName(sub.name) and not isGenericAgentName(row.name) then
            sub.name = row.name
        end
        if row.text ~= "" and (sub.text == "" or sub.source == "screen" or sub.text == "Starting…") then
            sub.text = row.text
        end
        if row.age ~= "" then
            sub.age_label = row.age
        end
        sub.screen_key = row.name
    end

    -- Pass 1: exact or substring match on name / text / raw against active hook subagents.
    for _, sid in ipairs(activeHookIds) do
        local sub = entry.subagents[sid]
        for idx, row in ipairs(rows) do
            if not matchedRow[idx] then
                if stringsOverlap(row.raw, sub.name)
                    or stringsOverlap(row.raw, sub.text)
                    or stringsOverlap(row.name, sub.name)
                    or (sub.screen_key and sub.screen_key == row.name)
                then
                    matchedRow[idx] = true
                    matchedSub[sid] = true
                    applyRowToSub(sub, row)
                    break
                end
            end
        end
    end

    -- Pass 2: match existing screen-tracked subagents by name or slot stability.
    for _, sid in ipairs(activeScreenIds) do
        local sub = entry.subagents[sid]
        for idx, row in ipairs(rows) do
            if not matchedRow[idx] then
                if sub.name == row.name or stringsOverlap(row.raw, sub.name) then
                    matchedRow[idx] = true
                    matchedSub[sid] = true
                    sub.name = row.name
                    sub.text = row.text
                    if row.age ~= "" then
                        sub.age_label = row.age
                    end
                    sub.screen_key = row.name
                    break
                end
            end
        end
    end

    -- Pass 3: pair any remaining unmatched active hook subagents 1-to-1 with unmatched screen rows
    -- (prevents duplicates when hook uses .meta.json description while screen shows live tool description).
    for _, sid in ipairs(activeHookIds) do
        if not matchedSub[sid] then
            local sub = entry.subagents[sid]
            for idx, row in ipairs(rows) do
                if not matchedRow[idx] then
                    matchedRow[idx] = true
                    matchedSub[sid] = true
                    applyRowToSub(sub, row)
                    break
                end
            end
        end
    end

    -- Pass 4: reuse unmatched active screen slots before allocating new ones (keeps order smooth as task text changes).
    for _, sid in ipairs(activeScreenIds) do
        if not matchedSub[sid] then
            local sub = entry.subagents[sid]
            for idx, row in ipairs(rows) do
                if not matchedRow[idx] then
                    matchedRow[idx] = true
                    matchedSub[sid] = true
                    sub.name = row.name
                    sub.text = row.text
                    if row.age ~= "" then
                        sub.age_label = row.age
                    end
                    sub.screen_key = row.name
                    break
                end
            end
        end
    end

    -- Pass 5: create screen-tracked entries for newly discovered live rows.
    for idx, row in ipairs(rows) do
        if not matchedRow[idx] then
            local newId = "screen:" .. tostring(tick) .. ":" .. tostring(idx)
            while entry.subagents[newId] do
                newId = newId .. "_"
            end
            entry.subagents[newId] = {
                id = newId,
                name = row.name,
                state = "working",
                text = row.text,
                since = tick,
                finished_at = nil,
                source = "screen",
                age_label = row.age ~= "" and row.age or nil,
                screen_key = row.name,
            }
            table.insert(entry.subagent_order, newId)
            matchedSub[newId] = true
        end
    end

    -- Pass 6: any previously screen-tracked subagent no longer listed in the live footer has finished.
    for _, sid in ipairs(activeScreenIds) do
        if not matchedSub[sid] then
            local sub = entry.subagents[sid]
            if sub then
                sub.state = "done"
                sub.finished_at = tick
                sub.age_label = nil
            end
        end
    end

    local nextEff = M.effectiveState(entry)
    if (nextEff == "blocked" or nextEff == "error") and not focused then
        entry.unread = true
    end
    return nextEff ~= prevEff, nextEff
end

function M.serializeSubagents(panesMeta: { [number]: PaneMeta }): { [string]: any }
    local out: { [string]: any } = {}
    for paneId, entry in pairs(panesMeta) do
        local list = {}
        for _, sid in ipairs(entry.subagent_order or {}) do
            local sub = entry.subagents[sid]
            if sub and sub.finished_at == nil then
                table.insert(list, {
                    id = sub.id,
                    name = sub.name,
                    state = sub.state,
                    text = sub.text,
                    source = sub.source or "hook",
                    age_label = sub.age_label or "",
                })
            end
        end
        if #list > 0 then
            out[tostring(paneId)] = list
        end
    end
    return out
end

function M.restoreSubagents(panesMeta: { [number]: PaneMeta }, saved: any, terminal: any, tick: number)
    if type(saved) ~= "table" then
        return
    end
    local live: { [number]: boolean } = {}
    for _, p in ipairs(terminal.panes or {}) do
        live[p.id] = true
    end
    for pidStr, list in pairs(saved) do
        local pid = tonumber(pidStr)
        if pid and live[pid] and type(list) == "table" then
            local entry = M.ensure(panesMeta, pid, tick)
            for _, item in ipairs(list) do
                if type(item) == "table" and type(item.id) == "string" and item.id ~= "" and not entry.subagents[item.id] then
                    entry.subagents[item.id] = {
                        id = item.id,
                        name = type(item.name) == "string" and item.name or item.id,
                        state = normalizeState(type(item.state) == "string" and item.state or "working"),
                        text = type(item.text) == "string" and item.text or "",
                        since = tick,
                        finished_at = nil,
                        source = type(item.source) == "string" and item.source or "hook",
                        age_label = (type(item.age_label) == "string" and item.age_label ~= "") and item.age_label or nil,
                        screen_key = nil,
                    }
                    table.insert(entry.subagent_order, item.id)
                end
            end
        end
    end
end

function M.clearSubagents(panesMeta: { [number]: PaneMeta }, paneId: number, onlyFinished: boolean): (boolean, AgentState)
    local entry = panesMeta[paneId]
    if not entry then
        return false, "idle"
    end
    local prevEff = M.effectiveState(entry)
    if not onlyFinished then
        entry.subagents = {}
        entry.subagent_order = {}
    else
        local keep = {}
        for _, sid in ipairs(entry.subagent_order or {}) do
            local sub = entry.subagents[sid]
            if sub and sub.finished_at == nil then
                table.insert(keep, sid)
            elseif sub then
                entry.subagents[sid] = nil
            end
        end
        entry.subagent_order = keep
    end
    local nextEff = M.effectiveState(entry)
    return nextEff ~= prevEff, nextEff
end

function M.finishActiveSubagents(panesMeta: { [number]: PaneMeta }, paneId: number, rawState: string?, text: string?, tick: number): (boolean, AgentState)
    local entry = panesMeta[paneId]
    if not entry then
        return false, "idle"
    end
    local prevEff = M.effectiveState(entry)
    local targetState = normalizeState(rawState or "done")
    for _, sid in ipairs(entry.subagent_order or {}) do
        local sub = entry.subagents[sid]
        if sub and sub.finished_at == nil then
            if targetState == "idle" then
                entry.subagents[sid] = nil
            else
                sub.state = targetState
                sub.finished_at = tick
                if text and text ~= "" then
                    sub.text = string.gsub(text, "[\r\n\t]+", " ")
                end
            end
        end
    end
    if targetState == "idle" then
        local keep = {}
        for _, sid in ipairs(entry.subagent_order or {}) do
            if entry.subagents[sid] then
                table.insert(keep, sid)
            end
        end
        entry.subagent_order = keep
    end
    local nextEff = M.effectiveState(entry)
    return nextEff ~= prevEff, nextEff
end

function M.expireSubagents(panesMeta: { [number]: PaneMeta }, tick: number): { number }
    local changedPanes: { number } = {}
    for paneId, entry in pairs(panesMeta) do
        if entry.subagent_order and #entry.subagent_order > 0 then
            local prevEff = M.effectiveState(entry)
            local removedAny = false
            local keep = {}
            for _, sid in ipairs(entry.subagent_order) do
                local sub = entry.subagents[sid]
                if sub then
                    local ttl = sub.state == "error" and SUBAGENT_ERROR_TTL or SUBAGENT_DONE_TTL
                    if sub.finished_at ~= nil and (tick - sub.finished_at) >= ttl then
                        entry.subagents[sid] = nil
                        removedAny = true
                    else
                        table.insert(keep, sid)
                    end
                end
            end
            if removedAny then
                entry.subagent_order = keep
                local nextEff = M.effectiveState(entry)
                if nextEff ~= prevEff then
                    table.insert(changedPanes, paneId)
                end
            end
        end
    end
    return changedPanes
end

function M.visibleSubagents(meta: PaneMeta?): { SubagentMeta }
    local out: { SubagentMeta } = {}
    if not meta or not meta.subagent_order then
        return out
    end
    for _, sid in ipairs(meta.subagent_order) do
        local sub = meta.subagents[sid]
        if sub then
            table.insert(out, sub)
        end
    end
    return out
end

function M.activeSubagentCount(meta: PaneMeta?): number
    if not meta or not meta.subagent_order then
        return 0
    end
    local n = 0
    for _, sid in ipairs(meta.subagent_order) do
        local sub = meta.subagents[sid]
        if sub and (sub.state == "working" or sub.state == "blocked") then
            n += 1
        end
    end
    return n
end

function M.effectiveState(meta: PaneMeta?): AgentState
    if not meta then
        return "idle"
    end
    local best: AgentState = meta.state
    local bestPrio = M.PRIORITY[best] or 0
    for _, sid in ipairs(meta.subagent_order or {}) do
        local sub = meta.subagents[sid]
        if sub then
            -- Active subagents (blocked/working) and recent errors escalate the parent pane;
            -- a finished "done" subagent does not override an idle/working parent.
            if sub.state == "blocked" or sub.state == "error" or sub.state == "working" then
                local prio = M.PRIORITY[sub.state] or 0
                if prio > bestPrio then
                    best = sub.state
                    bestPrio = prio
                end
            end
        end
    end
    return best
end

function M.effectiveDetail(meta: PaneMeta?, skipWorkingSubagent: boolean?): string
    if not meta then
        return ""
    end
    -- If a subagent is blocked or errored (and parent isn't already explicitly blocked), surface which subagent needs help.
    if meta.state ~= "blocked" then
        for _, sid in ipairs(meta.subagent_order or {}) do
            local sub = meta.subagents[sid]
            if sub and sub.state == "blocked" then
                local detail = sub.text ~= "" and sub.text or "Needs input"
                return "[" .. sub.name .. "] " .. detail
            end
        end
    end
    if meta.state ~= "blocked" and meta.state ~= "error" then
        for _, sid in ipairs(meta.subagent_order or {}) do
            local sub = meta.subagents[sid]
            if sub and sub.state == "error" then
                local detail = sub.text ~= "" and sub.text or "Subagent error"
                return "[" .. sub.name .. "] " .. detail
            end
        end
    end
    if meta.text ~= "" then
        return meta.text
    end
    if not skipWorkingSubagent then
        for _, sid in ipairs(meta.subagent_order or {}) do
            local sub = meta.subagents[sid]
            if sub and sub.state == "working" then
                local detail = sub.text ~= "" and sub.text or "Working…"
                return "[" .. sub.name .. "] " .. detail
            end
        end
    end
    return ""
end

function M.setState(panesMeta: { [number]: PaneMeta }, paneId: number, rawState: string, text: string?, tick: number, focused: boolean): (boolean, AgentState)
    local entry = M.ensure(panesMeta, paneId, tick)
    local prevEff = M.effectiveState(entry)
    local nextState = normalizeState(rawState)
    local changed = entry.state ~= nextState
    if changed then
        entry.state = nextState
        entry.since = tick
    end
    if text ~= nil then
        entry.text = string.gsub(text, "[\r\n\t]+", " ")
    elseif changed then
        entry.text = ""
    end
    local nextEff = M.effectiveState(entry)
    if (nextEff == "blocked" or nextEff == "error" or nextEff == "done") and not focused then
        entry.unread = true
    elseif nextEff == "idle" or nextEff == "working" then
        entry.unread = false
    end
    return nextEff ~= prevEff, nextEff
end

function M.prune(panesMeta: { [number]: PaneMeta }, terminal: any)
    local live: { [number]: boolean } = {}
    for _, pane in ipairs(terminal.panes) do
        live[pane.id] = true
    end
    for id in pairs(panesMeta) do
        if not live[id] then
            panesMeta[id] = nil
        end
    end
end

function M.basename(path: string?): string
    if not path or path == "" then
        return ""
    end
    local trimmed = string.gsub(path, "/+$", "")
    if trimmed == "" then
        return "/"
    end
    return string.match(trimmed, "([^/]+)$") or trimmed
end

-- Approximate terminal cell width for a single Unicode scalar value.
local function codepointWidth(cp: number): number
    if cp < 0x20 or (cp >= 0x7F and cp < 0xA0) then
        return 0
    end
    -- Combining diacritical marks / variation selectors / ZWJ
    if (cp >= 0x0300 and cp <= 0x036F)
        or (cp >= 0x1AB0 and cp <= 0x1AFF)
        or (cp >= 0x200B and cp <= 0x200F)
        or (cp >= 0xFE00 and cp <= 0xFE0F)
    then
        return 0
    end
    -- Common wide emojis and East Asian Wide / Fullwidth blocks
    if cp == 0x26A1
        or (cp >= 0x1100 and cp <= 0x115F)
        or (cp >= 0x2E80 and cp <= 0x303E)
        or (cp >= 0x3041 and cp <= 0x33FF)
        or (cp >= 0x3400 and cp <= 0x4DBF)
        or (cp >= 0x4E00 and cp <= 0x9FFF)
        or (cp >= 0xAC00 and cp <= 0xD7A3)
        or (cp >= 0xF900 and cp <= 0xFAFF)
        or (cp >= 0xFE10 and cp <= 0xFE6F)
        or (cp >= 0xFF01 and cp <= 0xFF60)
        or (cp >= 0xFFE0 and cp <= 0xFFE6)
        or (cp >= 0x1F300 and cp <= 0x1FAFF)
    then
        return 2
    end
    return 1
end

-- Decodes one UTF-8 scalar starting at byte index i, returning (codepoint, nextIndex).
local function nextUtf8(s: string, i: number): (number, number)
    local b1 = string.byte(s, i)
    if not b1 then
        return 0, i
    end
    if b1 < 0x80 then
        return b1, i + 1
    elseif b1 >= 0xC2 and b1 <= 0xDF then
        local b2 = string.byte(s, i + 1)
        if b2 and b2 >= 0x80 and b2 <= 0xBF then
            return (b1 - 0xC0) * 64 + (b2 - 0x80), i + 2
        end
    elseif b1 >= 0xE0 and b1 <= 0xEF then
        local b2, b3 = string.byte(s, i + 1, i + 2)
        if b2 and b3 then
            return ((b1 - 0xE0) * 4096) + ((b2 - 0x80) * 64) + (b3 - 0x80), i + 3
        end
    elseif b1 >= 0xF0 and b1 <= 0xF4 then
        local b2, b3, b4 = string.byte(s, i + 1, i + 3)
        if b2 and b3 and b4 then
            return ((b1 - 0xF0) * 262144) + ((b2 - 0x80) * 4096) + ((b3 - 0x80) * 64) + (b4 - 0x80), i + 4
        end
    end
    return 0xFFFD, i + 1
end

function M.displayWidth(text: string?): number
    if not text or text == "" then
        return 0
    end
    local w = 0
    local i = 1
    local len = #text
    while i <= len do
        local cp, nxt = nextUtf8(text, i)
        w += codepointWidth(cp)
        i = nxt
    end
    return w
end

function M.truncate(text: string?, maxCols: number): string
    if maxCols <= 0 then
        return ""
    end
    local clean = string.gsub(text or "", "[%c]+", " ")
    if M.displayWidth(clean) <= maxCols then
        return clean
    end
    if maxCols == 1 then
        return "…"
    end
    local limit = maxCols - 1
    local w = 0
    local i = 1
    local lastEnd = 0
    local len = #clean
    while i <= len do
        local cp, nxt = nextUtf8(clean, i)
        local cw = codepointWidth(cp)
        if w + cw > limit then
            break
        end
        w += cw
        lastEnd = nxt - 1
        i = nxt
    end
    return string.sub(clean, 1, lastEnd) .. "…"
end

function M.formatAge(seconds: number): string
    if seconds < 0 then
        seconds = 0
    end
    if seconds < 60 then
        return string.format("%ds", seconds)
    end
    local mins = math.floor(seconds / 60)
    if mins < 60 then
        return string.format("%dm", mins)
    end
    local hrs = math.floor(mins / 60)
    return string.format("%dh%02d", hrs, mins % 60)
end

local function looksLikePathTitle(title: string): boolean
    return string.match(title, "^~/") ~= nil or string.match(title, "^/") ~= nil
end

-- Turns verbose shell titles like "~/Projects/foo/bar - fish" or "~/Projects/foo: agy --resume ..."
-- into clean, human-scannable labels.
function M.cleanTitle(raw: string?): string
    if not raw or raw == "" then
        return ""
    end
    local t = string.match(raw, "^%s*(.-)%s*$") or ""
    if t == "" then
        return ""
    end
    -- "~/path/to/dir: cmd args - app" -> basename of dir
    local pathPrefix = string.match(t, "^(~?/[^:]+):%s+.+$")
    if pathPrefix then
        return M.basename(pathPrefix)
    end
    -- "~/path/to/dir - fish" -> basename of dir
    local dirOnly = string.match(t, "^(~?/.*)%s+%-%s+[%w_%.-]+$")
    if dirOnly then
        return M.basename(dirOnly)
    end
    if looksLikePathTitle(t) then
        return M.basename(t)
    end
    return t
end

function M.tabLabel(tab: any, index: number): string
    if tab and tab.title and tab.title ~= "" then
        local cleaned = M.cleanTitle(tab.title)
        if cleaned ~= "" then
            return cleaned
        end
    end
    return "tab-" .. tostring(index)
end

function M.paneLabel(pane: any, meta: PaneMeta?, terminal: any?): string
    if meta and meta.agent ~= "" then
        return meta.agent
    end
    -- Explicit short non-path pane title (e.g., Claude's /rename "nocti", "phee").
    if pane.title and pane.title ~= "" and not looksLikePathTitle(pane.title) then
        return pane.title
    end
    -- Prefer a clean custom tab title when the pane is in a single-pane tab (e.g., "fleet").
    if terminal and terminal.tabs and pane.tab_id then
        local panesInTab = 0
        for _, p in ipairs(terminal.panes or {}) do
            if p.tab_id == pane.tab_id then
                panesInTab += 1
            end
        end
        if panesInTab == 1 then
            for _, tab in ipairs(terminal.tabs) do
                if tab.id == pane.tab_id and tab.title and tab.title ~= "" and not looksLikePathTitle(tab.title) then
                    return tab.title
                end
            end
        end
    end
    if pane.title and pane.title ~= "" then
        local cleaned = M.cleanTitle(pane.title)
        if cleaned ~= "" then
            return cleaned
        end
    end
    local base = M.basename(pane.cwd)
    if base ~= "" then
        return base
    end
    if pane.command and pane.command ~= "" then
        return string.match(pane.command, "^%s*(%S+)") or pane.command
    end
    return "pane-" .. tostring(pane.id)
end

function M.paneState(pane: any, meta: PaneMeta?): AgentState
    if meta then
        return M.effectiveState(meta)
    end
    local s = M.initialPaneState(pane)
    return s
end

-- Highest-priority state among all panes in a given tab.
function M.tabState(terminal: any, tabId: number, panesMeta: { [number]: PaneMeta }): AgentState
    local best: AgentState = "idle"
    local bestPrio = 0
    for _, pane in ipairs(terminal.panes) do
        if pane.tab_id == tabId then
            local stName = M.paneState(pane, panesMeta[pane.id])
            local prio = M.PRIORITY[stName] or 0
            if prio > bestPrio then
                best = stName
                bestPrio = prio
            end
        end
    end
    return best
end

-- Panes that need user attention (blocked, error, or unread done), sorted by priority then age.
function M.attentionQueue(terminal: any, panesMeta: { [number]: PaneMeta }): { any }
    local list = {}
    for _, pane in ipairs(terminal.panes) do
        local meta = panesMeta[pane.id]
        if meta then
            local eff = M.effectiveState(meta)
            local needs = eff == "blocked" or eff == "error" or (eff == "done" and meta.unread)
            if needs then
                table.insert(list, { pane = pane, meta = meta, state = eff })
            end
        end
    end
    table.sort(list, function(a, b)
        local pa = M.PRIORITY[a.state] or 0
        local pb = M.PRIORITY[b.state] or 0
        if pa ~= pb then
            return pa > pb
        end
        if a.meta.since ~= b.meta.since then
            return a.meta.since < b.meta.since
        end
        return a.pane.id < b.pane.id
    end)
    return list
end

function M.counts(terminal: any, panesMeta: { [number]: PaneMeta })
    local c = { attention = 0, blocked = 0, error = 0, working = 0, done = 0, idle = 0, total = 0, subagents = 0 }
    for _, pane in ipairs(terminal.panes) do
        local meta = panesMeta[pane.id]
        local stName = M.paneState(pane, meta)
        c[stName] = (c[stName] or 0) + 1
        c.total += 1
        c.subagents += M.activeSubagentCount(meta)
        if stName == "blocked" or stName == "error" then
            c.attention += 1
        end
    end
    return c
end

-- Normalizes and sorts native `afterglow.mux_sessions()` results.
function M.normalizeMuxSessions(raw: { any }?): { MuxSession }
    local sessions: { MuxSession } = {}
    if not raw then
        return sessions
    end
    for _, s in ipairs(raw) do
        table.insert(sessions, {
            name = tostring(s.name or ""),
            attached = s.attached == true,
            panes = tonumber(s.panes) or 0,
            agent = s.agent == true,
            bound = tonumber(s.bound) or 0,
            blocked = tonumber(s.blocked) or 0,
            working = tonumber(s.working) or 0,
            done = tonumber(s.done) or 0,
            error = tonumber(s.error) or 0,
            attention_text = tostring(s.attention_text or ""),
        })
    end
    table.sort(sessions, function(a, b)
        local attA = (a.blocked or 0) + (a.error or 0)
        local attB = (b.blocked or 0) + (b.error or 0)
        if attA ~= attB then
            return attA > attB
        end
        if a.attached ~= b.attached then
            return not a.attached
        end
        return a.name < b.name
    end)
    return sessions
end

return M
