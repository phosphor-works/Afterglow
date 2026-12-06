<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Agent Fleet

This page tells users how to turn on and configure Agent Fleet, the bundled package that manages coding agents across
Git worktrees and mux sessions in Afterglow. It also tells how agents report their state to it.

## Turn on Agent Fleet

Afterglow installs Agent Fleet in `<datadir>/phosphor-works/afterglow/packages/agent-fleet`, in the package library
(see [bundled packages](PACKAGES.md#bundled-packages)). It does not load until you turn it on:

```sh
afterglow pkg enable agent-fleet
```

The command lists the permissions of Agent Fleet and asks first. **Packages…** in the command palette does the same.
Both write this entry in `config.json`, which you can also write yourself.
`permissions` lists the permissions that you approve. Agent Fleet loads only when it lists all seven:

```json
{
  "Scripts": {
    "packages": {
      "agent-fleet": {
        "enabled": true,
        "permissions": ["terminal.read", "terminal.input", "process", "open_url", "mux", "mux.agent", "remote"]
      }
    }
  }
}
```

The left sidebar, the right inspector, the top bar, the footer and the pane headers show. Run
`afterglow pkg disable agent-fleet`, set `"enabled": false`, or remove the entry, to turn Agent Fleet off. Afterglow
unloads the package and removes its docks.

### Agent sessions

The spawn dialog and `spawn-worker --detach` start detached mux sessions. They are plain sessions by default.
To start [agent sessions](MUX.md) instead, set both of these:

```json
{
  "Scripts": {
    "allowAgentSessions": true,
    "config": { "agent-fleet": { "agent_sessions": true } }
  }
}
```

With `agent_sessions` on and `Scripts.allowAgentSessions` off, the start fails with an error that names the setting.

### Shaders

The package has two shader packs. Run **Use Package Shaders…** from the command palette, or
`aglow run agent-fleet use-shaders`, and select them. You can also set them in `config.json`:

```json
{
  "Shaders": {
    "pane": ["agent-fleet.rim"],
    "overview": "agent-fleet.overview"
  }
}
```

| Pack | What it shows |
| --- | --- |
| `agent-fleet.rim` | A line at the edge of each pane in the color of its agent's state. The line is bright when the state changes, then settles. An idle pane has no line. |
| `agent-fleet.overview` | The flat pane overview, with the number of each card at its bottom. |

The packs show only while the package is loaded.

## Workspace layout

Agent Fleet arranges each window around Git worktrees and active agent sessions.

- **Left sidebar (`fleet_sidebar`):** Pins panes and detached mux sessions that need attention at the top. Below that,
  it groups active panes and linked worktrees by repository and branch, showing PR badges and diff stats. Click the mode
  button (`⎇` / `⊞`) or run `toggle-sidebar-mode` to switch between worktree grouping and flat window view.
- **Right inspector (`fleet_inspector`):** Follows the focused pane with three tabs: **Chg** (changed files in Working
  or Branch-vs-base scope, with quick Diff, Stage All, Commit and Push buttons), **PR** (GitHub pull request status,
  CI checks via `gh`, and actions to send failing CI logs or unresolved PR comments to the agent), and **WT** (create,
  switch, fan out or remove Git worktrees).
- **Top bar (`fleet_topbar`):** Replaces the tab bar with agent status icons, attention counters, an overview button
  (`⊞`) and an inspector toggle (`◫`).
- **Pane headers (`fleet_pane`):** Show each pane's agent state, branch, diff stats, PR badge, active subagents, and a
  `diff` button.
- **Footer (`fleet_footer`):** Shows bound fleet shortcuts, active key modes, and hover details for items in both the
  left sidebar and the right inspector.

## Interactive diff and review

Run `diff`, click `diff` on a pane header, or click any changed file in the right inspector to open the split-pane diff
and review overlay (`tools/diff_review.py`). It loads each file's diff on demand so large change sets stay responsive.

| Key | Action |
| --- | --- |
| `1`, `2`, `3` | Switch between Working Tree, Staged and Branch-vs-base diff modes |
| `Tab` or `f` | Switch focus between the file list and the diff view, or toggle the file panel |
| `j`, `k`, arrows, `]`, `[` | Move by line or file, or jump to the next or previous file |
| `{` or `}` | Jump to the previous or next diff hunk |
| `/` and `n` / `N` | Filter files in the file list, or search inside the diff |
| `v` | Toggle between Unified and Side-by-Side diff views |
| `c`, `C`, `V`, `d` | Add a line comment, add a file note, select a multi-line range, or delete a comment |
| `L` | Open the list of all review comments across files |
| `S` or Ctrl+S | Send all review comments back to the agent pane (submit or paste only) |
| `s`, `a`, `u`, `x` | Stage or unstage the current file, stage all, unstage all, or discard changes |
| `K`, `P`, `R` | Commit staged changes, push the branch, or open or create a pull request |
| `?`, `r`, `q` or Escape | Show help, refresh Git state, or close the viewer |

The viewer supports mouse clicks on tabs, files and diff lines, and mouse wheel scrolling over either panel. Without
`python3`, the `diff` command falls back to `delta` or `less -R`.

## Spawn agents and worktrees

The `spawn` command checks `PATH` and shows the installed coding CLIs (`agy`, `claude`, `codex`, `opencode`, `aider`,
`gemini`) plus `shell` and any custom presets from `agents` whose command is available. You can launch into the current
directory, a new Git worktree branched from a chosen base branch, or an existing worktree of the repository.

The `spawn-fanout` command launches 2 or 3 agents at once into separate Git worktrees created from a shared branch stem
and base branch, with an optional initial prompt passed directly to agents that accept one (such as `agy -i`, `claude`
or `codex`).

The `worktrees` command creates, focuses, opens shells in, diffs or removes linked worktrees. Removing a worktree checks
for uncommitted changes, asks before forcing removal or deleting the local branch, and refuses to remove the primary
checkout.

### Custom agent presets

Add or override agent entries in `Scripts.config.agent-fleet.agents`:

```json
{
  "Scripts": {
    "config": {
      "agent-fleet": {
        "default_agent": "agy-auto",
        "agents": [
          {
            "id": "agy-auto",
            "title": "Antigravity (auto)",
            "argv": ["agy", "--mode", "auto"],
            "prompt_flag": "-i"
          }
        ]
      }
    }
  }
}
```

Set `prompt_flag` to the option before an initial prompt (`"-i"` for `agy`), to `""` for a positional prompt argument,
or omit it when the command takes no initial prompt.

## Keys

The footer shows the keys that you bind to the package's commands, with `Keybinds.leader` as a short label.
The package binds no keys itself. Bind them in `Keybinds.bindings`:

```json
{
  "Keybinds": {
    "leader": "Ctrl+Space",
    "bindings": {
      "script:agent-fleet.menu": "Leader, F",
      "script:agent-fleet.triage": "Leader, A",
      "script:agent-fleet.overview": "Leader, D",
      "script:agent-fleet.spawn": "Leader, G",
      "script:agent-fleet.diff": "Leader, V",
      "script:agent-fleet.toggle-sidebar": "Leader, B",
      "script:agent-fleet.toggle-inspector": "Leader, I"
    }
  }
}
```

The fleet menu (`menu`) runs each action with one more key:

| Key | Action |
| --- | --- |
| `a` | Start triage |
| `d` or `o` | Open the pane overview |
| `g` or `s` | Spawn an agent |
| `m` | Fan out agents across parallel worktrees |
| `v` | Open the interactive Git diff and review overlay |
| `i` | Show or hide the right inspector |
| `w` | Manage Git worktrees |
| `c` | Open Git and PR actions |
| `p` | Send failing CI logs or PR comments to the agent |
| `n` or Tab | Focus the next agent that needs attention |
| `b` | Show or hide the left sidebar |
| `r` | Switch the left sidebar between worktree grouping and window view |
| `t` | Show or hide the top bar |
| `f` | Show or hide the footer |
| `h` | Show or hide the pane headers |
| `1` to `9` | Focus that pane of the window, in the order of the tabs |
| Escape or `q` | Close the menu |

Triage (`triage`) focuses each pane that needs attention in turn:

| Key | Action |
| --- | --- |
| Enter or Space | Stay in the pane and end triage |
| `y` | Type `approve_text` into the pane, then go to the next pane |
| `n` | Type `deny_text` into the pane, and end triage |
| `v` or `d` | Open the interactive Git diff and review overlay |
| Tab, `j` or Down | Go to the next pane |
| Escape or `q` | End triage and go back to the pane where it started |

`y` and `n` type only into the pane that triage shows, and only while its agent is blocked.

The fleet's overview (`overview`) has its own keys while it is open:

| Key | Action |
| --- | --- |
| `h`, `j`, `k`, `l` or the arrows | Move the highlight to the next card in that direction, also across tabs |
| Tab or Shift+Tab | Move to the next or the previous card |
| `1` to `9` | Choose that card |
| `n` or `!` | Highlight the next card that needs attention |
| `v` or `d` | Close the overview and open the interactive diff of the highlighted pane |
| `a` | Close the overview and start triage |
| `g` or `s` | Close the overview and spawn an agent |
| `x` | Close the highlighted pane |
| Enter or Space | Choose the highlighted pane |
| Leader, then a key | Run a command of the fleet that you bound to "Leader, key" |
| Escape or `q` | Close the overview |

## Mouse

| Where | Left click | Middle click | Right click |
| --- | --- | --- | --- |
| A pane in the sidebar | Focus the pane | Close the pane, after a confirmation | The pane's menu |
| A worktree in the sidebar or inspector | Focus its pane, or spawn an agent there | | The worktree's menu |
| A detached session in the sidebar | Show the session in a window | End the session, after a confirmation | The session's menu |
| A changed file in the inspector | Open the diff overlay on that file | | Stage, unstage, discard or copy path |
| A CI check in the inspector | Send failing logs to the agent, or open the check URL | | Send logs or open in browser |
| A tab in the top bar | Focus the tab | Close the tab | The tab's menu |

A right click opens a menu at the pointer, with the same look and keys as the context menu of the terminal.
Drag a pane in the sidebar onto another pane to move it beside that pane.
The mouse wheel scrolls both the left sidebar and the right inspector.

## Options

Set the options in `Scripts.config.agent-fleet` of `config.json`. A change applies without a restart.
A value of the wrong type takes the default, and a number goes into its range.

| Option | Default | Range | What it does |
| --- | --- | --- | --- |
| `sidebar` | `true` | | Shows the left sidebar |
| `sidebar_width` | `30` | 18 to 80 | The columns of the left sidebar |
| `sidebar_mode` | `"worktree"` | `"worktree"`, `"window"` | Groups panes by repository and worktree, or lists them by window |
| `inspector` | `true` | | Shows the right inspector dock |
| `inspector_width` | `32` | 20 to 80 | The columns of the right inspector |
| `inspector_tab` | `"changes"` | `"changes"`, `"pr"`, `"worktrees"` | The initial tab of the right inspector |
| `topbar` | `true` | | Shows the top bar in place of the tab bar |
| `footer` | `true` | | Shows the footer |
| `pane_headers` | `true` | | Shows a header on each pane |
| `git` | `true` | | Probes Git branches, worktrees and changed files for local panes |
| `git_refresh_seconds` | `15` | 5 to 300 | The seconds between two reads of a directory's Git state |
| `diff_base` | `""` | 64 bytes | Base branch for branch diffs (empty auto-detects `origin/main` or `main`) |
| `diff_side_by_side` | `false` | | Opens the diff overlay in side-by-side mode by default |
| `pr_status` | `true` | | Queries GitHub pull request and CI check state through `gh` |
| `pr_refresh_seconds` | `60` | 15 to 600 | The seconds between two reads of a branch's pull request state |
| `ports` | `true` | | Finds the TCP ports that the programs of the panes listen on, with `ss` |
| `port_poll_seconds` | `10` | 5 to 120 | The seconds between two reads of the ports |
| `subagent_scan` | `true` | | Reads the subagents that Claude Code lists at the bottom of its screen |
| `subagent_scan_seconds` | `3` | 2 to 30 | The seconds between two reads of each Claude Code pane |
| `pulses` | `true` | | Plays a pulse on a pane when its agent becomes blocked, done or fails |
| `leader_label` | `""` | 16 bytes | The text for `Keybinds.leader` in the footer, such as `SPC` |
| `overview_hints` | `true` | | Shows the keys of the fleet's overview in its badge |
| `approve_text` | `"1\n"` | 64 bytes | What `y` types in triage |
| `deny_text` | `"3\n"` | 64 bytes | What `n` types in triage |
| `signal_channel` | `6` | 0 to 7 | The signal channel of the agent states. Set the `channel` parameter of `agent-fleet.rim` to the same value |
| `agent_sessions` | `false` | | Starts detached sessions as agent sessions (see [Agent sessions](#agent-sessions)) |
| `default_agent` | `""` | 64 bytes | Agent preset ID pinned at the top of the spawn list |
| `agents` | `[]` | up to 32 presets | Custom agent presets merged ahead of the built-in presets |
| `worktree_dir` | `".worktrees"` | 128 bytes | Directory for newly created worktrees (relative to repo root, `~/...`, or absolute) |
| `worktree_setup_cmd` | `""` | 256 bytes | Optional shell command run inside each newly created worktree |
| `review_submit_mode` | `"ask"` | `"ask"`, `"submit"`, `"paste"` | Whether sending review comments or PR feedback asks, submits with Enter, or pastes only |

A dock that a command shows or hides in all windows stays so after a restart. A later change of its option wins over
the command.

## Report the state of an agent

Each pane has a state: working, blocked (it needs input), done, error or idle. An agent reports it in one of these
ways:

| Way | Example |
| --- | --- |
| An OSC 7501 report on its terminal | `printf '\033]7501;state=blocked:msg=%s\007' "$(printf 'Allow ctest' \| base64)"` |
| The `report` command | `aglow run agent-fleet report blocked "Allow ctest"` |
| The user variable `agent_state` | `afterglow ctl set-user-var agent_state=working` |

Other user variables add details: `agent_name`, `agent_task`, `agent_progress` (such as `2/5`), `agent_pr` (such as
`#42`) and `agent_port`.
`report` and `subagent` need the pane of the run: run them in a pane of Afterglow, or in a session of it.
An unknown state exits with status 2.

The shell also gives states: a command that runs is working, a failed command is an error, and a bell in a pane
without the focus is blocked. A state from the shell clears when you focus the pane.

### Subagents

`aglow run agent-fleet subagent` tracks the subagents of the agent in the pane:

| Action | Arguments |
| --- | --- |
| `start` | `ID [NAME] [TEXT...]` |
| `update` | `ID STATE [--name NAME] [TEXT...]` |
| `stop` | `ID [done\|error\|idle] [TEXT...]` |
| `finish-all` | `[done\|error\|idle] [TEXT...]` |
| `clear` | none: removes all subagents of the pane |
| `clear-finished` | none: removes the subagents that ended |

A blocked or failed subagent makes its pane need attention. A subagent that ended stays for 20 seconds, 45 after an
error. The subagents of a pane end when its agent program exits.

## Agent hooks

The package has hooks that report the state of Claude Code and Antigravity (`agy`) for you. Afterglow installs them
as two programs beside `afterglow`, so the hook commands below name a program, not a path in the package. They run the
hooks of the package that is installed with them, also before you turn the package on.

| Program | What it does |
| --- | --- |
| `aglow-session-start` | Gives the agent a short card about Afterglow at the start of a session. Outside Afterglow it gives nothing. |
| `aglow-agent-hook` | Reports the state of the agent and of its subagents. It also sets `agent_pr` from `gh pr create` and `agent_port` from a server that starts to listen. |

The hooks need `python3`. Without it, `aglow-agent-hook` reports only a STATE that you give, and the card is shorter.
A copy of the package that you change (`afterglow pkg fork agent-fleet`) has the same hooks in its `hooks` directory,
as `aglow-agent-hook.sh` and `aglow-session-start.sh`. Name those paths in the hook commands to run your copy.
A hook writes the state to the terminal of the agent. When the agent gives the hook no terminal, the hook runs
`aglow run agent-fleet report`.

### Claude Code

Add the hooks to `~/.claude/settings.json`:

```json
{
  "hooks": {
    "SessionStart": [{ "hooks": [{ "type": "command", "command": "aglow-session-start --claude" }] }],
    "UserPromptSubmit": [{ "hooks": [{ "type": "command", "command": "aglow-agent-hook --hook" }] }],
    "PreToolUse": [{ "hooks": [{ "type": "command", "command": "aglow-agent-hook --hook" }] }],
    "PostToolUse": [{ "hooks": [{ "type": "command", "command": "aglow-agent-hook --hook" }] }],
    "PermissionRequest": [{ "hooks": [{ "type": "command", "command": "aglow-agent-hook --hook" }] }],
    "Notification": [{ "hooks": [{ "type": "command", "command": "aglow-agent-hook --hook" }] }],
    "SubagentStart": [{ "hooks": [{ "type": "command", "command": "aglow-agent-hook --hook" }] }],
    "SubagentStop": [{ "hooks": [{ "type": "command", "command": "aglow-agent-hook --hook" }] }],
    "Stop": [{ "hooks": [{ "type": "command", "command": "aglow-agent-hook --hook" }] }]
  }
}
```

### Antigravity

Add the hooks to `~/.gemini/config/hooks.json`. Do not add a hook to `PreToolUse`: Antigravity reads its answer as a
permission decision.

```json
{
  "afterglow-fleet": {
    "SessionStart": [{ "type": "command", "command": "aglow-session-start --agy", "timeout": 5 }],
    "PreInvocation": [{ "type": "command", "command": "aglow-agent-hook --agy", "timeout": 5 }],
    "PostToolUse": [
      {
        "matcher": "run_command|edit_file|write_file|replace_file_content|multi_replace_file_content|invoke_subagent|manage_subagents|swarm|run_workflow|mcp__afterglow__.*",
        "hooks": [{ "type": "command", "command": "aglow-agent-hook --agy", "timeout": 5 }]
      }
    ],
    "Stop": [{ "type": "command", "command": "aglow-agent-hook --agy", "timeout": 5 }]
  }
}
```

The hooks keep the subagents of an Antigravity pane in `$XDG_RUNTIME_DIR/afterglow-agent-fleet`, a directory that
only you can read. Without `XDG_RUNTIME_DIR`, a subagent of Antigravity does not get the name of its role.

### The afterglow-terminal skill

The skill tells an agent when Afterglow helps more than a one-shot shell command. Copy it to the skills of the agent:

```sh
mkdir -p ~/.claude/skills/afterglow-terminal
cp "$(afterglow pkg path agent-fleet)/skills/afterglow-terminal/SKILL.md" ~/.claude/skills/afterglow-terminal/
```

For Antigravity, the directory is `~/.gemini/config/skills/afterglow-terminal`.
To give an agent the MCP server of Afterglow, see [The MCP server](MCP.md).

## Signals

The package sets the state of each pane on the signal channel of `signal_channel`, 6 by default:

| Value | State |
| --- | --- |
| 0 | idle |
| 1 | working |
| 2 | blocked |
| 3 | done |
| 4 | error |

The packs and scripts of a pane share its eight channels. The [Glasshouse](../examples/glasshouse/README.md) and
[Phosphor](../examples/phosphor/README.md) examples use channels 0 to 4. Give Agent Fleet a channel that the other
packs and scripts of your panes do not use.

## Limits

| Limit | Value | At the limit |
| --- | --- | --- |
| Subagents of a pane | 32 | A new one takes the place of the oldest that ended. While all 32 run, a new one is not shown. |
| Subagent rows under a pane in the sidebar | 8 | The last row counts the others. |
| Length of a subagent ID | 128 bytes | The command fails with status 2. |
| Changed files listed per scope in the inspector | 150 | Extra files still open in the interactive diff overlay. |
| Worktrees listed per repository | 64 | Extra worktrees are omitted from the sidebar and inspector. |
| Parallel fan-out workers per batch | 3 | Matches Afterglow's structural limit of 3 new panes or sessions in 10 seconds. |
| Diff lines loaded per file in the diff overlay | 30,000 lines or 1.5 MiB | Remaining lines are truncated with a notice. |
| Tabs in the top bar | 24, and the room of the bar | The bar shows the tabs nearest to the active tab, and counts the others at each end. |
| Effects of the package in two seconds | 18 effects and 56 docks | Afterglow allows 20 effects and 60 docks in each second. Background work waits for the next second. A dock that waits shows at a later tick. |

## Troubleshooting

| Problem | Cause and solution |
| --- | --- |
| Package shows as `needs-approval` after an update | Agent Fleet added the `open_url` permission. Run `afterglow pkg enable agent-fleet` or approve it in **Packages…**. |
| No dock shows | The package is not in your scripts directory. Run `afterglow ctl scripts` and look for `agent-fleet`. |
| PR tab says `gh CLI not installed` or unavailable | Install and authenticate `gh`, then click `↻` in the inspector or run `refresh`. |
| A pane stays idle while its agent works | The agent reports no state. Add the [agent hooks](#agent-hooks), or report with `aglow run agent-fleet report`. |
| `report` fails with "no pane" | The run has no pane. Run it in a pane of Afterglow, where `AFTERGLOW_PANE_ID` is set. |
| The rim shows the wrong color | Another pack or script uses the same signal channel. Change `signal_channel` and the `channel` parameter of `agent-fleet.rim`. |
| A detached spawn fails with `Scripts.allowAgentSessions` | `agent_sessions` is on. Turn on `Scripts.allowAgentSessions`, or turn off `agent_sessions`. |

## See also

- [Luau packages and saved state](PACKAGES.md)
- [Luau scripting](SCRIPTING.md)
- [The mux daemon](MUX.md)
- [Shaders](SHADERS.md)
