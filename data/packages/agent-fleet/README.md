<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Agent Fleet

An agentic-first workspace package for Afterglow: a multi-session fleet sidebar, a top attention bar, per-pane agent status headers, keyboard attention triage mode, git diff popup overlays, a reactive Vulkan rim shader, and ready-to-use agent hooks & skills for Claude Code, Antigravity (`agy`), and other MCP-capable agents.

## What it provides

- **Fleet Sidebar (`edge = "left"`):** Groups panes across all windows by semantic state (`NEEDS ATTENTION`, `THIS WINDOW`, `OTHER WINDOWS`), renders nested child subagent trees (`├─`/`└─`) under active panes with attention rollup, and lists detached `aglow-mux` sessions (`BACKGROUND`) for one-click attach. Automatically hides during Pane Overview (`hide_in_overview = true`).
- **Top Attention Bar (`edge = "top", tab_bar = true`):** Replaces the tab bar with state-colored tab dots, a clickable `▲ N NEED INPUT` badge, active/done counters, and a live Triage Mode banner.
- **Per-Pane Agent Headers (`scope = "pane"`):** 1-row status strip at the top of each pane (also rendered inside `Ctrl+Shift+D` Pane Overview cards) with clickable `diff` and `×` buttons.
- **Attention Triage Mode (`triage` / `next-attention`):** Jumps to the highest-priority blocked pane and enters a modal key mode: `[Enter]` focus PTY, `[y]` approve, `[n]` deny, `[d]` open git diff popup overlay (`delta` / `less -R`), `[Tab]` next blocked agent, `[Esc]` return to your previous pane.
- **Reactive Rim Shader (`agent-fleet.rim`):** Pane-chain Vulkan shader driven by `uSignal[0]` (`working`, `blocked`, `done`, `error`) with zero idle GPU burn after `settleSeconds`.
- **Fleet Overview Shader (`agent-fleet.overview`):** High-contrast mission-control overview grid showing live pane cards with their agent headers, hover highlights, direct mouse click selection, 2D spatial `hjkl`/arrow navigation across splits and tabs, unified action keys (`v` Diff, `n`/`!` Next Attention, `a` Triage, `g` Spawn, `x` Close, `1-9` Jump), and full `Leader` chord support (e.g. `Leader, D` toggles closed, `Leader, F` opens Fleet menu).
- **Spawn Agent & Worktree Flow (`spawn` / sidebar `[+]`):** Interactive selector to launch Claude Code, Codex, OpenCode, Aider, or a shell in the current directory or a fresh `.worktrees/<branch>` git worktree, placed in a split, tab, or detached `aglow-mux` agent session.
- **Automatic Agent Integration (`hooks/` + `skills/afterglow-terminal/`):**
  - `hooks/aglow-session-start.sh` — injects a compact Afterglow capability card at session start when running inside Afterglow (silent no-op elsewhere).
  - `hooks/aglow-agent-hook.sh` — JSON-aware lifecycle hook that reports live tool activity, permission prompts, notifications, and completion states via OSC 7501 + `aglow`, and automatically extracts PR numbers (`agent_pr`) and listening ports (`agent_port`) into OSC 1337 user vars.
  - `skills/afterglow-terminal/SKILL.md` — reusable skill teaching agents when to prefer `afterglow` MCP / `afterglow ctl` / `aglow` over one-shot Bash calls.

## Install & Activation

`agent-fleet` is bundled with Afterglow and installed under `/usr/local/share/phosphor-works/afterglow/scripts/agent-fleet/` (or your `CMAKE_INSTALL_PREFIX`).

Enable the bundled shaders from the command palette (**Use Package Shaders…** → `agent-fleet.rim` / `agent-fleet.overview`), or add them to `~/.config/phosphor-works/afterglow/config.json`:

```json
{
  "Control": {
    "enabled": true,
    "allowReadText": true
  },
  "Shaders": {
    "pane": ["agent-fleet.rim"],
    "overview": "agent-fleet.overview"
  }
}
```

## Recommended keybindings

The bottom footer bar dynamically reflects your configured shortcuts (including `Leader` chords and `Keybinds.tables`).

### Option A: One-chord Fleet command menu (recommended with `Leader`)

Bind a single chord to `script:agent-fleet.menu` to open an interactive Fleet command mode (`a` Triage · `d` Overview · `g` Spawn · `b` Sidebar · `v` Diff · `n` Next · `f` Footer · `1-9` Jump to pane · `Esc` Close):

```json
{
  "Keybinds": {
    "leader": "Ctrl+Space",
    "bindings": {
      "script:agent-fleet.menu": "Leader, F"
    }
  }
}
```

### Option B: Direct shortcuts or `Leader` chords

```json
{
  "Keybinds": {
    "leader": "Ctrl+Space",
    "bindings": {
      "script:agent-fleet.triage": "Leader, A",
      "script:agent-fleet.toggle-sidebar": "Leader, B",
      "script:agent-fleet.overview": "Leader, D",
      "script:agent-fleet.spawn": "Leader, G"
    }
  }
}
```

(Single-key bindings like `"Ctrl+Shift+A"` / `"Ctrl+Shift+D"` / `"Ctrl+Shift+G"` / `"Ctrl+Shift+B"` also work and can be combined with `script:agent-fleet.menu`.)

