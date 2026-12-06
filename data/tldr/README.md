<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# tldr pages

These are tldr pages for `afterglow`, `aglow` and `aglow-mux`, and for their subcommands. A `.page.md` file named
`foo-bar.page.md` is looked up by `tldr foo bar`: tealdeer joins command words with a hyphen. The `afterglow-<command>`
pages mirror their `aglow-<command>` counterparts because `afterglow` execs the sibling `aglow` for those commands.

CMake installs this directory to `share/phosphor-works/afterglow/tldr` of the prefix, for example
`/usr/share/phosphor-works/afterglow/tldr`. tealdeer reads local pages from one directory, its custom pages directory.
When you have no local pages of your own, set that directory to the installed one in the tealdeer config file, whose
path `tldr --show-paths` prints. Then no link is necessary, and an upgrade of Afterglow updates the pages:

```toml
[directories]
custom_pages_dir = "/usr/share/phosphor-works/afterglow/tldr"
```

When you have local pages of your own, link the installed pages into your custom pages directory, which
`tldr --show-paths` prints:

```sh
for page in /usr/share/phosphor-works/afterglow/tldr/*.page.md; do
    ln -sf "$page" "$(tldr --show-paths | sed -n 's/^Custom pages dir: *//p')/$(basename "$page")"
done
```

With Nix, use the directory in your profile. Do not use a path in `/nix/store`: after an upgrade, garbage collection can remove the
old store path. tealdeer 1.9 expands `~` in its config file, but not `$USER`. For example, set
`custom_pages_dir` to `~/.nix-profile/share/phosphor-works/afterglow/tldr`, or to
`/etc/profiles/per-user/alice/share/phosphor-works/afterglow/tldr` for the user `alice`. That directory follows
each upgrade, and new pages show at once.

When you link the pages, link them from the same directory in your profile. A page that an upgrade adds needs a new
link.

The pages are local additions, not overrides of upstream pages. Keep the trailing SPDX comment: a comment before the
`# name` line stops tealdeer from parsing the examples.
