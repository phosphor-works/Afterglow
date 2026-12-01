#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
"""Real picker -> layout -> reuse -> persistence, in an isolated nested desktop.

Requires the nested_desktop dependencies, dbus-run-session, Bash, git and fd.
"""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
from nested_desktop import HeadlessDesktop, check, exit_on_sigterm, run_on_private_bus, wait_for

# git finds a repository through these before -C or a path: a run from a git hook, which exports GIT_DIR, would
# create the test repositories in the developer's own.
GIT_ENV = {k: v for k, v in os.environ.items()
           if k not in {"GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_COMMON_DIR", "GIT_OBJECT_DIRECTORY",
                        "GIT_ALTERNATE_OBJECT_DIRECTORIES", "GIT_CONFIG_PARAMETERS", "GIT_CONFIG_COUNT"}}
GIT_ENV |= {"GIT_CONFIG_NOSYSTEM": "1", "GIT_CONFIG_GLOBAL": "/dev/null"}

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("binary", type=Path)
parser.add_argument("--artifacts", type=Path, help="directory for screenshots and the log (default: a new temporary directory)")
parser.add_argument("--timeout", type=float, default=300, help="Seconds for the whole run (default: 300)")
parser.add_argument("--private-bus", action="store_true", help=argparse.SUPPRESS)
args = parser.parse_args()
binary = str(args.binary.resolve())
if not args.private_bus:
    if args.artifacts is None:
        args.artifacts = Path(tempfile.mkdtemp(prefix="afterglow-navigator-ui-"))
        print(f"Artifacts: {args.artifacts}", flush=True)
    sys.exit(run_on_private_bus([sys.executable, __file__, binary, "--artifacts", args.artifacts, "--private-bus"],
                                args.timeout))
