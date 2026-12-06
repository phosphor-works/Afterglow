# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The Afterglow package: afterglow, aglow and aglow-mux, the shader packs,
# themes, shell integration, terminfo and desktop files, the bundled Agent
# Fleet package in share/phosphor-works/afterglow/packages (it loads only
# when a user turns it on, docs/AGENT-FLEET.md) with its hooks as the
# programs aglow-agent-hook and aglow-session-start. It links the Phosphor
# libraries of the phosphor-libs commit that cmake/AfterglowDependencies.cmake
# pins, which nix/phosphor-libs.nix builds as a derivation of their own
# (passthru.phosphorLibs). The package builds and runs the test suite in the
# sandbox, and the flake's `checks.<system>.tests` is the same derivation.
# `withTests = false` builds it with no tests. The sandbox has no Wayland
# display, so the tests that draw with Vulkan report Skipped, as
# docs/TESTING.md says.
#
# passthru.dependencies holds every derivation that the package builds from
# pinned sources and that is not Afterglow itself: the Phosphor libraries and
# the archives. The Nix job of the shared CI caches it, so a run that changes
# only Afterglow builds only Afterglow.
{
  lib,
  stdenv,
  callPackage,
  fetchurl,
  linkFarm,
  cmake,
  ninja,
  pkg-config,
  nasm,
  git,
  ncurses,
  python3,
  qt6,
  kdePackages,
  wayland,
  wayland-scanner,
  vulkan-headers,
  freetype,
  harfbuzz,
  fribidi,
  fontconfig,
  libxkbcommon,
  systemd,
  pcre2,
  gtest,
  glibc,
  bashInteractive,
  makeFontsConf,
  dejavu_fonts,
  src,
  version,
  withTests ? true,
}:

