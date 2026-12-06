-- SPDX-FileCopyrightText: 2026 Phosphor Works Team
-- SPDX-License-Identifier: GPL-3.0-or-later

-- The right inspector dock: Orca-style Changes (Source Control), GitHub PR &
-- CI Checks, and Worktrees for the focused pane.
local st = require("state")
local gitMod = require("git")
local T = st.THEME

local M = {}

local MaxRuns = 960
local MaxBytes = 15000

export type InspectorRefs = {
    files: { [number]: { entry: gitMod.FileEntry, scope: string, cwd: string } },
    checks: { [number]: gitMod.CheckEntry },
    worktrees: { [number]: { entry: gitMod.WorktreeEntry, pane_id: number? } },
}

local function lineCost(runs: { any }): (number, number)
    local bytes = 0
    for _, run in ipairs(runs) do
        bytes += #(run.text or "") + #(run.item or "")
    end
    return #runs, bytes
end

-- Left border separating the right inspector from the terminal panes.
local function withLeftBorder(runs: { any }, borderChar: string?): { any }
    local out = { { text = borderChar or "│", fg = T.border, bg = T.sidebar_bg } }
    for _, r in ipairs(runs) do
        table.insert(out, r)
    end
    return out
end

local function ruleLine(innerW: number)
    return withLeftBorder({ { text = string.rep("─", math.max(1, innerW)), fg = T.rule, bg = T.sidebar_bg } }, "├")
end

local function blankLine()
    return withLeftBorder({ { spacer = true, bg = T.sidebar_bg } })
end

local function sectionHeader(title: string, count: number?, color: string)
    local runs = {
        { text = " " .. title .. " ", fg = color, bg = T.sidebar_bg, bold = true },
    }
    if count ~= nil then
        table.insert(runs, { text = tostring(count), fg = T.text_subtle, bg = T.sidebar_bg })
    end
    table.insert(runs, { spacer = true, bg = T.sidebar_bg })
    return withLeftBorder(runs)
end

local function statusColor(status: string): string
    if status == "M" then
        return st.COLORS.blocked.text
    elseif status == "A" then
        return st.COLORS.done.text
    elseif status == "D" or status == "U" then
        return st.COLORS.error.text
    elseif status == "R" then
        return T.accent
    elseif status == "?" then
        return T.mux_fg
    end
    return T.text_muted
end

local function actionPill(runs: { any }, text: string, item: string, hoveredItem: string?, fg: string?, bg: string?)
    local isHover = hoveredItem == item
    table.insert(runs, {
        text = text,
        fg = isHover and T.text_strong or (fg or T.text),
        bg = isHover and T.hover_bg or (bg or T.surface),
        bold = isHover,
        item = item,
    })
    table.insert(runs, { text = " ", bg = T.sidebar_bg })
end

