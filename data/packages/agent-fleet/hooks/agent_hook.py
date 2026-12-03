# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
"""The hooks of Agent Fleet for coding agents (Claude Code, Antigravity and others).

aglow-agent-hook.sh and aglow-session-start.sh run this file with python3 -I:

    agent_hook.py report STATE [MESSAGE]   report a state: working, blocked, done, error or idle
    agent_hook.py hook                     a Claude Code hook event on stdin
    agent_hook.py agy                      an Antigravity hook event on stdin
    agent_hook.py session-start MODE       the card of SessionStart: MODE is auto, --claude or --agy

A state goes to Afterglow as an OSC 7501 report on the agent's terminal when the
hook can write to it, else through `aglow run agent-fleet report`. Subagents go
through `aglow run agent-fleet subagent`. Outside a pane of Afterglow nothing goes.
A hook event never fails the agent's action: the hook exits 0.
"""

import base64
import fcntl
import hashlib
import json
import os
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time

STATES = ("working", "blocked", "done", "error", "idle")
# The longest message of a report, in characters. The terminal takes at most 2048 bytes.
MAX_MESSAGE = 400
# The most of a hook event that the hook reads, in bytes.
MAX_PAYLOAD = 4 * 1024 * 1024
# The state of an Antigravity pane older than this is from another session.
STATE_MAX_AGE = 24 * 3600

_CONTROLS = re.compile(
    "[\x00-\x1f\x7f-\x9f؜‎‏‪-‮⁦-⁩  ]+"
)


def clean(text, limit=MAX_MESSAGE):
    """Text as a report gives it: no controls, no bidirectional controls, one line, at most limit characters."""
    out = _CONTROLS.sub(" ", str(text or "")).strip()
    out = re.sub(r" {2,}", " ", out)
    if len(out) > limit:
        out = out[: limit - 1] + "…"
    return out


def in_afterglow():
    return bool(
        os.environ.get("AFTERGLOW_PANE_ID")
        or os.environ.get("AFTERGLOW_SOCKET")
        or os.environ.get("TERM_PROGRAM") == "afterglow"
        or "afterglow" in os.environ.get("TERM", "").lower()
        or os.environ.get("AFTERGLOW_FORCE_OSC") == "1"
    )


def write_tty(data):
    """Writes to the controlling terminal. Returns False when there is none."""
    try:
        fd = os.open("/dev/tty", os.O_WRONLY | os.O_NOCTTY | os.O_CLOEXEC)
    except OSError:
        return False
    try:
        view = memoryview(data)
        while view:
            written = os.write(fd, view)
            view = view[written:]
        return True
    except OSError:
        return False
    finally:
        os.close(fd)


def run_quiet(argv, timeout=2):
    try:
        subprocess.run(
            argv,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=timeout,
            check=False,
        )
    except (OSError, subprocess.SubprocessError):
        pass


def can_run_aglow():
    return bool(os.environ.get("AFTERGLOW_PANE_ID")) and shutil.which("aglow") is not None


def b64(text):
    return base64.b64encode(text.encode("utf-8")).decode("ascii")


def emit_status(state, message="", permission=False):
    """Reports the state of the agent: one OSC 7501 report, else one aglow run."""
    if state not in STATES or not in_afterglow():
        return
    msg = clean(message)
    body = "state=" + state
    if state == "blocked" and permission:
        body += ":kind=permission"
    if msg:
        body += ":msg=" + b64(msg)
    if write_tty(("\x1b]7501;" + body + "\x07").encode("ascii")):
        return
    if can_run_aglow():
        run_quiet(["aglow", "run", "agent-fleet", "report", state] + ([msg] if msg else []))


def set_user_vars(pairs):
    """Sets user variables of the pane: OSC 1337 SetUserVar, else afterglow ctl."""
    pairs = {k: clean(v, 64) for k, v in pairs.items() if v}
    if not pairs or not in_afterglow():
        return
    data = "".join("\x1b]1337;SetUserVar={}={}\x07".format(k, b64(v)) for k, v in pairs.items())
    if write_tty(data.encode("ascii")):
        return
    if os.environ.get("AFTERGLOW_PANE_ID") and shutil.which("afterglow"):
        run_quiet(["afterglow", "ctl", "set-user-var"] + ["{}={}".format(k, v) for k, v in pairs.items()])