let
  # The archives that cmake/AfterglowDependencies.cmake pins. The sandbox has
  # no network, so they are fetched here as fixed-output derivations and handed
  # to CMake as one directory (PHOSPHOR_DEPS_ARCHIVES), each under the FILE
  # name of its pin. CMake checks each against the pin's hash again before it
  # unpacks it. fetchurl, not fetchFromGitHub: the pin hashes the archive file
  # itself. A pin that changes there changes here too: tools/change pin of the
  # workspace repository moves both. The phosphor-libs archive is the source of
  # the Phosphor libraries below, and the test of aglow and aglow-mux alone
  # builds phosphor-channel from it.
  phosphorLibsArchive = {
    name = "phosphor-libs-9b9e9c34bed0cbc984fa26aeaf4c308477a6f1bb.tar.gz";
    path = fetchurl {
      url = "https://github.com/phosphor-works/phosphor-libs/archive/9b9e9c34bed0cbc984fa26aeaf4c308477a6f1bb.tar.gz";
      # sha256 90a1555f01b1cee9caaec6e0f1e68e4f8d5d4338963f3fb04e692800e3a9fc0c
      hash = "sha256-kKFVXwGxzunKrsbg8eaOT41dQziWPz+wTmkoAOOp/Aw=";
    };
  };
  depsArchives = linkFarm "afterglow-deps-archives" [
    phosphorLibsArchive
    {
      name = "zlib-ng-2.3.3.tar.gz";
      path = fetchurl {
        url = "https://github.com/zlib-ng/zlib-ng/archive/refs/tags/2.3.3.tar.gz";
        # sha256 f9c65aa9c852eb8255b636fd9f07ce1c406f061ec19a2e7d508b318ca0c907d1
        hash = "sha256-+cZaqchS64JVtjb9nwfOHEBvBh7Bmi59UIsxjKDJB9E=";
      };
    }
    {
      name = "xxHash-0.8.4.tar.gz";
      path = fetchurl {
        url = "https://github.com/Cyan4973/xxHash/archive/refs/tags/v0.8.4.tar.gz";
        # sha256 5738270935e7c3d38a79b3adf7c9692566ce7895a25f67de43ad52ab504acd32
        hash = "sha256-VzgnCTXnw9OKebOt98lpJWbOeJWiX2feQ61Sq1BKzTI=";
      };
    }
    {
      name = "libpng-1.6.59.tar.xz";
      path = fetchurl {
        url = "https://downloads.sourceforge.net/project/libpng/libpng16/1.6.59/libpng-1.6.59.tar.xz";
        # sha256 d80dd2a38a37f803cb9b6ac7b14bd6e74ddc3b654780a8380bdf93523fdb4389
        hash = "sha256-2A3So4o3+APLm2rHsUvW503cO2VHgKg4C9+TUj/bQ4k=";
      };
    }
    {
      name = "libjpeg-turbo-3.2.1.tar.gz";
      path = fetchurl {
        url = "https://github.com/libjpeg-turbo/libjpeg-turbo/releases/download/3.2.1/libjpeg-turbo-3.2.1.tar.gz";
        # sha256 c27ad72a68da151177929aa969ae773a2da5ac2af9ce946079314fdac8cece7f
        hash = "sha256-wnrXKmjaFRF3kpqpaa53Oi2lrCr5zpRgeTFP2sjOzn8=";
      };
    }
    {
      name = "libwebp-1.6.0.tar.gz";
      path = fetchurl {
        url = "https://storage.googleapis.com/downloads.webmproject.org/releases/webp/libwebp-1.6.0.tar.gz";
        # sha256 e4ab7009bf0629fd11982d4c2aa83964cf244cffba7347ecd39019a9e38c4564
        hash = "sha256-5KtwCb8GKf0RmC1MKqg5ZM8kTP+6c0fs05AZqeOMRWQ=";
      };
    }
    {
      name = "lcms2-2.20.tar.gz";
      path = fetchurl {
        url = "https://github.com/mm2/Little-CMS/releases/download/lcms2.20/lcms2-2.20.tar.gz";
        # sha256 18ff5504fa9cc8a2b1f3591180d90ead16c8a2ea78e530523b46eab70e1ca6b9
        hash = "sha256-GP9VBPqcyKKx81kRgNkOrRbIoup45TBSO0bqtw4cprk=";
      };
    }
    {
      name = "phosphor-branding-0.3.1.tar.gz";
      path = fetchurl {
        url = "https://github.com/phosphor-works/branding/releases/download/v0.3.1/phosphor-branding-0.3.1.tar.gz";
        # sha256 d6ec9261d4391148f5c21dfb02be410214d42ea675f1558a826042d63f495094
        hash = "sha256-1uySYdQ5EUj1wh37Ar5BAhTULqZ18VWKgmBC1j9JUJQ=";
      };
    }
  ];

  # The Phosphor libraries, from the pinned phosphor-libs archive, with the
  # Luau and jsoncons archives that the pinned commit pins in its
  # cmake/PhosphorDependencies.cmake.
  phosphorLibs = callPackage ./phosphor-libs.nix {
    src = phosphorLibsArchive.path;
    # The pinned commit.
    version = lib.removeSuffix ".tar.gz" (lib.removePrefix "phosphor-libs-" phosphorLibsArchive.name);
    archives = linkFarm "phosphor-libs-deps-archives" [
      {
        name = "luau-0.745.tar.gz";
        path = fetchurl {
          url = "https://github.com/luau-lang/luau/archive/refs/tags/0.745.tar.gz";
          # sha256 53c22773bace6cabbabaead576fbc08d11a0317fce11a3dbf9d027dda6849248
          hash = "sha256-U8Inc7rObKu6uurVdvvAjRGgMX/OEaPb+dAn3aaEkkg=";
        };
      }
      {
        name = "jsoncons-1.10.0.tar.gz";
        path = fetchurl {
          url = "https://github.com/danielaparker/jsoncons/archive/refs/tags/v1.10.0.tar.gz";
          # sha256 c829350a2eece662beb378143e2ab1c1cbb07d703687bf168626665a8a7d8bc1
          hash = "sha256-yCk1Ci7s5mK+s3gUPiqxwcuwfXA2h78WhiZmWop9i8E=";
        };
      }
    ];
  };
