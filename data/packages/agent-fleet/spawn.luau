-- SPDX-FileCopyrightText: 2026 Phosphor Works Team
-- SPDX-License-Identifier: GPL-3.0-or-later

-- Starts an agent in a split, a tab or a detached mux session, in the pane's
-- directory or in a new Git worktree, through the select and prompt dialogs.
local st = require("state")
local triageMod = require("triage")

local M = {}

local HARNESSES = {
    { id = "claude", title = "Claude Code (claude)", argv = { "claude" } },
    { id = "codex", title = "Codex (codex)", argv = { "codex" } },
    { id = "opencode", title = "OpenCode (opencode)", argv = { "opencode" } },
    { id = "aider", title = "Aider (aider)", argv = { "aider" } },
    { id = "shell", title = "Shell (default)", argv = {} },
}

-- What a spawn made: a pane of a window, or a detached session.
export type Spawned = {
    pane_id: number?,
    session: string?,
    label: string,
    working: boolean, -- an agent program runs, not a shell
}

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

-- Git's own message of a failed exec, else the error's.
local function gitError(err: any?, res: any?): string
    local stderr = res and res.data and res.data.stderr
    if type(stderr) == "string" then
        local line = string.match(stderr, "^%s*(.-)%s*$") or ""
        if line ~= "" then
            return st.cleanText(line, 400)
        end
    end
    return err and err.message or "git failed"
end

local function git(name: string, args: { string }, timeoutMs: number): (any?, string?)
    local command = { "git", "-c", "core.fsmonitor=false" }
    for _, a in ipairs(args) do
        table.insert(command, a)
    end
    local data, err, res = afterglow.await(afterglow.exec(name, command, { timeout_ms = timeoutMs, max_bytes = 16384 }))
    if err then
        return nil, gitError(err, res)
    end
    return data, nil
end

-- Makes a worktree for @p branch under .worktrees/ of the repository of
-- @p baseCwd: on the branch when it exists, else on a new branch.
local function createWorktree(baseCwd: string, branch: string): (string?, string?)
    -- A name that starts with "-" would read as an option of git.
    if string.sub(branch, 1, 1) == "-" then
        return nil, "A branch name cannot start with -"
    end
    local top, topErr = git("git-top", { "-C", baseCwd, "rev-parse", "--show-toplevel" }, 3000)
    if not top then
        return nil, topErr
    end
    local root = string.match(top.stdout or "", "^%s*(.-)%s*$")
    if not root or root == "" then
        return nil, "Could not find the root of the Git repository"
    end
    local _, refErr = git("git-ref", { "-C", root, "check-ref-format", "--branch", branch }, 3000)
    if refErr then
        return nil, "Not a valid branch name: " .. refErr
    end

    local wtPath = root .. "/.worktrees/" .. M.sanitizeName(branch)
    local _, existsErr = git("git-branch-exists", { "-C", root, "rev-parse", "--verify", "--quiet", "refs/heads/" .. branch }, 3000)
    local args = existsErr == nil and { "-C", root, "worktree", "add", "--", wtPath, branch }
        or { "-C", root, "worktree", "add", "-b", branch, "--", wtPath }
    local _, addErr = git("git-worktree", args, 10000)
    if addErr then
        return nil, addErr
    end
    return wtPath, nil
end

-- Runs the dialogs and starts the agent. @p agentSessions: whether a
-- detached session is an agent session (Scripts.allowAgentSessions).
-- Returns what it made, or nil and an error, or nil and nil when the user
-- cancelled a dialog.
function M.run(pane: any, muxSessions: { st.MuxSession }, agentSessions: boolean): (Spawned?, string?)
    if not pane then
        return nil, "No pane"
    end

    -- 1. The program
    local harnessItems = {}
    for _, h in ipairs(HARNESSES) do
        table.insert(harnessItems, { id = h.id, title = h.title })
    end
    local chosenHarness = afterglow.await(afterglow.select(pane, "Spawn agent · Program", harnessItems))
    if not chosenHarness then
        return nil, nil
    end

    local argv: { string } = {}
    for _, h in ipairs(HARNESSES) do
        if h.id == chosenHarness.id then
            argv = h.argv
            break
        end
    end

    -- 2. The directory: the pane's, or a new Git worktree
    local localProblem = triageMod.localDirectoryProblem(pane)
    local isoItems = {
        { id = "current", title = "Current directory (" .. st.truncate(st.basename(pane.cwd), 40) .. ")" },
    }
    -- A worktree is made on this computer, in the directory of a local pane only.
    if not localProblem then
        table.insert(isoItems, { id = "worktree", title = "New Git worktree (.worktrees/<branch>)" })
    end
    local iso = afterglow.await(afterglow.select(pane, "Spawn agent · Directory", isoItems))
    if not iso then
        return nil, nil
    end

    local targetCwd = (not localProblem) and pane.cwd or nil
    local label = chosenHarness.id

    if iso.id == "worktree" then
        local branchRes = afterglow.await(afterglow.prompt(pane, "Branch of the worktree", "feat/"))
        local branch = branchRes and type(branchRes.text) == "string" and (string.match(branchRes.text, "^%s*(.-)%s*$") or "") or ""
        if branch == "" then
            return nil, nil
        end
        local wtPath, wtErr = createWorktree(pane.cwd, branch)
        if not wtPath then
            return nil, wtErr or "Could not make the worktree"
        end
        targetCwd = wtPath
        label = chosenHarness.id .. ":" .. M.sanitizeName(branch)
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
        return nil, nil
    end

    if place.id == "mux-detach" then
        local sessName = M.freeSessionName(label, muxSessions)
        local created, err = afterglow.await(afterglow.mux_new({
            name = sessName,
            cwd = targetCwd,
            command = argv,
            agent = agentSessions,
            detach = true,
        }))
        if not created then
            return nil, err and err.message or "Could not start the session"
        end
        return { session = created.name or sessName, label = label, working = #argv > 0 }, nil
    end

    local options = { cwd = targetCwd, env = { AFTERGLOW_AGENT_NAME = label } }
    local launchEffect
    if place.id == "split-right" then
        launchEffect = afterglow.split(pane, "right", argv, options)
    elseif place.id == "split-down" then
        launchEffect = afterglow.split(pane, "down", argv, options)
    else
        launchEffect = afterglow.new_tab(pane, targetCwd, argv, options)
    end

    local created, err = afterglow.await(launchEffect)
    if not created or not created.pane_id then
        return nil, err and err.message or "Could not open the pane"
    end
    return { pane_id = created.pane_id, label = label, working = #argv > 0 }, nil
end

return M