local function wrapLines(text: string, width: number, maxLines: number): { string }
    local out = {}
    local remaining = text
    while #remaining > 0 and #out < maxLines do
        if st.displayWidth(remaining) <= width or #out == maxLines - 1 then
            table.insert(out, st.truncate(remaining, width))
            break
        end
        local cut = st.truncate(remaining, width)
        -- Strip trailing ellipsis and break at a word boundary when possible.
        local raw = string.gsub(cut, "…$", "")
        local space = string.match(raw, "^(.*)%s+%S*$")
        if space and #space >= math.floor(#raw * 0.5) then
            raw = space
        end
        table.insert(out, raw)
        remaining = string.match(string.sub(remaining, #raw + 1), "^%s*(.*)$") or ""
    end
    return out
end

local function buildChangesTab(
    pushBody: (any) -> (),
    pane: any?,
    gitInfo: gitMod.GitInfo?,
    diffScope: string,
    innerW: number,
    hoveredItem: string?,
    refs: InspectorRefs
)
    if not pane then
        pushBody(withLeftBorder({
            { text = " No active pane", fg = T.text_subtle, bg = T.sidebar_bg, italic = true },
            { spacer = true, bg = T.sidebar_bg },
        }))
        return
    end
    if not gitInfo or not gitInfo.is_repo then
        local msg = (pane.context or "") ~= "" and " Remote pane (no local Git)" or " Not a Git repository"
        pushBody(withLeftBorder({
            { text = msg, fg = T.text_subtle, bg = T.sidebar_bg, italic = true },
            { spacer = true, bg = T.sidebar_bg },
        }))
        return
    end

    -- Scope toggle row: Working vs Branch
    local workN = #gitInfo.files
    local brN = #gitInfo.branch_files
    local isBranch = diffScope == "branch"
    local workHover = hoveredItem == "insp_scope:working"
    local brHover = hoveredItem == "insp_scope:branch"
    local scopeRow = {
        { text = " ", bg = T.sidebar_bg },
        {
            text = string.format(" Work %d ", workN),
            fg = (not isBranch or workHover) and T.text_strong or T.text_muted,
            bg = workHover and T.hover_bg or (not isBranch and T.surface_hi or T.sidebar_bg),
            bold = not isBranch,
            item = "insp_scope:working",
        },
        { text = " ", bg = T.sidebar_bg },
        {
            text = string.format(" Branch %d ", brN),
            fg = (isBranch or brHover) and T.text_strong or T.text_muted,
            bg = brHover and T.hover_bg or (isBranch and T.surface_hi or T.sidebar_bg),
            bold = isBranch,
            item = "insp_scope:branch",
        },
        { spacer = true, bg = T.sidebar_bg },
    }
    pushBody(withLeftBorder(scopeRow))

    -- Compact Source Control action bar (always near top so never buried under long file lists)
    local actRuns = { { text = " ", bg = T.sidebar_bg } }
    actionPill(actRuns, " Diff ", "open_diff", hoveredItem, T.accent, T.accent_bg)
    if innerW >= 26 then
        actionPill(actRuns, " +All ", "git_stage_all", hoveredItem, st.COLORS.done.text, T.surface)
    end
    if innerW >= 30 then
        actionPill(actRuns, " Commit ", "git_commit", hoveredItem, T.text, T.surface)
    elseif innerW >= 22 then
        actionPill(actRuns, " Cmt ", "git_commit", hoveredItem, T.text, T.surface)
    end
    if innerW >= 36 then
        actionPill(actRuns, " Push ", "git_push", hoveredItem, T.text_muted, T.surface)
    end
    table.insert(actRuns, { spacer = true, bg = T.sidebar_bg })
    pushBody(withLeftBorder(actRuns))
    pushBody(ruleLine(innerW))

    local list = isBranch and gitInfo.branch_files or gitInfo.files
    if #list == 0 then
        local cleanMsg = isBranch and " No changes vs " .. (gitInfo.base ~= "" and gitInfo.base or "base")
            or " Working tree clean"
        pushBody(withLeftBorder({
            { text = st.truncate(cleanMsg, innerW), fg = T.text_subtle, bg = T.sidebar_bg, italic = true },
            { spacer = true, bg = T.sidebar_bg },
        }))
        return
    end

    -- Summary stat line
    local insTotal = isBranch and gitInfo.branch_ins or gitInfo.ins
    local delTotal = isBranch and gitInfo.branch_del or gitInfo.dels
    local sumRuns = {
        { text = string.format(" %d file%s ", #list, #list == 1 and "" or "s"), fg = T.text_muted, bg = T.sidebar_bg },
        { spacer = true, bg = T.sidebar_bg },
    }
    if insTotal > 0 then
        table.insert(sumRuns, { text = "+" .. tostring(insTotal) .. " ", fg = st.COLORS.done.text, bg = T.sidebar_bg })
    end
    if delTotal > 0 then
        table.insert(sumRuns, { text = "-" .. tostring(delTotal) .. " ", fg = st.COLORS.error.text, bg = T.sidebar_bg })
    end
    pushBody(withLeftBorder(sumRuns))

    local lastGroup = ""
    local cwd = gitInfo.wt_root ~= "" and gitInfo.wt_root or pane.cwd
    for idx, entry in ipairs(list) do
        if not isBranch then
            local grp = entry.stage == "S" and "STAGED" or (entry.stage == "?" and "UNTRACKED" or "CHANGES")
            if grp ~= lastGroup then
                lastGroup = grp
                local grpCount = grp == "STAGED" and gitInfo.staged or (grp == "UNTRACKED" and gitInfo.untracked or gitInfo.unstaged)
                local grpCol = grp == "STAGED" and st.COLORS.done.text or (grp == "UNTRACKED" and T.mux_fg or st.COLORS.blocked.text)
                pushBody(sectionHeader(grp, grpCount, grpCol))
            end
        end

        refs.files[idx] = { entry = entry, scope = isBranch and "branch" or (entry.stage == "S" and "staged" or "working"), cwd = cwd }
        local item = "ifile:" .. tostring(idx)
        local isHover = hoveredItem == item
        local bg = isHover and T.hover_bg or T.sidebar_bg
        local statParts = {}
        local rightW = 0
        if entry.ins > 0 then
            local s = "+" .. tostring(entry.ins)
            table.insert(statParts, { text = s .. " ", fg = st.COLORS.done.text })
            rightW += #s + 1
        end
        if entry.dels > 0 then
            local s = "-" .. tostring(entry.dels)
            table.insert(statParts, { text = s .. " ", fg = st.COLORS.error.text })
            rightW += #s + 1
        end
        local nameMax = math.max(5, innerW - 4 - rightW - 1)
        local base = st.basename(entry.path)
        local dir = string.match(entry.path, "^(.*)/[^/]+$")
        local shown = base
        if dir and st.displayWidth(base) + 4 < nameMax then
            local rem = nameMax - st.displayWidth(base) - 1
            shown = st.truncate(dir, rem) .. "/" .. base
        end
        shown = st.truncate(shown, nameMax)

        local runs = {
            { text = " ", bg = bg, item = item },
            { text = entry.status .. " ", fg = statusColor(entry.status), bg = bg, bold = true, item = item },
            { text = shown, fg = isHover and T.text_strong or T.text, bg = bg, item = item },
            { spacer = true, bg = bg, item = item },
        }
        for _, sp in ipairs(statParts) do
            table.insert(runs, { text = sp.text, fg = sp.fg, bg = bg, item = item })
        end
        pushBody(withLeftBorder(runs))
    end
end

local function buildPrTab(
    pushBody: (any) -> (),
    pane: any?,
    gitInfo: gitMod.GitInfo?,
    prInfo: gitMod.PrInfo?,
    innerW: number,
    hoveredItem: string?,
    refs: InspectorRefs
)
    if not pane or not gitInfo or not gitInfo.is_repo then
        pushBody(withLeftBorder({
            { text = " Open a Git repo pane", fg = T.text_subtle, bg = T.sidebar_bg, italic = true },
            { spacer = true, bg = T.sidebar_bg },
        }))
        return
    end
    if not prInfo then
        pushBody(withLeftBorder({
            { text = " Checking PR status…", fg = T.text_subtle, bg = T.sidebar_bg, italic = true },
            { spacer = true, bg = T.sidebar_bg },
        }))
        return
    end
    if prInfo.status == "nogh" or prInfo.status == "unavailable" then
        local reason = prInfo.reason ~= "" and prInfo.reason or "GitHub CLI unavailable"
        pushBody(withLeftBorder({
            { text = " " .. st.truncate(reason, innerW - 2), fg = T.text_muted, bg = T.sidebar_bg },
            { spacer = true, bg = T.sidebar_bg },
        }))
        pushBody(blankLine())
        local retryRuns = { { text = " ", bg = T.sidebar_bg } }
        actionPill(retryRuns, " ↻ Retry ", "insp_refresh", hoveredItem, T.accent, T.surface)
        table.insert(retryRuns, { spacer = true, bg = T.sidebar_bg })
        pushBody(withLeftBorder(retryRuns))
        return
    end
    if prInfo.status == "nopr" then
        pushBody(withLeftBorder({
            { text = " No PR for " .. st.truncate(gitInfo.label, math.max(6, innerW - 12)), fg = T.text_muted, bg = T.sidebar_bg },
            { spacer = true, bg = T.sidebar_bg },
        }))
        if gitInfo.ahead_base > 0 then
            pushBody(withLeftBorder({
                { text = string.format(" %d commit%s ahead of %s", gitInfo.ahead_base, gitInfo.ahead_base == 1 and "" or "s", gitInfo.base ~= "" and gitInfo.base or "base"), fg = T.text_subtle, bg = T.sidebar_bg },
                { spacer = true, bg = T.sidebar_bg },
            }))
        end
        pushBody(blankLine())
        local actRuns = { { text = " ", bg = T.sidebar_bg } }
        actionPill(actRuns, " + Create PR ", "insp_pr_create", hoveredItem, T.accent, T.accent_bg)
        if innerW >= 26 then
            actionPill(actRuns, " Push ", "git_push", hoveredItem, T.text, T.surface)
        end
        table.insert(actRuns, { spacer = true, bg = T.sidebar_bg })
        pushBody(withLeftBorder(actRuns))
        return
    end

    -- PR exists!
    local stateLabel = prInfo.draft and "DRAFT" or (prInfo.state ~= "" and prInfo.state or "OPEN")
    local statePal = stateLabel == "MERGED" and st.COLORS.done
        or (stateLabel == "CLOSED" and st.COLORS.error or (prInfo.draft and st.COLORS.idle or st.COLORS.working))
    pushBody(withLeftBorder({
        { text = " #" .. tostring(prInfo.number or 0) .. " ", fg = T.text_strong, bg = T.sidebar_bg, bold = true, item = "insp_pr_open" },
        { text = " " .. stateLabel .. " ", fg = statePal.fg, bg = statePal.bg, bold = true, item = "insp_pr_open" },
        { spacer = true, bg = T.sidebar_bg, item = "insp_pr_open" },
        { text = " ↗ ", fg = hoveredItem == "insp_pr_open" and T.text_strong or T.accent, bg = hoveredItem == "insp_pr_open" and T.hover_bg or T.surface, item = "insp_pr_open" },
        { text = " ", bg = T.sidebar_bg },
    }))
    if prInfo.title ~= "" then
        for _, line in ipairs(wrapLines(prInfo.title, math.max(8, innerW - 2), 2)) do
            pushBody(withLeftBorder({
                { text = " " .. line, fg = T.text, bg = T.sidebar_bg },
                { spacer = true, bg = T.sidebar_bg },
            }))
        end
    end
    if prInfo.mergeable == "CONFLICTING" then
        pushBody(withLeftBorder({
            { text = " ▲ Merge conflicts with base", fg = st.COLORS.blocked.text, bg = st.COLORS.blocked.bg, bold = true },
            { spacer = true, bg = st.COLORS.blocked.bg },
        }))
    elseif prInfo.review ~= "" then
        local revCol = prInfo.review == "APPROVED" and st.COLORS.done.text
            or (prInfo.review == "CHANGES_REQUESTED" and st.COLORS.error.text or T.text_muted)
        pushBody(withLeftBorder({
            { text = " Review: " .. string.lower(string.gsub(prInfo.review, "_", " ")), fg = revCol, bg = T.sidebar_bg },
            { spacer = true, bg = T.sidebar_bg },
        }))
    end

    pushBody(blankLine())
    -- Quick Orca feedback actions: send failing CI or PR review comments straight to agent!
    local fbRuns = { { text = " ", bg = T.sidebar_bg } }
    if prInfo.fail > 0 then
        actionPill(fbRuns, " Fix CI → ", "insp_send_ci", hoveredItem, st.COLORS.error.solid_fg, st.COLORS.error.solid_bg)
    end
    actionPill(fbRuns, " Comments → ", "insp_send_comments", hoveredItem, T.accent, T.accent_bg)
    table.insert(fbRuns, { spacer = true, bg = T.sidebar_bg })
    pushBody(withLeftBorder(fbRuns))
    pushBody(ruleLine(innerW))

    local totalChecks = #prInfo.checks
    local chkColor = prInfo.fail > 0 and st.COLORS.error.text
        or (prInfo.pending > 0 and st.COLORS.working.text or st.COLORS.done.text)
    pushBody(sectionHeader(
        string.format("CHECKS ✓%d ✕%d ●%d", prInfo.pass, prInfo.fail, prInfo.pending),
        nil,
        chkColor
    ))
    if totalChecks == 0 then
        pushBody(withLeftBorder({
            { text = " No status checks reported", fg = T.text_subtle, bg = T.sidebar_bg, italic = true },
            { spacer = true, bg = T.sidebar_bg },
        }))
    else
        for idx, chk in ipairs(prInfo.checks) do
            refs.checks[idx] = chk
            local item = "ichk:" .. tostring(idx)
            local isHover = hoveredItem == item
            local bg = isHover and T.hover_bg or T.sidebar_bg
            local icon = chk.bucket == "fail" and "✕ "
                or (chk.bucket == "pending" and "● " or (chk.bucket == "pass" and "✓ " or "○ "))
            local iconFg = chk.bucket == "fail" and st.COLORS.error.text
                or (chk.bucket == "pending" and st.COLORS.working.text or (chk.bucket == "pass" and st.COLORS.done.text or T.text_subtle))
            local nameFg = isHover and T.text_strong or (chk.bucket == "fail" and st.COLORS.error.text or T.text)
            pushBody(withLeftBorder({
                { text = " ", bg = bg, item = item },
                { text = icon, fg = iconFg, bg = bg, bold = chk.bucket == "fail", item = item },
                { text = st.truncate(chk.name, math.max(6, innerW - 5)), fg = nameFg, bg = bg, item = item },
                { spacer = true, bg = bg, item = item },
            }))
        end
    end
end

local function buildWorktreesTab(
    pushBody: (any) -> (),
    terminal: any,
    pane: any?,
    panesMeta: { [number]: st.PaneMeta },
    gitCache: { [string]: gitMod.GitInfo },
    gitInfo: gitMod.GitInfo?,
    innerW: number,
    hoveredItem: string?,
    refs: InspectorRefs
)
    if not pane or not gitInfo or not gitInfo.is_repo then
        pushBody(withLeftBorder({
            { text = " Open a Git repo pane", fg = T.text_subtle, bg = T.sidebar_bg, italic = true },
            { spacer = true, bg = T.sidebar_bg },
        }))
        return
    end

    local actRuns = { { text = " ", bg = T.sidebar_bg } }
    actionPill(actRuns, " + New WT ", "insp_wt_new", hoveredItem, T.accent, T.accent_bg)
    if innerW >= 25 then
        actionPill(actRuns, " ⚡ Fan-out ", "spawn_fanout", hoveredItem, T.mux_fg, T.mux_bg)
    end
    table.insert(actRuns, { spacer = true, bg = T.sidebar_bg })
    pushBody(withLeftBorder(actRuns))
    pushBody(ruleLine(innerW))

    local wts = gitInfo.worktrees or {}
    pushBody(sectionHeader("WORKTREES", #wts, T.accent))
    for idx, wt in ipairs(wts) do
        if not wt.bare then
            local cleanWt = string.gsub(wt.path, "/+$", "")
            local prefix = cleanWt .. "/"
            local matchedPane = nil
            local bestPrio = -1
            local paneCount = 0
            for _, p in ipairs(terminal.panes or {}) do
                local pcwd = type(p.cwd) == "string" and string.gsub(p.cwd, "/+$", "") or ""
                if pcwd == cleanWt or string.sub(pcwd, 1, #prefix) == prefix then
                    paneCount += 1
                    local pState = st.paneState(p, panesMeta[p.id])
                    local prio = st.PRIORITY[pState] or 0
                    if p.focused or prio > bestPrio then
                        matchedPane = p
                        bestPrio = prio
                    end
                end
            end

            refs.worktrees[idx] = { entry = wt, pane_id = matchedPane and matchedPane.id or nil }
            local item = "iwt:" .. tostring(idx)
            local isHover = hoveredItem == item
            local bg = isHover and T.hover_bg or (wt.is_current and T.focused_bg or T.sidebar_bg)

            local stateName = matchedPane and st.paneState(matchedPane, panesMeta[matchedPane.id]) or "idle"
            local icon = matchedPane and (st.ICON[stateName] or "○") or "◇"
            local iconFg = matchedPane and ((st.COLORS[stateName] and st.COLORS[stateName].text) or T.text_muted) or T.text_subtle

            local cachedWt = gitCache[wt.path]
            local badge = ""
            local badgeFg = T.text_subtle
            if cachedWt and cachedWt.stat ~= "" then
                badge = cachedWt.stat
                badgeFg = T.text_muted
            elseif wt.is_main then
                badge = "main"
            elseif paneCount > 0 then
                badge = tostring(paneCount) .. "p"
            else
                badge = "idle"
            end
            local badgeW = st.displayWidth(badge)
            local brMax = math.max(5, innerW - 5 - (badgeW > 0 and (badgeW + 2) or 1))
            pushBody(withLeftBorder({
                { text = wt.is_current and "▎" or " ", fg = wt.is_current and T.accent or T.sidebar_bg, bg = bg, item = item },
                { text = " " .. icon .. " ", fg = iconFg, bg = bg, bold = matchedPane ~= nil, item = item },
                { text = st.truncate(wt.branch ~= "" and wt.branch or st.basename(wt.path), brMax), fg = (isHover or wt.is_current) and T.text_strong or T.text, bg = bg, bold = wt.is_current, item = item },
                { spacer = true, bg = bg, item = item },
                { text = badge .. " ", fg = badgeFg, bg = bg, item = item },
            }))
            pushBody(withLeftBorder({
                { text = "    " .. st.truncate(st.basename(wt.path), math.max(5, innerW - 5)), fg = T.text_subtle, bg = bg, item = item },
                { spacer = true, bg = bg, item = item },
            }))
        end
    end
end

function M.build(
    terminal: any,
    window: any,
    panesMeta: { [number]: st.PaneMeta },
    gitCache: { [string]: gitMod.GitInfo },
    prCache: { [string]: gitMod.PrInfo },
    activeTab: string,
    diffScope: string,
    size: number,
    layoutCols: number?,
    hoveredItem: string?,
    scrollOffset: number
): (any, number, InspectorRefs)
    local w = math.max(20, math.min(80, size))
    local innerW = math.max(19, math.min(w, layoutCols or w)) - 1
    local visibleRows = math.max(2, math.min(256, math.floor(tonumber(window.rows) or 45)))
    local lines = {}
    local refs: InspectorRefs = { files = {}, checks = {}, worktrees = {} }

    local activePane = window.active_pane ~= 0 and afterglow.panes(terminal, "pane", window.active_pane)[1] or nil
    local gitInfo = activePane and activePane.cwd and gitCache[activePane.cwd] or nil
    local prInfo = (gitInfo and gitInfo.is_repo and gitInfo.label ~= "")
            and prCache[gitInfo.repo_root .. "|" .. gitInfo.label]
        or nil

    local tab = (activeTab == "pr" or activeTab == "worktrees") and activeTab or "changes"

    -- Row 1: Tab bar + refresh + close
    local chgCount = gitInfo and gitInfo.is_repo and (diffScope == "branch" and #gitInfo.branch_files or #gitInfo.files) or 0
    local wtCount = gitInfo and gitInfo.is_repo and #(gitInfo.worktrees or {}) or 0
    local prDot = ""
    local prDotFg = T.text_muted
    if prInfo and prInfo.status == "ok" then
        if prInfo.fail > 0 then
            prDot = "✕"
            prDotFg = st.COLORS.error.text
        elseif prInfo.pending > 0 then
            prDot = "●"
            prDotFg = st.COLORS.working.text
        elseif prInfo.pass > 0 then
            prDot = "✓"
            prDotFg = st.COLORS.done.text
        end
    end

    local tabRuns = { { text = " ", bg = T.sidebar_bg } }
    local function addTab(id: string, label: string, extra: string?, extraFg: string?)
        local isAct = tab == id
        local item = "insp_tab:" .. id
        local isHover = hoveredItem == item
        local bg = isHover and T.hover_bg or (isAct and T.surface_hi or T.sidebar_bg)
        local fg = (isAct or isHover) and T.text_strong or T.text_muted
        table.insert(tabRuns, { text = " " .. label, fg = fg, bg = bg, bold = isAct, item = item })
        if extra and extra ~= "" then
            table.insert(tabRuns, { text = extra, fg = extraFg or T.accent, bg = bg, bold = isAct, item = item })
        end
        table.insert(tabRuns, { text = " ", bg = bg, item = item })
    end

    addTab("changes", innerW >= 30 and "Chg" or "Δ", chgCount > 0 and (" " .. tostring(chgCount)) or "", T.accent)
    addTab("pr", "PR", prDot ~= "" and (" " .. prDot) or "", prDotFg)
    addTab("worktrees", innerW >= 30 and "WT" or "⎇", wtCount > 1 and (" " .. tostring(wtCount)) or "", T.text_muted)
    table.insert(tabRuns, { spacer = true, bg = T.sidebar_bg })
    local refHover = hoveredItem == "insp_refresh"
    local hideHover = hoveredItem == "hide_inspector"
    table.insert(tabRuns, { text = " ↻ ", fg = refHover and T.text_strong or T.text_muted, bg = refHover and T.hover_bg or T.sidebar_bg, item = "insp_refresh" })
    table.insert(tabRuns, { text = " × ", fg = hideHover and T.text_strong or T.text_muted, bg = hideHover and T.hover_bg or T.sidebar_bg, item = "hide_inspector" })
    table.insert(lines, withLeftBorder(tabRuns))

    -- Row 2: Context strip (repo / branch / ahead-behind)
    local ctxLeft = " Inspector"
    local ctxRight = ""
    if gitInfo and gitInfo.is_repo then
        ctxLeft = " ⎇ " .. (gitInfo.label ~= "" and gitInfo.label or gitInfo.repo_name)
        local ab = {}
        if gitInfo.ahead > 0 then
            table.insert(ab, "↑" .. tostring(gitInfo.ahead))
        end
        if gitInfo.behind > 0 then
            table.insert(ab, "↓" .. tostring(gitInfo.behind))
        end
        ctxRight = table.concat(ab, " ")
    elseif activePane then
        ctxLeft = " " .. st.paneLabel(activePane, panesMeta[activePane.id], terminal)
    end
    local rightW = st.displayWidth(ctxRight)
    local ctxRuns = {
        { text = st.truncate(ctxLeft, math.max(6, innerW - rightW - 2)), fg = T.accent, bg = T.header_bg, bold = true },
        { spacer = true, bg = T.header_bg },
    }
    if rightW > 0 then
        table.insert(ctxRuns, { text = ctxRight .. " ", fg = T.text_muted, bg = T.header_bg })
    end
    table.insert(lines, withLeftBorder(ctxRuns))
    table.insert(lines, ruleLine(innerW))

    -- Scrollable body
    local body = {}
    local function pushBody(runs)
        table.insert(body, runs)
    end

    if tab == "changes" then
        buildChangesTab(pushBody, activePane, gitInfo, diffScope, innerW, hoveredItem, refs)
    elseif tab == "pr" then
        buildPrTab(pushBody, activePane, gitInfo, prInfo, innerW, hoveredItem, refs)
    else
        buildWorktreesTab(pushBody, terminal, activePane, panesMeta, gitCache, gitInfo, innerW, hoveredItem, refs)
    end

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
        id = "fleet_inspector",
        edge = "right",
        size = w,
        scope = "window",
        hide_in_overview = true,
        fill = T.sidebar_bg,
        lines = lines,
    },
        offset,
        refs
end

return M
