#!/bin/sh
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Builds the DOOM-fire-zig of terminal_compare.py in DIR: the source at the
# commit of zig-0.17.patch, with the patch, built with the zig of PATH (0.17).
# The program is DIR/DOOM-fire. Usage: build.sh DIR
set -eu
DIR=$1
COMMIT=eb0631b141b5778eefc6f5767bb45f8974c1be71
PATCH=$(cd "$(dirname "$0")" && pwd)/zig-0.17.patch
mkdir -p "$DIR"
cd "$DIR"
if [ ! -d src ]; then
    git init -q src
    git -C src fetch -q --depth 1 https://github.com/const-void/DOOM-fire-zig.git "$COMMIT"
    git -C src checkout -q FETCH_HEAD
    git -C src apply "$PATCH"
fi
cd src
ZIG_GLOBAL_CACHE_DIR="$DIR/cache" ZIG_LOCAL_CACHE_DIR="$DIR/cache" \
    zig build-exe -OReleaseFast -lc src/main.zig -femit-bin="$DIR/DOOM-fire"
echo "$DIR/DOOM-fire"
