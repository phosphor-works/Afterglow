-- SPDX-FileCopyrightText: 2026 Phosphor Works Team
-- SPDX-License-Identifier: GPL-3.0-or-later

-- Top Window Dock (replaces tab bar): tabs with live semantic state dots + attention pill.
-- Automatically hides while Pane Overview is open so the Mission Control canvas stays clean.
local st = require("state")
local T = st.THEME

local M = {}

local function windowTabs(terminal: any, windowId: number)
    local tabs = {}
    for _, tab in ipairs(terminal.tabs) do
        if tab.window == windowId then
            table.insert(tabs, tab)
        end
    end
    table.sort(tabs, function(a, b)
        return a.index < b.index
    end)
    return tabs
end

function M.build(terminal: any, window: any, panesMeta: { [number]: st.PaneMeta }, muxSessions: { st.MuxSession }, hoveredItem: string?, activeMode: string?, dockCols: number?)
    local runs = {}
    local cols = dockCols or window.cols or 100

    -- Leftmost fleet/session pill (clicking toggles sidebar)
    local toggleHover = hoveredItem == "toggle_sidebar"
    local brand = window.session ~= "" and (" ⚡ " .. st.truncate(window.session, 14) .. " ")
        or (window.project ~= "" and (" ⚡ " .. st.truncate(window.project, 14) .. " ") or " ⚡ fleet ")
    table.insert(runs, {
        text = brand,
        fg = toggleHover and T.text_strong or (window.agent and T.mux_fg or T.accent),
        bg = toggleHover and T.hover_bg or (window.agent and T.mux_bg or T.accent_bg),
        bold = true,
        item = "toggle_sidebar",
    })
    table.insert(runs, { text = "│", fg = T.border, bg = T.bar_bg })

    -- Tabs with semantic status dots (budget tab titles so right-side status never clips on narrow windows)
    local tabs = windowTabs(terminal, window.id)
    local rightReserve = (activeMode == "triage" or activeMode == "menu") and 28 or 28
    local tabAvail = math.max(12, cols - st.displayWidth(brand) - 6 - rightReserve)
    local perTabBudget = #tabs > 0 and math.max(4, math.min(18, math.floor(tabAvail / #tabs) - 7)) or 18
    for i, tab in ipairs(tabs) do
        local item = "tab:" .. tostring(tab.id)
        local isHover = hoveredItem == item
        local tabSt = st.tabState(terminal, tab.id, panesMeta)
        local icon = st.ICON[tabSt] or "○"
        local palette = st.COLORS[tabSt] or st.COLORS.idle

        local title = st.truncate(st.tabLabel(tab, i), perTabBudget)
        local bg = tab.active and T.surface_hi or (isHover and T.surface or T.bar_bg)
        local fg = tab.active and T.text_strong or (isHover and T.text or T.text_muted)
        local numFg = tab.active and T.accent or T.text_subtle

        table.insert(runs, {
            text = " " .. icon .. " ",
            fg = palette.text,
            bg = bg,
            bold = true,
            item = item,
        })
        table.insert(runs, {
            text = tostring(i) .. ":",
            fg = numFg,
            bg = bg,
            bold = tab.active,
            item = item,
        })
        table.insert(runs, {
            text = title .. " ",
            fg = fg,
            bg = bg,
            bold = tab.active,
            item = item,
        })
        if i < #tabs then
            table.insert(runs, { text = "│", fg = T.rule, bg = T.bar_bg })
        end
    end

    -- New tab button
    local addHover = hoveredItem == "new_tab"
    table.insert(runs, { text = " ", bg = T.bar_bg })
    table.insert(runs, {
        text = " + ",
        fg = addHover and T.text_strong or T.text_muted,
        bg = addHover and T.hover_bg or T.bar_bg,
        bold = true,
        item = "new_tab",
    })

    table.insert(runs, { spacer = true, bg = T.bar_bg })

    -- Right side: Triage mode pill OR live attention/status counts + overview button
    local counts = st.counts(terminal, panesMeta)
    for _, sess in ipairs(muxSessions or {}) do
        if not sess.attached then
            counts.blocked += (sess.blocked or 0)
            counts.error += (sess.error or 0)
            counts.attention += (sess.blocked or 0) + (sess.error or 0)
            counts.working += (sess.working or 0)
            counts.done += (sess.done or 0)
        end
    end

    if activeMode == "triage" then
        table.insert(runs, {
            text = " ▲ TRIAGE ",
            fg = st.COLORS.blocked.solid_fg,
            bg = st.COLORS.blocked.solid_bg,
            bold = true,
            item = "end_mode",
        })
        if counts.attention > 0 then
            table.insert(runs, {
                text = string.format(" %d queued ", counts.attention),
                fg = T.text_muted,
                bg = T.surface,
                item = "end_mode",
            })
        end
    elseif activeMode == "menu" then
        table.insert(runs, {
            text = " ⚡ FLEET ",
            fg = T.bar_bg,
            bg = T.accent,
            bold = true,
            item = "end_mode",
        })
        table.insert(runs, {
            text = " Esc ",
            fg = T.text_muted,
            bg = T.surface,
            item = "end_mode",
        })
    else
        if counts.attention > 0 then
            local attHover = hoveredItem == "next_attention"
            local label
            local pillBg
            local pillFg
            if counts.blocked > 0 and counts.error > 0 then
                label = string.format(" ▲ %d ATTENTION ", counts.attention)
                pillBg = st.COLORS.blocked.solid_bg
                pillFg = st.COLORS.blocked.solid_fg
            elseif counts.blocked > 0 then
                label = string.format(" ▲ %d NEED INPUT ", counts.blocked)
                pillBg = st.COLORS.blocked.solid_bg
                pillFg = st.COLORS.blocked.solid_fg
            else
                label = string.format(" ✕ %d ERROR ", counts.error)
                pillBg = st.COLORS.error.solid_bg
                pillFg = st.COLORS.error.solid_fg
            end
            table.insert(runs, {
                text = label,
                fg = attHover and T.text_strong or pillFg,
                bg = attHover and T.hover_bg or pillBg,
                bold = true,
                item = "next_attention",
            })
            table.insert(runs, { text = " ", bg = T.bar_bg })
        end
        if counts.working > 0 then
            table.insert(runs, { text = string.format("● %d  ", counts.working), fg = st.COLORS.working.text, bg = T.bar_bg, bold = true })
        end
        if (counts.subagents or 0) > 0 then
            table.insert(runs, { text = string.format("↳%d  ", counts.subagents), fg = T.mux_fg, bg = T.bar_bg, bold = true })
        end
        if counts.done > 0 then
            table.insert(runs, { text = string.format("✓ %d  ", counts.done), fg = st.COLORS.done.text, bg = T.bar_bg, bold = true })
        end
        local ovHover = hoveredItem == "open_overview"
        table.insert(runs, {
            text = " ⊞ ",
            fg = ovHover and T.text_strong or T.text_muted,
            bg = ovHover and T.hover_bg or T.surface,
            item = "open_overview",
        })
    end

    return {
        id = "fleet_topbar",
        edge = "top",
        size = 1,
        tab_bar = true,
        hide_in_overview = true,
        scope = "window",
        fill = T.bar_bg,
        lines = { runs },
    }
end

return M
