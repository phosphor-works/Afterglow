-- SPDX-FileCopyrightText: 2026 Phosphor Works Team
-- SPDX-License-Identifier: GPL-3.0-or-later

-- Starts one or more coding agents in splits, tabs or detached mux sessions,
-- in the current directory, an existing worktree or fresh Git worktrees.
-- Supports first-class agy, PATH auto-detection, user-configured presets and
-- Orca-style parallel worktree fan-out.
local st = require("state")
local triageMod = require("triage")
local wtMod = require("worktree")

local M = {}

export type Harness = {
    id: string,
    title: string,
    argv: { string },
    bin: string?,
    prompt_flag: string?, -- nil = no CLI prompt arg, "" = positional arg, "-i" = flag before prompt
}

export type Spawned = {
    pane_id: number?,
    session: string?,
    label: string,
    working: boolean,
}

M.DEFAULT_HARNESSES = {
    { id = "agy", title = "Antigravity (agy)", argv = { "agy" }, bin = "agy", prompt_flag = "-i" },
    { id = "claude", title = "Claude Code (claude)", argv = { "claude" }, bin = "claude", prompt_flag = "" },
    { id = "codex", title = "Codex (codex)", argv = { "codex" }, bin = "codex", prompt_flag = "" },
    { id = "opencode", title = "OpenCode (opencode)", argv = { "opencode" }, bin = "opencode", prompt_flag = "--prompt" },
    { id = "aider", title = "Aider (aider)", argv = { "aider" }, bin = "aider", prompt_flag = "--message" },
    { id = "gemini", title = "Gemini CLI (gemini)", argv = { "gemini" }, bin = "gemini", prompt_flag = "-i" },
    { id = "shell", title = "Shell (default)", argv = {}, bin = nil, prompt_flag = nil },
}

-- Normalizes user-supplied custom presets from Scripts.config.agent-fleet.agents
-- and merges them with the built-in harnesses.
function M.resolveHarnesses(config: any?): { Harness }
    local list: { Harness } = {}
    local byId: { [string]: number } = {}

    -- User presets come first so custom profiles show at the top.
    local custom = type(config) == "table" and config.agents
    if type(custom) == "table" then
        for _, raw in ipairs(custom) do
            if #list >= 32 then
                break
            end
            if type(raw) == "table" and type(raw.id) == "string" and raw.id ~= "" then
                local id = st.cleanText(raw.id, 48)
                local argv: { string } = {}
                local validArgv = true
                local rawCmd = if raw.argv ~= nil then raw.argv else raw.command
                if type(rawCmd) == "table" then
                    for _, a in ipairs(rawCmd) do
                        if type(a) == "string" and a ~= "" then
                            table.insert(argv, a)
                        else
                            validArgv = false
                            break
                        end
                    end
                elseif type(rawCmd) == "string" and rawCmd ~= "" then
                    argv = { rawCmd }
                end
                if validArgv and not byId[id] then
                    local title = type(raw.title) == "string" and raw.title ~= "" and st.cleanText(raw.title, 80) or id
                    local pf = type(raw.prompt_flag) == "string" and raw.prompt_flag or nil
                    table.insert(list, {
                        id = id,
                        title = title,
                        argv = argv,
                        bin = argv[1],
                        prompt_flag = pf,
                    })
                    byId[id] = #list
                end
            end
        end
    end

    for _, def in ipairs(M.DEFAULT_HARNESSES) do
        if not byId[def.id] then
            table.insert(list, {
                id = def.id,
                title = def.title,
                argv = table.clone(def.argv),
                bin = def.bin,
                prompt_flag = def.prompt_flag,
            })
            byId[def.id] = #list
        end
    end

    -- Pin default_agent to the top when configured.
    local defaultId = type(config) == "table" and type(config.default_agent) == "string" and config.default_agent or ""
    if defaultId ~= "" and byId[defaultId] and byId[defaultId] > 1 then
        local idx = byId[defaultId]
        local entry = table.remove(list, idx)
        table.insert(list, 1, entry)
    end
    return list
