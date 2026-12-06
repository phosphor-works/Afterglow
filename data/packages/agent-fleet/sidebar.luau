-- SPDX-FileCopyrightText: 2026 Phosphor Works Team
-- SPDX-License-Identifier: GPL-3.0-or-later

-- The sidebar: a window dock at the left edge with pinned Needs Attention,
-- panes and worktrees grouped by Repo -> Worktree/Branch (or flat Window view),
-- and detached mux sessions.
local st = require("state")
local gitMod = require("git")
local T = st.THEME

local M = {}

-- Below the limits of a dock (MaxDockAreaRuns and MaxDockText in ScriptHost),
-- with room for the lines that pad the visible rows.
local MaxRuns = 960
local MaxBytes = 15000

export type SidebarRefs = {
    worktrees: { [number]: { path: string, branch: string, repo_root: string, is_main: boolean, pane_id: number? } },
    repos: { [number]: { repo_root: string, repo_name: string, sample_cwd: string } },
}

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

local function cleanPath(p: string?): string
    if type(p) ~= "string" then
        return ""
    end
    return (string.gsub(p, "/+$", ""))
end

local function lookupPr(prCache: { [string]: gitMod.PrInfo }?, gitInfo: gitMod.GitInfo?): gitMod.PrInfo?
    if not prCache or not gitInfo or not gitInfo.is_repo or gitInfo.label == "" then
        return nil
    end
    return prCache[gitInfo.repo_root .. "|" .. gitInfo.label]
end

