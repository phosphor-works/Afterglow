-- SPDX-FileCopyrightText: 2026 Phosphor Works Team
-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- Type definitions for afterglow scripts, for editors with Luau support.
--
-- A script is a .luau file that returns a module table, in a scripts
-- directory: scripts/ beside the configuration file
-- (~/.config/phosphor-works/afterglow/scripts/),
-- ~/.local/share/phosphor-works/afterglow/scripts/, or
-- phosphor-works/afterglow/scripts/ in a system data directory such as
-- /usr/share. Of two scripts with one id, the one in the
-- directory earlier in this list loads:
--
--   local script = {}
--   script.metadata = {
--       id = "my-script",              -- optional, defaults to the file name
--       name = "My Script",            -- optional: the name in afterglow ctl scripts, defaults to the id
--       commands = { hello = { summary = "Say hello", usage = "[NAME]", palette = "Say Hello" } },
--   }
--   function script.on_command_finished(ev: CommandFinishedEvent): Effects? ... end
--   function script.run_command(command: string, ev: CommandEvent): Effects? ... end
--   return script
--
-- Handlers run sandboxed with a short limit of CPU time and no direct access to files
-- or processes. They return an effect, a list of effects, or nil, and can wait
-- for an effect's result with afterglow.await. Commands run from the shell
-- (`aglow run <id> <command>`), from the command palette and the context
-- menu when they have a palette title, from a key as "script:<id>.<command>"
-- (Keybinds.bindings, a key table or a key sequence), from
-- `afterglow ctl action script:<id>.<command>` or a SCRIPT.COMMAND call of
-- the commands target, and, for a command with remote = true, from
-- `aglow run` on a remote host in an `afterglow ssh` session, or in a pane of
-- a mux session of another host.
-- A package declares its commands in package.json, not in metadata.
--
-- A helper that takes a pane targets the event's pane when the pane is nil.
-- In an event without a pane (on_load, on_unload, on_config_changed, on_mux_changed,
-- on_overview_changed, on_key_mode_ended, a command run with no pane, and on_timer,
-- on_file_changed and results of a handler that had none) such an effect fails: pass
-- ev.terminal.active_pane instead.

-- A row of afterglow.menu: an item to choose (id, with title, shortcut, enabled and checked), a submenu
-- (title and items, with enabled), or { separator = true }. title and shortcut show as plain text.
export type MenuItem = {
    id: string?,
    title: string?,
    shortcut: string?, -- the hint at the right of the row, such as "Ctrl+Shift+D"
    enabled: boolean?, -- true when absent
    checked: boolean?, -- a check mark: absent for an item that is not a check item
    separator: boolean?,
    items: { MenuItem }?,
}

-- The options of afterglow.read_bytes. records and max_output need inflate.
export type ReadBytesOptions = { offset: number?, length: number?, inflate: "zlib"?, records: "u32le"?,
    max_output: number?, timeout_ms: number? }
export type LaunchOptions = { cwd: string?, env: {[string]: string | false}?, size: number? }

export type Pane = {
    id: number,
    window: number,
    tab: number,
    tab_id: number, -- stable for the process lifetime; tab is the zero-based position
    title: string,
    cwd: string,
    command: string, -- running now (OSC 133), "" at the prompt
    cols: number, -- the text's cells, without the pane's docks
    rows: number,
    focused: boolean,
    context: string, -- where the shell runs when not here as you ("root", "deploy@prod-1"), else ""
    status: string, -- newest OSC 7501 status: "idle", "working", "blocked", "done" or "error"
    status_text: string, -- text of the newest OSC 7501 status, else ""
    shell: string, -- OSC 133 shell state: "none", "prompt", "continuation" or "running"
    input: boolean, -- whether the shell prompt currently has typed text
    last_exit: number?, -- exit code of the last OSC 133 command, if any
    session: string?, -- mux session name for a session pane
    session_host: string?, -- ssh destination of that session's daemon, "" for this computer
    session_pane: number?, -- daemon's stable pane ID for a session pane
}

export type MuxSession = {
    name: string,
    attached: boolean,
    panes: number,
    jobs: { string },
    agent: boolean,
    bound: number,
    blocked: number,
    working: number,
    done: number,
    error: number,
    attention_text: string,
}

-- The pane overview: cards are the pane IDs of every tab in tab order while it is open, else the current tab's.
export type Overview = { open: boolean, highlighted: number, cards: { number } }
-- cols and rows: the cells that fit in the window. A top or bottom window dock is cols wide.
-- session: the mux session that the window shows, else "". session_host: the ssh destination
-- of that session's daemon, "" for this computer. agent: that session is an agent session.
export type Window = { id: number, project: string, project_directory: string, focused: boolean, active_tab: number,
    active_pane: number, overview: Overview, session: string, session_host: string, agent: boolean, cols: number,
    rows: number }