end

-- Detects which harness binaries are installed on PATH in one fast exec call.
function M.detectInstalled(harnesses: { Harness }): { [string]: boolean }
    local bins: { string } = {}
    local seen: { [string]: boolean } = {}
    for _, h in ipairs(harnesses) do
        if h.bin and h.bin ~= "" and not seen[h.bin] then
            seen[h.bin] = true
            table.insert(bins, h.bin)
        end
    end
    local found: { [string]: boolean } = {}
    if #bins == 0 then
        return found
    end
    local argv = {
        "sh",
        "-c",
        'for b in "$@"; do command -v "$b" >/dev/null 2>&1 && printf "%s\\n" "$b"; done; true',
        "_",
    }
    for _, b in ipairs(bins) do
        table.insert(argv, b)
    end
    local data = afterglow.await(afterglow.exec("detect-agents", argv, { timeout_ms = 2000, max_bytes = 4096 }))
    if data and type(data.stdout) == "string" then
        for ln in string.gmatch(data.stdout, "[^\r\n]+") do
            local clean = string.match(ln, "^%s*(.-)%s*$") or ""
            if clean ~= "" then
                found[clean] = true
            end
        end
    end
    return found
end

function M.sanitizeName(raw: string): string
    local clean = string.gsub(raw, "[^A-Za-z0-9_%-]+", "-")
    clean = string.gsub(clean, "^%-+", "")
    clean = string.gsub(clean, "%-+$", "")
    if clean == "" then
        return "agent"
    end
    return string.sub(clean, 1, 48)
end

-- A session name from @p base that no session in @p sessions has.
function M.freeSessionName(base: string, sessions: { st.MuxSession }): string
    local taken: { [string]: boolean } = {}
    for _, sess in ipairs(sessions) do
        taken[sess.name] = true
    end
    local stem = M.sanitizeName(base)
    for n = 1, 999 do
        local name = stem .. "-" .. tostring(n)
        if not taken[name] then
            return name
        end
    end
    return stem
end

local function buildArgv(harness: Harness, promptText: string?): { string }
    local argv = table.clone(harness.argv)
    local p = promptText and (string.match(promptText, "^%s*(.-)%s*$") or "") or ""
    if p ~= "" and #argv > 0 and harness.prompt_flag ~= nil then
        if harness.prompt_flag ~= "" then
            table.insert(argv, harness.prompt_flag)
        end
        table.insert(argv, p)
    end
    return argv
end

-- Formats harness choices, showing only binaries detected on PATH (plus shell).
local function harnessSelectItems(harnesses: { Harness }, installed: { [string]: boolean }, includeFanout: boolean): { { id: string, title: string } }
    local items = {}
    for _, h in ipairs(harnesses) do
        if not h.bin or installed[h.bin] then
            table.insert(items, { id = h.id, title = h.title })
        end
    end
    if includeFanout then
        table.insert(items, { id = "__fanout__", title = "⚡ Parallel fan-out across worktrees…" })
    end
    return items
end

local function findHarness(harnesses: { Harness }, id: string): Harness?
    for _, h in ipairs(harnesses) do
        if h.id == id then
            return h
        end
    end
    return nil
end

