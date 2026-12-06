-- SPDX-FileCopyrightText: 2026 Phosphor Works Team
-- SPDX-License-Identifier: GPL-3.0-or-later

-- The header of each pane: a pane dock of one row with the agent's state,
-- Git branch, diff stat and PR/CI badge. It also shows on the pane's overview card.
local st = require("state")
local gitMod = require("git")
local T = st.THEME

local M = {}

function M.build(
    terminal: any,
    pane: any,
    meta: st.PaneMeta?,
    gitInfo: gitMod.GitInfo?,
    prInfo: gitMod.PrInfo?,
    hoveredItem: string?,
    tick: number
)
    local stateName = st.paneState(pane, meta)
    local palette = st.COLORS[stateName] or st.COLORS.idle
    local icon = st.ICON[stateName] or "○"
    local badge = " " .. icon .. " " .. (st.LABEL[stateName] or "IDLE") .. " "

    local label = st.paneLabel(pane, meta, terminal)
    local branchPart = ""
    local gitBranch = gitInfo and gitInfo.label or nil
    if gitBranch and gitBranch ~= "" then
        branchPart = "  ⎇  " .. gitBranch
        if gitInfo and gitInfo.stat ~= "" then
            branchPart = branchPart .. " (" .. gitInfo.stat .. ")"
        end
    elseif pane.context and pane.context ~= "" then
        branchPart = "  @" .. pane.context
    end
    local activePort = meta and (meta.port ~= "" and meta.port or meta.detected_port) or ""
    if activePort ~= "" then
        branchPart = branchPart .. "  :" .. activePort
    end
    local prTag, prKind = gitMod.prBadge(prInfo)
    if prTag ~= "" then
        branchPart = branchPart .. "  " .. prTag
    elseif meta and meta.pr ~= "" then
        branchPart = branchPart .. "  " .. meta.pr
    end
    if meta and meta.progress ~= "" then
        branchPart = branchPart .. "  [" .. meta.progress .. "]"
    end
    local activeSubs = st.activeSubagentCount(meta)
    local subBadge = activeSubs > 0 and (" ↳" .. tostring(activeSubs) .. " ") or ""
    local effDetail = st.effectiveDetail(meta)
    local msgPart = effDetail ~= "" and ("  · " .. effDetail) or ""
    local age = (meta and meta.since and stateName ~= "idle") and (st.formatAgeCoarse(tick - meta.since) .. " ") or ""

    local rightCols = st.displayWidth(age) + 11 -- " diff ", " ", " × " and a pad column
    local subBadgeW = subBadge ~= "" and (st.displayWidth(subBadge) + 1) or 0
    local availMid = math.max(6, (pane.cols or 80) - st.displayWidth(badge) - subBadgeW - rightCols - 2)

    local labelText = st.truncate(label, math.min(availMid, 28))
    local rem = availMid - st.displayWidth(labelText)
    local detailText = rem > 4 and st.truncate(branchPart .. msgPart, rem) or ""

    local diffHover = hoveredItem == "diff"
    local closeHover = hoveredItem == "close"
    local detailFg = (prKind == "error" and st.COLORS.error.text) or T.text_muted

    local runs = {
        { text = badge, fg = palette.fg, bg = palette.bg, bold = true, item = "focus" },
        { text = " " .. labelText, fg = pane.focused and T.text_strong or T.text, bg = T.header_bg, bold = pane.focused, item = "focus" },
    }
    if subBadge ~= "" then
        table.insert(runs, { text = " ", bg = T.header_bg, item = "focus" })
        table.insert(runs, { text = subBadge, fg = T.mux_fg, bg = T.mux_bg, bold = true, item = "focus" })
    end
    if detailText ~= "" then
        table.insert(runs, { text = detailText, fg = detailFg, bg = T.header_bg, item = "focus" })
    end
    table.insert(runs, { spacer = true, bg = T.header_bg, item = "focus" })

    if age ~= "" then
        table.insert(runs, { text = age, fg = T.text_muted, bg = T.header_bg, item = "focus" })
    end
    table.insert(runs, {
        text = " diff ",
        fg = diffHover and T.text_strong or T.text_muted,
        bg = diffHover and T.hover_bg or T.surface,
        item = "diff",
    })
    table.insert(runs, { text = " ", bg = T.header_bg })
    table.insert(runs, {
        text = " × ",
        fg = closeHover and T.danger_fg or T.text_subtle,
        bg = closeHover and T.danger_bg or T.header_bg,
        item = "close",
    })

    return {
        id = "fleet_pane",
        edge = "top",
        size = 1,
        scope = "pane",
        fill = T.header_bg,
        lines = { runs },
    }
end

return M