export type Tab = {
    id: number, window: number, index: number, title: string, active: boolean, active_pane: number,
    sync_input: boolean, -- what the user types goes to all of its panes (toggle_sync_input)
    color: string, -- its Tab Color (choose_tab_color): red, green, yellow, blue, magenta, cyan, or "" for none
}
-- Detached metadata, captured before dispatch. Editing it cannot mutate the host.
-- Zero active IDs mean that no terminal window currently has keyboard focus.
export type State = {
    version: number, -- 1
    windows: { Window },
    tabs: { Tab },
    panes: { Pane },
    active_window: number,
    active_tab: number, -- stable ID, not an index
    active_pane: number,
}
export type PaneEvent = { pane: Pane, terminal: State }
export type ClosedPaneEvent = { pane: { id: number, tab_id: number, window: number }, terminal: State }
export type TitleEvent = { pane: Pane, title: string, terminal: State }
-- The commands that a pane's shell runs (shell integration), not script commands.
export type CommandStartedEvent = { pane: Pane, command: string, terminal: State }
export type CommandFinishedEvent = {
    pane: Pane,
    command: string,
    exit_code: number, -- -1 when the shell did not report one
    duration_ms: number,
    terminal: State,
}
export type StatusEvent = { pane: Pane, state: string, text: string, terminal: State }
-- Keys in Qt's portable text form ("Ctrl+Space"), which the desktop's language does not change. A chord
-- is keys with ", " between them ("Ctrl+Space, F"). A key table's chord starts with the keys that open it.
export type KeybindsInfo = {
    leader: string, -- Keybinds.leader, or "" when it is unset or does not work
    commands: {[string]: { string }}, -- each command of this script to its chords, single keys first
}
export type HostEvent = { pane: Pane?, terminal: State } -- the targeted pane, if any
-- on_load of a single-file script. It has no pane.
export type LoadEvent = {
    terminal: State,
    -- Scripts.config.<id>. For a package: package.json's config, then config.json, then Scripts.config.<id>,
    -- each option replacing the one of its name whole.
    config: {[string]: any},
    keybinds: KeybindsInfo,
}
export type ConfigChangedEvent = {
    terminal: State,
    config: {[string]: any}, -- as LoadEvent.config is now
    keybinds: KeybindsInfo,
}
-- reason: "end_key" (end_script_key_mode), "error" (a handler failed), "overview" (the overview that the
-- mode drove closed), "replaced" (a key mode of this script in another window) or "window_closed".
export type KeyModeEndedEvent = { window: number, reason: "end_key" | "error" | "overview" | "replaced" | "window_closed", terminal: State }
-- A command run. A run from the palette, a key, the menu or `afterglow ctl action` has
-- no arguments. It ends when the handler returns, also after it waited.
export type CommandEvent = {
    args: { string }, -- at most 256, each at most 4096 UTF-16 units
    -- The client's directory, else the pane's, else "". For source "remote", a directory on the
    -- remote host, as text: not a local path, and "" when the client gives none.
    cwd: string,
    pane: (Pane | { id: number })?, -- only the id when the pane closed before the run started
    -- All of the client's stdin, for a command with stdin = true run from the shell or from a
    -- remote host. nil for another source, and when aglow run reads none: with -n, or when
    -- stdin is a terminal.
    -- A run with more than Scripts.commandStdinLimit does not start, and aglow run refuses
    -- stdin that is not UTF-8 text (exit status 2).
    stdin: string?,
    source: "shell" | "palette" | "key" | "menu" | "control" | "remote",
    remote: { host: string }?, -- for source "remote": the host of the ssh session as afterglow ssh named it, or of the mux session as --ssh named it
    run: string, -- for afterglow.output, output_error and exit
    terminal: State,
}
-- iTerm2 SetUserVar, afterglow ctl set-user-var, or the variables of a launch
export type UserVarEvent = { pane: Pane, name: string, value: string, terminal: State }
export type ContextEvent = { pane: Pane, context: string, terminal: State } -- OSC 3008 / RemoteHost; "" back home
-- A split also says which pane it split from and the edge they share: 1 left, 2 top, 3 right, 4 bottom.
export type PaneCreatedEvent = PaneEvent & { split_from: number?, edge: number? }
-- A palette index (0-255, the theme's 0-15 included) or "#rrggbb". Absent: the theme's
-- default color, except that a run without bg takes the dock's fill.
export type DockColor = number | string
export type DockRun = { text: string?, fg: DockColor?, bg: DockColor?, bold: boolean?, italic: boolean?,
    underline: boolean?,
    item: string?, -- 1-64 characters, no control characters; names the run's cells in on_dock_click, on_dock_hover, on_dock_wheel and on_dock_drag
    spacer: boolean? } -- no text: takes the cells the other runs of its line leave, shared among the spacers
-- A field that is not listed here refuses the dock.
export type DockSpec = {
    id: string, -- 1 to 32 ASCII letters, digits, - or _
    edge: "top" | "bottom" | "left" | "right",
    size: number?, -- rows (top, bottom: 1-8) or columns (left, right: 1-80); default 1
    tab_bar: boolean?, -- top, window scope only: drawn in place of the tab bar; default false
    hide_in_overview: boolean?, -- window scope only: fades out while the pane overview shows, without resizing panes; default false
    -- "window" (default): at the window's edge, the panes get what is left. "pane": at the pane's
    -- edge, part of the pane (its shaders, overview card, transitions); its text gets what is left.
    scope: ("window" | "pane")?,
    fill: DockColor?, -- the background of the whole dock; default the theme's background
    lines: { { DockRun } }?, -- top, bottom: at most size lines; left, right: at most 256
}
-- Every dock event below has dock, scope and window. scope: the dock's scope. pane: a pane
-- dock's pane, or the window's focused pane for a window dock.
export type DockClickEvent = { pane: Pane?, dock: string, scope: "window" | "pane", item: string, button: "left" | "middle" | "right",
    window: number, terminal: State }
-- item: the item under the pointer; nil when the pointer left the dock's items.
export type DockHoverEvent = { pane: Pane?, dock: string, scope: "window" | "pane", item: string?, window: number, terminal: State }
-- steps: whole wheel notches, at least 1. item: the item under the pointer, if any.
export type DockWheelEvent = { pane: Pane?, dock: string, scope: "window" | "pane", item: string?, direction: "up" | "down" | "left" | "right",
    steps: number, window: number, terminal: State }
-- A left-button drag that began on item. phase: "start" once the pointer has moved the drag
-- distance, "move" when a pointer move changes over or the cell, "end" at the release, "cancel"
-- when the drag was cut off. Moves count toward the callback limit. over: the item under the
-- pointer, if any. col, row: the cell under the pointer, from 0 at the dock's top left; past the
-- dock's edges they are below 0, or its size or more.
export type DockDragEvent = { pane: Pane?, dock: string, scope: "window" | "pane", item: string, phase: "start" | "move" | "end" | "cancel",
    over: string?, col: number, row: number, window: number, terminal: State }
-- Where the dock shows: cols and rows are its cells, 0 when it does not show.
export type DockLayoutEvent = { pane: Pane?, dock: string, scope: "window" | "pane", shown: boolean, cols: number, rows: number, window: number,
    terminal: State }
export type TabSwitchEvent = { pane: Pane, from_tab: number, to_tab: number, direction: number, terminal: State }
-- key: "a", "A", "Enter", "Escape", "Left", "F5"...; text: what it types, "" for control keys.
export type KeyEvent = { pane: Pane?, key: string, text: string, ctrl: boolean, shift: boolean, alt: boolean,
    meta: boolean, ["repeat"]: boolean, terminal: State }

-- curve: "linear", "ease-in-out", "spring" or a Phosphor curve spec such as "0.2,0,0,1" or "spring:20,1"
export type ShaderTransition = { duration_ms: number, curve: string? }
export type ShaderParameter = {
    id: string, name: string, type: string, default: (number | boolean | string),
    min: number?, max: number?, slot: number, unit: string, supported: boolean,
}
export type ShaderInstance = {
    -- kind: "pack", or "graph" for a render graph of a script, with its ID in graph.
    instance: string, shader: string, kind: ("pack" | "graph")?, graph: number?, layer: string,
    parameters: { ShaderParameter }, values: {[string]: number | boolean | string},
}
export type OperationError = { code: string, message: string }
export type SceneState = {
    tab_id: number, sample_ms: number, history_rows: number, history_normalized: number,
    audio_available: boolean, bass: number, mids: number, treble: number, overall: number,
}
export type SemanticPosition = {row: string, col: number} -- stable row identity, zero-based column
export type SemanticRegion = {
    id: string, kind: "prompt" | "input" | "output", start: SemanticPosition, finish: SemanticPosition,
    open: boolean, start_trimmed: boolean, available: boolean, exit_code: number?,
}
-- A key that is not listed here refuses the overlay.
export type OverlayOptions = {
    -- At most 4 MiB of UTF-8. Without it, the program reads the terminal.
    stdin: string?,
    -- Where stdout of the result comes from: the program's stdout (the default), the
    -- file that $AFTERGLOW_RESULT names, or nowhere.
    capture: ("stdout" | "file" | "none")?,
    -- Absolute, "~" or "~/...". A directory that does not exist here starts it in $HOME.
    cwd: string?,
    -- At most 256 variables and 64 KiB of names and values.
    env: {[string]: string | false}?,
    -- Shows as the pane's title while the overlay runs, and in the top edge of a border (cut
    -- to its width), at most 512 UTF-16 units, with no control character, line break or
    -- bidirectional control.
    title: string?,
    -- A popup over the pane, which stays visible around it: a whole number of cells, 1-10000,
    -- or a percentage of the pane's grid, "1%"-"100%". The border counts. Unset: the whole grid.
    width: (number | string)?,
    height: (number | string)?,
    -- Where a popup sits in the pane. The default is "center". No effect without a size.
    position: ("center" | "top" | "bottom" | "left" | "right" | "top-left" | "top-right" | "bottom-left" | "bottom-right")?,
    -- A line around the program's grid, in the popup border color. The default is true for
    -- a popup and false for a full-pane overlay. true without a size: a popup that fills the pane.
    border: boolean?,
}
export type OperationData = {
    regions: {SemanticRegion}?,
    scene: SceneState?, presets: {{id: string, name: string, read_only: boolean}}?,
    shaders: { ShaderInstance }?,
    text: string?, truncated: boolean?, available: boolean?, name: string?,
    stdout: string?, stderr: string?, exit_code: number?, id: string?, title: string?,
    pane: Pane?, pane_id: number?, tab_id: number?, window_id: number?, panes: { number }?,
    -- The values that a shader_preset applied.
    values: {[string]: number | boolean | string}?,
    -- push_shader and graph: the instance ID of the pushed pack or graph. release_shader and
    -- graph_release: whether it was still there.
    instance: string?, released: boolean?,
    -- graph: the ID of the render graph, for graph_update, graph_release and on_graph_state.
    graph: number?,
    -- graph_update: the targets and storage buffers of the new spec that start as zeros, by name.
    reset: { targets: { string }, buffers: { string } }?,
    -- graph_caps: what render graphs can have on this device.
    backend: string?, compute: boolean?, storage_per_pass: number?, max_local_size: { number }?,
    max_group_invocations: number?, max_groups: number?, storage_budget: number?, storage_free: number?,
    -- Overview results.
    open: boolean?, highlighted: number?, cards: { number }?,
    -- Durable state results; revision must be supplied to the next state_write.
    value: {[string]: any}?, version: number?, revision: number?,
    -- Project listing and launch/restore results. session: the mux session that a project opened into.
    names: { string }?, cwd: string?, reused: boolean?, session: string?,
    pane_ids: {[string]: number}?, tab_ids: {[string]: number}?, warnings: { string }?,
    -- Local aglow-mux session listing (afterglow.mux_sessions).
    sessions: { MuxSession }?,
    -- mux_new: the daemon's ID of the first pane of the new session.
    session_pane: number?,
}
export type ResultEvent = {
    request_id: string,
    kind: string,
    ok: boolean,
    data: OperationData,
    error: OperationError?,
    pane: (Pane | { id: number })?,
    -- Fresh at delivery; data describes the earlier operation. Absent from the
    -- busy result that afterglow.await gives when too many handlers wait.
    terminal: State?,
}
export type SignalValue = { channel: number, value: number }