local function launchOne(
    pane: any,
    placeId: string,
    argv: { string },
    targetCwd: string?,
    label: string,
    muxSessions: { st.MuxSession },
    agentSessions: boolean
): (Spawned?, string?)
    if placeId == "mux-detach" then
        local sessName = M.freeSessionName(label, muxSessions)
        local created, err = afterglow.await(afterglow.mux_new({
            name = sessName,
            cwd = targetCwd,
            command = argv,
            agent = agentSessions,
            detach = true,
        }))
        if not created then
            return nil, (err and err.message) or "Could not start the session"
        end
        return { session = created.name or sessName, label = label, working = #argv > 0 }, nil
    end

    local options = { cwd = targetCwd, env = { AFTERGLOW_AGENT_NAME = label } }
    local launchEffect
    if placeId == "split-right" then
        launchEffect = afterglow.split(pane, "right", argv, options)
    elseif placeId == "split-down" then
        launchEffect = afterglow.split(pane, "down", argv, options)
    else
        launchEffect = afterglow.new_tab(pane, targetCwd, argv, options)
    end

    local created, err = afterglow.await(launchEffect)
    if not created or not created.pane_id then
        return nil, (err and err.message) or "Could not open the pane"
    end
    return { pane_id = created.pane_id, label = label, working = #argv > 0 }, nil
end

-- Spawns an agent into an explicit directory (e.g. from the Worktrees inspector).
function M.runInDirectory(
    pane: any,
    targetDir: string,
    branchLabel: string?,
    muxSessions: { st.MuxSession },
    config: any,
    installedCache: { [string]: boolean }?
): (Spawned?, string?)
    if not pane then
        return nil, "No pane"
    end
    local harnesses = M.resolveHarnesses(config)
    local installed = installedCache or M.detectInstalled(harnesses)
    local chosen = afterglow.await(afterglow.select(pane, "Spawn agent in " .. st.truncate(branchLabel or st.basename(targetDir), 36), harnessSelectItems(harnesses, installed, false)))
    if not chosen then
        return nil, nil
    end
    local h = findHarness(harnesses, chosen.id)
    if not h then
        return nil, "Unknown agent preset"
    end
    local place = afterglow.await(afterglow.select(pane, "Spawn agent · Place", {
        { id = "new-tab", title = "New tab" },
        { id = "split-right", title = "Split right" },
        { id = "split-down", title = "Split down" },
        { id = "mux-detach", title = "Detached mux session" },
    }))
    if not place then
        return nil, nil
    end
    local label = branchLabel and branchLabel ~= "" and (h.id .. ":" .. M.sanitizeName(branchLabel)) or h.id
    return launchOne(pane, place.id, h.argv, targetDir, label, muxSessions, config and config.agent_sessions == true)
end

-- Parallel fan-out across 2 or 3 isolated Git worktrees (capped at 3 to stay
-- within Afterglow's structural rate limit of 3 per 10 seconds).
function M.runFanout(
    pane: any,
    muxSessions: { st.MuxSession },
    config: any,
    homeDir: string?,
    installedCache: { [string]: boolean }?
): ({ Spawned }, string?)
    if not pane then
        return {}, "No pane"
    end
    local localProblem = triageMod.localDirectoryProblem(pane)
    if localProblem then
        return {}, localProblem
    end
    local harnesses = M.resolveHarnesses(config)
    local installed = installedCache or M.detectInstalled(harnesses)

    local pattern = afterglow.await(afterglow.select(pane, "Parallel fan-out · Mode", {
        { id = "same-2", title = "2× same agent in parallel worktrees" },
        { id = "same-3", title = "3× same agent in parallel worktrees" },
        { id = "compare-2", title = "Compare 2 different agents side-by-side" },
        { id = "compare-3", title = "Compare 3 different agents side-by-side" },
    }))
    if not pattern then
        return {}, nil
    end

    local picks: { Harness } = {}
    local agentItems = harnessSelectItems(harnesses, installed, false)
    if pattern.id == "same-2" or pattern.id == "same-3" then
        local count = pattern.id == "same-3" and 3 or 2
        local ch = afterglow.await(afterglow.select(pane, "Fan-out · Agent (" .. tostring(count) .. "×)", agentItems))
        if not ch then
            return {}, nil
        end
        local h = findHarness(harnesses, ch.id)
        if not h then
            return {}, "Unknown agent preset"
        end
        for _ = 1, count do
            table.insert(picks, h)
        end
    else
        local count = pattern.id == "compare-3" and 3 or 2
        for idx = 1, count do
            local ch = afterglow.await(afterglow.select(pane, "Fan-out · Agent " .. tostring(idx) .. " of " .. tostring(count), agentItems))
            if not ch then
                return {}, nil
            end
            local h = findHarness(harnesses, ch.id)
            if not h then
                return {}, "Unknown agent preset"
            end
            table.insert(picks, h)
        end
    end

    local stemRes = afterglow.await(afterglow.prompt(pane, "Branch prefix for fan-out worktrees", "feat/"))
    local stem = stemRes and type(stemRes.text) == "string" and (string.match(stemRes.text, "^%s*(.-)%s*$") or "") or ""
    if stem == "" then
        return {}, nil
    end
    stem = string.gsub(stem, "/+$", "")

    local branches = wtMod.listBaseBranches(pane.cwd)
    local baseItems = {}
    for _, b in ipairs(branches) do
        table.insert(baseItems, { id = b, title = b == "HEAD" and "HEAD (current commit)" or b })
    end
    local baseChoice = afterglow.await(afterglow.select(pane, "Fan-out · Base branch", baseItems))
    if not baseChoice then
        return {}, nil
    end

    local placeChoice = afterglow.await(afterglow.select(pane, "Fan-out · Place", {
        { id = "new-tab", title = "New tabs (one per worktree)" },
        { id = "split-right", title = "Splits in current tab" },
        { id = "mux-detach", title = "Detached mux sessions" },
    }))
    if not placeChoice then
        return {}, nil
    end

    local promptRes = afterglow.await(afterglow.prompt(pane, "Initial prompt for all workers (optional)", ""))
    local initPrompt = promptRes and type(promptRes.text) == "string" and (string.match(promptRes.text, "^%s*(.-)%s*$") or "") or ""

    local root, rootErr = wtMod.repoRoot(pane.cwd)
    if not root then
        return {}, rootErr or "Could not find the root of the Git repository"
    end

    local sameMode = pattern.id == "same-2" or pattern.id == "same-3"
    local spawned: { Spawned } = {}
    local errors: { string } = {}
    local usedNames: { [string]: number } = {}

    for idx, h in ipairs(picks) do
        local suffix
        if sameMode then
            suffix = tostring(idx)
        else
            usedNames[h.id] = (usedNames[h.id] or 0) + 1
            suffix = usedNames[h.id] == 1 and h.id or (h.id .. "-" .. tostring(usedNames[h.id]))
        end
        local branch = stem .. "-" .. suffix
        local wtPath, wtErr = wtMod.create(
            pane.cwd,
            branch,
            baseChoice.id,
            config and config.worktree_dir,
            config and config.worktree_setup_cmd,
            homeDir,
            root
        )
        if not wtPath then
            table.insert(errors, branch .. ": " .. (wtErr or "worktree failed"))
        else
            local argv = buildArgv(h, initPrompt)
            local label = h.id .. ":" .. M.sanitizeName(branch)
            local made, lErr = launchOne(
                pane,
                placeChoice.id,
                argv,
                wtPath,
                label,
                muxSessions,
                config and config.agent_sessions == true
            )
            if made then
                table.insert(spawned, made)
            else
                table.insert(errors, branch .. ": " .. (lErr or "launch failed"))
            end
        end
    end

    local errSummary = #errors > 0 and table.concat(errors, ", ") or nil
    return spawned, errSummary
end

-- Runs the single-agent spawn dialogs (with shortcut to parallel fan-out and
-- reuse of existing worktrees). Returns a list of spawned entries (1 for normal,
-- up to 3 for fan-out), or empty + optional error.
function M.run(
    pane: any,
    muxSessions: { st.MuxSession },
    config: any,
    homeDir: string?,
    installedCache: { [string]: boolean }?
): ({ Spawned }, string?)
    if not pane then
        return {}, "No pane"
    end

    local harnesses = M.resolveHarnesses(config)
    local installed = installedCache or M.detectInstalled(harnesses)
    local localProblem = triageMod.localDirectoryProblem(pane)

    -- 1. The program (or parallel fan-out)
    local chosenHarness = afterglow.await(
        afterglow.select(pane, "Spawn agent · Program", harnessSelectItems(harnesses, installed, not localProblem))
    )
    if not chosenHarness then
        return {}, nil
    end

    if chosenHarness.id == "__fanout__" then
        return M.runFanout(pane, muxSessions, config, homeDir, installed)
    end

    local harness = findHarness(harnesses, chosenHarness.id)
    if not harness then
        return {}, "Unknown agent preset"
    end

    -- 2. The directory: current, new worktree, or existing worktree
    local isoItems = {
        { id = "current", title = "Current directory (" .. st.truncate(st.basename(pane.cwd), 40) .. ")" },
    }
    local existingWorktrees = {}
    if not localProblem then
        local wtDirLabel = (type(config) == "table" and type(config.worktree_dir) == "string" and config.worktree_dir ~= "")
                and config.worktree_dir
            or ".worktrees"
        table.insert(isoItems, { id = "worktree", title = "New Git worktree (" .. st.truncate(wtDirLabel, 24) .. "/<branch>)" })
        existingWorktrees = wtMod.listWorktrees(pane.cwd)
        if #existingWorktrees > 1 then
            table.insert(isoItems, {
                id = "existing",
                title = string.format("Existing Git worktree (%d available)…", #existingWorktrees),
            })
        end
    end
    local iso = afterglow.await(afterglow.select(pane, "Spawn agent · Directory", isoItems))
    if not iso then
        return {}, nil
    end

    local targetCwd = (not localProblem) and pane.cwd or nil
    local label = harness.id

    if iso.id == "worktree" then
        local branchRes = afterglow.await(afterglow.prompt(pane, "Branch of the worktree", "feat/"))
        local branch = branchRes and type(branchRes.text) == "string" and (string.match(branchRes.text, "^%s*(.-)%s*$") or "") or ""
        if branch == "" then
            return {}, nil
        end
        local baseBranches = wtMod.listBaseBranches(pane.cwd)
        local baseChoice = nil
        if #baseBranches > 1 then
            local baseItems = {}
            for _, b in ipairs(baseBranches) do
                table.insert(baseItems, { id = b, title = b == "HEAD" and "HEAD (current commit)" or b })
            end
            baseChoice = afterglow.await(afterglow.select(pane, "Base branch for " .. st.truncate(branch, 32), baseItems))
            if not baseChoice then
                return {}, nil
            end
        end
        local wtPath, wtErr = wtMod.create(
            pane.cwd,
            branch,
            baseChoice and baseChoice.id or nil,
            config and config.worktree_dir,
            config and config.worktree_setup_cmd,
            homeDir
        )
        if not wtPath then
            return {}, wtErr or "Could not make the worktree"
        end
        targetCwd = wtPath
        label = harness.id .. ":" .. M.sanitizeName(branch)
    elseif iso.id == "existing" then
        local wtItems = {}
        for idx, wt in ipairs(existingWorktrees) do
            if not wt.bare then
                local tag = wt.is_main and " [main]" or ""
                table.insert(wtItems, {
                    id = tostring(idx),
                    title = wt.branch .. tag .. " · " .. st.truncate(wt.path, 48),
                })
            end
        end
        if #wtItems == 0 then
            return {}, "No selectable worktrees found"
        end
        local picked = afterglow.await(afterglow.select(pane, "Spawn agent · Existing worktree", wtItems))
        if not picked then
            return {}, nil
        end
        local wt = existingWorktrees[tonumber(picked.id) or 0]
        if not wt then
            return {}, nil
        end
        targetCwd = wt.path
        label = harness.id .. ":" .. M.sanitizeName(wt.branch)
    end

    -- 3. The place
    local placeItems = {
        { id = "split-right", title = "Split right" },
        { id = "split-down", title = "Split down" },
        { id = "new-tab", title = "New tab" },
    }
    if targetCwd then
        table.insert(placeItems, { id = "mux-detach", title = "Detached mux session" })
    end
    local place = afterglow.await(afterglow.select(pane, "Spawn agent · Place", placeItems))
    if not place then
        return {}, nil
    end

    local made, err = launchOne(
        pane,
        place.id,
        harness.argv,
        targetCwd,
        label,
        muxSessions,
        config and config.agent_sessions == true
    )
    if not made then
        return {}, err
    end
    return { made }, nil
end

return M
