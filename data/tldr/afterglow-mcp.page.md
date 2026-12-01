# afterglow-mcp

> Run an MCP server on stdin and stdout that gives an agent a terminal session of its own.
> The session ends when the server exits unless `Mcp.endSessionOnExit` is off.

- Start a server with a new session:

`afterglow mcp`

- Use or create a named session:

`afterglow mcp --session {{name}}`

- Start the first pane in a directory:

`afterglow mcp --cwd {{directory}}`

- Adopt an existing non-agent session and make it an agent session:

`afterglow mcp --session {{name}} --adopt`

- Show the options:

`afterglow mcp --help`

<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