## Package options (`Scripts.config`)

Override any `agent-fleet` option directly in `~/.config/phosphor-works/afterglow/config.json` (changes apply live without restarting):

```json
{
  "Scripts": {
    "config": {
      "agent-fleet": {
        "sidebar_width": 32,
        "leader_label": "SPC",
        "git": true,
        "ports": true,
        "subagent_scan": true,
        "approve_text": "1\n",
        "deny_text": "3\n"
      }
    }
  }
}
```

## Reporting agent state

Agents and hooks can report semantic state in any of three ways:

1. **OSC 7501 (Program Status Protocol):** Native support for `working`, `blocked`, `done`, `error`, `idle`.
2. **Script command (local, MCP `run_script_command`, or over SSH):**
   ```sh
   aglow run agent-fleet report blocked "Allow tool: Bash (ctest)"
   aglow run agent-fleet report working "Running test suite"
   aglow run agent-fleet notify-done "PR ready for review"
   ```
3. **User variables (`afterglow ctl set-user-var` or OSC 1337 `SetUserVar`):** `agent_name`, `agent_role`, `agent_state`, `agent_task`, `agent_progress`, `agent_pr`, `agent_port`.

## Full 4-Layer Agent Harness Setup

To make coding agents automatically discover and utilize `afterglow mcp`, `afterglow ctl`, and `aglow`:

### 1. Register `afterglow mcp` at user scope

```sh
# Claude Code (MCP 2026-07-28)
claude mcp add -s user afterglow -- afterglow mcp

# Antigravity (agy)
agy mcp add afterglow afterglow mcp
```

### 2. Install the `afterglow-terminal` skill globally

```sh
# Claude Code
mkdir -p ~/.claude/skills/afterglow-terminal
cp /usr/local/share/phosphor-works/afterglow/scripts/agent-fleet/skills/afterglow-terminal/SKILL.md \
   ~/.claude/skills/afterglow-terminal/SKILL.md

# Antigravity (agy)
mkdir -p ~/.gemini/config/skills/afterglow-terminal
cp /usr/local/share/phosphor-works/afterglow/scripts/agent-fleet/skills/afterglow-terminal/SKILL.md \
   ~/.gemini/config/skills/afterglow-terminal/SKILL.md
```

### 3. Wire Claude Code lifecycle & SessionStart hooks (`~/.claude/settings.json`)

```json
{
  "hooks": {
    "SessionStart": [{ "hooks": [{ "type": "command", "command": "/usr/local/share/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-session-start.sh --claude" }] }],
    "UserPromptSubmit": [{ "hooks": [{ "type": "command", "command": "/usr/local/share/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-agent-hook.sh working \"Thinking…\"" }] }],
    "PreToolUse": [{ "hooks": [{ "type": "command", "command": "/usr/local/share/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-agent-hook.sh --hook" }] }],
    "PostToolUse": [{ "hooks": [{ "type": "command", "command": "/usr/local/share/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-agent-hook.sh --hook" }] }],
    "SubagentStart": [{ "hooks": [{ "type": "command", "command": "/usr/local/share/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-agent-hook.sh --hook" }] }],
    "SubagentStop": [{ "hooks": [{ "type": "command", "command": "/usr/local/share/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-agent-hook.sh --hook" }] }],
    "PermissionRequest": [{ "hooks": [{ "type": "command", "command": "/usr/local/share/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-agent-hook.sh --hook" }] }],
    "Notification": [{ "hooks": [{ "type": "command", "command": "/usr/local/share/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-agent-hook.sh blocked \"Needs input\"" }] }],
    "Stop": [{ "hooks": [{ "type": "command", "command": "/usr/local/share/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-agent-hook.sh done \"Ready for review\"" }] }]
  }
}
```

### 4. Wire Antigravity (`agy`) lifecycle & SessionStart hooks (`~/.gemini/config/hooks.json`)

> Note: Do not attach passive telemetry hooks to Antigravity `PreToolUse` (Antigravity `PreToolUse` requires a permission decision and `"allow"` bypasses user prompts). Use `SessionStart`, `PreInvocation`, `PostToolUse`, and `Stop`.

```json
{
  "afterglow-fleet": {
    "SessionStart": [
      {
        "type": "command",
        "command": "/usr/local/share/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-session-start.sh --agy",
        "timeout": 5
      }
    ],
    "PreInvocation": [
      {
        "type": "command",
        "command": "/usr/local/share/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-agent-hook.sh --agy",
        "timeout": 5
      }
    ],
    "PostToolUse": [
      {
        "matcher": "run_command|edit_file|write_file|replace_file_content|multi_replace_file_content|invoke_subagent|manage_subagents|swarm|run_workflow|mcp__afterglow__.*",
        "hooks": [
          {
            "type": "command",
            "command": "/usr/local/share/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-agent-hook.sh --agy",
            "timeout": 5
          }
        ]
      }
    ],
    "Stop": [
      {
        "type": "command",
        "command": "/usr/local/share/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-agent-hook.sh --agy",
        "timeout": 5
      }
    ]
  }
}
```
