# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The check of nix/hm-module.nix (checks.<system>.hm-module): it evaluates the
# module with the few Home Manager options that it uses, and runs its
# activation on config files of its own. Home Manager is no input of the flake.
{ pkgs, module }:

let
  # lib.hm.dag of Home Manager, as far as the module uses it.
  lib = pkgs.lib.extend (
    final: prev: {
      hm.dag.entryAfter = after: data: {
        inherit after data;
        before = [ ];
      };
    }
  );
  evaluated = lib.evalModules {
    specialArgs = { inherit pkgs; };
    modules = [
      module
      (
        { lib, ... }:
        {
          options.home.packages = lib.mkOption {
            type = lib.types.listOf lib.types.package;
            default = [ ];
          };
          options.home.activation = lib.mkOption {
            type = lib.types.attrsOf lib.types.anything;
            default = { };
          };
          options.xdg.configHome = lib.mkOption { type = lib.types.str; };
          config = {
            # The check puts its own directory in place of this word.
            xdg.configHome = "@CONFIG@";
            programs.afterglow = {
              enable = true;
              package = pkgs.hello;
              packages = {
                agent-fleet = {
                  enable = true;
                  permissions = [
                    "terminal.read"
                    "mux"
                  ];
                };
                mine.enable = false;
              };
            };
          };
        }
      )
    ];
  };
  activation = pkgs.writeText "afterglow-activation" evaluated.config.home.activation.afterglowPackages.data;
in
pkgs.runCommand "afterglow-hm-module-test"
  {
    nativeBuildInputs = [ pkgs.jq ];
  }
  ''
    set -eu -o pipefail
    config=$PWD/config
    sed "s|@CONFIG@|$config|g" ${activation} > activate.sh
    # Home Manager's runner of the commands that a dry run only shows.
    run() { "$@"; }
    activate() { source ./activate.sh; }
    file=$config/phosphor-works/afterglow/config.json
    expect() {
      if ! jq -e "$1" "$file" > /dev/null; then
        echo "FAIL: $1"; cat "$file"; exit 1
      fi
    }

    # No config file: a new one, readable by the owner only.
    activate
    expect '.Scripts.packages == {"agent-fleet": {"enabled": true, "permissions": ["terminal.read", "mux"]}, "mine": {"enabled": false}}'
    [ "$(stat -c %a "$file")" = 600 ] || { echo "FAIL: mode $(stat -c %a "$file")"; exit 1; }

    # The other keys, the other entries and the other fields of an entry stay,
    # and so does the mode.
    echo '{"Font": {"size": 14}, "Scripts": {"enabled": true, "packages":
      {"agent-fleet": {"enabled": false, "permissions": ["process"], "note": "kept"}, "other": {"enabled": true}}}}' > "$file"
    chmod 640 "$file"
    activate
    expect '.Font.size == 14 and .Scripts.enabled == true'
    expect '.Scripts.packages["agent-fleet"] == {"enabled": true, "permissions": ["terminal.read", "mux"], "note": "kept"}'
    expect '.Scripts.packages.other == {"enabled": true} and .Scripts.packages.mine == {"enabled": false}'
    [ "$(stat -c %a "$file")" = 640 ] || { echo "FAIL: mode $(stat -c %a "$file")"; exit 1; }

    # A link stays a link, and the file that it points to changes.
    mkdir dotfiles
    mv "$file" dotfiles/config.json
    ln -s "$PWD/dotfiles/config.json" "$file"
    jq '.Scripts.packages.mine.enabled = true' dotfiles/config.json > tmp && mv tmp dotfiles/config.json
    activate
    [ -L "$file" ] || { echo "FAIL: the link was replaced"; exit 1; }
    expect '.Scripts.packages.mine == {"enabled": false}'

    # A file that is no JSON object stays as it is.
    rm "$file"
    echo 'not json' > "$file"
    activate
    [ "$(cat "$file")" = "not json" ] || { echo "FAIL: a bad file changed"; exit 1; }
    [ -z "$(ls "$config/phosphor-works/afterglow" | grep -v '^config.json$' || true)" ] \
      || { echo "FAIL: a temporary file stayed"; ls -a "$config/phosphor-works/afterglow"; exit 1; }

    touch $out
  ''
