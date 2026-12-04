# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
#
# nix/hm-module.nix: the Home Manager module (programs.afterglow).
#
# It installs Afterglow, and turns the packages of programs.afterglow.packages
# on and off in Scripts.packages of config.json. Afterglow writes config.json
# itself (afterglow pkg, Choose Theme…, Packages…), so the module does not own
# the file: at each activation it merges only Scripts.packages.<id>.enabled
# and .permissions into it with jq, and keeps every other key, the other fields of each entry
# and the mode of the file. A config.json that is a link into the Nix store is
# read-only: the activation then changes nothing and says so.
#
# Usage:
#   inputs.afterglow.url = "github:phosphor-works/Afterglow";
#   { inputs, ... }: {
#     imports = [ inputs.afterglow.homeManagerModules.default ];
#     programs.afterglow.enable = true;
#     programs.afterglow.packages.agent-fleet = {
#       enable = true;
#       permissions = [ "terminal.read" "terminal.input" "process" "mux" "mux.agent" "remote" ];
#     };
#   }
{ src, version }:

{
  config,
  lib,
  pkgs,
  ...
}:
let
  cfg = config.programs.afterglow;
  # Scripts.packages as the module sets it:
  # { "<id>": { "enabled": bool, "permissions": [ string ] } }, permissions only when set.
  states = builtins.toJSON (
    lib.mapAttrs (
      _: package:
      { enabled = package.enable; } // lib.optionalAttrs (package.permissions != null) { inherit (package) permissions; }
    ) cfg.packages
  );
  configFile = "${config.xdg.configHome}/phosphor-works/afterglow/config.json";
in
{
  options.programs.afterglow = {
    enable = lib.mkEnableOption "Afterglow, a terminal for Wayland";

    package = lib.mkOption {
      type = lib.types.package;
      default = pkgs.callPackage ./package.nix { inherit src version; };
      defaultText = lib.literalExpression "pkgs.callPackage ./package.nix { inherit src version; }";
      description = "The Afterglow package to install.";
    };

    packages = lib.mkOption {
      type = lib.types.attrsOf (
        lib.types.submodule {
          options.enable = lib.mkOption {
            type = lib.types.bool;
            default = true;
            description = ''
              Whether the package loads. A bundled or installed package loads
              only when this is true. A package of a scripts directory loads
              unless this is false.
            '';
          };
          options.permissions = lib.mkOption {
            type = lib.types.nullOr (lib.types.listOf lib.types.str);
            default = null;
            example = [
              "terminal.read"
              "process"
            ];
            description = ''
              The permissions of the package that you approve, as afterglow
              pkg enable writes them after its question. A bundled or
              installed package loads only when this lists every permission
              that it declares: afterglow pkg info lists them. null keeps the
              permissions that the file gives.
            '';
          };
        }
      );
      default = { };
      example = lib.literalExpression ''{ agent-fleet = { enable = true; permissions = [ "terminal.read" "mux" ]; }; tab-line.enable = false; }'';
      description = ''
        Scripts and packages to turn on or off, by ID, as afterglow pkg enable
        and disable do. The activation writes Scripts.packages.<id>.enabled,
        and .permissions when it is set, in config.json and keeps the rest of
        the file. An ID that this option
        does not name keeps the state that the file gives it.
      '';
    };
  };

  config = lib.mkIf cfg.enable {
    home.packages = [ cfg.package ];

    home.activation.afterglowPackages = lib.mkIf (cfg.packages != { }) (
      lib.hm.dag.entryAfter [ "writeBoundary" ] ''
        afterglowConfig=${lib.escapeShellArg configFile}
        afterglowStates=${lib.escapeShellArg states}
        # Through a link, the file that it points to: a dotfile manager's
        # link stays a link.
        afterglowTarget=$(${pkgs.coreutils}/bin/readlink -m "$afterglowConfig")
        case "$afterglowTarget" in
        /nix/store/*)
          echo "afterglow: $afterglowConfig is in the Nix store and read-only: Scripts.packages is not changed" >&2
          ;;
        *)
          run ${pkgs.coreutils}/bin/mkdir -p "$(${pkgs.coreutils}/bin/dirname "$afterglowTarget")"
          # Afterglow creates its config readable by the owner only: it can
          # hold the password of file transfers.
          if [ ! -s "$afterglowTarget" ]; then
            run ${pkgs.bash}/bin/sh -c 'umask 077 && echo "{}" > "$1"' sh "$afterglowTarget"
          fi
          if [ -z "''${DRY_RUN:-}" ]; then
            afterglowNew=$(${pkgs.coreutils}/bin/mktemp "$afterglowTarget.XXXXXX")
            if ${pkgs.jq}/bin/jq --argjson states "$afterglowStates" \
                '.Scripts.packages = ((.Scripts.packages // {}) * $states)' \
                "$afterglowTarget" > "$afterglowNew"; then
              ${pkgs.coreutils}/bin/chmod --reference="$afterglowTarget" "$afterglowNew"
              ${pkgs.coreutils}/bin/mv "$afterglowNew" "$afterglowTarget"
            else
              ${pkgs.coreutils}/bin/rm -f "$afterglowNew"
              echo "afterglow: $afterglowConfig does not hold a JSON object: Scripts.packages is not changed" >&2
            fi
          else
            echo "afterglow: would set Scripts.packages in $afterglowConfig to include $afterglowStates"
          fi
          ;;
        esac
      ''
    );
  };
}
