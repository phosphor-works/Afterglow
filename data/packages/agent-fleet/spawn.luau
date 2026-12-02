-- SPDX-FileCopyrightText: 2026 Phosphor Works Team
-- SPDX-License-Identifier: GPL-3.0-or-later

-- Interactive Spawn Agent & Git Worktree flow using native Afterglow selectors/prompts.
local st = require("state")

local M = {}

local HARNESSES = {
    { id = "claude", title = "Claude Code (claude)", argv = { "claude" } },
    { id = "codex", title = "Codex (codex)", argv = { "codex" } },
    { id = "opencode", title = "OpenCode (opencode)", argv = { "opencode" } },
    { id = "aider", title = "Aider (aider)", argv = { "aider" } },
    { id = "shell", title = "Shell (default)", argv = {} },
}

local function sanitizeName(raw: string): string
    local clean = string.gsub(raw, "[^A-Za-z0-9_%-]+", "-")
    clean = string.gsub(clean, "^%-+", "")
    clean = string.gsub(clean, "%-+$", "")
    if clean == "" then
        return "agent"
    end
    return string.sub(clean, 1, 48)
end

local function createWorktree(baseCwd: string, branch: string): (string?, string?)
    local topRes, topErr = afterglow.await(
        afterglow.exec(
            "git-top",
            { "git", "-c", "core.fsmonitor=false", "-C", baseCwd, "rev-parse", "--show-toplevel" },
            { timeout_ms = 3000, max_bytes = 4096 }
        )
    )
    if not topRes or not topRes.stdout then
        return nil, topErr and topErr.message or "Not inside a git repository"
    end
    local root = string.match(topRes.stdout, "^%s*(.-)%s*$")
    if not root or root == "" then
        return nil, "Could not resolve git repository root"
    end

    local safeDir = sanitizeName(branch)
    local wtPath = root .. "/.worktrees/" .. safeDir
    local _, addErr = afterglow.await(
        afterglow.exec(
            "git-wt",
            { "git", "-c", "core.fsmonitor=false", "-C", root, "worktree", "add", "-b", branch, wtPath },
            { timeout_ms = 10000, max_bytes = 16384 }
        )
    )
    if addErr then
        -- If the branch already exists, try attaching a worktree to the existing branch.
        local _, retryErr = afterglow.await(
            afterglow.exec(
                "git-wt-existing",
                { "git", "-c", "core.fsmonitor=false", "-C", root, "worktree", "add", wtPath, branch },
                { timeout_ms = 10000, max_bytes = 16384 }
            )
        )
        if retryErr then
            return nil, retryErr.message
        end
    end
    return wtPath, nil
end

function M.run(pane: any, panesMeta: { [number]: st.PaneMeta }, tick: number): ({ any }?, string?)
    if not pane then
        return nil, "no active pane"
    end

    -- 1. Choose harness
    local harnessItems = {}
    for _, h in ipairs(HARNESSES) do
        table.insert(harnessItems, { id = h.id, title = h.title })
    end
    local chosenHarness = afterglow.await(afterglow.select(pane, "Spawn Agent · Harness", harnessItems))
    if not chosenHarness then
        return nil, nil -- cancelled
    end

    local argv: { string } = {}
    for _, h in ipairs(HARNESSES) do
        if h.id == chosenHarness.id then
            argv = h.argv
            break
        end
    end

    -- 2. Choose isolation (current dir vs new git worktree)
    local iso = afterglow.await(afterglow.select(pane, "Spawn Agent · Workspace", {
        { id = "current", title = "Current directory (" .. st.basename(pane.cwd) .. ")" },
        { id = "worktree", title = "New Git Worktree (.worktrees/<branch>)" },
    }))
    if not iso then
        return nil, nil
    end

    local targetCwd = (pane.cwd and pane.cwd ~= "") and pane.cwd or "~"
    local label = chosenHarness.id

    if iso.id == "worktree" then
        local branchRes = afterglow.await(afterglow.prompt(pane, "Worktree branch name", "feat/"))
        if not branchRes or not branchRes.text or branchRes.text == "" then
            return nil, nil
        end
        local branch = string.match(branchRes.text, "^%s*(.-)%s*$") or ""
        if branch == "" then
            return nil, nil
        end
        local wtPath, wtErr = createWorktree(targetCwd, branch)
        if not wtPath then
            return { afterglow.notify("Spawn Agent Failed", wtErr or "worktree error", pane) }, wtErr
        end
        targetCwd = wtPath
        label = chosenHarness.id .. ":" .. sanitizeName(branch)
    end

    -- 3. Choose placement
    local place = afterglow.await(afterglow.select(pane, "Spawn Agent · Placement", {
        { id = "split-right", title = "Split Right" },
        { id = "split-down", title = "Split Down" },
        { id = "new-tab", title = "New Tab" },
        { id = "mux-detach", title = "Background Mux Agent Session" },
    }))
    if not place then
        return nil, nil
    end

    local env = { AFTERGLOW_AGENT_NAME = label }

    if place.id == "mux-detach" then
        local sessName = sanitizeName(label .. "-" .. tostring(tick % 1000))
        local created, err = afterglow.await(afterglow.mux_new({
            name = sessName,
            cwd = targetCwd,
            command = argv,
            agent = true,
            detach = true,
        }))
        if not created then
            return { afterglow.notify("Spawn Mux Agent Failed", err and err.message or "could not start session", pane) },
                err and err.message or "spawn failed"
        end
        return {
            afterglow.notify("Agent Spawned", "Background session '" .. (created.name or sessName) .. "' started", pane),
            afterglow.request("mux-sessions", afterglow.mux_sessions()),
        }, nil
    end

    local launchEffect
    if place.id == "split-right" then
        launchEffect = afterglow.split(pane, "right", argv, { cwd = targetCwd, env = env })
    elseif place.id == "split-down" then
        launchEffect = afterglow.split(pane, "down", argv, { cwd = targetCwd, env = env })
    else
        launchEffect = afterglow.new_tab(pane, targetCwd, argv, { cwd = targetCwd, env = env })
    end

    local created, err = afterglow.await(launchEffect)
    if not created or not created.pane_id then
        return { afterglow.notify("Spawn Agent Failed", err and err.message or "could not open pane", pane) },
            err and err.message or "spawn failed"
    end

    local meta = st.ensure(panesMeta, created.pane_id, tick)
    meta.agent = label
    meta.state = #argv > 0 and "working" or "idle"
    return {
        afterglow.set_title(created.pane_id, label),
        afterglow.signal(created.pane_id, 0, st.SIGNAL[meta.state] or 0),
    }, nil
end

return M
