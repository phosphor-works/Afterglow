# afterglow pkg

> List, install and update the Luau packages of Afterglow, and turn them on and off.
> The commands write `Scripts.packages` in `config.json`, and a running Afterglow follows at once.

- List the packages with their state, version and origin:

`afterglow pkg list`

- Show the description, the permissions and the directory of a package:

`afterglow pkg info {{agent-fleet}}`

- Turn a bundled package on, after its permissions:

`afterglow pkg enable {{agent-fleet}}`

- Turn a package off:

`afterglow pkg disable {{agent-fleet}}`

- Copy a bundled package into the scripts directory to change it:

`afterglow pkg fork {{agent-fleet}}`

- Remove that copy and use the bundled package again:

`afterglow pkg unfork {{agent-fleet}}`

- Install a package and its libraries from a Git repository:

`afterglow pkg add gh:{{owner}}/{{repository}}`

- Update the installed packages, or go back to the packages before the last change:

`afterglow pkg {{update|rollback}}`

- Find packages in the package indexes:

`afterglow pkg search {{words}}`

- Install a package of a package index by its ID, or from the index with that name:

`afterglow pkg add {{package_id|index_name/package_id}}`

- Add a package index by its name and the URL of its `index.json`:

`afterglow pkg index add {{name}} {{https://example.org/index.json}}`

- Install what `packages.lock.json` pins, for example on a new computer:

`afterglow pkg sync`

<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