exit_on_sigterm()
args.artifacts.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(prefix="afterglow-navigator-") as temp:
    root = Path(temp)
    config = root / "phosphor-works/afterglow"
    config.mkdir(parents=True)
    (root / ".bashrc").write_text("PS1='L3> '\n")
    (config / "config.json").write_text(json.dumps({
        "Terminal": {"shell": "/bin/bash", "env": {"HOME": temp}, "confirmClose": False},
        "Control": {"allowReadText": True}, "QuickTerminal": {"shortcut": ""},
        "Audio": {"enabled": False}, "Animation": {"cursor": False, "scroll": False, "splits": False}}))
    repositories = root / "repositories"
    alpha, beta = repositories / "alpha", repositories / "beta"
    for repo in (alpha, beta):
        repo.mkdir(parents=True)
        subprocess.run(["git", "init", "-q", str(repo)], check=True, timeout=30, env=GIT_ENV)
    package = config / "scripts/project-navigator"
    source = Path(__file__).resolve().parents[2] / "examples/packages/project-navigator"
    with HeadlessDesktop(root) as desktop, (args.artifacts / "application.log").open("w") as log:
        env = dict(desktop.env, QT_FORCE_STDERR_LOGGING="1", QT_LOGGING_TO_CONSOLE="1",
                   QT_LOGGING_RULES="afterglow.scripts.info=true")
        def start():
            return subprocess.Popen([binary, "--title", "L3 navigator acceptance"], env=env,
                                    stdout=log, stderr=subprocess.STDOUT)
        app = start()
        def stop():
            app.terminate()
            try:
                app.wait(timeout=5)
            except subprocess.TimeoutExpired:
                app.kill()
                app.wait()
        log_path = args.artifacts / "application.log"
        def check_log():
            log.flush()
            errors = log_path.read_text(errors="replace")
            check(not any(e in errors for e in ("TypeError", "ReferenceError", "QML failed", "Cannot assign")), errors)
        def ctl(*values):
            return subprocess.check_output([binary, "ctl", *map(str, values)], env=env,
                                           text=True, stderr=subprocess.PIPE, timeout=5).strip()
        def panes():
            try:
                return json.loads(ctl("ls", "--json"))
            except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
                return []
        def state():
            return json.loads((config / "state/scripts/project-navigator.json").read_text())
        def status():
            try:
                return {s["id"]: s["status"] for s in json.loads(ctl("scripts"))}
            except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
                return None
        def screen(pane):
            try:
                return ctl("get-text", "--pane", pane, "--screen")
            except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
                return ""
        def identity(pane):
            # A fresh nonce, so that output already on the screen cannot answer.
            nonce = os.urandom(6).hex()
            ctl("send-text", "--pane", pane, f"printf 'PID_{nonce}_%s_END\\n' $$\\n")
            return wait_for(lambda: re.findall(rf"PID_{nonce}_(\d+)_END", screen(pane)))[-1]
        def keys_reach(pane, marker):
            """Types a command with the real keyboard and waits for its output in the pane.
            This proves that no dialog holds the keyboard any more."""
            desktop.text("echo " + marker)
            desktop.key("Return")
            wait_for(lambda: any(line.strip() == marker for line in screen(pane).splitlines()))
        def configured(roots):
            (package / "config.json").write_text(json.dumps({"roots": list(map(str, roots)), "fd": True, "zoxide": False}))
        focused = [None]
        def command(pane, name="pick"):
            focused[0] = pane
            ctl("focus", "--pane", pane)
            ctl("action", "script:project-navigator." + name, "--pane", pane)
            # The picker fills from an asynchronous provider, and a script dialog
            # shows nothing that the control socket reports.
            time.sleep(0.7)
        def loads():
            """How many times the navigator has loaded, from its log lines."""
            log.flush()
            return log_path.read_text(errors="replace").count("loaded project-navigator from")
        def choose(text, capture=None):
            desktop.text(text)
            if capture:
                desktop.screenshot(args.artifacts / (capture + ".png"))
            desktop.key("Return")
            time.sleep(0.6)
            # With no picker open, the typed text would have run in the shell.
            check("command not found" not in screen(focused[0]), f"No picker took {text!r}")
        try:
            first = wait_for(panes)[0]["id"]
            wait_for(lambda: "L3>" in screen(first))
            desktop.activate()
            # Install into a previously nonexistent scripts directory while running.
            package.parent.mkdir()
            shutil.copytree(source, package)
            configured([repositories])
            wait_for(lambda: (status() or {}).get("project-navigator") == "active")
            second = int(ctl("split", "--pane", first, "--right"))
            wait_for(lambda: len(panes()) == 2)
            ctl("save-project", "two-pane", "--pane", first)
            # Discovery is real fd, selections are real keyboard/QML events.
            command(first)
            choose("alpha", "discovery")
            choose("two-pane", "layout")
            wait_for(lambda: len(panes()) == 4)
            wait_for(lambda: state()["value"].get("templates", {}).get(str(alpha)) == "two-pane")
            opened = [p for p in panes() if p["cwd"] == str(alpha)]
            check(len(opened) == 2, panes())
            active = opened[0]["id"]
            pid = identity(active)
            command(active, "favorite")
            wait_for(lambda: state()["value"]["favorites"].get(str(alpha)))
            revision = state()["revision"]
            command(first)
            choose("alpha", "favorite-running")
            wait_for(lambda: state()["revision"] > revision)
            check(len(panes()) == 4, "Opening a running directory duplicated its window")
            check(identity(active) == pid, "The reused pane lost its shell")
            # Cancelling the picker must leave commands usable and storage unchanged.
            revision = state()["revision"]
            command(active)
            desktop.key("Escape")
            keys_reach(active, "picker-cancelled-ok")
            check(state()["revision"] == revision)
            # Reload provider configuration, then choose a newly discoverable repo.
            external = root / "external"
            gamma = external / "gamma"
            gamma.mkdir(parents=True)
            subprocess.run(["git", "init", "-q", str(gamma)], check=True, timeout=30, env=GIT_ENV)
            reloads = loads()
            configured([external])
            wait_for(lambda: loads() > reloads)
            command(first)
            choose("gamma", "config-reload")
            choose("shell", "shell-layout")
            wait_for(lambda: len(panes()) == 5)
            wait_for(lambda: state()["value"]["recent"][0]["value"] == str(gamma))
            # Uninstall while its selector is open: UI disappears and state survives.
            command(first)
            before = (config / "state/scripts/project-navigator.json").read_bytes()
            shutil.move(package, root / "removed-package")
            wait_for(lambda: status() == {})
            desktop.screenshot(args.artifacts / "uninstalled.png")
            keys_reach(first, "uninstalled-ok")
            check((config / "state/scripts/project-navigator.json").read_bytes() == before)
            shutil.move(root / "removed-package", package)
            wait_for(lambda: (status() or {}).get("project-navigator") == "active")
            # Reinstall/restart preserves favorites and remembered templates.
            stop()
            app = start()
            first = wait_for(panes)[0]["id"]
            wait_for(lambda: "L3>" in screen(first))
            check(state()["value"]["favorites"][str(alpha)])
            command(first)
            choose("alpha", "restored-favorites")
            # Last-used layout is first: Enter alone should restore two panes.
            desktop.screenshot(args.artifacts / "remembered-layout.png")
            desktop.key("Return")
            wait_for(lambda: len(panes()) == 3)
            check(len([p for p in panes() if p["cwd"] == str(alpha)]) == 2)
            desktop.screenshot(args.artifacts / "restored-layout.png")
            check_log()
            print("PASS: navigator UI and package lifecycle", flush=True)
            # Companion packages: real periodic saves, the native restore picker and the tab line.
            for name in ("project-autosave", "tab-line"):
                shutil.copytree(source.parent / name, package.parent / name)
            (package.parent / "project-autosave/config.json").write_text(json.dumps({"interval_seconds": 10}))
            wait_for(lambda: status() == {name: "active" for name in ("project-navigator", "project-autosave", "tab-line")})
            active = next(p["id"] for p in panes() if p["cwd"] == str(alpha))
            ctl("save-project", "autosave-demo", "--pane", active)
            ctl("action", "script:project-autosave.enable", "--pane", active)
            autosave_state = config / "state/scripts/project-autosave.json"
            wait_for(lambda: autosave_state.exists() and json.loads(autosave_state.read_text())["value"].get("enabled", {}).get("autosave-demo"))
            third = int(ctl("split", "--pane", active, "--down"))
            def leaf_count(node):
                return 1 if "pane" in node else leaf_count(node["first"]) + leaf_count(node["second"])
            def saved_panes():
                layout = json.loads((config / "projects/autosave-demo.json").read_text())
                return sum(leaf_count(tab["tree"]) for tab in layout["tabs"])
            wait_for(lambda: saved_panes() == 3, timeout=20)
            stop()
            app = start()
            first = wait_for(panes)[0]["id"]
            wait_for(lambda: "L3>" in screen(first))
            ctl("focus", "--pane", first)
            focused[0] = first
            ctl("action", "script:project-autosave.restore", "--pane", first)
            time.sleep(0.5)
            choose("autosave-demo", "autosave-restore")
            wait_for(lambda: len(panes()) == 4)
            active = next(p["id"] for p in panes() if p["cwd"] == str(alpha))
            ctl("focus", "--pane", active)
            ctl("new-tab", "--pane", active, "--cwd", alpha)
            ctl("focus", "--pane", active)
            ctl("send-text", "--pane", active, "sleep 3; false\\n")
            time.sleep(1.5)
            desktop.screenshot(args.artifacts / "status-running.png")
            time.sleep(5)  # command finishes, then all three tabs receive a refresh
            desktop.screenshot(args.artifacts / "status-failed.png")
            ctl("action", "script:tab-line.toggle", "--pane", active)
            status_state = config / "state/scripts/tab-line.json"
            wait_for(lambda: status_state.exists() and json.loads(status_state.read_text())["value"].get("enabled") is False)
            time.sleep(2)
            desktop.screenshot(args.artifacts / "status-disabled.png")
            ctl("action", "script:project-autosave.disable", "--pane", active)
            wait_for(lambda: not json.loads(autosave_state.read_text())["value"].get("enabled", {}).get("autosave-demo"))
            check_log()
            # The tab line screenshots are for a person to look at: nothing here reads the rendered marks.
            print("PASS: periodic project autosave, restart/native restore, tab line toggle state and screenshots", flush=True)
            print("PASS: live installation, fd discovery, keyboard picker/layout, running-window reuse, favorites, cancellation, config reload, uninstall with open selector, reinstall, restart and remembered split layout")
        except BaseException:
            try:
                desktop.screenshot(args.artifacts / "failure.png")
                print("PANES", panes(), file=sys.stderr)
            except Exception as error:
                print("Could not record the failure state:", error, file=sys.stderr)
            raise
        finally:
            stop()
