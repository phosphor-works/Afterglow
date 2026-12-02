-- SPDX-FileCopyrightText: 2026 Phosphor Works Team
-- SPDX-License-Identifier: GPL-3.0-or-later

-- The sidebar: a window dock at the left edge with the agents of all panes and
-- the detached mux sessions.
local st = require("state")
local T = st.THEME

local M = {}

-- Below the limits of a dock (MaxDockAreaRuns and MaxDockText in ScriptHost),
-- with room for the lines that pad the visible rows.
local MaxRuns = 960
local MaxBytes = 15000

local function lineCost(runs: { any }): (number, number)
    local bytes = 0
    for _, run in ipairs(runs) do
        bytes += #(run.text or "") + #(run.item or "")
    end
    return #runs, bytes
end

-- The border between the sidebar and the panes, one column wide.
local function withBorder(runs: { any }, borderChar: string?): { any }
    table.insert(runs, { text = borderChar or "│", fg = T.border, bg = T.sidebar_bg })
    return runs
end

local function ruleLine(innerW: number)
    return withBorder({ { text = string.rep("─", math.max(1, innerW)), fg = T.rule, bg = T.sidebar_bg } }, "┤")
end

local function blankLine()
    return withBorder({ { spacer = true, bg = T.sidebar_bg } })
end

local function sectionHeader(title: string, count: number, color: string)
    return withBorder({
        { text = " " .. title .. " ", fg = color, bg = T.sidebar_bg, bold = true },
        { text = tostring(count), fg = T.text_subtle, bg = T.sidebar_bg },
        { spacer = true, bg = T.sidebar_bg },
    })
end