export type Effect = { kind: string, request_id: string? }
-- A command's fields, in metadata.commands, package.json and set_commands.
-- remote: aglow run on a remote host can run it, through afterglow ssh or a mux session of that host (Terminal.sshRemoteCommands).
export type CommandSpec = { summary: string, usage: string?, palette: string?, stdin: boolean?, remote: boolean? }
export type Effects = Effect | { Effect }

-- Handlers a script may define, all optional:
--   on_pane_closed(ev: ClosedPaneEvent)
--   on_pane_moved(ev: PaneEvent) -- same pane ID, new window/tab in the snapshot
--   on_focus(ev: PaneEvent)               on_bell(ev: PaneEvent)
--   on_title(ev: TitleEvent)              on_status(ev: StatusEvent)
--   on_command_started(ev: CommandStartedEvent)
--   on_command_finished(ev: CommandFinishedEvent)
--   on_user_var(ev: UserVarEvent)            on_context(ev: ContextEvent)
--   on_pane_created(ev: PaneCreatedEvent)    on_tab_switch(ev: TabSwitchEvent)
--   on_key(ev: KeyEvent) -- only while this script holds a key mode
--   on_dock_click(ev: DockClickEvent) -- a click on an item of this script's dock
--   on_dock_hover(ev: DockHoverEvent) -- the pointer moved onto an item of this script's dock, or off its items
--   on_dock_wheel(ev: DockWheelEvent) -- the mouse wheel over this script's dock
--   on_dock_drag(ev: DockDragEvent) -- a drag that began on an item of this script's dock
--   on_dock_layout(ev: DockLayoutEvent) -- this script's dock showed, went or changed its size
--   run_command(command: string, ev: CommandEvent)
-- Packages receive on_load(ev: PackageLoadEvent); migrate(value, oldVersion, newVersion)
-- returns a new state object. Migration/init failures retain the old instance.
--   on_load(ev: LoadEvent)             on_unload(ev: HostEvent) -- returns state_write and log only
--   on_config_changed(ev: ConfigChangedEvent)
--   on_mux_changed(ev: { sessions: { MuxSession }, terminal: State }) -- once after on_load, then at each change
--   on_overview_changed(ev: { window: number, open: boolean, highlighted: number, cards: { number }, terminal: State }) -- opens and closes
--   on_key_mode_ended(ev: KeyModeEndedEvent) -- this script's key mode ended, not by its own end_key_mode
--   on_timer(ev: HostEvent & { name: string })
--   on_file_changed(ev: HostEvent & { name: string, path: string, exists: boolean })
--   on_result(ev: ResultEvent) -- for effects with a request_id: afterglow.request, exec, read_file and read_bytes
--   on_graph_state(ev: GraphStateEvent) -- a render graph of this script stopped, started again, reset or ended
--   on_graph_frame(ev: GraphFrameEvent) -- frame_rate times each second while a render graph of this script lives

