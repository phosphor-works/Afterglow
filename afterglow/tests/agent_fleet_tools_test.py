#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit, integration and PTY tests for Agent Fleet's bundled Python helpers."""

import fcntl
import importlib.util
import os
from pathlib import Path
import pty
import select
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import termios
import time
import unittest

sys.dont_write_bytecode = True

ROOT = Path(__file__).resolve().parents[2]
TOOLS_DIR = ROOT / "data" / "packages" / "agent-fleet" / "tools"


def load_tool(name):
    path = TOOLS_DIR / f"{name}.py"
    spec = importlib.util.spec_from_file_location(f"agent_fleet_{name}", path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    spec.loader.exec_module(mod)
    return mod


git_probe = load_tool("git_probe")
gh_probe = load_tool("gh_probe")
diff_review = load_tool("diff_review")


def run_git(cwd, *args):
    env = os.environ.copy()
    env.setdefault("GIT_AUTHOR_NAME", "Test User")
    env.setdefault("GIT_AUTHOR_EMAIL", "test@example.com")
    env.setdefault("GIT_COMMITTER_NAME", "Test User")
    env.setdefault("GIT_COMMITTER_EMAIL", "test@example.com")
    res = subprocess.run(
        ["git", "-c", "init.defaultBranch=main", "-C", str(cwd)] + list(args),
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        check=False,
    )
    if res.returncode != 0:
        raise AssertionError(f"git {args} failed ({res.returncode}): {res.stderr}")
    return res.stdout


def make_test_repo(tmp_root):
    repo = Path(tmp_root) / "demo-repo"
    repo.mkdir()
    run_git(repo, "init")
    run_git(repo, "config", "user.name", "Test User")
    run_git(repo, "config", "user.email", "test@example.com")
    (repo / "alpha.txt").write_text("line 1\nline 2\nline 3\nline 4\n", encoding="utf-8")
    (repo / "beta.txt").write_text("hello world\n", encoding="utf-8")
    run_git(repo, "add", ".")
    run_git(repo, "commit", "-m", "Initial commit")
    return repo


class GitProbeTests(unittest.TestCase):
    def test_outside_repo_returns_norepo(self):
        with tempfile.TemporaryDirectory() as tmp:
            lines = git_probe.probe(tmp)
            self.assertEqual(lines, ["NOREPO"])

    def test_working_branch_and_worktree_grouping(self):
        with tempfile.TemporaryDirectory() as tmp:
            repo = make_test_repo(tmp)
            run_git(repo, "checkout", "-b", "feat/orca")
            (repo / "committed.txt").write_text("committed one\ncommitted two\n", encoding="utf-8")
            run_git(repo, "add", "committed.txt")
            run_git(repo, "commit", "-m", "Add committed file")

            # Staged change, unstaged change, and untracked text + binary files.
            (repo / "beta.txt").write_text("hello staged world\n", encoding="utf-8")
            run_git(repo, "add", "beta.txt")
            (repo / "alpha.txt").write_text("line 1\nline TWO\nline 3\nline 4\nline 5\n", encoding="utf-8")
            (repo / "notes.md").write_text("a\nb\nc\n", encoding="utf-8")
            (repo / "blob.bin").write_bytes(b"\x00\x01\x02binary")

            # Linked worktree in a sibling directory (as workspace/tools/change uses).
            wt_dir = Path(tmp) / "linked-wt"
            run_git(repo, "worktree", "add", "-b", "feat/linked", str(wt_dir), "main")

            lines = git_probe.probe(str(repo))
            recs = [ln.split("\t") for ln in lines]
            by_kind = {}
            for rec in recs:
                by_kind.setdefault(rec[0], []).append(rec)

            self.assertEqual(len(by_kind["REPO"]), 1)
            repo_root = by_kind["REPO"][0][1]
            self.assertEqual(by_kind["REPO"][0][2], "demo-repo")
            self.assertEqual(os.path.realpath(by_kind["REPO"][0][3]), os.path.realpath(str(repo)))

            br = by_kind["BRANCH"][0]
            self.assertEqual(br[1], "feat/orca")
            self.assertEqual(br[2], "main")
            self.assertEqual(br[6], "1")  # ahead_base

            stat_rec = by_kind["STAT"][0]
            self.assertEqual(stat_rec[3], "1")  # staged count
            self.assertEqual(stat_rec[4], "1")  # unstaged count
            self.assertEqual(stat_rec[5], "2")  # untracked count

            w_files = {(r[2], r[6]): (int(r[4]), int(r[5])) for r in by_kind["FILE"] if r[1] == "W"}
            self.assertIn(("S", "beta.txt"), w_files)
            self.assertIn(("U", "alpha.txt"), w_files)
            self.assertEqual(w_files[("?", "notes.md")], (3, 0))
            self.assertEqual(w_files[("?", "blob.bin")], (0, 0))

            b_paths = {r[6] for r in by_kind["FILE"] if r[1] == "B"}
            self.assertIn("committed.txt", b_paths)
            self.assertIn("alpha.txt", b_paths)
            self.assertIn("beta.txt", b_paths)
            self.assertIn("notes.md", b_paths)

            wts = by_kind["WT"]
            self.assertEqual(len(wts), 2)
            branches = {r[2] for r in wts}
            self.assertEqual(branches, {"feat/orca", "feat/linked"})

            # Probing from the linked worktree resolves the same shared repo_root.
            wt_lines = git_probe.probe(str(wt_dir))
            wt_recs = [ln.split("\t") for ln in wt_lines]
            wt_repo = [r for r in wt_recs if r[0] == "REPO"][0]
            self.assertEqual(wt_repo[1], repo_root)
            self.assertEqual(wt_repo[2], "demo-repo")
            self.assertEqual(os.path.realpath(wt_repo[3]), os.path.realpath(str(wt_dir)))
            wt_entries = [r for r in wt_recs if r[0] == "WT"]
            cur_entries = [r for r in wt_entries if r[4] == "1"]
            self.assertEqual(len(cur_entries), 1)
            self.assertEqual(cur_entries[0][2], "feat/linked")


class GhProbeTests(unittest.TestCase):
    def test_helpers(self):
        self.assertEqual(gh_probe.check_bucket({"conclusion": "SUCCESS"}), "pass")
        self.assertEqual(gh_probe.check_bucket({"conclusion": "SKIPPED"}), "skip")
        self.assertEqual(gh_probe.check_bucket({"status": "IN_PROGRESS"}), "pending")
        self.assertEqual(gh_probe.check_bucket({"conclusion": "FAILURE"}), "fail")
        long_log = "\n".join(f"line {i}" for i in range(100))
        trimmed = gh_probe.trim_log_tail(long_log, max_lines=5, max_chars=200)
        self.assertEqual(trimmed.splitlines(), ["line 95", "line 96", "line 97", "line 98", "line 99"])

    def _run_with_path(self, args, path_env):
        env = os.environ.copy()
        env["PATH"] = path_env
        return subprocess.run(
            [sys.executable, "-I", str(TOOLS_DIR / "gh_probe.py")] + args,
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            check=False,
        )

    def test_missing_gh_prints_nogh(self):
        with tempfile.TemporaryDirectory() as tmp:
            res = self._run_with_path(["status", tmp], tmp)
            self.assertEqual(res.returncode, 0)
            self.assertEqual(res.stdout.strip(), "NOGH")

    def test_stub_gh_status_failed_logs_and_pr_comments(self):
        with tempfile.TemporaryDirectory() as tmp:
            bin_dir = Path(tmp) / "bin"
            bin_dir.mkdir()
            stub = bin_dir / "gh"
            stub.write_text(
                f"""#!{sys.executable}
import json, sys
args = sys.argv[1:]
if args[:2] == ["pr", "view"]:
    if "no-pr" in args:
        sys.stderr.write("no pull requests found for branch\\n")
        sys.exit(1)
    print(json.dumps({{
        "number": 42,
        "title": "Redesign agent fleet",
        "url": "https://github.com/org/repo/pull/42",
        "state": "OPEN",
        "isDraft": False,
        "reviewDecision": "CHANGES_REQUESTED",
        "mergeable": "MERGEABLE",
        "statusCheckRollup": [
            {{"name": "lint", "conclusion": "SUCCESS", "detailsUrl": "https://github.com/org/repo/actions/runs/10/job/11"}},
            {{"name": "unit-tests", "conclusion": "FAILURE", "workflowName": "CI", "detailsUrl": "https://github.com/org/repo/actions/runs/10/job/22"}},
            {{"name": "build", "status": "IN_PROGRESS", "detailsUrl": "https://github.com/org/repo/actions/runs/10/job/33"}},
        ],
        "reviews": [
            {{"state": "CHANGES_REQUESTED", "body": "Please add test coverage.", "author": {{"login": "alice"}}}}
        ],
        "comments": []
    }}))
    sys.exit(0)
if args[:2] == ["run", "view"]:
    print("step 1 ok\\nFAILED test_sidebar: expected worktree group")
    sys.exit(0)
if args[:2] == ["repo", "view"]:
    print("org/repo")
    sys.exit(0)
if args[:2] == ["api", "graphql"]:
    print(json.dumps({{
        "data": {{
            "repository": {{
                "pullRequest": {{
                    "reviewThreads": {{
                        "nodes": [
                            {{
                                "isResolved": True,
                                "isOutdated": False,
                                "path": "old.luau",
                                "line": 10,
                                "comments": {{"nodes": [{{"author": {{"login": "bob"}}, "body": "Already fixed"}}]}}
                            }},
                            {{
                                "isResolved": False,
                                "isOutdated": False,
                                "path": "sidebar.luau",
                                "line": 88,
                                "comments": {{"nodes": [{{"author": {{"login": "alice"}}, "body": "Guard nil branch label."}}]}}
                            }}
                        ]
                    }}
                }}
            }}
        }}
    }}))
    sys.exit(0)
sys.exit(1)
""",
                encoding="utf-8",
            )
            stub.chmod(stub.stat().st_mode | stat.S_IXUSR)
            path_env = f"{bin_dir}:{os.environ.get('PATH', '')}"

            # status
            res = self._run_with_path(["status", tmp, "feat/orca"], path_env)
            self.assertEqual(res.returncode, 0, res.stderr)
            lines = [ln.split("\t") for ln in res.stdout.strip().splitlines()]
            self.assertEqual(lines[0][:5], ["PR", "42", "OPEN", "0", "CHANGES_REQUESTED"])
            self.assertEqual(lines[1], ["COUNTS", "1", "1", "1", "0", "1", "0"])
            # Sorted: fail first, then pending, then pass.
            self.assertEqual([r[1] for r in lines[2:]], ["fail", "pending", "pass"])
            self.assertEqual(lines[2][2], "unit-tests")

            # NOPR
            nopr = self._run_with_path(["status", tmp, "no-pr"], path_env)
            self.assertEqual(nopr.returncode, 0)
            self.assertEqual(nopr.stdout.strip(), "NOPR")

            # failed-logs
            logs = self._run_with_path(["failed-logs", tmp, "feat/orca"], path_env)
            self.assertEqual(logs.returncode, 0, logs.stderr)
            self.assertIn("PR #42", logs.stdout)
            self.assertIn("unit-tests", logs.stdout)
            self.assertIn("FAILED test_sidebar", logs.stdout)

            # pr-comments (filters out resolved thread, keeps unresolved + review)
            comments = self._run_with_path(["pr-comments", tmp, "feat/orca"], path_env)
            self.assertEqual(comments.returncode, 0, comments.stderr)
            self.assertIn("sidebar.luau:88", comments.stdout)
            self.assertIn("Guard nil branch label.", comments.stdout)
            self.assertNotIn("Already fixed", comments.stdout)
            self.assertIn("Please add test coverage.", comments.stdout)


class DiffReviewTests(unittest.TestCase):
    def test_parse_unified_diff_word_spans_and_side_by_side(self):
        sample = (
            "diff --git a/foo.py b/foo.py\n"
            "index 1111111..2222222 100644\n"
            "--- a/foo.py\n"
            "+++ b/foo.py\n"
            "@@ -1,3 +1,4 @@ def greet():\n"
            " def greet():\n"
            "-    return 'hello world'\n"
            "+    return 'hello orca'\n"
            "+    # added line\n"
            " pass\n"
        )
        rows = diff_review.parse_unified_diff(sample)
        self.assertEqual([r.kind for r in rows], ["hunk", "ctx", "del", "add", "add", "ctx"])
        self.assertEqual(rows[2].old_no, 2)
        self.assertEqual(rows[3].new_no, 2)
        self.assertEqual(rows[4].new_no, 3)
        # Word-diff spans should highlight the changed portion of the paired del/add lines.
        self.assertTrue(rows[2].spans)
        self.assertTrue(rows[3].spans)

        sbs = diff_review.build_side_by_side(rows)
        self.assertEqual([r.left_kind for r in sbs], ["hunk", "ctx", "del", "empty", "ctx"])
        self.assertEqual([r.right_kind for r in sbs], ["hunk", "ctx", "add", "add", "ctx"])
        self.assertEqual(sbs[2].comment_side, "new")
        self.assertEqual(sbs[2].comment_line, 2)
        self.assertEqual(sbs[3].comment_line, 3)

    def test_filter_files_and_review_wire_format(self):
        items = [
            diff_review.FileItem("src/sidebar.luau", "M", "U", 5, 2),
            diff_review.FileItem("src/inspector.luau", "A", "S", 20, 0),
            diff_review.FileItem("docs/AGENT-FLEET.md", "M", "U", 3, 1),
        ]
        filtered = diff_review.filter_files(items, "src insp")
        self.assertEqual([f.path for f in filtered], ["src/inspector.luau"])

        comments = [
            diff_review.ReviewComment("src/sidebar.luau", 12, 12, "new", "local x = 1", "Rename x to width"),
            diff_review.ReviewComment("src/sidebar.luau", 20, 25, "new", "for i = 1, n do", "Extract helper"),
            diff_review.ReviewComment("src/sidebar.luau", 8, 8, "old", "old_call()", "Keep fallback"),
            diff_review.ReviewComment("docs/AGENT-FLEET.md", 0, 0, "file", "", "Add keyboard shortcut"),
        ]
        prompt = diff_review.format_review_prompt(comments, branch="feat/orca")
        self.assertIn("`src/sidebar.luau:12`", prompt)
        self.assertIn("`src/sidebar.luau:20-25`", prompt)
        self.assertIn("`src/sidebar.luau:old:8`", prompt)
        self.assertIn("`docs/AGENT-FLEET.md (file)`", prompt)

        encoded = diff_review.encode_result({"action": "send_review", "submit": True, "count": 4, "prompt": prompt})
        self.assertTrue(encoded.startswith("ACTION:send_review\nSUBMIT:1\nCOUNT:4\n---\n"))
        self.assertIn("Rename x to width", encoded)

    def test_app_modes_auto_branch_comments_and_git_actions(self):
        with tempfile.TemporaryDirectory() as tmp:
            repo = make_test_repo(tmp)
            run_git(repo, "checkout", "-b", "feat/review")
            (repo / "alpha.txt").write_text("line 1\nline 2 committed\nline 3\nline 4\n", encoding="utf-8")
            run_git(repo, "add", "alpha.txt")
            run_git(repo, "commit", "-m", "Update alpha")

            # Clean working tree on a branch with commits -> auto-switches to branch mode on first load.
            clean_app = diff_review.DiffReviewApp(str(repo), initial_mode="working")
            self.assertEqual(clean_app.mode, "branch")
            self.assertEqual([f.path for f in clean_app.current_files()], ["alpha.txt"])

            # Now introduce an unstaged change and an untracked file.
            (repo / "beta.txt").write_text("hello orca\nsecond line\n", encoding="utf-8")
            (repo / "newfile.txt").write_text("brand new\n", encoding="utf-8")

            app = diff_review.DiffReviewApp(str(repo), initial_mode="working", submit_mode="submit")
            self.assertEqual(app.mode, "working")
            self.assertEqual({f.path for f in app.current_files()}, {"beta.txt", "newfile.txt"})

            # Render in wide split, side-by-side, and narrow single-pane layouts without error.
            app.cols, app.rows = 120, 32
            frame_wide = app.render()
            self.assertIn("beta.txt", frame_wide)
            app.handle_key(("key", "v"))
            self.assertTrue(app.side_by_side)
            frame_sbs = app.render()
            self.assertIn("Side-by-side", frame_sbs)
            app.handle_key(("key", "v"))  # back to unified
            app.cols, app.rows = 80, 24
            frame_narrow = app.render()
            self.assertTrue(len(frame_narrow) > 0)
            app.cols, app.rows = 120, 32

            # Select beta.txt, move to diff, add line comment + visual range comment + file note.
            for idx, item in enumerate(app.current_files()):
                if item.path == "beta.txt":
                    app.file_idx = idx
                    break
            app.handle_key(("key", "Tab"))
            self.assertEqual(app.focus, "diff")
            # Move cursor onto an added line.
            rows = app.get_diff_lines(app.current_file())
            add_idx = next(i for i, r in enumerate(rows) if r.kind == "add")
            app.diff_cursor = add_idx

            # Line comment via 'c'
            app.handle_key(("key", "c"))
            self.assertEqual(app.overlay_mode, "input")
            for ch in "Check greeting":
                app.handle_key(("key", ch))
            app.handle_key(("key", "Enter"))
            self.assertIsNone(app.overlay_mode)
            self.assertEqual(len(app.comments), 1)
            self.assertEqual(app.comments[0].body, "Check greeting")

            # File-level comment via 'C'
            app.handle_key(("key", "C"))
            for ch in "Add doc comment":
                app.handle_key(("key", ch))
            app.handle_key(("key", "Enter"))
            self.assertEqual(len(app.comments), 2)
            self.assertEqual(app.comments[1].side, "file")

            # Stage beta.txt via 's' and verify staged mode has it.
            app.handle_key(("key", "s"))
            staged_paths = [f.path for f in app.mode_files["staged"]]
            self.assertIn("beta.txt", staged_paths)

            # Commit staged via 'K'
            app.handle_key(("key", "K"))
            self.assertEqual(app.overlay_mode, "input")
            for ch in "Commit beta":
                app.handle_key(("key", ch))
            app.handle_key(("key", "Enter"))
            self.assertEqual(app.mode_files["staged"], [])
            log_out = run_git(repo, "log", "-1", "--pretty=%s").strip()
            self.assertEqual(log_out, "Commit beta")

            # Send review comments via 'S' (submit_mode="submit" exits immediately with payload).
            app.handle_key(("key", "S"))
            self.assertFalse(app.running)
            self.assertIsNotNone(app.result_payload)
            self.assertEqual(app.result_payload["action"], "send_review")
            self.assertTrue(app.result_payload["submit"])
            self.assertEqual(app.result_payload["count"], 2)
            self.assertIn("Check greeting", app.result_payload["prompt"])
            self.assertIn("Add doc comment", app.result_payload["prompt"])

    def test_pty_smoke_and_result_capture(self):
        with tempfile.TemporaryDirectory() as tmp:
            repo = make_test_repo(tmp)
            (repo / "alpha.txt").write_text("line 1\nline 2 modified\nline 3\nline 4\n", encoding="utf-8")
            result_file = Path(tmp) / "result.txt"

            master_fd, slave_fd = pty.openpty()
            try:
                # Set PTY size to 120x32 so split view renders.
                winsize = struct.pack("HHHH", 32, 120, 0, 0)
                fcntl.ioctl(slave_fd, termios.TIOCSWINSZ, winsize)

                env = os.environ.copy()
                env["AFTERGLOW_RESULT"] = str(result_file)
                env["TERM"] = "xterm-256color"
                proc = subprocess.Popen(
                    [
                        sys.executable,
                        "-I",
                        str(TOOLS_DIR / "diff_review.py"),
                        "--cwd",
                        str(repo),
                        "--submit-mode",
                        "submit",
                    ],
                    stdin=slave_fd,
                    stdout=slave_fd,
                    stderr=slave_fd,
                    env=env,
                    start_new_session=True,
                )
            finally:
                os.close(slave_fd)

            output = bytearray()

            def drain(duration):
                end = time.monotonic() + duration
                while time.monotonic() < end:
                    r, _, _ = select.select([master_fd], [], [], 0.05)
                    if not r:
                        continue
                    try:
                        chunk = os.read(master_fd, 4096)
                        if not chunk:
                            break
                        output.extend(chunk)
                    except OSError:
                        break

            try:
                # Wait for initial render containing alpha.txt
                deadline = time.monotonic() + 5.0
                while time.monotonic() < deadline and b"alpha.txt" not in output:
                    drain(0.1)
                self.assertIn(b"alpha.txt", output)

                # Switch focus to diff, jump to first hunk + down twice, add comment, send review.
                os.write(master_fd, b"\t")
                drain(0.15)
                os.write(master_fd, b"jjcFix line two\r")
                drain(0.2)
                os.write(master_fd, b"S")

                ret = proc.wait(timeout=5.0)
                drain(0.1)
                self.assertEqual(ret, 0)
            finally:
                os.close(master_fd)
                if proc.poll() is None:
                    proc.kill()
                    proc.wait(timeout=5.0)

            self.assertTrue(result_file.exists(), "AFTERGLOW_RESULT was not written")
            payload = result_file.read_text(encoding="utf-8")
            self.assertTrue(payload.startswith("ACTION:send_review\nSUBMIT:1\nCOUNT:1\n---\n"), payload)
            self.assertIn("alpha.txt", payload)
            self.assertIn("Fix line two", payload)


if __name__ == "__main__":
    if shutil.which("git") is None:
        sys.exit(77)
    unittest.main(verbosity=2)
