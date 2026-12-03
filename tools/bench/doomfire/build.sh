#!/bin/sh
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Builds the doomfire of terminal_compare.py in DIR: the C port of
# DOOM-fire-zig at COMMIT, built with make and the C compiler of PATH.
# The program is DIR/doomfire. Usage: build.sh DIR
set -eu
DIR=$1
COMMIT=e2d693e9bfd0f747bc3f9b4cb9aa9004a4f2d472
mkdir -p "$DIR"
DIR=$(cd "$DIR" && pwd)
if [ ! -d "$DIR/src" ]; then
    git init -q "$DIR/src"
    git -C "$DIR/src" fetch -q --depth 1 https://github.com/phosphor-works/doomfire.git "$COMMIT"
    git -C "$DIR/src" checkout -q FETCH_HEAD
fi
make -s -C "$DIR/src" doomfire >&2
cp "$DIR/src/doomfire" "$DIR/doomfire"
echo "$DIR/doomfire"
