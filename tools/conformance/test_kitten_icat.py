#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
"""Regression checks for kitten_icat.py that need no kitten: the path of the tmux socket with a long TMPDIR."""
import os
import socket
import sys
import tempfile
from pathlib import Path

# python -I leaves the script's own directory out of the path. The import writes no __pycache__.
sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import kitten_icat  # noqa: E402


def check(condition, *message):
    # Not assert: python -O would skip the checks.
    if not condition:
        raise SystemExit(f"FAIL: {message}")


def bind(path):
    """A Unix socket binds at path, as the tmux server does."""
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as server:
        server.bind(str(path))
    path.unlink()


with tempfile.TemporaryDirectory(prefix="afterglow-kitten-icat-paths-") as temporary:
    # A directory that is short enough keeps the socket. The test's own directory is under TMPDIR, which can be
    # too long itself.
    short = Path(temporary) / "short"
    short.mkdir()
    fits = len(os.fsencode(short / "tmux")) <= kitten_icat.SOCKET_PATH_MAX
    with kitten_icat.socket_path(short, "tmux") as path:
        check((path == short / "tmux") == fits, path, fits)
        bind(path)
    # A TMPDIR that is too long for sockaddr_un: the socket goes to a directory of a fixed length, which goes away.
    deep = Path(temporary) / ("d" * 120)
    deep.mkdir()
    check(len(os.fsencode(deep / "tmux")) > kitten_icat.SOCKET_PATH_MAX, deep)
    with kitten_icat.socket_path(deep, "tmux") as path:
        check(len(os.fsencode(path)) <= kitten_icat.SOCKET_PATH_MAX, path)
        check(not path.is_relative_to(deep), path)
        bind(path)
        directory = path.parent
        check(directory.is_dir(), directory)
    check(not directory.exists(), "the socket directory stays", directory)
print("kitten icat socket paths: passed")