-- Render graphs (docs/SCRIPTING.md, "Render graphs"). The code of each stage is GLSL in a string.
export type GraphUniform = {
    type: "float" | "int" | "bool" | "color",
    default: number | boolean | string,
    -- float and int only.
    min: number?, max: number?,
    label: string?,
}
export type GraphTarget = {
    -- size: pixels. Without it, the pane's size times scale (default 1).
    size: { number }?, scale: number?,
    format: ("rgba8" | "rgba16f" | "r32f")?, filter: ("linear" | "nearest")?,
    wrap: ("clamp" | "repeat" | "mirror")?,
    -- feedback: the last frame's content stays readable through afterglow.graph_input.previous.
    feedback: boolean?, samples: number?,
}
export type GraphBuffer = {
    bytes: number,
    -- The members of a std430 block, such as "vec4 points[256];".
    layout: string,
    -- "frame" zeroes the buffer before each frame: it needs compute.
    clear: ("never" | "frame")?,
    -- The bytes from offset 0 that on_graph_frame gets in ev.readback, 0 to 256. Default 0.
    readback: number?,
}
export type GraphInput = { kind: "terminal" } | { kind: "target", name: string, previous: boolean? }
export type GraphPass = {
    name: string,
    kind: "fragment" | "mesh" | "compute",
    -- fragment and mesh: defines pTerminal(uv). compute: defines pCompute(id).
    code: string,
    -- mesh only: defines pMesh(), with vertex_count vertices and instances instances.
    vertex: string?, vertex_count: number?, instances: number?,
    -- compute only: the invocations, and the size of a work group.
    invocations: { number }?, local_size: { number }?,
    inputs: {[string]: GraphInput}?,
    -- fragment and mesh: the target that the pass writes, or "out" in the last pass, which must write it.
    output: string?, aux_output: string?, quad_vertex: string?,
    -- Storage buffers that the pass reads, and that a compute pass writes.
    reads: { string }?, writes: { string }?,
}
export type GraphSpec = {
    -- "window": after the configured window chain, over the whole window.
    chain: ("background" | "text" | "cursor" | "pane" | "window")?,
    -- With chain "background": one graph for the whole window, under each visible pane.
    window_background: boolean?,
    includes: {[string]: string}?,
    uniforms: {[string]: GraphUniform}?,
    targets: {[string]: GraphTarget}?,
    buffers: {[string]: GraphBuffer}?,
    passes: { GraphPass },
    -- on_graph_frame calls each second, 0 to 120. Default 0: none.
    frame_rate: number?,
}
-- afterglow.graph_frame: values for the uniforms, and bytes for the storage buffers, of the next frame.
export type GraphWrite = {
    buffer: string,
    -- Bytes from the start of the buffer, a multiple of 4. Default 0.
    offset: number?,
    -- The whole buffer is written.
    data: buffer,
}
export type GraphFrame = {
    uniforms: {[string]: number | boolean | string}?,
    writes: { GraphWrite }?,
}
export type GraphFrameEvent = {
    graph: number,
    -- The graph ran since the last call. False while its pane or window does not show, or it is suspended.
    ran: boolean,
    -- The frames that the graph ran, and the shader time of its newest frame in seconds.
    frame: number, time: number,
    -- Seconds since the last call, 0 at the first.
    delta: number,
    canvas: { width: number, height: number },
    -- The newest bytes of each buffer with readback, by name. They arrive 1 to 3 frames after the GPU
    -- wrote them. Empty for a graph of a remote run without Control.allowRemoteReadText.
    readback: {[string]: buffer},
}
export type GraphStateEvent = {
    graph: number,
    state: "running" | "suspended" | "reset" | "ended",
    -- released, run_ended, pane_closed, pane_moved, window_closed and gpu_time end a graph.
    -- memory and gpu_time suspend one. memory, or updated after gpu_time, starts it again. released_gpu resets it.
    reason: string,
    pane: Pane?,
    terminal: State,
}