in
stdenv.mkDerivation {
  pname = "afterglow";
  inherit version src;

  nativeBuildInputs = [
    cmake
    ninja
    pkg-config
    wayland-scanner
    # The SIMD code of libjpeg-turbo.
    nasm
    # tic compiles the terminfo entry.
    ncurses
    # Wraps afterglow so it finds every Qt input's plugins and QML modules, the
    # layer-shell plugin of phosphorLibs too, and collects those directories
    # into qtWrapperArgs, which preCheck turns into the test environment.
    qt6.wrapQtAppsHook
  ]
  # The Python tests in CTest, and the reference generator.
  ++ lib.optional withTests python3;

  buildInputs = [
    phosphorLibs
    qt6.qtbase
    qt6.qtdeclarative
    qt6.qtshadertools
    qt6.qtsvg
    qt6.qtwayland
    kdePackages.kwindowsystem
    wayland
    # QRhi declares its Vulkan backend only with the Vulkan headers present.
    vulkan-headers
    freetype
    harfbuzz
    fribidi
    fontconfig
    libxkbcommon
    pcre2
  ]
  # libsystemd: the systemd scope of each pane (Terminal.paneScopes).
  ++ lib.optionals stdenv.hostPlatform.isLinux [ systemd ];

  checkInputs = [ gtest ];
  # The shell integration and completion tests run bash as a user does: the
  # bash of stdenv has no readline, no prompt escapes and no complete.
  # afterglow pkg add runs git for a Git source. The git of the user comes
  # first on PATH.
  preFixup = ''
    qtWrapperArgs+=(--suffix PATH : ${lib.makeBinPath [ git ]})
  '';

  # git: the package tests install packages from Git repositories that they
  # make.
  nativeCheckInputs = [
    bashInteractive
    git
  ];

  cmakeFlags = [
    "-DCMAKE_BUILD_TYPE=Release"
    "-DBUILD_TESTING=${if withTests then "ON" else "OFF"}"
    "-DPHOSPHOR_DEPS_ARCHIVES=${depsArchives}"
    "-DPHOSPHOR_LIBS_INSTALLED=ON"
    # libc.a for the static aglow. Only its link searches here: in
    # buildInputs, every link would find this libc.a first, the shared
    # libraries' too.
    "-DAFTERGLOW_STATIC_RUNTIME_DIRS=${glibc.static}/lib"
  ];

  doCheck = withTests;
  # The tests run uninstalled, from the build tree, so nothing wraps them.
  # nixpkgs' Qt finds QML modules through NIXPKGS_QT6_QML_IMPORT_PATH and
  # plugins through QT_PLUGIN_PATH, and wrapQtAppsHook puts both only into the
  # wrapper arguments of installed programs. Export the same entries here.
  # Then fonts, the offscreen platform for the GUI tests, and a writable HOME.
  preCheck = ''
    for ((i = 0; i + 3 < ''${#qtWrapperArgs[@]}; i++)); do
      if [[ "''${qtWrapperArgs[i]}" == --prefix ]]; then
        case "''${qtWrapperArgs[i + 1]}" in
          NIXPKGS_QT6_QML_IMPORT_PATH | QT_PLUGIN_PATH)
            addToSearchPath "''${qtWrapperArgs[i + 1]}" "''${qtWrapperArgs[i + 3]}"
            ;;
        esac
      fi
    done
    export NIXPKGS_QT6_QML_IMPORT_PATH QT_PLUGIN_PATH
    # A fontconfig configuration with the DejaVu families of the font tests.
    # Without one, fontconfig writes an error that the tests of messages
    # read, and every family is DejaVu Sans.
    export FONTCONFIG_FILE=${makeFontsConf { fontDirectories = [ dejavu_fonts ]; }}
    export QT_QPA_PLATFORM=offscreen
    export HOME="$(mktemp -d)"
    export CTEST_OUTPUT_ON_FAILURE=1
  '';

  passthru = {
    inherit phosphorLibs;
    dependencies = linkFarm "afterglow-dependencies" [
      {
        name = "phosphor-libs";
        path = phosphorLibs;
      }
      {
        name = "archives";
        path = depsArchives;
      }
    ];
  };

  meta = {
    description = "A terminal for Wayland with shader packs, splits, shell integration and Luau scripts";
    homepage = "https://github.com/phosphor-works/Afterglow";
    mainProgram = "afterglow";
    license = with lib.licenses; [
      gpl3Plus
      lgpl21Plus
      zlib
      bsd2
      bsd3
      boost
      ijg
      libpng2
      mit
    ];
    platforms = [
      "x86_64-linux"
      "aarch64-linux"
    ];
  };
}
