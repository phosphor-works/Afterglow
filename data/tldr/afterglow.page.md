# afterglow

> A Linux terminal for Wayland with Qt 6, tabs, splits, a Vulkan renderer and reactive shader packs.
> Subcommands: ctl, mux, mcp, pkg, ssh, run, transfer, dnd, icat, clipboard.
> The last five are `aglow` commands with the same options; see `tldr aglow run` and its sibling pages.

- Start a window:

`afterglow`

- Start in a directory:

`afterglow --working-directory {{directory}}`

- Run a command instead of the shell:

`afterglow --execute {{command}} {{argument}}`

- Give the window a title and keep it open after the program exits:

`afterglow --title {{title}} --hold --execute {{command}}`

- Start with a separate configuration file:

`afterglow --config {{config.json}}`

- Override one setting for this start only:

`afterglow --override {{Font.size=14}}`

- Show or hide the quick terminal:

`afterglow --quick-terminal`

- Print the configuration schema as JSON without starting the window:

`afterglow --config-reference`

- Control a running instance:

`afterglow ctl {{command}}`

- Manage persistent sessions:

`afterglow mux {{command}}`

- Start an MCP server for an agent session:

`afterglow mcp --session {{name}}`

- List the Luau packages, and turn them on and off:

`afterglow pkg {{list|enable|disable}}`

- Show the help:

`afterglow --help`

<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