export type PackageLoadEvent = {
    terminal: State,
    -- config: the configuration at load time, as ev.config. It does not follow a later change.
    -- directory: the package directory, with every link resolved. libraries: the directory of each library, by ID.
    package: { id: string, version: string, api_version: number, home: string,
        config: {[string]: any}, assets: {[string]: string}, directory: string, libraries: {[string]: string} },
    config: {[string]: any},
    keybinds: KeybindsInfo,
    storage: { version: number, revision: number, value: {[string]: any} },
}
-- Package modules expose tables through local require("declared-module") or require("@dependency").

-- A pane record or its id. nil: the event's pane (see the top of this file).
type PaneRef = Pane | { id: number } | number | nil

declare afterglow: {
    -- The version of the script API, and the permissions of this script: all of them when
    -- full_trust is true. Frozen.
    host: { api: number, full_trust: boolean, permissions: { string } },
    panes: (state: State, scope: ("all" | "pane" | "tab" | "window")?, anchor: PaneRef?) -> { Pane },
    -- Applies the effect and waits in this handler: its data, or nil and the error,
    -- then the result event. Not in migrate, on_unload or code that runs at load time.
    -- Only afterglow resumes a waiting handler: coroutine.resume refuses its coroutine.
    await: (effect: Effect) -> (any?, OperationError?, ResultEvent),
    -- Applies 0-16 effects in order and waits for all: their result events, in order.
    await_all: (effects: { Effect }) -> { ResultEvent },
    -- Waits 0-600000 ms. Each sleep is a result: see the result limits.
    sleep: (ms: number) -> (any?, OperationError?, ResultEvent),
    -- id: 1-64 UTF-16 units. Results are queued to the originating script instance.
    request: (id: string, effect: Effect) -> Effect,
    semantic_regions: (pane: PaneRef) -> Effect,
    -- read_region and read_text: result data {text: string, truncated: boolean, available: boolean};
    -- max_bytes 1 to 1048576 (1 MiB), default 65536. read_text's scope defaults to "last-output".
    read_region: (pane: PaneRef, region: string, max_bytes: number?) -> Effect,
    read_text: (pane: PaneRef, scope: ("screen" | "scrollback" | "last-output" | "first-output-on-screen" | "last-visited-output" | "selection")?, max_bytes: number?) -> Effect,
    -- The script's own JSON object, of a package or of a single file by its id; writes use
    -- the revision returned by state_read. The only effects of on_unload, with log.
    state_read: () -> Effect,
    state_write: (value: {[string]: any}, revision: number) -> Effect,
    open_directory: (cwd: string, layout: string?) -> Effect,
    save_project: (pane: PaneRef, name: string, overwrite: boolean?) -> Effect,
    open_project: (name: string, newInstance: boolean?) -> Effect,
    list_projects: () -> Effect,
    -- left, right, up and down need a target. new-tab goes to the window of its target, else to the pane's own. new-window takes none.
    move_pane: (pane: PaneRef, target: PaneRef?, placement: ("left" | "right" | "up" | "down" | "new-tab" | "new-window")?) -> Effect,
    detach_tab: (pane: PaneRef) -> Effect,
    timer: (name: string, delay_ms: number, repeat_ms: number?) -> Effect,
    cancel: (name: string) -> Effect,
    -- A command string is the program alone, with no arguments: it is not split and no shell runs it.
    -- cwd is an absolute path; without one the process runs in Afterglow's working directory.
    exec: (name: string, command: string | { string }, options: { env: {[string]: string | false}?, cwd: string?, timeout_ms: number?, max_bytes: number? }?) -> Effect,
    -- path is absolute.
    read_file: (name: string, path: string, options: { timeout_ms: number?, max_bytes: number? }?) -> Effect,
    -- path is absolute. Reads length bytes (1 to 1 MiB, default 65536) from offset. With inflate = "zlib" the
    -- bytes are one zlib stream; with records = "u32le" too, they are records: a 4-byte little-endian length,
    -- then that many bytes of zlib data. max_output (1 to 1 MiB, default 1 MiB) limits the inflated bytes.
    -- Result data: {bytes: buffer, size: number, next: number, records: number?}. size is the size of the
    -- file. next is the offset after the bytes or the whole records that were used.
    -- Errors: invalid_effect, busy, rate_limited, timeout, cancelled, io_error, output_limit, operation_failed.
    read_bytes: (name: string, path: string, options: ReadBytesOptions?) -> Effect,
    watch_file: (name: string, path: string) -> Effect,
    -- Commands added at runtime, beside the manifest's, by name. Replaces the commands of the last set_commands.
    -- A name that the manifest has is refused.
    set_commands: (commands: {[string]: CommandSpec}) -> Effect,
    -- To the stdout and stderr of `aglow run`, within Scripts.commandOutputLimit. A run
    -- with no client drops stdout and shows stderr in a notification.
    output: (run: string | CommandEvent, text: string) -> Effect,
    output_error: (run: string | CommandEvent, text: string) -> Effect,
    -- The run's exit status, 0-255. A run that sets none exits with 0.
    exit: (run: string | CommandEvent, code: number) -> Effect,
    -- An item without a title shows its id.
    select: (pane: PaneRef, title: string, items: { { id: string, title: string? } }) -> Effect,
    prompt: (pane: PaneRef, title: string, text: string?) -> Effect,
    -- A menu that looks and works as the context menu: at the last click on an item of a docked area of the
    -- pane's window, else at the pointer, or at the pane's text cursor with at = "cursor".
    -- The result is the { id, title } of the chosen item; a dismissed menu fails with cancelled.
    menu: (pane: PaneRef, items: { MenuItem }, options: { at: ("pointer" | "cursor")? }?) -> Effect,
    -- Runs command over the pane, in its place or as a popup over a part of it, and with its
    -- input, until the program exits.
    -- Result data: {exit_code: number, stdout: string, truncated: boolean}. exit_code is -1
    -- when the status is unknown. stdout holds at most 1 MiB of the program's bytes.
    -- Errors: invalid_effect, rate_limited, no_pane, busy, spawn_failed, cancelled (no data).
    -- The overlay takes the focus: of several at once, the last one opened has it.
    overlay: (pane: PaneRef, command: string | { string }, options: OverlayOptions?) -> Effect,
    status: (pane: PaneRef, text: string?, tab_title: string?) -> Effect,
    override: (pane: PaneRef, values: { cursorBlink: boolean?, backgroundOpacity: number?, unfocusedDim: number? }) -> Effect,
    -- Lines of styled text at an edge of the pane's window, or of the pane (spec.scope). Sending one id again replaces it.
    dock: (pane: PaneRef, spec: DockSpec) -> Effect,
    undock: (pane: PaneRef, id: string, scope: ("window" | "pane")?) -> Effect,
    send_text: (pane: PaneRef, text: string) -> Effect,
    -- pane defaults to the event's pane; an event without one needs it given
    notify: (title: string, body: string?, pane: PaneRef?) -> Effect,
    split: (pane: PaneRef, direction: ("right" | "down" | "left" | "up")?, command: (string | { string })?, options: LaunchOptions?) -> Effect,
    new_tab: (pane: PaneRef, cwd: string?, command: (string | { string })?, options: LaunchOptions?) -> Effect,
    new_window: (cwd: string?, command: (string | { string })?, options: LaunchOptions?) -> Effect,
    focus: (pane: PaneRef) -> Effect,
    close: (pane: PaneRef) -> Effect,
    set_title: (pane: PaneRef, title: string) -> Effect, -- "" returns to the program's title
    set_window_title: (pane: PaneRef, title: string) -> Effect, -- the pane's window; "" returns to the pane's title
    copy: (text: string) -> Effect,
    open_url: (url: string) -> Effect, -- http, https and mailto
    -- A keybind action: split_right, new_tab... Not a script command (script:<id>.<command>).
    -- Fails while a prompt or a script dialog is open in the window.
    action: (pane: PaneRef, name: string) -> Effect,
    -- The tab menu of the pane's tab: where the click on a dock item before it was, else at the pointer.
    -- busy while a prompt, a script dialog or the command palette is open in the window.
    tab_menu: (pane: PaneRef) -> Effect,
    -- Moves the pane's tab to index (Tab.index, from 0) in its window, without showing it.
    move_tab: (pane: PaneRef, index: number) -> Effect,
    -- Query active instances, metadata and effective values: await them, or get them in on_result.
    shaders: (pane: PaneRef) -> Effect,
    scene_state: (pane: PaneRef) -> Effect,
    shader_presets: (pane: PaneRef, instance: string) -> Effect,
    shader_preset: (pane: PaneRef, instance: string, preset: string, scope: ("pane" | "tab" | "window")?, transition: ShaderTransition?) -> Effect,
    save_shader_preset: (pane: PaneRef, instance: string, name: string) -> Effect,
    -- Replaces this script's overrides; {} resets. Window effects require window scope.
    shader_parameters: (pane: PaneRef, instance: string, values: {[string]: number | boolean | string}, scope: ("pane" | "tab" | "window")?, transition: ShaderTransition?) -> Effect,
    -- Runs the pack after the pane's configured chain (default "text"), on that pane only, with values over
    -- its configured ones. Await it for data.instance. The config file does not change.
    push_shader: (pane: PaneRef, pack: string, values: {[string]: number | boolean | string}?, chain: ("background" | "text" | "cursor" | "pane")?) -> Effect,
    -- Removes a pack that this script pushed. A pack that has gone already is no error (data.released is false).
    release_shader: (pane: PaneRef, instance: string) -> Effect,
    -- Compiles the render graph off the main thread, then runs it after the pane's chain (spec.chain,
    -- default "text"), on that pane only. A window graph (chain "window", or window_background) runs
    -- for the window of the pane instead. Await it for data.graph and data.instance. lifetime "run"
    -- ends it with the command run of the handler (the default there), "script" with the script.
    graph: (pane: PaneRef, spec: GraphSpec, options: { lifetime: ("run" | "script")? }?) -> Effect,
    -- Gives a live render graph of this script a new spec, with the same chain. The old spec runs until
    -- the new one has compiled. Then the new one takes its place in one frame. Targets and buffers with
    -- the same shape keep their contents: data.reset names the others. Uniforms with the same name and
    -- type keep their values. It starts a graph that was suspended for GPU time again.
    graph_update: (graph: number, spec: GraphSpec) -> Effect,
    -- Ends a render graph of this script. One that has ended is no error (data.released is false).
    graph_release: (graph: number) -> Effect,
    -- Sets uniforms and writes buffer bytes for the next frame that the graph runs. Writes wait while it
    -- does not run. It gives no result: do not await it.
    graph_frame: (graph: number, frame: GraphFrame) -> Effect,
    -- What render graphs can have on this device: compute, storage buffers, limits and free memory.
    graph_caps: (pane: PaneRef) -> Effect,
    graph_input: {
        terminal: () -> GraphInput,
        target: (name: string) -> GraphInput,
        previous: (name: string) -> GraphInput,
    },
    -- sets uSignal[channel] (0-7) on the pane's shaders: the value (default 1), and its age from now
    signal: (pane: PaneRef, channel: number, value: number?) -> Effect,
    -- One effect, 1-8 unique channels, at most 128 panes. Defaults to anchor's tab.
    signals: (pane: PaneRef, values: { SignalValue }, scope: ("pane" | "tab" | "window")?) -> Effect,
    log: (message: string) -> Effect,
    -- The window's keys go to on_key until end_key_mode, a handler error or unload. An end for another
    -- cause than end_key_mode calls on_key_mode_ended.
    key_mode: (pane: PaneRef, label: string?) -> Effect,
    end_key_mode: () -> Effect,
    -- Result data: the Overview.
    overview: (pane: PaneRef, operation: ("open" | "close" | "choose")?) -> Effect,
    -- A step of -32 to 32 cards, a target (over a step), or a direction alone, which moves as the
    -- overview's arrow keys do (the pack's overviewNavigation). A direction with a target is refused.
    overview_move: (pane: PaneRef, step_or_dir: (number | "left" | "right" | "up" | "down")?, target: PaneRef?) -> Effect,
    -- Plays over the pane in Shaders.paneEffects. duration_ms: a whole number from 50 to 10000
    -- (default 600). color is a palette index (default 4).
    pulse: (pane: PaneRef, effect: ("portal" | "flash" | "shake" | string | number), options: { duration_ms: number?, color: number? }?) -> Effect,
    -- The sessions of the mux daemon of this computer. mux_new, mux_detach and mux_kill are structural.
    -- mux_attach is structural only when it opens a window. A value of another type is refused.
    mux_sessions: () -> Effect,
    -- name: absent or "" lets the daemon name it. agent needs Scripts.allowAgentSessions. detach defaults to true.
    mux_new: (options: { name: string?, cwd: string?, command: (string | { string })?, agent: boolean?, detach: boolean? }?) -> Effect,
    mux_attach: (name: string) -> Effect,
    mux_detach: (name: string) -> Effect,
    -- new_name must be free. The windows of the session and afterglow ctl --session follow it.
    mux_rename: (name: string, new_name: string) -> Effect,
    mux_kill: (name: string) -> Effect,
}