local function paneRow(
    terminal: any,
    pane: any,
    meta: st.PaneMeta?,
    innerW: number,
    hoveredItem: string?,
    gitInfo: gitMod.GitInfo?,
    prInfo: gitMod.PrInfo?,
    tick: number,
    inAttention: boolean,
    indent: string?
): { any }
    local stateName = st.paneState(pane, meta)
    local palette = st.COLORS[stateName] or st.COLORS.idle
    local item = "pane:" .. tostring(pane.id)
    local isHovered = hoveredItem == item
    local isFocused = pane.focused
    local padLeft = indent or ""
    local padW = st.displayWidth(padLeft)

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

    local badgeW = st.displayWidth(badgeText)
    local avail = math.max(4, innerW - 4 - padW - (badgeW > 0 and (badgeW + 2) or 1))
    local shortLabel = st.truncate(label, avail)

    local line = {
        { text = railChar .. " " .. padLeft, fg = railFg, bg = rowBg, item = item },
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
    elseif padW == 0 and gitInfo and gitInfo.label and gitInfo.label ~= "" then
        leftDetail = "⎇  " .. gitInfo.label
    elseif pane.context and pane.context ~= "" then
        leftDetail = "@" .. pane.context
    elseif padW == 0 and pane.cwd and pane.cwd ~= "" then
        leftDetail = st.basename(pane.cwd)
    end

    local activePort = meta and (meta.port ~= "" and meta.port or meta.detected_port) or ""
    local rightMeta = ""
    local rightFg = T.text_subtle
    local gitIns: string? = nil
    local gitDel: string? = nil
    local prTag, prKind = gitMod.prBadge(prInfo)
    if prTag ~= "" and padW == 0 then
        rightMeta = prTag
        rightFg = (st.COLORS[prKind] and st.COLORS[prKind].text) or st.COLORS.done.text
    elseif meta and meta.pr ~= "" then
        rightMeta = meta.pr
        rightFg = st.COLORS.done.text
    elseif activePort ~= "" then
        rightMeta = ":" .. activePort
        rightFg = T.accent
    elseif padW == 0 and gitInfo and gitInfo.stat and gitInfo.stat ~= "" then
        rightMeta = gitInfo.stat
        gitIns = string.match(gitInfo.stat, "(%+%d+)")
        gitDel = string.match(gitInfo.stat, "(%-%d+)")
        rightFg = T.text_muted
    end

    if leftDetail ~= "" or rightMeta ~= "" then
        local rightW = st.displayWidth(rightMeta)
        local maxLeft = math.max(4, innerW - 4 - padW - (rightW > 0 and (rightW + 2) or 1))
        local subRail = isFocused and "▎" or " "
        local subRailFg = isFocused and T.accent_dim or T.sidebar_bg
        sub = {
            { text = subRail, fg = subRailFg, bg = rowBg, item = item },
            { text = "   " .. padLeft .. st.truncate(leftDetail, maxLeft), fg = isHovered and T.text or T.text_muted, bg = rowBg, item = item },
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
            local saNameMax = math.max(4, innerW - 8 - padW - (saBadgeW > 0 and (saBadgeW + 2) or 1))
            local saNameFg = (saHover or sa.state == "blocked" or sa.state == "error") and T.text_strong
                or (sa.state == "done" and T.text_muted or T.text)

            local sline = {
                { text = subRail .. "  " .. padLeft, fg = subRailFg, bg = saBg, item = saItem },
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
                { text = subRail .. "  " .. padLeft .. "└─ ", fg = T.text_subtle, bg = rowBg, item = item },
                { text = string.format("+%d more subagents", overflow), fg = T.mux_fg, bg = rowBg, italic = true, item = item },
                { spacer = true, bg = rowBg, item = item },
            })
            table.insert(subagentRows, moreLine)
        end
    end

    return { primary = line, secondary = sub, subagents = subagentRows }
end

local function pushPaneRow(pushBody: (any) -> (), row: any)
    pushBody(row.primary)
    if row.secondary then
        pushBody(row.secondary)
    end
    for _, sline in ipairs(row.subagents or {}) do
        pushBody(sline)
    end
end

-- Groups panes by Repo -> Worktree/Branch (Orca style), also surfacing idle
-- linked worktrees discovered by git_probe so the user can jump or spawn in one click.
local function buildWorktreeSections(
    pushBody: (any) -> (),
    terminal: any,
    window: any,
    panesMeta: { [number]: st.PaneMeta },
    gitCache: { [string]: gitMod.GitInfo },
    prCache: { [string]: gitMod.PrInfo }?,
    attentionIds: { [number]: boolean },
    innerW: number,
    hoveredItem: string?,
    tick: number,
    refs: SidebarRefs
): boolean
    type WtGroup = {
        path: string,
        branch: string,
        is_main: boolean,
        panes: { any },
        git: gitMod.GitInfo?,
        has_focused: boolean,
    }
    type RepoGroup = {
        repo_root: string,
        repo_name: string,
        sample_cwd: string,
        has_focused: boolean,
        wt_map: { [string]: WtGroup },
        wt_order: { string },
    }

    local repoMap: { [string]: RepoGroup } = {}
    local repoOrder: { string } = {}
    local nonGitPanes: { any } = {}
    local anyRepo = false

    local function ensureRepo(root: string, name: string, sampleCwd: string): RepoGroup
        local key = cleanPath(root)
        local g = repoMap[key]
        if not g then
            g = {
                repo_root = key,
                repo_name = name ~= "" and name or st.basename(key),
                sample_cwd = sampleCwd,
                has_focused = false,
                wt_map = {},
                wt_order = {},
            }
            repoMap[key] = g
            table.insert(repoOrder, key)
        end
        return g
    end

    local function ensureWt(repo: RepoGroup, wtPath: string, branch: string, isMain: boolean): WtGroup
        local key = cleanPath(wtPath)
        local w = repo.wt_map[key]
        if not w then
            w = {
                path = key,
                branch = branch,
                is_main = isMain,
                panes = {},
                git = gitCache[key],
                has_focused = false,
            }
            repo.wt_map[key] = w
            table.insert(repo.wt_order, key)
        else
            if branch ~= "" and w.branch == "" then
                w.branch = branch
            end
            if isMain then
                w.is_main = true
            end
        end
        return w
    end

    -- First register every repo and worktree known from live panes.
    for _, pane in ipairs(terminal.panes or {}) do
        local g = pane.cwd and gitCache[pane.cwd] or nil
        if g and g.is_repo and g.repo_root ~= "" then
            anyRepo = true
            local repo = ensureRepo(g.repo_root, g.repo_name, pane.cwd)
            local wtKey = cleanPath(g.wt_root ~= "" and g.wt_root or pane.cwd)
            local wt = ensureWt(repo, wtKey, g.label, wtKey == cleanPath(g.repo_root))
            wt.git = g
            if pane.focused and pane.window == window.id then
                repo.has_focused = true
                wt.has_focused = true
            end
            if not attentionIds[pane.id] then
                table.insert(wt.panes, pane)
            end
            -- Also register sibling worktrees reported by git worktree list.
            for _, wInfo in ipairs(g.worktrees or {}) do
                if not wInfo.bare and wInfo.path ~= "" then
                    ensureWt(repo, wInfo.path, wInfo.branch, wInfo.is_main)
                end
            end
        elseif not attentionIds[pane.id] then
            table.insert(nonGitPanes, pane)
        end
    end

    if not anyRepo then
        return false
    end

    -- Sort repos: focused repo first, then alphabetically.
    table.sort(repoOrder, function(a, b)
        local ra, rb = repoMap[a], repoMap[b]
        if ra.has_focused ~= rb.has_focused then
            return ra.has_focused
        end
        return string.lower(ra.repo_name) < string.lower(rb.repo_name)
    end)

    local nextWtHandle = 1
    local nextRepoHandle = 1

    for rIdx, rKey in ipairs(repoOrder) do
        local repo = repoMap[rKey]
        if rIdx > 1 then
            pushBody(blankLine())
        end
        local rh = nextRepoHandle
        nextRepoHandle += 1
        refs.repos[rh] = { repo_root = repo.repo_root, repo_name = repo.repo_name, sample_cwd = repo.sample_cwd }
        local addItem = "repo_wt:" .. tostring(rh)
        local addHover = hoveredItem == addItem
        local wtCount = #repo.wt_order
        local repoMax = math.max(6, innerW - 9 - #tostring(wtCount))
        pushBody(withBorder({
            { text = " ▾ " .. st.truncate(repo.repo_name, repoMax) .. " ", fg = T.accent, bg = T.sidebar_bg, bold = true },
            { text = tostring(wtCount), fg = T.text_subtle, bg = T.sidebar_bg },
            { spacer = true, bg = T.sidebar_bg },
            { text = " + ", fg = addHover and T.text_strong or T.text_muted, bg = addHover and T.hover_bg or T.surface, bold = true, item = addItem },
            { text = " ", bg = T.sidebar_bg },
        }))

        -- Sort worktrees: focused first, then active panes, then main, then branch name.
        table.sort(repo.wt_order, function(a, b)
            local wa, wb = repo.wt_map[a], repo.wt_map[b]
            if wa.has_focused ~= wb.has_focused then
                return wa.has_focused
            end
            local actA, actB = #wa.panes > 0, #wb.panes > 0
            if actA ~= actB then
                return actA
            end
            if wa.is_main ~= wb.is_main then
                return wa.is_main
            end
            return string.lower(wa.branch) < string.lower(wb.branch)
        end)

        for _, wKey in ipairs(repo.wt_order) do
            local wt = repo.wt_map[wKey]
            local wh = nextWtHandle
            nextWtHandle += 1
            local primaryPane = wt.panes[1]
            refs.worktrees[wh] = {
                path = wt.path,
                branch = wt.branch,
                repo_root = repo.repo_root,
                is_main = wt.is_main,
                pane_id = primaryPane and primaryPane.id or nil,
            }
            local wtItem = "wt:" .. tostring(wh)
            local wtHover = hoveredItem == wtItem
            local wtBg = wtHover and T.hover_bg or (wt.has_focused and T.surface or T.sidebar_bg)

            local prInfo = lookupPr(prCache, wt.git)
            local prTag, prKind = gitMod.prBadge(prInfo)
            local statStr = (wt.git and wt.git.stat) or ""
            local rightText = ""
            local rightFg = T.text_subtle
            local insPart: string? = nil
            local delPart: string? = nil
            if prTag ~= "" then
                rightText = prTag
                rightFg = (st.COLORS[prKind] and st.COLORS[prKind].text) or st.COLORS.done.text
            elseif statStr ~= "" then
                rightText = statStr
                insPart = string.match(statStr, "(%+%d+)")
                delPart = string.match(statStr, "(%-%d+)")
            elseif #wt.panes == 0 then
                rightText = wt.is_main and "main" or "idle"
            elseif wt.is_main then
                rightText = "main"
            end

            local rightW = st.displayWidth(rightText)
            local brIcon = #wt.panes > 0 and "⎇ " or "◇ "
            local brIconFg = #wt.panes > 0 and T.accent or T.text_subtle
            local brFg = wtHover and T.text_strong or (#wt.panes > 0 and T.text or T.text_muted)
            local brMax = math.max(4, innerW - 5 - (rightW > 0 and (rightW + 2) or 1))
            local brLine = {
                { text = "  ", bg = wtBg, item = wtItem },
                { text = brIcon, fg = brIconFg, bg = wtBg, bold = #wt.panes > 0, item = wtItem },
                { text = st.truncate(wt.branch ~= "" and wt.branch or st.basename(wt.path), brMax), fg = brFg, bg = wtBg, bold = wt.has_focused, item = wtItem },
                { spacer = true, bg = wtBg, item = wtItem },
            }
            if insPart or delPart then
                if insPart then
                    table.insert(brLine, { text = insPart .. " ", fg = st.COLORS.done.text, bg = wtBg, item = wtItem })
                end
                if delPart then
                    table.insert(brLine, { text = delPart .. " ", fg = st.COLORS.error.text, bg = wtBg, item = wtItem })
                end
            elseif rightText ~= "" then
                table.insert(brLine, { text = rightText .. " ", fg = rightFg, bg = wtBg, item = wtItem })
            end
            withBorder(brLine)
            pushBody(brLine)

            for _, pane in ipairs(wt.panes) do
                local row = paneRow(terminal, pane, panesMeta[pane.id], innerW, hoveredItem, wt.git, prInfo, tick, false, "  ")
                pushPaneRow(pushBody, row)
            end
        end
    end

    if #nonGitPanes > 0 then
        pushBody(blankLine())
        pushBody(sectionHeader("OTHER PANES", #nonGitPanes, T.text_muted))
        for _, pane in ipairs(nonGitPanes) do
            local row = paneRow(terminal, pane, panesMeta[pane.id], innerW, hoveredItem, nil, nil, tick, false, "")
            pushPaneRow(pushBody, row)
        end
    end

    return true
end

-- Returns the dock, the clamped scroll offset, and the handle lookup tables
-- for clickable worktrees and repos.
function M.build(
    terminal: any,
    window: any,
    panesMeta: { [number]: st.PaneMeta },
    muxSessions: { st.MuxSession },
    gitCache: { [string]: gitMod.GitInfo },
    size: number,
    layoutCols: number?,
    hoveredItem: string?,
    scrollOffset: number,
    tick: number,
    sidebarMode: string?,
    prCache: { [string]: gitMod.PrInfo }?
): (any, number, SidebarRefs)
    local w = math.max(18, math.min(80, size))
    local innerW = math.max(17, math.min(w, layoutCols or w)) - 1
    local visibleRows = math.max(2, math.min(256, math.floor(tonumber(window.rows) or 45)))
    local lines = {}
    local refs: SidebarRefs = { worktrees = {}, repos = {} }
    local mode = sidebarMode == "window" and "window" or "worktree"

    -- The header, which does not scroll
    local headerTitle = window.session ~= "" and ("⚡ " .. st.truncate(window.session, math.max(6, innerW - 15))) or "⚡ Fleet"
    local modeHover = hoveredItem == "toggle_sidebar_mode"
    local addHover = hoveredItem == "spawn_agent"
    local hideHover = hoveredItem == "hide_sidebar"
    local modeIcon = mode == "worktree" and " ⎇ " or " ⊞ "
    table.insert(lines, withBorder({
        { text = " " .. headerTitle, fg = T.accent, bg = T.sidebar_bg, bold = true },
        { spacer = true, bg = T.sidebar_bg },
        { text = modeIcon, fg = modeHover and T.text_strong or T.accent, bg = modeHover and T.hover_bg or T.surface, item = "toggle_sidebar_mode" },
        { text = " ", bg = T.sidebar_bg },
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

    -- 1. Panes and detached sessions that need attention (always pinned at top)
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
            local g = entry.pane.cwd and gitCache[entry.pane.cwd] or nil
            local pr = lookupPr(prCache, g)
            local row = paneRow(terminal, entry.pane, entry.meta, innerW, hoveredItem, g, pr, tick, true, "")
            pushPaneRow(pushBody, row)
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

    -- 2. Repo -> Worktree grouping (when enabled and repos are known), else Window view
    local drewWorktrees = false
    if mode == "worktree" then
        drewWorktrees = buildWorktreeSections(pushBody, terminal, window, panesMeta, gitCache, prCache, attentionIds, innerW, hoveredItem, tick, refs)
    end

    if not drewWorktrees then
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
                local g = pane.cwd and gitCache[pane.cwd] or nil
                local pr = lookupPr(prCache, g)
                local row = paneRow(terminal, pane, panesMeta[pane.id], innerW, hoveredItem, g, pr, tick, false, "")
                pushPaneRow(pushBody, row)
            end
        end

        if #otherWin > 0 then
            pushBody(blankLine())
            pushBody(sectionHeader("OTHER WINDOWS", #otherWin, T.text_muted))
            for _, pane in ipairs(otherWin) do
                local g = pane.cwd and gitCache[pane.cwd] or nil
                local pr = lookupPr(prCache, g)
                local row = paneRow(terminal, pane, panesMeta[pane.id], innerW, hoveredItem, g, pr, tick, false, "")
                pushBody(row.primary)
            end
        end
    end

    -- 3. Detached mux sessions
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

    -- Only the rows that show go to the dock, within its limits of runs and bytes.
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
        id = "fleet_sidebar",
        edge = "left",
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
