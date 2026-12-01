<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# tldr pages

These are tldr pages for `afterglow`, `aglow` and `aglow-mux`, and for their subcommands. A `.page.md` file named
`foo-bar.page.md` is looked up by `tldr foo bar`: tealdeer joins command words with a hyphen. The `afterglow-<command>`
pages mirror their `aglow-<command>` counterparts because `afterglow` execs the sibling `aglow` for those commands.

CMake installs this directory to `share/phosphor-works/afterglow/tldr`. To use the pages with tealdeer, link them
into its custom pages directory, which `tldr --show-paths` prints:

```sh
for page in /path/to/Afterglow/data/tldr/*.page.md; do
    ln -sf "$page" "$(tldr --show-paths | sed -n 's/^Custom pages dir: *//p')/$(basename "$page")"
done
```

The pages are local additions, not overrides of upstream pages. Keep the trailing SPDX comment: a comment before the
`# name` line stops tealdeer from parsing the examples.