local function paneRow(terminal: any, pane: any, meta: st.PaneMeta?, innerW: number, hoveredItem: string?, gitInfo: any?, tick: number, inAttention: boolean): { any }
    local stateName = st.paneState(pane, meta)
    local palette = st.COLORS[stateName] or st.COLORS.idle
    local item = "pane:" .. tostring(pane.id)
    local isHovered = hoveredItem == item
    local isFocused = pane.focused

    local icon = st.ICON[stateName] or "○"
    local label = st.paneLabel(pane, meta, terminal)
    local age = meta and meta.since and st.formatAgeCoarse(tick - meta.since) or ""

    local activeSubs = st.activeSubagentCount(meta)
    local visSubs = st.visibleSubagents(meta)

    local badgeText = ""
    local badgeFg: string = T.text_subtle
    local badgeBg: string? = nil
    if stateName == "blocked" then
        badgeText = " input "
        badgeFg = palette.fg
        badgeBg = palette.bg
    elseif stateName == "error" then
        badgeText = " err "
        badgeFg = palette.fg
        badgeBg = palette.bg
    elseif activeSubs > 0 then
        badgeText = " ↳" .. tostring(activeSubs) .. " "
        badgeFg = T.mux_fg
        badgeBg = T.mux_bg
    elseif meta and meta.progress ~= "" then
        badgeText = " " .. meta.progress .. " "
        badgeFg = T.accent
        badgeBg = T.accent_bg
    elseif age ~= "" and stateName ~= "idle" then
        badgeText = age .. " "
        badgeFg = T.text_subtle
    end

    local rowBg = isHovered and T.hover_bg or (isFocused and T.focused_bg or T.sidebar_bg)
    local textFg = (isHovered or isFocused) and T.text_strong or (inAttention and T.text_strong or T.text)
    local railChar = isFocused and "▎" or " "
    local railFg = isFocused and (inAttention and palette.text or T.accent) or T.sidebar_bg

    -- The columns: rail, space, icon, space, label, space, badge, right pad.
    local badgeW = st.displayWidth(badgeText)
    local avail = math.max(4, innerW - 4 - (badgeW > 0 and (badgeW + 2) or 1))
    local shortLabel = st.truncate(label, avail)

    local line = {
        { text = railChar .. " ", fg = railFg, bg = rowBg, item = item },
        { text = icon .. " ", fg = palette.text, bg = rowBg, bold = true, item = item },
        { text = shortLabel, fg = textFg, bg = rowBg, bold = isFocused or inAttention, item = item },
        { spacer = true, bg = rowBg, item = item },
    }
    if badgeText ~= "" then
        table.insert(line, {
            text = badgeText,
            fg = badgeFg,
            bg = isHovered and rowBg or (badgeBg or rowBg),
            bold = stateName == "blocked" or stateName == "error",
            item = item,
        })
        table.insert(line, { text = " ", bg = rowBg, item = item })
    end
    withBorder(line)

    -- The detail row
    local sub = nil
    local leftDetail = ""
    local effDetail = st.effectiveDetail(meta, #visSubs > 0)
    if effDetail ~= "" then
        leftDetail = effDetail
    elseif gitInfo and gitInfo.label and gitInfo.label ~= "" then
        leftDetail = "⎇  " .. gitInfo.label
    elseif pane.context and pane.context ~= "" then
        leftDetail = "@" .. pane.context
    elseif pane.cwd and pane.cwd ~= "" then
        leftDetail = st.basename(pane.cwd)
    end

    local activePort = meta and (meta.port ~= "" and meta.port or meta.detected_port) or ""
    local rightMeta = ""
    local rightFg = T.text_subtle
    local gitIns: string? = nil
    local gitDel: string? = nil
    if meta and meta.pr ~= "" then
        rightMeta = meta.pr
        rightFg = st.COLORS.done.text
    elseif activePort ~= "" then
        rightMeta = ":" .. activePort
        rightFg = T.accent
    elseif gitInfo and gitInfo.stat and gitInfo.stat ~= "" then
        rightMeta = gitInfo.stat
        gitIns = string.match(gitInfo.stat, "(%+%d+)")
        gitDel = string.match(gitInfo.stat, "(%-%d+)")
        rightFg = T.text_muted
    end

    if leftDetail ~= "" or rightMeta ~= "" then
        local rightW = st.displayWidth(rightMeta)
        local maxLeft = math.max(4, innerW - 4 - (rightW > 0 and (rightW + 2) or 1))
        local subRail = isFocused and "▎" or " "
        local subRailFg = isFocused and T.accent_dim or T.sidebar_bg
        sub = {
            { text = subRail, fg = subRailFg, bg = rowBg, item = item },
            { text = "   " .. st.truncate(leftDetail, maxLeft), fg = isHovered and T.text or T.text_muted, bg = rowBg, item = item },
            { spacer = true, bg = rowBg, item = item },
        }
        if gitIns or gitDel then
            if gitIns then
                table.insert(sub, { text = gitIns .. " ", fg = st.COLORS.done.text, bg = rowBg, item = item })
            end
            if gitDel then
                table.insert(sub, { text = gitDel .. " ", fg = st.COLORS.error.text, bg = rowBg, item = item })
            end
        elseif rightMeta ~= "" then
            table.insert(sub, {
                text = rightMeta .. " ",
                fg = rightFg,
                bg = rowBg,
                item = item,
            })
        end
        withBorder(sub)
    end

    -- The subagents as a tree under their pane, at most 8 rows
    local subagentRows = {}
    if #visSubs > 0 then
        local maxRows = 8
        local overflow = #visSubs > maxRows and (#visSubs - (maxRows - 1)) or 0
        local showCount = overflow > 0 and (maxRows - 1) or #visSubs
        local subRail = isFocused and "▎" or " "
        local subRailFg = isFocused and T.accent_dim or T.sidebar_bg

        for idx = 1, showCount do
            local sa = visSubs[idx]
            local saItem = "sub:" .. tostring(pane.id) .. ":" .. tostring(sa.handle)
            local saHover = hoveredItem == saItem
            local saBg = saHover and T.hover_bg or (isFocused and T.focused_bg or T.sidebar_bg)
            local saPalette = st.COLORS[sa.state] or st.COLORS.idle
            local saIcon = st.ICON[sa.state] or "○"
            local isLast = (idx == showCount) and (overflow == 0)
            local branch = isLast and "└─ " or "├─ "

            local saBadge = ""
            local saBadgeFg = T.text_subtle
            local saBadgeBg: string? = nil
            if sa.state == "blocked" then
                saBadge = " input "
                saBadgeFg = saPalette.fg
                saBadgeBg = saPalette.bg
            elseif sa.state == "error" then
                saBadge = " err "
                saBadgeFg = saPalette.fg
                saBadgeBg = saPalette.bg
            elseif sa.state == "done" then
                saBadge = " ok "
                saBadgeFg = saPalette.text
            else
                saBadge = ((sa.age_label and sa.age_label ~= "") and sa.age_label or st.formatAgeCoarse(tick - sa.since)) .. " "
            end

            local saBadgeW = st.displayWidth(saBadge)
            local saNameMax = math.max(4, innerW - 8 - (saBadgeW > 0 and (saBadgeW + 2) or 1))
            local saNameFg = (saHover or sa.state == "blocked" or sa.state == "error") and T.text_strong
                or (sa.state == "done" and T.text_muted or T.text)

            local sline = {
                { text = subRail .. "  ", fg = subRailFg, bg = saBg, item = saItem },
                { text = branch, fg = T.text_subtle, bg = saBg, item = saItem },
                { text = saIcon .. " ", fg = saPalette.text, bg = saBg, bold = sa.state == "blocked" or sa.state == "error", item = saItem },
                { text = st.truncate(sa.name, saNameMax), fg = saNameFg, bg = saBg, bold = sa.state == "blocked" or sa.state == "error", item = saItem },
                { spacer = true, bg = saBg, item = saItem },
            }
            if saBadge ~= "" then
                table.insert(sline, {
                    text = saBadge,
                    fg = saBadgeFg,
                    bg = saHover and saBg or (saBadgeBg or saBg),
                    bold = sa.state == "blocked" or sa.state == "error",
                    item = saItem,
                })
                table.insert(sline, { text = " ", bg = saBg, item = saItem })
            end
            withBorder(sline)
            table.insert(subagentRows, sline)
        end

        if overflow > 0 then
            local moreLine = withBorder({
                { text = subRail .. "  └─ ", fg = T.text_subtle, bg = rowBg, item = item },
                { text = string.format("+%d more subagents", overflow), fg = T.mux_fg, bg = rowBg, italic = true, item = item },
                { spacer = true, bg = rowBg, item = item },
            })
            table.insert(subagentRows, moreLine)
        end
    end

    return { primary = line, secondary = sub, subagents = subagentRows }
end

-- Returns the dock and the scroll offset that it shows, which is within the
-- rows that can scroll. @p size: the columns that the dock asks for.
-- @p layoutCols: the columns that the window gives it, when it is known.
function M.build(
    terminal: any,
    window: any,
    panesMeta: { [number]: st.PaneMeta },
    muxSessions: { st.MuxSession },
    gitCache: { [string]: any },
    size: number,
    layoutCols: number?,
    hoveredItem: string?,
    scrollOffset: number,
    tick: number
): (any, number)
    local w = math.max(18, math.min(80, size))
    local innerW = math.max(17, math.min(w, layoutCols or w)) - 1
    local visibleRows = math.max(2, math.min(256, math.floor(tonumber(window.rows) or 45)))
    local lines = {}

    -- The header, which does not scroll
    local headerTitle = window.session ~= "" and ("⚡ " .. st.truncate(window.session, math.max(6, innerW - 11))) or "⚡ Fleet"
    local addHover = hoveredItem == "spawn_agent"
    local hideHover = hoveredItem == "hide_sidebar"
    table.insert(lines, withBorder({
        { text = " " .. headerTitle, fg = T.accent, bg = T.sidebar_bg, bold = true },
        { spacer = true, bg = T.sidebar_bg },
        { text = " + ", fg = addHover and T.text_strong or T.text, bg = addHover and T.hover_bg or T.surface, bold = true, item = "spawn_agent" },
        { text = " ", bg = T.sidebar_bg },
        { text = " × ", fg = hideHover and T.text_strong or T.text_muted, bg = hideHover and T.hover_bg or T.sidebar_bg, item = "hide_sidebar" },
    }))
    table.insert(lines, ruleLine(innerW))

    -- The rows that scroll under the header
    local body = {}
    local function pushBody(runs)
        table.insert(body, runs)
    end

    -- 1. Panes and detached sessions that need attention
    local queue = st.attentionQueue(terminal, panesMeta)
    local detachedAttention = {}
    local detachedNormal = {}
    for _, sess in ipairs(muxSessions) do
        if not sess.attached then
            if sess.blocked > 0 or sess.error > 0 then
                table.insert(detachedAttention, sess)
            else
                table.insert(detachedNormal, sess)
            end
        end
    end

    local attentionIds: { [number]: boolean } = {}
    local totalAttention = #queue + #detachedAttention
    if totalAttention > 0 then
        local hasBlocked = false
        for _, entry in ipairs(queue) do
            if entry.state == "blocked" then
                hasBlocked = true
                break
            end
        end
        for _, sess in ipairs(detachedAttention) do
            if sess.blocked > 0 then
                hasBlocked = true
                break
            end
        end
        pushBody(sectionHeader("NEEDS ATTENTION", totalAttention, hasBlocked and st.COLORS.blocked.text or st.COLORS.error.text))
        for _, entry in ipairs(queue) do
            attentionIds[entry.pane.id] = true
            local row = paneRow(terminal, entry.pane, entry.meta, innerW, hoveredItem, gitCache[entry.pane.cwd], tick, true)
            pushBody(row.primary)
            if row.secondary then
                pushBody(row.secondary)
            end
            for _, sline in ipairs(row.subagents or {}) do
                pushBody(sline)
            end
        end
        for _, sess in ipairs(detachedAttention) do
            local item = "mux:" .. tostring(sess.handle)
            local isHovered = hoveredItem == item
            local bg = isHovered and T.hover_bg or T.sidebar_bg
            local fg = isHovered and T.text_strong or T.text
            local isErr = sess.blocked == 0 and sess.error > 0
            local palette = isErr and st.COLORS.error or st.COLORS.blocked
            local icon = isErr and "✕ " or "▲ "
            local badge = " mux "
            local maxName = math.max(4, innerW - 4 - st.displayWidth(badge) - 2)
            pushBody(withBorder({
                { text = "  ", bg = bg, item = item },
                { text = icon, fg = palette.text, bg = bg, bold = true, item = item },
                { text = st.truncate(sess.name, maxName), fg = fg, bg = bg, bold = true, item = item },
                { spacer = true, bg = bg, item = item },
                { text = badge, fg = palette.fg, bg = isHovered and bg or palette.bg, bold = true, item = item },
                { text = " ", bg = bg, item = item },
            }))
            local detail = sess.attention_text ~= "" and sess.attention_text
                or string.format("%d panes · detached · click to attach", sess.panes)
            pushBody(withBorder({
                { text = "    " .. st.truncate(detail, math.max(4, innerW - 5)), fg = T.text_muted, bg = bg, item = item },
                { spacer = true, bg = bg, item = item },
            }))
        end
        pushBody(blankLine())
    end

    -- 2. The panes of this window
    local thisWin = {}
    local otherWin = {}
    for _, pane in ipairs(terminal.panes) do
        if not attentionIds[pane.id] then
            if pane.window == window.id then
                table.insert(thisWin, pane)
            else
                table.insert(otherWin, pane)
            end
        end
    end

    pushBody(sectionHeader("THIS WINDOW", #thisWin, T.accent))
    if #thisWin == 0 then
        pushBody(withBorder({
            { text = "  (all need attention)", fg = T.text_subtle, bg = T.sidebar_bg, italic = true },
            { spacer = true, bg = T.sidebar_bg },
        }))
    else
        for _, pane in ipairs(thisWin) do
            local row = paneRow(terminal, pane, panesMeta[pane.id], innerW, hoveredItem, gitCache[pane.cwd], tick, false)
            pushBody(row.primary)
            if row.secondary then
                pushBody(row.secondary)
            end
            for _, sline in ipairs(row.subagents or {}) do
                pushBody(sline)
            end
        end
    end

    -- 3. The panes of the other windows
    if #otherWin > 0 then
        pushBody(blankLine())
        pushBody(sectionHeader("OTHER WINDOWS", #otherWin, T.text_muted))
        for _, pane in ipairs(otherWin) do
            local row = paneRow(terminal, pane, panesMeta[pane.id], innerW, hoveredItem, gitCache[pane.cwd], tick, false)
            pushBody(row.primary)
        end
    end

    -- 4. Detached mux sessions
    if #detachedNormal > 0 then
        pushBody(blankLine())
        pushBody(sectionHeader("BACKGROUND", #detachedNormal, T.mux_fg))
        for _, sess in ipairs(detachedNormal) do
            local item = "mux:" .. tostring(sess.handle)
            local isHovered = hoveredItem == item
            local bg = isHovered and T.hover_bg or T.sidebar_bg
            local fg = isHovered and T.text_strong or T.text
            local icon = sess.working > 0 and "● " or (sess.done > 0 and "✓ " or (sess.agent and "◆ " or "◇ "))
            local iconFg = sess.working > 0 and st.COLORS.working.text
                or (sess.done > 0 and st.COLORS.done.text or T.mux_fg)
            local badge = string.format("%dp%s", sess.panes, sess.agent and "·agt" or "")
            local maxName = math.max(4, innerW - 4 - st.displayWidth(badge) - 2)
            pushBody(withBorder({
                { text = "  ", bg = bg, item = item },
                { text = icon, fg = iconFg, bg = bg, bold = true, item = item },
                { text = st.truncate(sess.name, maxName), fg = fg, bg = bg, item = item },
                { spacer = true, bg = bg, item = item },
                { text = badge .. " ", fg = T.text_subtle, bg = bg, item = item },
            }))
        end
    end

    -- Only the rows that show go to the dock, within its limits of runs and
    -- bytes. The scroll offset stays within the rows that can scroll.
    local bodyRows = visibleRows - #lines
    local maxScroll = math.max(0, #body - bodyRows)
    local offset = math.max(0, math.min(maxScroll, math.floor(scrollOffset or 0)))
    local runs, bytes = 0, 0
    for _, line in ipairs(lines) do
        local r, b = lineCost(line)
        runs += r
        bytes += b
    end
    local pad = blankLine()
    local padRuns, padBytes = lineCost(pad)
    for i = offset + 1, math.min(#body, offset + bodyRows) do
        local r, b = lineCost(body[i])
        -- Room for this line and for the pad lines of the rows below it.
        local below = visibleRows - #lines - 1
        if runs + r + below * padRuns > MaxRuns or bytes + b + below * padBytes > MaxBytes then
            break
        end
        table.insert(lines, body[i])
        runs += r
        bytes += b
    end
    while #lines < visibleRows do
        table.insert(lines, blankLine())
    end

    return {
        id = "fleet_sidebar",
        edge = "left",
        size = w,
        scope = "window",
        hide_in_overview = true,
        fill = T.sidebar_bg,
        lines = lines,
    },
        offset
end

return M