def emit_subagent(args):
    if in_afterglow() and can_run_aglow():
        run_quiet(["aglow", "run", "agent-fleet", "subagent"] + [str(a) for a in args])


def agent_name_var():
    name = os.environ.get("AFTERGLOW_AGENT_NAME", "")
    return {"agent_name": name} if name else {}


def short_path(p):
    return os.path.basename(p.rstrip("/")) or p if p else ""


def summarize_tool(name, tool_input):
    if not isinstance(tool_input, dict):
        return clean(name, 48)
    low = name.lower()
    if low in ("bash", "run_command"):
        summary = str(tool_input.get("toolSummary") or tool_input.get("description") or "").strip()
        if summary:
            return clean(summary, 48)
        cmd = str(tool_input.get("command") or tool_input.get("CommandLine") or "").strip()
        if cmd:
            return "Bash: " + clean(cmd.splitlines()[0], 40)
    if low in (
        "edit", "write", "read", "multiedit", "edit_file", "write_file", "read_file",
        "replace_file_content", "multi_replace_file_content",
    ):
        path = str(
            tool_input.get("file_path") or tool_input.get("Path") or tool_input.get("TargetFile") or tool_input.get("path") or ""
        )
        if path:
            return "{}: {}".format(name, clean(short_path(path), 40))
    if low.startswith("mcp__afterglow__"):
        return "Afterglow: " + clean(name[len("mcp__afterglow__"):], 32)
    if low in ("grep", "glob", "search_web"):
        pat = str(tool_input.get("pattern") or tool_input.get("query") or "")
        if pat:
            return "{}: {}".format(name, clean(pat, 36))
    if low in ("agent", "task", "invoke_subagent"):
        desc = str(
            tool_input.get("Role") or tool_input.get("description") or tool_input.get("subagent_type") or tool_input.get("TypeName") or ""
        )
        if desc:
            return "Subagent: " + clean(desc, 36)
    return clean(name, 48)


# A pull request that a command made or showed, and a server that listens.
_PR_COMMAND = re.compile(r"\b(gh\s+pr\s+(create|view)|glab\s+mr\s+(create|view))\b")
_PR_URL = re.compile(r"https://(?:github\.com/[^/\s]+/[^/\s]+/pull|gitlab\.[^/\s]+/\S+/-/merge_requests)/(\d+)\b")
_PORT_URL = re.compile(r"https?://(?:localhost|127\.0\.0\.1|0\.0\.0\.0|\[::1?\]):(\d{2,5})\b", re.IGNORECASE)
_PORT_LISTEN = re.compile(
    r"listening on\s+(?:port\s+(\d{2,5})\b|(?:https?://)?(?:\[[0-9A-Fa-f:]*\]|[A-Za-z0-9.\-]*):(\d{2,5})\b)",
    re.IGNORECASE,
)


def extract_enrichments(command, output):
    """The user variables agent_pr and agent_port from a command and its output."""
    found = {}
    if not output:
        return found
    if command and _PR_COMMAND.search(command):
        m = _PR_URL.search(output)
        if m:
            found["agent_pr"] = "#" + m.group(1)
    m = _PORT_URL.search(output) or _PORT_LISTEN.search(output)
    if m:
        port = int(next(g for g in m.groups() if g))
        if 80 <= port <= 65535:
            found["agent_port"] = str(port)
    return found


# --- The state of an Antigravity pane, for its subagents ---------------------


