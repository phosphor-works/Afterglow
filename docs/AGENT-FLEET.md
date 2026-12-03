<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Agent Fleet

This page tells users how to turn on and set up Agent Fleet, the bundled package that shows the coding agents that
run in Afterglow. It also tells how agents report their state to it.

## Turn on Agent Fleet

Afterglow installs Agent Fleet in `<datadir>/phosphor-works/afterglow/packages/agent-fleet`, in the package library
(see [bundled packages](PACKAGES.md#bundled-packages)). It does not load until you turn it on:

```sh
afterglow pkg enable agent-fleet
```

The command lists the permissions of Agent Fleet and asks first. **Packages…** in the command palette does the same.
Both write this entry in `config.json`, which you can also write yourself:

```json
{
  "Scripts": {
    "packages": { "agent-fleet": { "enabled": true } }
  }
}
```

The sidebar, the top bar, the footer and the pane headers show. Run `afterglow pkg disable agent-fleet`, set
`"enabled": false`, or remove the entry, to turn Agent Fleet off. Afterglow unloads the package and removes its docks.

The hooks of Claude Code and Antigravity (see [agent hooks](#agent-hooks)) name the package through a link in your scripts
directory. For the hooks, make that link:

`<datadir>` is `/usr/share` for a distribution package, `/usr/local/share` for a build with the default prefix, and
the `share` directory of the profile for a Nix install.

1. Find the package directory. With Nix, use the path in the profile that has Afterglow:

   | Nix install | `FLEET` |
   | --- | --- |
   | `nix profile`, `nix-env` or a standalone home-manager | `~/.nix-profile/share/phosphor-works/afterglow/packages/agent-fleet` |
   | home-manager as a NixOS module, with `useUserPackages` | `/etc/profiles/per-user/$USER/share/phosphor-works/afterglow/packages/agent-fleet` |
   | NixOS `environment.systemPackages` | `/run/current-system/sw/share/phosphor-works/afterglow/packages/agent-fleet` |

   For example:

   ```sh
   FLEET=~/.nix-profile/share/phosphor-works/afterglow/packages/agent-fleet
   ```

   Without Nix, find it beside the `afterglow` program:

   ```sh
   FLEET="$(readlink -f "$(dirname "$(readlink -f "$(command -v afterglow)")")/../share/phosphor-works/afterglow/packages/agent-fleet")"
   ```

2. Make your scripts directory:

   ```sh
   mkdir -p ~/.config/phosphor-works/afterglow/scripts
   ```

3. Link the package into it:

   ```sh
   ln -s "$FLEET" ~/.config/phosphor-works/afterglow/scripts/agent-fleet
   ```

A package in a scripts directory loads also without an entry, so the link turns Agent Fleet on too.
A link follows an update of Afterglow. To keep one version, copy the directory instead of the link.
Do not link a path in the Nix store: the link breaks when the garbage collector removes that store path.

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
      "script:agent-fleet.toggle-sidebar": "Leader, B"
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
| `v` | Show the Git diff of the pane |
| `n` or Tab | Focus the next agent that needs attention |
| `b` | Show or hide the sidebar |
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
| `v` or `d` | Show the Git diff of the pane |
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
| `v` or `d` | Close the overview and show the Git diff of the highlighted pane |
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
| A detached session in the sidebar | Show the session in a window | End the session, after a confirmation | The session's menu |
| A tab in the top bar | Focus the tab | Close the tab | The tab's menu |

The menu of a pane can focus it, show its Git diff, interrupt its agent with Ctrl+C, move it to a new tab or window,
clear its subagents and close it. The menu of a session can show it in a window, rename it and end it.
Interrupt the Agent and Close Pane in the menu of a pane, and End the Session in the menu of a session, ask for a
confirmation first. Rename the Session asks for the new name.
Drag a pane in the sidebar onto another pane to move it beside that pane.
The mouse wheel scrolls the sidebar.

## Options

Set the options in `Scripts.config.agent-fleet` of `config.json`. A change applies without a restart.
A value of the wrong type takes the default, and a number goes into its range.

| Option | Default | Range | What it does |
| --- | --- | --- | --- |
| `sidebar` | `true` | | Shows the sidebar |
| `sidebar_width` | `30` | 18 to 80 | The columns of the sidebar |
| `topbar` | `true` | | Shows the top bar in place of the tab bar |
| `footer` | `true` | | Shows the footer |
| `pane_headers` | `true` | | Shows a header on each pane |
| `git` | `true` | | Shows the Git branch and the size of the change of each pane's directory |
| `git_refresh_seconds` | `15` | 5 to 300 | The seconds between two reads of a directory's Git state |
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

The package has hooks that report the state of Claude Code and Antigravity (`agy`) for you. In the commands below,
`$HOME/.config/phosphor-works/afterglow/scripts/agent-fleet` is the link of [Turn on Agent Fleet](#turn-on-agent-fleet).

| Hook | What it does |
| --- | --- |
| `hooks/aglow-session-start.sh` | Gives the agent a short card about Afterglow at the start of a session. Outside Afterglow it gives nothing. |
| `hooks/aglow-agent-hook.sh` | Reports the state of the agent and of its subagents. It also sets `agent_pr` from `gh pr create` and `agent_port` from a server that starts to listen. |

The hooks need `python3`. Without it, `aglow-agent-hook.sh` reports only a STATE that you give, and the card is shorter.
A hook writes the state to the terminal of the agent. When the agent gives the hook no terminal, the hook runs
`aglow run agent-fleet report`.

### Claude Code

Add the hooks to `~/.claude/settings.json`:

```json
{
  "hooks": {
    "SessionStart": [{ "hooks": [{ "type": "command", "command": "$HOME/.config/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-session-start.sh --claude" }] }],
    "UserPromptSubmit": [{ "hooks": [{ "type": "command", "command": "$HOME/.config/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-agent-hook.sh --hook" }] }],
    "PreToolUse": [{ "hooks": [{ "type": "command", "command": "$HOME/.config/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-agent-hook.sh --hook" }] }],
    "PostToolUse": [{ "hooks": [{ "type": "command", "command": "$HOME/.config/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-agent-hook.sh --hook" }] }],
    "PermissionRequest": [{ "hooks": [{ "type": "command", "command": "$HOME/.config/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-agent-hook.sh --hook" }] }],
    "Notification": [{ "hooks": [{ "type": "command", "command": "$HOME/.config/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-agent-hook.sh --hook" }] }],
    "SubagentStart": [{ "hooks": [{ "type": "command", "command": "$HOME/.config/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-agent-hook.sh --hook" }] }],
    "SubagentStop": [{ "hooks": [{ "type": "command", "command": "$HOME/.config/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-agent-hook.sh --hook" }] }],
    "Stop": [{ "hooks": [{ "type": "command", "command": "$HOME/.config/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-agent-hook.sh --hook" }] }]
  }
}
```

### Antigravity

Add the hooks to `~/.gemini/config/hooks.json`. Do not add a hook to `PreToolUse`: Antigravity reads its answer as a
permission decision.

```json
{
  "afterglow-fleet": {
    "SessionStart": [{ "type": "command", "command": "$HOME/.config/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-session-start.sh --agy", "timeout": 5 }],
    "PreInvocation": [{ "type": "command", "command": "$HOME/.config/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-agent-hook.sh --agy", "timeout": 5 }],
    "PostToolUse": [
      {
        "matcher": "run_command|edit_file|write_file|replace_file_content|multi_replace_file_content|invoke_subagent|manage_subagents|swarm|run_workflow|mcp__afterglow__.*",
        "hooks": [{ "type": "command", "command": "$HOME/.config/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-agent-hook.sh --agy", "timeout": 5 }]
      }
    ],
    "Stop": [{ "type": "command", "command": "$HOME/.config/phosphor-works/afterglow/scripts/agent-fleet/hooks/aglow-agent-hook.sh --agy", "timeout": 5 }]
  }
}
```

The hooks keep the subagents of an Antigravity pane in `$XDG_RUNTIME_DIR/afterglow-agent-fleet`, a directory that
only you can read. Without `XDG_RUNTIME_DIR`, a subagent of Antigravity does not get the name of its role.

### The afterglow-terminal skill

The skill tells an agent when Afterglow helps more than a one-shot shell command. Copy it to the skills of the agent:

```sh
mkdir -p ~/.claude/skills/afterglow-terminal
cp ~/.config/phosphor-works/afterglow/scripts/agent-fleet/skills/afterglow-terminal/SKILL.md ~/.claude/skills/afterglow-terminal/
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
| Tabs in the top bar | 24, and the room of the bar | The bar shows the tabs nearest to the active tab, and counts the others at each end. |
| Effects of the package in two seconds | 18 effects and 56 docks | Afterglow allows 20 effects and 60 docks in each second. Background work waits for the next second. A dock that waits shows at a later tick. |

## Troubleshooting

| Problem | Cause and solution |
| --- | --- |
| No dock shows | The package is not in your scripts directory. Run `afterglow ctl scripts` and look for `agent-fleet`. |
| A pane stays idle while its agent works | The agent reports no state. Add the [agent hooks](#agent-hooks), or report with `aglow run agent-fleet report`. |
| `report` fails with "no pane" | The run has no pane. Run it in a pane of Afterglow, where `AFTERGLOW_PANE_ID` is set. |
| The rim shows the wrong color | Another pack or script uses the same signal channel. Change `signal_channel` and the `channel` parameter of `agent-fleet.rim`. |
| A detached spawn fails with `Scripts.allowAgentSessions` | `agent_sessions` is on. Turn on `Scripts.allowAgentSessions`, or turn off `agent_sessions`. |

## See also

- [Luau packages and saved state](PACKAGES.md)
- [Luau scripting](SCRIPTING.md)
- [The mux daemon](MUX.md)
- [Shaders](SHADERS.md)
