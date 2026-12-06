# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later

{
  description = "Afterglow, a terminal for Wayland with shader packs, splits, shell integration and Luau scripts";

  # The same nixpkgs as PlasmaZones' flake.lock, so both build against one Qt.
  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  };

  outputs =
    { self, nixpkgs }:
    let
      inherit (nixpkgs) lib;
      supportedSystems = [
        "x86_64-linux"
        "aarch64-linux"
      ];
      forAllSystems = f: lib.genAttrs supportedSystems (system: f nixpkgs.legacyPackages.${system});

      # project(Afterglow VERSION x.y.z) in CMakeLists.txt is the one source of
      # the version.
      version =
        let
          m = builtins.match ".*project\\(Afterglow VERSION ([0-9.]+).*" (builtins.readFile ./CMakeLists.txt);
        in
        if m == null then throw "no project(Afterglow VERSION ...) in CMakeLists.txt" else builtins.head m;

      package =
        pkgs:
        pkgs.callPackage ./nix/package.nix {
          inherit version;
          src = self;
        };
      homeManagerModule = import ./nix/hm-module.nix {
        inherit version;
        src = self;
      };
    in
    {
      packages = forAllSystems (pkgs: {
        afterglow = package pkgs;
        default = package pkgs;
      });

      # `nix flake check` builds Afterglow and the Phosphor libraries it is
      # built with, and runs the test suite.
      # The check is the package: the package runs the tests when it builds.
      # Then `nix build` installs the build that passed them, and CI builds
      # it once, not twice.
      checks = forAllSystems (pkgs: {
        tests = package pkgs;
        # The Home Manager module, evaluated and its activation run on
        # config files of the check's own.
        hm-module = pkgs.callPackage ./nix/hm-module-test.nix { module = homeManagerModule; };
      });

      # programs.afterglow for Home Manager: the package, and the packages
      # that it turns on in Scripts.packages (nix/hm-module.nix).
      homeManagerModules.default = homeManagerModule;

      devShells = forAllSystems (pkgs: {
        default = pkgs.mkShell {
          # The Phosphor libraries too: a configure in the shell builds the
          # pinned tree, which needs libarchive.
          inputsFrom = [
            (package pkgs)
            (package pkgs).passthru.phosphorLibs
          ];
          packages = [
            pkgs.ccache
            pkgs.clang-tools
          ];
        };
      });

      formatter = forAllSystems (pkgs: pkgs.nixfmt-rfc-style);
    };
}