def state_dir():
    """$XDG_RUNTIME_DIR/afterglow-agent-fleet, private to the user, else None."""
    base = os.environ.get("XDG_RUNTIME_DIR", "")
    if not base or not os.path.isabs(base):
        return None
    path = os.path.join(base, "afterglow-agent-fleet")
    try:
        os.mkdir(path, 0o700)
    except FileExistsError:
        pass
    except OSError:
        return None
    try:
        info = os.lstat(path)
    except OSError:
        return None
    if not stat.S_ISDIR(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o077:
        return None
    return path


def state_paths():
    """The state file and its lock file of this pane, else (None, None)."""
    pane = os.environ.get("AFTERGLOW_PANE_ID", "")
    directory = state_dir() if pane else None
    if not directory:
        return None, None
    # Pane IDs start again in each Afterglow process: its socket names the process.
    key = hashlib.sha256((os.environ.get("AFTERGLOW_SOCKET", "") + "\0" + pane).encode()).hexdigest()[:24]
    return os.path.join(directory, "agy-" + key + ".json"), os.path.join(directory, "agy-" + key + ".lock")


class PaneState:
    """The state of the pane, locked from open to close so that two hooks do not lose a change."""

    def __init__(self):
        self.path, lock_path = state_paths()
        self.lock = None
        self.data = {}
        if not self.path:
            return
        try:
            self.lock = os.open(lock_path, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600)
            fcntl.flock(self.lock, fcntl.LOCK_EX)
        except OSError:
            self.close()
            self.path = None
            return
        try:
            fd = os.open(self.path, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC)
        except OSError:
            return
        with os.fdopen(fd, "rb") as f:
            info = os.fstat(f.fileno())
            if not stat.S_ISREG(info.st_mode) or time.time() - info.st_mtime > STATE_MAX_AGE:
                return
            try:
                data = json.loads(f.read(256 * 1024))
            except ValueError:
                return
            if isinstance(data, dict):
                self.data = data

    def save(self):
        if not self.path or self.lock is None:
            return
        directory = os.path.dirname(self.path)
        try:
            fd, tmp = tempfile.mkstemp(dir=directory, prefix=".agy-", suffix=".tmp")
        except OSError:
            return
        try:
            with os.fdopen(fd, "w") as f:
                json.dump(self.data, f)
            os.replace(tmp, self.path)
        except OSError:
            try:
                os.unlink(tmp)
            except OSError:
                pass

    def close(self):
        if self.lock is not None:
            os.close(self.lock)
            self.lock = None

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()


def agy_env_root():
    raw = os.environ.get("ANTIGRAVITY_SOURCE_METADATA", "")
    if not raw:
        return ""
    try:
        meta = json.loads(raw)
    except ValueError:
        return ""
    return str(meta.get("rootConversationId") or "").strip() if isinstance(meta, dict) else ""


def agy_is_subagent(payload, conv_id, state):
    if payload.get("parentConversationId"):
        return True
    env_root = agy_env_root()
    if env_root and conv_id and conv_id != env_root:
        return True
    root = str(state.data.get("root_id") or "").strip()
    return bool(root and conv_id and conv_id != root)


def handle_agy(payload):
    ev = str(payload.get("hookEventName") or "")
    conv_id = str(payload.get("conversationId") or "").strip()
    with PaneState() as state:
        is_sub = agy_is_subagent(payload, conv_id, state)
        if is_sub:
            return handle_agy_subagent(payload, ev, conv_id, state)
        # The first conversation of a pane is its root, until a SessionStart names another.
        if conv_id and not state.data.get("root_id"):
            state.data["root_id"] = conv_id
            state.save()

    if ev == "PreInvocation":
        inv = payload.get("invocationNum")
        if inv is None or inv == 1:
            emit_subagent(["clear-finished"])
            set_user_vars(agent_name_var())
            emit_status("working", "Thinking…")
        return {"injectSteps": [], "terminationBehavior": ""}
    if ev == "PostToolUse":
        tc = payload.get("toolCall") if isinstance(payload.get("toolCall"), dict) else {}
        tname = str(tc.get("name") or "")
        targs = tc.get("args") if isinstance(tc.get("args"), dict) else {}
        if tname == "invoke_subagent":
            role = clean(targs.get("Role") or targs.get("TypeName") or "Subagent", 36)
            sub_type = clean(targs.get("TypeName") or "subagent", 24)
            sid = str(tc.get("id") or "sub:" + role)
            with PaneState() as state:
                pending = state.data.get("pending_roles") if isinstance(state.data.get("pending_roles"), list) else []
                pending.append({"sid": sid, "role": role})
                state.data["pending_roles"] = pending[-16:]
                state.save()
            emit_subagent(["start", sid, role, "Running ({})".format(sub_type)])
            emit_status("working", "Subagent: " + role)
        elif tname == "manage_subagents":
            act = str(targs.get("action") or "")
            if act == "kill_all":
                emit_subagent(["finish-all", "idle"])
            elif act == "kill":
                for cid in (targs.get("ConversationIds") or [])[:16]:
                    emit_subagent(["stop", str(cid), "idle"])
        elif tname == "swarm":
            # One entry for the whole swarm: a run of aglow for each worker
            # would hold the agent for seconds.
            act = str(targs.get("action") or "")
            sname = clean(targs.get("name") or "", 32)
            if act == "add" and sname:
                tasks = targs.get("tasks")
                n = targs.get("n")
                count = len(tasks) if isinstance(tasks, list) else (n if isinstance(n, int) and n > 0 else 1)
                brief = clean(targs.get("brief") or "Swarm worker", 40)
                emit_subagent(["start", "swarm:" + sname, sname, "{} workers: {}".format(count, brief)])
            elif act == "kill" and sname:
                emit_subagent(["stop", "swarm:" + sname, "idle"])
        elif tname == "run_workflow":
            wdesc = clean(targs.get("Description") or "Workflow", 36)
            emit_subagent(["start", str(tc.get("id") or "workflow"), wdesc, "Running the workflow"])
            emit_status("working", "Workflow: " + wdesc)
        elif tname:
            emit_status("working", summarize_tool(tname, targs))
        if tname == "run_command":
            output = payload.get("output") or tc.get("result") or ""
            set_user_vars(extract_enrichments(str(targs.get("CommandLine") or ""), str(output)[:256 * 1024]))
        return {}
    if ev == "Stop":
        reason = str(payload.get("terminationReason") or "")
        err = str(payload.get("error") or "")
        if reason == "ERROR" or err:
            emit_status("error", err or "The agent stopped with an error")
        elif reason == "USER_CANCELED":
            emit_subagent(["finish-all", "idle"])
            emit_status("idle")
        elif payload.get("fullyIdle") is False:
            emit_status("working", "Waiting for subagents")
        else:
            emit_subagent(["finish-all", "done", "Done"])
            emit_status("done", "Ready for review")
        return {"decision": "stop"}
    return {}


def handle_agy_subagent(payload, ev, conv_id, state):
    sub_id = conv_id or "subagent"
    roles = state.data.get("roles") if isinstance(state.data.get("roles"), dict) else {}
    sub_name = roles.get(sub_id) or ""
    # Sent after the lock goes: aglow run can take seconds, and the other
    # hooks of the pane wait for the lock.
    stopped = None
    if not sub_name:
        # The role that the root gave with invoke_subagent, in the order of the calls.
        pending = state.data.get("pending_roles") if isinstance(state.data.get("pending_roles"), list) else []
        if pending:
            claimed = pending.pop(0)
            if isinstance(claimed, dict):
                sub_name = str(claimed.get("role") or "")
                old_sid = str(claimed.get("sid") or "")
                if old_sid and old_sid != sub_id:
                    stopped = old_sid
            if sub_name:
                roles[sub_id] = sub_name
                state.data["roles"] = dict(list(roles.items())[-64:])
            state.data["pending_roles"] = pending
            state.save()
    state.close()
    if stopped:
        emit_subagent(["stop", stopped, "idle"])
    sub_name = clean(sub_name or payload.get("role") or payload.get("agentName") or "sub-" + sub_id[:6], 36)
    if ev == "PreInvocation":
        emit_subagent(["update", sub_id, "working", "--name", sub_name, "Thinking…"])
        return {"injectSteps": [], "terminationBehavior": ""}
    if ev == "PostToolUse":
        tc = payload.get("toolCall") if isinstance(payload.get("toolCall"), dict) else {}
        tname = str(tc.get("name") or "")
        if tname:
            emit_subagent(["update", sub_id, "working", "--name", sub_name, summarize_tool(tname, tc.get("args"))])
        return {}
    if ev == "Stop":
        reason = str(payload.get("terminationReason") or "")
        err = str(payload.get("error") or "")
        if reason == "ERROR" or err:
            emit_subagent(["stop", sub_id, "error", clean(err or "Subagent error", 80)])
        elif reason == "USER_CANCELED":
            emit_subagent(["stop", sub_id, "idle"])
        else:
            emit_subagent(["stop", sub_id, "done", "Done"])
        return {"decision": "stop"}
    return {}


# --- Claude Code ---------------------------------------------------------------


def claude_subagent_name(payload, aid, atype):
    direct = clean(payload.get("description") or "", 48)
    if direct:
        return direct
    candidates = []
    for key in ("agent_transcript_path", "transcript_path"):
        tp = str(payload.get(key) or "").strip()
        if tp.endswith(".jsonl") and os.path.isabs(tp):
            stem = tp[:-6]
            if aid and stem.endswith("/agent-" + aid):
                candidates.append(stem + ".meta.json")
            elif aid:
                candidates.append(stem + "/subagents/agent-" + aid + ".meta.json")
    for meta_path in candidates:
        try:
            with open(meta_path, "rb") as f:
                meta = json.loads(f.read(64 * 1024))
        except (OSError, ValueError):
            continue
        if isinstance(meta, dict):
            desc = clean(meta.get("description") or "", 48)
            if desc:
                return desc
    return atype or aid or "subagent"


def handle_claude(payload):
    event = str(payload.get("hook_event_name") or "")
    agent_id = str(payload.get("agent_id") or "").strip()
    agent_type = clean(payload.get("agent_type") or "", 36)
    label = claude_subagent_name(payload, agent_id, agent_type) if agent_id else ""
    tool_name = str(payload.get("tool_name") or "")
    tool_input = payload.get("tool_input")

    def subagent_update(state, text):
        cmd = ["update", agent_id, state]
        if label:
            cmd += ["--name", label]
        emit_subagent(cmd + [text])

    if event == "SubagentStart":
        emit_subagent(["start", agent_id or "subagent", label or "subagent", "Starting…"])
    elif event == "SubagentStop":
        summary = clean(payload.get("last_assistant_message") or "", 48) or "Done"
        emit_subagent(["stop", agent_id or "subagent", "done", summary])
    elif event == "UserPromptSubmit":
        emit_subagent(["clear-finished"])
        set_user_vars(agent_name_var())
        emit_status("working", "Thinking…")
    elif event == "PreToolUse" and tool_name:
        if agent_id:
            subagent_update("working", summarize_tool(tool_name, tool_input))
        else:
            emit_status("working", summarize_tool(tool_name, tool_input))
    elif event == "PermissionRequest":
        detail = "Allow " + summarize_tool(tool_name, tool_input) if tool_name else "Needs approval"
        if agent_id:
            subagent_update("blocked", detail)
        else:
            emit_status("blocked", detail, permission=True)
    elif event == "PostToolUse" and tool_name:
        # After an approval the agent works again: the pane leaves blocked.
        if agent_id:
            subagent_update("working", summarize_tool(tool_name, tool_input))
        else:
            emit_status("working", summarize_tool(tool_name, tool_input))
        if tool_name in ("Bash", "mcp__afterglow__run", "mcp__afterglow__wait"):
            resp = payload.get("tool_response")
            if isinstance(resp, dict):
                output = "\n".join(str(resp.get(k) or "") for k in ("stdout", "stderr", "content"))
            else:
                output = resp if isinstance(resp, str) else ""
            command = str(tool_input.get("command") or "") if isinstance(tool_input, dict) else ""
            set_user_vars(extract_enrichments(command, output[:256 * 1024]))
    elif event == "Notification":
        # idle_prompt comes a while after Stop: the done state of Stop stays.
        ntype = str(payload.get("notification_type") or "")
        if ntype in ("permission_prompt", "elicitation_dialog"):
            emit_status("blocked", payload.get("message") or payload.get("title") or "Needs input", ntype == "permission_prompt")
    elif event == "Stop":
        if agent_id:
            emit_subagent(["stop", agent_id, "done", "Done"])
        else:
            emit_status("done", "Ready for review")


# --- SessionStart --------------------------------------------------------------

CARD_MAIN = """{header}
Use Afterglow (the `afterglow` MCP tools, `afterglow ctl` or `aglow`) instead of one-shot shell commands when it helps:
- Interactive programs (gdb, lldb, REPLs, psql, ssh, TUIs): MCP `open_pane`, `send`, `wait` and `read`, or `afterglow ctl split`, `send-text`, `wait` and `get-text`.
- Dev servers, build watchers and emulators: start them in their own pane and `wait` until they are ready. The logs stay, and the user can attach with `afterglow mux attach NAME`.
- Errors in other panes: `afterglow ctl ls` and `afterglow ctl get-text --pane N --last-output`.
- Screenshots and previews: MCP `screenshot`, `afterglow ctl screenshot FILE`, or `aglow run agent-fleet render-preview PATH_OR_URL`.
- Status for the Agent Fleet sidebar: `aglow run agent-fleet report STATE "MESSAGE"` (working, blocked, done or error), `afterglow ctl set-user-var agent_progress=2/5 agent_pr=#N agent_port=PORT`, and `aglow run agent-fleet subagent start|update|stop`.
Load the `afterglow-terminal` skill for terminal work with several steps."""

CARD_SUBAGENT = """{header}
You are a subagent in an Afterglow workspace that you share with other agents:
- With the `afterglow` MCP tools, open a tab of your own (`open_pane` with `where="tab"`), and do not write into panes that you did not open. Close only your own panes, and never pass `end_session=true`.
- Do not run `aglow run agent-fleet notify-done` or `report done`: they change the state of the parent's pane. The hooks report your state."""


def session_start(mode, payload):
    is_agy = mode == "--agy" or (mode == "auto" and "hookEventName" in payload)
    is_subagent = bool(payload.get("agent_id"))
    if is_agy and not is_subagent:
        conv_id = str(payload.get("conversationId") or "").strip()
        env_root = agy_env_root()
        # The event itself says whether a subagent starts. The stored root does
        # not: it can be the root of the session before this one.
        is_subagent = bool(payload.get("parentConversationId")) or bool(env_root and conv_id and conv_id != env_root)
        if not is_subagent and conv_id:
            with PaneState() as state:
                # A new root conversation starts a new state. The same root keeps its roles.
                if state.data.get("root_id") != conv_id:
                    state.data = {"root_id": conv_id}
                    state.save()

    parts = []
    if os.environ.get("AFTERGLOW_PANE_ID"):
        parts.append("pane=" + clean(os.environ["AFTERGLOW_PANE_ID"], 16))
    if os.environ.get("AFTERGLOW_SESSION"):
        parts.append("mux_session=" + clean(os.environ["AFTERGLOW_SESSION"], 64))
    if shutil.which("aglow"):
        parts.append("aglow=available")
    kind = "subagent" if is_subagent else "terminal"
    header = "Afterglow {} integration is active{}.".format(kind, " (" + ", ".join(parts) + ")" if parts else "")
    msg = (CARD_SUBAGENT if is_subagent else CARD_MAIN).format(header=header)
    if is_agy:
        print(json.dumps({"injectSteps": [{"systemMessage": {"systemMessage": msg}}]}))
    else:
        print(msg)


def read_payload():
    if sys.stdin is None or sys.stdin.isatty():
        return {}
    try:
        raw = sys.stdin.buffer.read(MAX_PAYLOAD)
        parsed = json.loads(raw.decode("utf-8", "replace")) if raw.strip() else {}
    except (OSError, ValueError):
        return {}
    return parsed if isinstance(parsed, dict) else {}


def main(argv):
    command = argv[1] if len(argv) > 1 else "hook"
    if command == "report":
        state = argv[2] if len(argv) > 2 else ""
        if state not in STATES:
            sys.stderr.write("usage: aglow-agent-hook.sh <working|blocked|done|error|idle> [MESSAGE...]\n")
            return 1
        set_user_vars(agent_name_var())
        emit_status(state, " ".join(argv[3:]))
        return 0
    if command == "session-start":
        mode = argv[2] if len(argv) > 2 else "auto"
        payload = read_payload()
        if not in_afterglow():
            if mode == "--agy":
                print("{}")
            return 0
        session_start(mode, payload)
        return 0
    payload = read_payload()
    if command == "agy" or "hookEventName" in payload:
        out = handle_agy(payload)
        print(json.dumps(out if out is not None else {}))
        return 0
    handle_claude(payload)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except Exception:  # noqa: BLE001 - a hook must never fail the agent's action
        if len(sys.argv) > 1 and sys.argv[1] == "agy":
            print("{}")
        sys.exit(0)
