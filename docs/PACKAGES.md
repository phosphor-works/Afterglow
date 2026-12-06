<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Luau packages and saved state

This page tells script authors how to write a Luau package: its manifest, commands, configuration, assets, saved state and shaders.
It also tells users how to install a package.

## Package directories

Afterglow supports single `.luau` files and local packages.
A package is a directory in a scripts directory, usually `scripts/` beside the active configuration file.
Afterglow reads packages from every scripts directory, with the priority of [single files](SCRIPTING.md#install-a-script).
The directory contains a `package.json` manifest.
The directory can be a symlink, for example to a Git checkout.
Afterglow checks the package paths against the directory that the symlink points to.

## Install a package

To install a package from a Git repository or an archive, use `afterglow pkg add` (see [install remote packages](#install-remote-packages)).

To install a local copy of a package:

1. Copy a complete package directory into `~/.config/phosphor-works/afterglow/scripts/`.
2. Keep the directory name, the manifest ID and the module file names unchanged.
3. Follow the instructions of the package for the settings that it needs.
4. After the reload, open the command palette again to see the new commands.

The example packages do not activate themselves.

## Manifest

```json
{
  "id": "my-extension",
  "name": "My extension",
  "description": "Formats the output of the last command",
  "version": "1.0.0",
  "api_version": 1,
  "state_version": 1,
  "entry": "main",
  "modules": {"main": "init.luau", "format": "format.luau"},
  "config": {"enabled": true},
  "dependencies": {"utils": {"path": "vendor/utils", "version": "1.0.0"}},
  "assets": {"theme": "assets/theme.json"},
  "commands": {"format": {"summary": "Format the pane's last output", "palette": "Format output"}},
  "permissions": {"terminal.read": "Reads the output that it formats"}
}
```

| Field | Rule |
| --- | --- |
| `id` | Required. 1 to 64 letters, digits, `_` and `-`. It must not start with `-`. The ID of an installed package must equal its directory name |
| `name` | Optional. The name that lists show, such as `afterglow pkg info`. Text of 1 to 64 characters on one line |
| `description` | Optional. One sentence that tells what the package does. Text of 1 to 512 characters on one line |
| `version` | Required. `X.Y.Z`: three numbers of 1 to 6 digits, with no leading zero, such as `1.0.12` |
| `api_version` | Required. `1` |
| `state_version` | Optional. A whole number from 1 to 10,000. The default is 1 (see [state migration](#state-migration)) |
| `entry` | Required. The name of the module that Afterglow loads first. It must be a key of `modules` |
| `modules` | Required. Maps each module name to its file. A module name has 1 to 64 letters, digits, `_` and `-` |
| `config` | Optional. An object of configuration values (see [configuration and assets](#configuration-and-assets)) |
| `kind` | Optional. `package` (the default) or `library`. A library loads only through `require("@id")` of a package that depends on it (see [library packages](#library-packages)) |
| `dependencies` | Optional. Maps each package ID to its `path` and its exact `version` (a vendored copy), or to its `source` and a `version` range (a library that `afterglow pkg add` installs) |
| `assets` | Optional. Maps each asset name to its file. An asset name has the rules of a module name |
| `commands` | Optional. See [commands](#commands) |
| `shaders`, `pulses` | Optional. See [shaders](#shaders) |
| `permissions` | Optional. Maps each permission that the package uses to the reason, text of 1 to 512 characters on one line (see [permissions](#permissions)) |

A manifest that breaks a rule stops the package from loading. `afterglow ctl scripts` shows the error.
Each module returns a table.
The entry module can set `metadata.id`. It must then equal the manifest ID.
`require("format")` loads the declared module once for each instance.
`require("@utils")` loads the entry module of the included dependency.
The dependency must have its own manifest, the ID `utils` and the exact declared version.
Afterglow reads only `id`, `version`, `api_version`, `kind`, `entry`, `modules` and `dependencies` from the manifest of a dependency.
Its other fields, such as `commands`, `config`, `assets` and `shaders`, have no effect.

A vendored dependency is a local copy in the package: Afterglow does not download it.
A dependency with a `source` is a library that `afterglow pkg add` installs (see [library packages](#library-packages)).
Dependencies share the caller's sandbox and state namespace.
Cycles and undeclared imports cause an error.
When two packages of one tree include the same dependency, each gets its own copy.
Its modules then load two times, and the two copies do not share module variables.
A module cannot wait while it loads. A `require` in a handler loads the module in a coroutine of its own, so `afterglow.await` in the module's code causes an error.

| Source limit | Value |
| --- | --- |
| Packages in one package tree, the package itself included | 16 |
| Modules in one package tree, the modules of dependencies included | 64 |
| Each source file | 256 KiB |
| Each JSON file: `package.json`, `config.json`, a pack's `metadata.json` | 64 KiB |
| Total source, manifest and configuration data | 1 MiB |

A package over a limit does not load. `afterglow ctl scripts` shows the error.
An error in a module names the module file and its line.
Each module must be complete Luau code by itself.
Afterglow parses each module alone before it loads the package.
As a result, a syntax error names the module that contains it, as for a single-file script.

## Permissions

A package declares the permissions that it uses, each with a reason.
`afterglow pkg info` shows them, and `afterglow pkg enable` shows them and asks before it turns the package on.
**Packages…** in the command palette asks the same question.
The answer approves every permission that the package declares, and Afterglow writes them in `Scripts.packages.<id>.permissions` beside `enabled`.

A bundled or installed package loads only when `permissions` lists every permission that it declares.
An update of the package that declares a new permission does not load until you approve it:

1. Run `afterglow pkg enable ID`, or choose the package in **Packages…**.
2. Read the permissions. The question names those that are new since you approved the package.
3. Approve them.

Result: Afterglow writes the new list, and the package loads.

Until you approve them, `afterglow pkg list` and `afterglow ctl scripts` show the package as `needs-approval`, and a notice at each start names it.
To stop the notice without an approval, turn the package off.
A package of a scripts directory is your own: it asks nothing, also with a `permissions` field.

Each script has a grant: the permissions that it has.

| Script | Grant |
| --- | --- |
| A bundled or installed package | The permissions that its manifest declares, once you approve them. A manifest with no `permissions` field gets none. |
| A package of a scripts directory, with a `permissions` field | The permissions that its manifest declares |
| A package of a scripts directory, with no `permissions` field | Full trust: every permission |
| A single-file script | Full trust: every permission |

The dependencies of a package run in its sandbox, so they have its grant.
`afterglow.host` gives a script its grant, and `afterglow ctl scripts` shows it in `full_trust` and `permissions`.
Afterglow holds each script to its grant (see [what each permission covers](#what-each-permission-covers)).

```lua
if not table.find(afterglow.host.permissions, "process") then
    return afterglow.log("Git status needs the process permission")
end
```

| Field of `afterglow.host` | Value |
| --- | --- |
| `api` | The version of the script API: `1`. A manifest declares the same number in `api_version`. |
| `full_trust` | `true` when the script has every permission, also those that a later version adds |
| `permissions` | The names of the permissions that the script has, in the order of the table below |

`afterglow.host` and its `permissions` list are frozen: a script cannot change them.

| Permission | What it lets the package do |
| --- | --- |
| `terminal.read` | Read the text of panes, and the commands that you run |
| `terminal.input` | Type into panes |
| `process` | Run programs |
| `files.read` | Read files |
| `open_url` | Open links, and write the clipboard |
| `mux` | Start, show and end mux sessions |
| `mux.agent` | Start agent sessions |
| `remote` | Have commands that programs on remote hosts can run |

A package with `process` or `terminal.input` can run any program as you, and the question says so.
A package with `terminal.read` and one of `process`, `terminal.input` or `open_url` can send what you type and see to another place. The question says that too.
An unknown permission stops the package from loading.

### What each permission covers

An effect that needs a permission that the script does not have fails with `permission_denied`.
The error names the effect, the permission and the script, for example `send_text needs the permission terminal.input, which my-extension does not have`.
The effect does not count toward the [effect budgets](SCRIPTING.md#execution-limits).

| Permission | Effects, actions and events that need it |
| --- | --- |
| `terminal.read` | `read_text`, `read_region` and `semantic_regions`. The actions `copy`, `copy_html`, `paste`, `select_all`, `show_last_output`, `show_first_output_on_screen` and `show_last_visited_output`. |
| `terminal.input` | `send_text`, and the action `paste` |
| `process` | `exec` and `overlay`. `split`, `new_tab` and `new_window` with a command or with `env` in their options. `mux_new` with a command. |
| `files.read` | `read_file`, `read_bytes` and `watch_file`, and so `on_file_changed`. A package reads the files of its own directory and of its libraries with `read_file` and `read_bytes` without it. |
| `open_url` | `open_url` and `copy`, and the actions `copy` and `copy_html` |
| `mux` | `mux_sessions`, `mux_new`, `mux_attach`, `mux_detach`, `mux_rename` and `mux_kill`. The actions `rename_session`, `detach_session` and `switch_session`. The event `on_mux_changed`. |
| `mux.agent` | `mux_new` with `agent`. `Scripts.allowAgentSessions` must also be on. |
| `remote` | A command with `"remote": true`, in the manifest or in `set_commands` |

Every other effect, action and event needs no permission.
These act on the script's own state, tasks, commands and log, or on what Afterglow shows: panes, tabs, windows, dialogs, menus, docks, shaders and projects.
A new pane without a command and without `env` runs your shell, as a new pane of the user does.
`overlay` needs `process` also with no command: the shell would run its standard input.

Without `terminal.read`, a script gets the command lines of shell integration blank:

- `command` of each pane record, in `ev.pane`, `ev.terminal` and the data of results.
- `ev.command` of `on_command_started` and `on_command_finished`.
- `ev.value` of `on_user_var`. The name of the variable stays.

The other fields stay, such as titles, directories and status texts.
Without `mux`, a script does not get `on_mux_changed`.
Without `files.read`, it does not get `on_file_changed`.
A package whose grant does not have `remote` and that declares a remote command does not load. `afterglow ctl scripts` shows the error.
`set_commands` with such a command fails in the same way.

## Commands

`commands` maps each command name to its fields.
The fields and their rules are the same as for `metadata.commands` of a single-file script (see [commands](SCRIPTING.md#commands)).
A package can have at most 64 commands, with those of `afterglow.set_commands`.
A package declares its commands only in `package.json`. `metadata.commands` in a package is an error.

```json
"commands": {
  "open": {"summary": "Open a project directory", "usage": "DIR [LAYOUT]", "palette": "Open project…"},
  "list": {"summary": "Print the saved projects"},
  "import": {"summary": "Add projects from a list on stdin", "stdin": true},
  "notice": {"summary": "Show a notification from a remote job", "usage": "MESSAGE", "remote": true}
}
```

A command with `"remote": true` can also run from a remote host, with `aglow run` in an `afterglow ssh` session.
It can also run with `aglow run` in a pane of a mux session of another host (see [MUX.md](MUX.md#script-commands-in-a-session-pane)).
Remote commands are off until you set `Terminal.sshRemoteCommands`. [Remote commands](CONTROL.md#remote-commands) gives the other requirements.
The handler gets `ev.source` `"remote"`, and `ev.cwd` is a directory on the remote host.
Any process of the remote user can run the command. Check its arguments and stdin before you use them (see [Run a command](SCRIPTING.md#run-a-command)).

The entry module must export `run_command(command, ev)`.
`aglow run <id> --help` lists the package's commands. `aglow run <id> <command>` runs one.

## Configuration and assets

An optional `config.json` beside `package.json` adds options, or replaces the options of the same name in `config`.
A user can set options for a package in the Afterglow configuration, under `Scripts.config.<id>`.
This also works for a package in a system directory, and for a single-file script.
These options replace the options of the same name of `package.json` and `config.json` (see [events and lifecycle](SCRIPTING.md#events-and-lifecycle)).
A change to them sends `on_config_changed(ev)` with the new `ev.config`, and does not load the package again.
`on_load(ev)` receives `ev.terminal`, `ev.package`, `ev.config`, `ev.keybinds` and `ev.storage`.

| Object | Contents |
| --- | --- |
| `ev.terminal` | The [terminal snapshot](SCRIPTING.md#terminal-state) |
| `ev.package` | ID, version, API version, user home directory (`home`), asset paths, the package directory with every link resolved (`directory`), the directory of each library by ID (`libraries`), and `config`. `config` is the configuration at load time, the same as `ev.config` of `on_load`. It does not change: read `ev.config` of `on_config_changed` for a later change. |
| `ev.config` | The configuration: `config` of `package.json`, with the options of `config.json`, then those of `Scripts.config.<id>`, each over the one before |
| `ev.keybinds` | `leader`: `Keybinds.leader`. `commands`: each command of this package to the key chords that run it. The keys are in Qt's portable text form (see [events and lifecycle](SCRIPTING.md#events-and-lifecycle)). |
| `ev.storage` | Stored value, schema version and revision |

Assets can be themes, shader presets or images.
Limits are 32 local files, 4 MiB for each file and 16 MiB in total.
Asset declarations supply paths. They do not activate a theme or shader.
A path in a manifest is relative to the directory of that manifest.
It cannot be absolute, and `..` cannot lead out of that directory.
A dependency's paths thus stay inside the dependency's own directory.
A symlink on a path must point inside the directory of the package that Afterglow loads, the top of the package tree.
These rules apply to modules, dependencies, assets, `config.json`, the shader directory, its `shared` directory, the pack directories and their `metadata.json` files.
Afterglow does not check the stages and includes that a shader pack reads.

Afterglow monitors source files, dependency manifests and configuration together.
A change replaces the complete instance. This includes a change to `shaders`, `pulses` or `commands`.
Compilation, initialization or migration errors keep the previous working instance.
When a file changes while Afterglow reads the package, Afterglow does not use what it read, and reads the package again.
So a checkout that changes many files does not load, or migrate state with, a mix of old and new files.
When the package directory is a symlink and you point it to another directory, Afterglow monitors the new directory.

## Saved state

```lua
local script = {}
function script.on_load(ev)
    local state = ev.storage.value
    state.launches = (state.launches or 0) + 1
    local _, err = afterglow.await(afterglow.state_write(state, ev.storage.revision))
    if err then return afterglow.log("State was not saved: " .. err.message) end
    return nil
end
return script
```

Wait for the results of `state_read()` and `state_write(value, revision)` with `afterglow.await`.
The result contains `value`, `version` and `revision`.
Storage uses the script ID below `state/scripts/`, beside the active configuration.
Writes use a lock, revision comparison and atomic file replacement.
A revision conflict returns `state_error`.
Read the current state before you merge changes and try again.

| State limit | Value |
| --- | --- |
| Encoded size of the value | 255 KiB |
| Nesting depth, the top-level object included | 16 |
| Values, tables and the top-level object included | 8,192 |
| Each string | 65,536 characters |
| Each object key | 256 characters |
| Each number | Finite, magnitude at most 9,007,199,254,740,991 (2^53 − 1) |

A `state_write` over a limit fails with `invalid_effect` and writes nothing.
The top-level value must be a JSON-compatible object table.
A list can contain other lists.
Unsupported values, symlinks and corrupt files cause an error.
Afterglow keeps corrupt data for manual recovery.
Single-file scripts use schema version 1 and the same state effects.

## State migration

Increase `state_version` when the stored structure changes.
Export `migrate(value, oldVersion, newVersion)` to return the new object.
Afterglow calls `migrate` once, from the stored version to the current `state_version`.
Handle every older version in that one call.
Migration and `on_load` each use the 100 ms command limit, in CPU time (see [execution limits](SCRIPTING.md#execution-limits)).

Afterglow validates migration output before activation.
It writes the new state only after the replacement compiles and initializes.
Exceptions, timeouts and revision conflicts keep the original file and active instance.
A transition to an older state schema is not permitted.

Return effects from `on_load`.
Afterglow applies these effects after successful activation.
`on_load` can wait for results. See [waiting for results](SCRIPTING.md#wait-for-results).

## Shaders

A package can ship shader packs with the script that uses them.

```json
{
  "id": "my-extension",
  "shaders": {"path": "shaders", "suggests": {"overview": "wall"}},
  "pulses": {"ripple": 4}
}
```

`shaders.path` names a directory inside the package. The default is `shaders`.
Each directory in it is a shader pack. It can contain 1 to 16 packs.
A pack directory name has 1 to 64 letters, digits, `_` or `-`.
The directory `shared` holds files that packs include. It is not a pack.
The name `none` is reserved.
A pack's `metadata.json` must declare the ID `<package>.<pack>`, such as `my-extension.wall`.
A symlinked pack must point inside the package, and passes the same checks.
Configuration refers to the pack by that ID only.
So a package that loads cannot collide with another package or replace a bundled pack.

The packs are available while the package is loaded.
They reload when they change, and disappear when you remove or disable the package.
Afterglow checks the pack rules again when a pack changes or a new pack directory appears.
If a rule breaks, the package keeps its last working instance, and `afterglow ctl scripts` shows the error.
A pack that does not declare the ID `<package>.<pack>` is then not available.
A pack in a directory with a name that breaks the rules is also not available.
A pack that declares the ID of a pack of another package can hide that pack until you correct the ID.
A package pack never replaces a bundled pack, a system pack or one of your own packs, whatever ID it declares.
A configuration that names a missing pack shows a notice, logs a warning and skips the pack, as for any pack.

A package never changes the configuration file by itself.
`shaders.suggests` maps `Shaders` keys to the package's packs.
The keys are `background`, `text`, `cursor`, `pane`, `window`, `overview`, `tabTransition`, `paneEffects` and `overlayTransition`.
The **Use Package Shaders…** command (`use_package_shaders`) lists the suggestions of loaded packages.
It writes the one you select to the configuration file. A chain key gains the pack at its end.

`pulses` names effect numbers from 4 to 255 that the package's packs draw.
`afterglow.pulse(pane, "ripple")` then plays effect 4.
A package names at most 32 pulses.
A pulse name has 1 to 64 letters, digits, `_` and `-`. It cannot be only digits.
The names `portal`, `flash` and `shake` are reserved.
The [scripted overview](../examples/packages/scripted-overview/README.md) ships a key script and its own overview shader.

## Reload and removal

```sh
afterglow ctl scripts
```

This command lists active, disabled, failed, last-good and superseded instances.
It includes paths, errors and execution counters.
Correct the file to try loading it again.
A package that failed on its stored state loads again when you correct or remove `state/scripts/<id>.json`.
A disabled package loads again when its source, its `package.json` or its `config.json` changes. A change to `Scripts.config` does not load it again.

Module memory survives a reload when the source does not change.
Replacement, removal and process exit remove that memory.
Only explicit disk state survives these operations.
Package removal cancels tasks and removes UI contributions.
The stored data remains available for a later installation.

## Install remote packages

`afterglow pkg add SOURCE` installs a package from a Git repository or an archive, with the libraries that it requires.

| Source | Example | Fetched from |
| --- | --- | --- |
| GitHub | `gh:alice/fmt` | `https://github.com/alice/fmt.git` |
| Git over HTTPS or a local Git repository | `git+https://example.org/fmt.git`, `git+file:///home/alice/src/fmt` | The URL after `git+` |
| An archive | `https://example.org/fmt-0.3.0.tar.gz`, `file:///home/alice/fmt.zip` | The URL |

A Git source has its versions in tags `vX.Y.Z`. `add` installs the highest version in the range of `--version`, by default the highest version.
An archive holds one version: the version of its manifest. An archive is a `.tar`, `.tar.gz`, `.tgz`, `.tar.xz`, `.tar.zst`, `.tar.bz2` or `.zip` file.
When all its files are in one top directory, as in the archives of a Git host, that directory is the package.
Plain HTTP is refused.
Afterglow runs the `git` program to fetch a Git source, with only the `https` and `file` transports, and never checks out a work tree.

Before it installs, `add` shows what changes.
When a package declares a permission that you have not approved, `add` shows its permissions and asks.
`--yes` does not ask. Without a terminal, such a package needs `--yes`.
`add` then turns the package on, with the permissions that you approved.
An approval counts only for the same package from the same source. A new package, or a package from another source with an ID that you approved before, asks again.
A package with the ID of an installed package from another source needs `--replace`.

### What a remote package can hold

The code of a package is Luau (`.luau`) and GLSL (`.glsl`, `.frag`, `.vert`) only.
`add` refuses a package that holds any of these files:

- A file that is executable.
- A native binary (ELF, Mach-O or PE) or a WASM module, by the first bytes of the file.
- A script that starts with `#!`.
- Code of another kind, such as `.so`, `.dll`, `.wasm`, `.lua`, `.py`, `.sh` or `.js`.

A data file of any other type installs: images, textures, fonts, color schemes, sounds and JSON.
A package reads its own files with `afterglow.read_file` and `afterglow.read_bytes` without the `files.read` permission, but only in its own directory and in the directories of its libraries. The path must be absolute: `ev.package.directory`, `ev.package.libraries` and the asset paths give them.
A file outside them needs `files.read`.
Afterglow leaves out the files and directories whose name starts with a dot, such as `.github`, and symbolic links.

| Limit | Value | At the limit |
| --- | --- | --- |
| Files of one package | 1,024 | The package does not install. |
| One file | 4 MiB | The package does not install. |
| All the files of one package | 32 MiB | The package does not install. |
| One archive, compressed | 32 MiB | The download stops, and the package does not install. |
| Entries of one archive or Git tree, also those that it leaves out | 8,192 | The package does not install. |
| All the packages that `add` installed, the libraries included | 64 | The change stops. |
| One version range | 128 characters and 4 comparators | The manifest is refused. |
| One run of `git`, or one download | 300 seconds | The install stops. |

### The lock file and the store

`add` writes `packages.lock.json` in the configuration directory of Afterglow, `~/.config/phosphor-works/afterglow`. Only the installer writes it.
The lock file, the store and the links belong to the user, not to one config file: `--config` changes only where the commands write the `enabled` and `permissions` entries.
For each installed package and library, it records the version, the source, the commit of the tag or the SHA-256 of the archive, and the tree hash of its files.
It also records the packages before the last change, for `afterglow pkg rollback`.

The files of each version are in a read-only directory of the store, `~/.local/share/phosphor-works/afterglow/package-store/<id>/<hash>`.
A package that is not a library has a link to its version in `~/.local/share/phosphor-works/afterglow/packages`.
At each load, Afterglow checks the files of an installed package and of each of its libraries against the tree hash of the lock file.
A package whose files changed does not load, and `afterglow ctl scripts` shows the error.
`afterglow pkg verify` names the changed packages, and `afterglow pkg sync` puts the pinned files back.

To set up the same packages on another computer:

1. Copy `packages.lock.json` into `~/.config/phosphor-works/afterglow/` there.
2. Copy the `Scripts.packages` entries of `config.json`, or set them with Home Manager.
3. Run `afterglow pkg sync`.

The packages then load with the permissions that you approved. `sync` turns no package on.

| Command | What it does |
| --- | --- |
| `afterglow pkg add SOURCE [--version RANGE] [--replace] [--yes]` | Installs the package at `SOURCE`, or the package of a [package index](#package-indexes) with the ID `SOURCE` (`NAME/ID` for the index `NAME`), and its libraries, and turns it on. An installed package with the same ID and source changes to the new range. One from another source needs `--replace`, and its approved permissions do not count. |
| `afterglow pkg update [ID]` | Changes `ID`, or each package that `add` installed, and its libraries, to the highest versions in their ranges. A new permission asks again. |
| `afterglow pkg remove ID` | Removes a package that `add` installed, and each library that no other package requires. When no other copy has the ID, it turns the entry off and clears its approved permissions. |
| `afterglow pkg rollback` | Goes back to the packages before the last `add`, `update`, `remove` or `rollback`. It needs no network: the store keeps the previous versions. |
| `afterglow pkg sync` | Installs what `packages.lock.json` names, at the commits and archive hashes that it pins. A version that the store holds needs no network. A tag that points to another commit now, or an archive with another hash, is refused. |
| `afterglow pkg verify` | Checks the files of each installed package against its tree hash, and each link. |
| `afterglow pkg search [WORDS]` | Lists the packages of the [package indexes](#package-indexes) whose ID, name or description holds each word, with the index of each. |

### Package indexes

A package index is a reviewed list of packages. For each package, it names the source and the versions that a review pinned by commit or archive hash, and by tree hash.
The index holds no package files.
`Scripts.packageIndexes` in `config.json` lists the indexes, in order. Each one has a short name and the `https` or `file` URL of its `index.json`.
Each index needs its own name and its own URL. An entry that repeats a name or a URL is left out, and the settings report it.
The default list holds the official index, [afterglow-packages](https://github.com/phosphor-works/afterglow-packages):

```json
{"Scripts": {"packageIndexes": [
  {"name": "official", "url": "https://raw.githubusercontent.com/phosphor-works/afterglow-packages/main/index.json"},
  {"name": "mine", "url": "https://example.org/packages/index.json"}]}}
```

| Command | What it does |
| --- | --- |
| `afterglow pkg index list` | Shows the indexes, in order |
| `afterglow pkg index add NAME URL [--first]` | Adds an index at the end of the list, or first with `--first`. A name is 1 to 32 lowercase letters, digits and `-`, and does not start with `-`. |
| `afterglow pkg index remove NAME` | Removes an index |

With indexes:

- `afterglow pkg add ID` installs the package with that ID. When more than one index lists the ID, it refuses and names the indexes. `afterglow pkg add NAME/ID` installs it from the index `NAME`.
- To take an installed package from another index, add it with `afterglow pkg add NAME/ID --replace`.
- `afterglow pkg search WORDS` lists the packages of every index whose ID, name or description holds each word, with the index, the highest version and a state. When an index cannot be read, the search reports it and lists the packages of the other indexes.
- A dependency in the short form `"fmt": "^0.3"` of a package that an index gave resolves through that index only. For any other package, it resolves when exactly one index lists the ID. When several indexes list it, it keeps the index that `packages.lock.json` records, and is refused when the lock records none.
- One command takes a source from one index only. When two packages need one source from two indexes, the command refuses and names both.

The STATE column of `afterglow pkg search`:

| State | Meaning |
| --- | --- |
| `-` | No installed package has the ID. |
| `installed VERSION` | The package is installed from this index, at `VERSION`. |
| `other-index` | The package is installed from the same source, but from another index or by its source. |
| `other-source` | An installed package with the ID comes from another source. |

A package that `add ID` or a short-form dependency installs from an index installs only at the versions that the index lists.
Its files must match the pins of the index, and its kind and permissions must match the index.
A package that you add by its source is not held to the index.
An update of a package from an index keeps to that index, because `packages.lock.json` records the name of the index that gave its source.
When the index of a package is removed from the list, `afterglow pkg update ID` refuses a new version of that package, and `afterglow pkg update` leaves it as it is and updates the others. Add the index again, or remove the package.
`packages.lock.json` records the index by its name. A rename of an index acts as a remove. An index that you add later with the old name, also with another URL, checks the packages that the old index gave.
When an index cannot be reached (no connection, a time-out, or no file), the commands use the copy of its last read, in `~/.cache/phosphor-works/afterglow/`, and say so.
Each index URL has a copy of its own, and its own pin checks. An index that is not valid stops the command, except `afterglow pkg search`, which reports it and lists the other indexes.
A file URL names an index on this computer, whose packages can come from local Git repositories and archives. An `https` index cannot name a local source.

`index.json` has these fields:

```json
{"indexVersion": 1, "packages": {"fmt": {"source": "gh:alice/fmt", "kind": "library", "name": "Fmt",
  "description": "Formats text.", "versions": {"0.3.1": {"commit": "<40 hex>", "tree": "sha256-<64 hex>", "permissions": []}}}}}
```

| Field | Rule |
| --- | --- |
| `indexVersion` | `1`. Another value refuses the index. |
| `packages` | An object with one entry for each package ID |
| `source` | A source, as `add` takes it. A local `file:` or `git+file:` source is allowed only in a `file` index. Two entries with one source refuse the index. |
| `kind` | `package` (the default) or `library` |
| `name` | Text of 1 to 64 characters, with no control or bidirectional characters |
| `description` | Text of 1 to 512 characters, with no control or bidirectional characters |
| `versions` | For each version `X.Y.Z`: `commit` (40 or 64 hex digits) for a Git source, or `archiveSha256` (64 hex digits) for an archive, `tree` (`sha256-` and 64 hex digits), and `permissions`, the names that the manifest declares |

| Limit | Value | At the limit |
| --- | --- | --- |
| Packages of one index | 10,000 | The index is refused. |
| Versions of one entry | 1 to 256 | The index is refused. |
| The size of `index.json` | 32 MiB | The download stops, and the command fails. |

`add ID` fails when the manifest of the source has another ID, or when its kind or permissions differ from the index.

### Library packages

A library is a package with `"kind": "library"`. It does not load on its own: a package loads it with `require("@id")`.
A package names a library in `dependencies`, with its source and a range of versions:

```json
"dependencies": {"fmt": {"source": "gh:alice/fmt", "version": "^0.3"}}
```

| Range | Versions |
| --- | --- |
| `*` | Any version |
| `1.2.3` | Only 1.2.3 |
| `1.2`, `1` | 1.2.x, 1.x.x |
| `^1.2.3`, `^0.3`, `^0.0.3` | From 1.2.3 to before 2.0.0, from 0.3.0 to before 0.4.0, only 0.0.3 |
| `~1.2.3` | From 1.2.3 to before 1.3.0 |
| `>=1.2.3 <2.0.0` | The comparators `>=`, `>`, `<=`, `<` and `=`, separated by spaces, all of which must hold |

Each ID has one version and one source for all the packages of Afterglow.
`add` chooses the highest version that is in every range that asks for the ID, and keeps an installed version that still fits.
Two sources for one ID, or no version in every range, stop the install.
The short form `"fmt": "^0.3"`, with no source, needs a [package index](#package-indexes). At load, it uses the library that an index gave, as the lock file records it.

A library runs in the sandbox of the package that requires it, with the permissions of that package.
So a library declares no permissions, and the manifest of a library that declares a permission does not install.
A vendored dependency cannot name a library: name it in the manifest of the package.
A package in a scripts directory can require an installed library, but `afterglow pkg remove` removes each library that no installed package requires.
At load, a package tree holds at most 16 packages, the libraries included, although `add` accepts up to 64 packages in all.

## Bundled packages

Afterglow installs the bundled packages from `data/packages/` into `<datadir>/phosphor-works/afterglow/packages/`.
That directory is part of the package library.
A package of the library does not load until you turn it on in `Scripts.packages` of `config.json`:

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

The entry names the package by its ID, not by a path, so an upgrade of Afterglow does not break it.
`permissions` lists the permissions that you approved (see [permissions](#permissions)).
A change applies at once: the package loads, or stops.

| Directory | Holds |
| --- | --- |
| `phosphor-works/afterglow/packages` in each system data directory, such as `/usr/share` | The bundled packages |
| `~/.local/share/phosphor-works/afterglow/packages` | Packages that you install, and the links of `afterglow pkg add`. A package here wins over a bundled package with the same ID. |
| A scripts directory, such as `~/.config/phosphor-works/afterglow/scripts` | Scripts and packages that load unless their entry has `"enabled": false` |

`afterglow pkg enable agent-fleet` writes the same entry (see [turn packages on and off](#turn-packages-on-and-off)).

A copy of a bundled package in a scripts directory overrides the bundled package.
`afterglow ctl scripts` shows each package of the library that is off as `available`, one that waits for the approval of a permission as `needs-approval`, a bundled package that a copy overrides as `overridden`, and a script that its entry turns off as `off`.
It reports each entry of `Scripts.packages` that turns on an ID that no script or package has. The status of such an entry is `unused-package`.

### Turn packages on and off

`afterglow pkg` reads and writes `Scripts.packages`. A running Afterglow follows the change at once.

| Command | What it does |
| --- | --- |
| `afterglow pkg list` | Lists the packages of the scripts directories and of the package library, with the state (`on`, `off`, `needs-approval` or `invalid`), the version and the origin of each: `bundled`, `installed` or `scripts`. It names the copies that a package overrides. An entry that turns on an ID that no package or script has shows as `missing`. `afterglow ctl scripts` shows the same entry as `unused-package` while scripts are on. A misspelled ID causes this, or an upgrade that removes a package that is on. `afterglow pkg disable ID` turns the entry off. An entry whose key is not a valid ID needs an edit of the config file. The list knows a single-file script by its file name only. So an entry for a `metadata.id` that differs from the file name shows as `missing`, and an entry for the file name never does. |
| `afterglow pkg info ID` | Shows the name, the description, the state, the directory, the permissions, the commands, the options and the shader packs of a package |
| `afterglow pkg enable ID` | Turns a package on, or approves the new permissions of a package that is on and waits for them. When the package declares permissions, it shows them and asks first, and writes those that you approve. `--yes` approves them without a question. Without a terminal, the command needs `--yes`. |
| `afterglow pkg disable ID` | Turns a package off. An ID that no package has turns off the single-file script with that ID. |
| `afterglow pkg path ID` | Prints the directory of the copy that loads |
| `afterglow pkg fork ID` | Copies a bundled or installed package into the scripts directory beside `config.json`, and prints the directory of the copy. Change the copy there. It overrides the package, and it is on or off as the package was. When the manifest has no `permissions` field, the copy gets an empty one, so it keeps the grant of the package and does not get full trust. |
| `afterglow pkg unfork ID` | Removes the copy that `fork` made, after a question, and the bundled or installed package is used again. `--yes` does not ask. It refuses a package that has no bundled or installed copy. |

**Packages…** (`manage_packages`) in the command palette and in the Config submenu of the pane menu does the same as
these commands in the window. It lists the packages with their state, their description and their permissions. Choose a package to turn
it off, or to turn it on. Before it turns on a package that declares permissions, it shows them and asks.

Afterglow tells once about each bundled package that an install or an upgrade brings, while the package is off.
The notice names the package and the Packages… command. `state/bundled-packages.json` beside `config.json` records the bundled
packages that Afterglow told about.

With Home Manager, `programs.afterglow.packages.<id>.enable` and `permissions` set the same entries (see
[Home Manager](BUILD.md#home-manager)).

Each command takes `--config FILE`, the config file to read and write. The scripts directory is beside that file.
`afterglow pkg list` reads the manifests only. `afterglow ctl scripts` shows what a running Afterglow loaded, and the errors of a load.

### The bundled packages

| Package | Function |
| --- | --- |
| [Agent Fleet](AGENT-FLEET.md) | Shows the agents that run in panes and mux sessions: a sidebar, a top bar, a footer and a header on each pane. It has key modes to triage the agents, starts agents in Git worktrees, and has a rim shader and an overview shader. [Turn on Agent Fleet](AGENT-FLEET.md#turn-on-agent-fleet) tells the steps. |

## Example packages

| Package | Function |
| --- | --- |
| [Project navigator](../examples/packages/project-navigator/README.md) | Finds directories and opens project layouts |
| [Project autosave](../examples/packages/project-autosave/README.md) | Saves selected layouts periodically and supplies a restore selector |
| [Tab line](../examples/packages/tab-line/README.md) | Draws the tab bar as a tab line with Git, directory, command and exit information |
| [Scene controls](../examples/packages/scene-controls/README.md) | Selects, changes and saves shader parameters |
| [Contextual scene](../examples/packages/contextual-scene/README.md) | Changes scene intensity from audio and history data |
| [Scripted overview](../examples/packages/scripted-overview/README.md) | Drives the pane overview from its own keys, with its own overview shader |
| [fzf picker](../examples/packages/fzf-picker/README.md) | Picks a saved project or a file with fzf in a popup overlay, or with the select dialog without fzf |

Copy a complete package directory into `~/.config/phosphor-works/afterglow/scripts/` to install it.
A package in a system data directory, such as `/usr/share/phosphor-works/afterglow/scripts`, also loads.
Use the package instructions for configuration and commands.
