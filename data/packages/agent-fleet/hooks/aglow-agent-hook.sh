#!/usr/bin/env sh
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Lifecycle hook adapter for CLI coding agents (Claude Code, Antigravity `agy`,
# Codex, OpenCode, Aider, etc.) with first-class subagent & swarm tracking.
#
# Supports two invocation styles:
#   1. Explicit CLI state:
#        aglow-agent-hook.sh <working|blocked|done|error|idle> [MESSAGE...]
#      (If Claude Code / Antigravity JSON is also present on stdin, enriches
#      the message with active tool/command/notification details, routes
#      subagent events cleanly, and extracts PR numbers / localhost ports into
#      OSC 1337 user vars automatically.)
#   2. Automatic hook JSON mode:
#        aglow-agent-hook.sh --hook
#        aglow-agent-hook.sh --agy
#
# Environment variables (optional):
#   AFTERGLOW_AGENT_NAME  Display name shown in the Fleet Sidebar and Pane Header.

set -eu

MODE=""
ARG_STATE=""
ARG_MSG=""

case "${1:-}" in
    --hook|--agy)
        MODE="$1"
        shift
        ;;
    "")
        MODE="--hook"
        ;;
    *)
        ARG_STATE="$1"
        shift 2>/dev/null || true
        ARG_MSG="$*"
        ;;
esac

if command -v python3 >/dev/null 2>&1; then
    exec python3 -c '
import base64
import json
import os
import re
import shutil
import subprocess
import sys

mode = sys.argv[1]
arg_state = sys.argv[2]
arg_msg = sys.argv[3]

raw = ""
if not sys.stdin.isatty():
    try:
        raw = sys.stdin.read()
    except Exception:
        raw = ""

payload = {}
if raw.strip():
    try:
        parsed = json.loads(raw)
        if isinstance(parsed, dict):
            payload = parsed
    except Exception:
        payload = {}

is_agy = mode == "--agy" or ("hookEventName" in payload)
in_afterglow = bool(
    os.environ.get("AFTERGLOW_PANE_ID")
    or os.environ.get("AFTERGLOW_SOCKET")
    or os.environ.get("TERM_PROGRAM") == "afterglow"
    or "afterglow" in os.environ.get("TERM", "").lower()
    or os.environ.get("AFTERGLOW_FORCE_OSC") == "1"
)


def finish(agy_out=None):
    if is_agy:
        print(json.dumps(agy_out if agy_out is not None else {}))
    sys.exit(0)


def sanitize(text: str, limit: int = 96) -> str:
    clean = re.sub(r"[\x00-\x1f\x7f]+", " ", text or "").strip()
    if len(clean) > limit:
        return clean[: limit - 1] + "…"
    return clean


def short_path(p: str) -> str:
    if not p:
        return ""
    return os.path.basename(p.rstrip("/")) or p


def summarize_tool(name: str, tool_input) -> str:
    if not isinstance(tool_input, dict):
        return name
    low = name.lower()
    if low in ("bash", "run_command"):
        cmd = str(tool_input.get("command") or tool_input.get("CommandLine") or "").strip()
        summary = str(tool_input.get("toolSummary") or tool_input.get("description") or "").strip()
        if summary:
            return sanitize(summary, 48)
        if cmd:
            first_line = cmd.splitlines()[0].strip()
            return f"Bash: {sanitize(first_line, 40)}"
    if low in ("edit", "write", "read", "multiedit", "edit_file", "write_file", "read_file", "replace_file_content", "multi_replace_file_content"):
        path = str(tool_input.get("file_path") or tool_input.get("Path") or tool_input.get("TargetFile") or tool_input.get("path") or "")
        if path:
            return f"{name}: {short_path(path)}"
    if low.startswith("mcp__afterglow__"):
        return f"Afterglow: {name[16:]}"
    if low in ("grep", "glob", "search_web"):
        pat = str(tool_input.get("pattern") or tool_input.get("query") or "")
        if pat:
            return f"{name}: {sanitize(pat, 36)}"
    if low in ("agent", "task", "invoke_subagent"):
        desc = str(tool_input.get("Role") or tool_input.get("description") or tool_input.get("subagent_type") or tool_input.get("TypeName") or "")
        if desc:
            return f"Subagent: {sanitize(desc, 36)}"
    return name


def set_user_vars(pairs: dict):
    if not pairs or not in_afterglow:
        return
    try:
        if os.access("/dev/tty", os.W_OK):
            with open("/dev/tty", "wb", buffering=0) as tty:
                for k, v in pairs.items():
                    b64 = base64.b64encode(v.encode("utf-8")).decode("ascii")
                    tty.write(f"\x1b]1337;SetUserVar={k}={b64}\x07".encode("ascii"))
    except Exception:
        pass
    if os.environ.get("AFTERGLOW_PANE_ID") and shutil.which("afterglow"):
        args = ["afterglow", "ctl", "set-user-var"] + [f"{k}={v}" for k, v in pairs.items()]
        try:
            subprocess.run(args, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=2, check=False)
        except Exception:
            pass


def emit_status(state: str, message: str):
    if not in_afterglow:
        return
    safe_msg = sanitize(message, 120)
    try:
        if os.access("/dev/tty", os.W_OK):
            with open("/dev/tty", "wb", buffering=0) as tty:
                tty.write(f"\x1b]7501;state={state};text={safe_msg}\x07".encode("utf-8"))
                agent_name = os.environ.get("AFTERGLOW_AGENT_NAME", "")
                if agent_name:
                    b64 = base64.b64encode(agent_name.encode("utf-8")).decode("ascii")
                    tty.write(f"\x1b]1337;SetUserVar=agent_name={b64}\x07".encode("ascii"))
    except Exception:
        pass

    if os.environ.get("AFTERGLOW_PANE_ID") and shutil.which("aglow"):
        cmd = ["aglow", "run", "agent-fleet", "report", state]
        if safe_msg:
            cmd.append(safe_msg)
        try:
            subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=2, check=False)
        except Exception:
            pass


def emit_subagent(args: list):
    if not in_afterglow:
        return
    if os.environ.get("AFTERGLOW_PANE_ID") and shutil.which("aglow"):
        cmd = ["aglow", "run", "agent-fleet", "subagent"] + [str(a) for a in args]
        try:
            subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=2, check=False)
        except Exception:
            pass


def extract_enrichments(blob: str) -> dict:
    vars_out = {}
    if not blob:
        return vars_out
    pr_match = re.search(r"https?://github\.com/[^/\s]+/[^/\s]+/pull/(\d+)", blob)
    if not pr_match:
        pr_match = re.search(r"https?://gitlab\.[^/\s]+/.+/-/merge_requests/(\d+)", blob)
    if pr_match:
        vars_out["agent_pr"] = f"#{pr_match.group(1)}"
    port_match = re.search(r"(?:https?://(?:localhost|127\.0\.0\.1|0\.0\.0\.0):|listening on[^0-9]{0,20}:?)(\d{2,5})\b", blob, re.IGNORECASE)
    if port_match:
        port_num = int(port_match.group(1))
        if 80 <= port_num <= 65535:
            vars_out["agent_port"] = str(port_num)
    return vars_out


def agy_pane_state_path() -> str:
    pid = os.environ.get("AFTERGLOW_PANE_ID", "")
    return f"/tmp/aglow-agy-pane-{pid}.json" if pid else ""


def load_agy_pane_state() -> dict:
    path = agy_pane_state_path()
    if not path:
        return {}
    try:
        with open(path, "r") as f:
            data = json.load(f)
            if isinstance(data, dict):
                return data
    except Exception:
        pass
    return {}


def save_agy_pane_state(data: dict):
    path = agy_pane_state_path()
    if not path:
        return
    try:
        tmp_path = f"{path}.{os.getpid()}"
        with open(tmp_path, "w") as f:
            json.dump(data, f)
        os.replace(tmp_path, path)
    except Exception:
        pass


def agy_is_subagent(conv_id: str) -> bool:
    if payload.get("parentConversationId"):
        return True
    meta_raw = os.environ.get("ANTIGRAVITY_SOURCE_METADATA", "")
    if meta_raw:
        try:
            meta = json.loads(meta_raw)
            if isinstance(meta, dict):
                root_id = str(meta.get("rootConversationId") or "").strip()
                if root_id and conv_id and conv_id != root_id:
                    return True
        except Exception:
            pass
    if conv_id:
        st_data = load_agy_pane_state()
        root_id = str(st_data.get("root_id") or "").strip()
        if root_id and conv_id != root_id:
            return True
    return False


# Handle Antigravity lifecycle payloads (PreInvocation, PostToolUse, Stop) safely without touching PreToolUse decisions.
if is_agy:
    ev = str(payload.get("hookEventName") or "")
    conv_id = str(payload.get("conversationId") or "").strip()
    is_sub = agy_is_subagent(conv_id)

    if is_sub:
        sub_id = conv_id or "subagent"
        st_data = load_agy_pane_state()
        roles = st_data.get("roles") if isinstance(st_data.get("roles"), dict) else {}
        sub_name = roles.get(sub_id) or ""
        if not sub_name:
            pending = st_data.get("pending_roles") if isinstance(st_data.get("pending_roles"), list) else []
            if pending:
                claimed = pending.pop(0)
                if isinstance(claimed, dict):
                    sub_name = str(claimed.get("role") or "")
                    old_sid = str(claimed.get("sid") or "")
                    if old_sid and old_sid != sub_id:
                        emit_subagent(["stop", old_sid, "idle"])
                if sub_name:
                    roles[sub_id] = sub_name
                st_data["roles"] = roles
                st_data["pending_roles"] = pending
                save_agy_pane_state(st_data)
        sub_name = sanitize(str(sub_name or payload.get("role") or payload.get("agentName") or f"sub-{sub_id[:6]}"), 36)
        if ev == "PreInvocation":
            emit_subagent(["update", sub_id, "working", "--name", sub_name, "Thinking…"])
            finish({"injectSteps": [], "terminationBehavior": ""})
        elif ev == "PostToolUse":
            tc = payload.get("toolCall") if isinstance(payload.get("toolCall"), dict) else {}
            tname = str(tc.get("name") or "")
            targs = tc.get("args")
            if tname:
                emit_subagent(["update", sub_id, "working", "--name", sub_name, summarize_tool(tname, targs)])
            blob = json.dumps(tc) + " " + str(payload.get("error") or "")
            set_user_vars(extract_enrichments(blob))
            finish({})
        elif ev == "Stop":
            reason = str(payload.get("terminationReason") or "")
            err = str(payload.get("error") or "")
            if reason == "ERROR" or err:
                emit_subagent(["stop", sub_id, "error", sanitize(err or "Subagent error", 80)])
            elif reason == "USER_CANCELED":
                emit_subagent(["stop", sub_id, "idle"])
            else:
                emit_subagent(["stop", sub_id, "done", "Done"])
            finish({"decision": "stop"})
        finish({})

    # Root Antigravity conversation
    if conv_id:
        st_data = load_agy_pane_state()
        if not st_data.get("root_id"):
            st_data["root_id"] = conv_id
            save_agy_pane_state(st_data)

    if ev == "PreInvocation":
        inv = payload.get("invocationNum")
        if inv is None or inv == 1:
            emit_subagent(["clear-finished"])
            emit_status("working", "Thinking…")
        finish({"injectSteps": [], "terminationBehavior": ""})
    elif ev == "PostToolUse":
        tc = payload.get("toolCall") if isinstance(payload.get("toolCall"), dict) else {}
        tname = str(tc.get("name") or "")
        targs = tc.get("args") if isinstance(tc.get("args"), dict) else {}
        if tname == "invoke_subagent":
            role = sanitize(str(targs.get("Role") or targs.get("TypeName") or "Subagent"), 36)
            sub_type = sanitize(str(targs.get("TypeName") or "subagent"), 24)
            sid = str(tc.get("id") or f"sub:{role}")
            st_data = load_agy_pane_state()
            pending = st_data.get("pending_roles") if isinstance(st_data.get("pending_roles"), list) else []
            pending.append({"sid": sid, "role": role})
            st_data["pending_roles"] = pending[-16:]
            save_agy_pane_state(st_data)
            emit_subagent(["start", sid, role, f"Running ({sub_type})"])
            emit_status("working", f"Subagent: {role}")
        elif tname == "manage_subagents":
            act = str(targs.get("action") or "")
            if act == "kill_all":
                emit_subagent(["finish-all", "idle"])
            elif act == "kill":
                for cid in (targs.get("ConversationIds") or []):
                    emit_subagent(["stop", str(cid), "idle"])
        elif tname == "swarm":
            act = str(targs.get("action") or "")
            sname = sanitize(str(targs.get("name") or ""), 32)
            if act == "add" and sname:
                tasks = targs.get("tasks")
                n = targs.get("n")
                brief = sanitize(str(targs.get("brief") or "Swarm worker"), 48)
                if isinstance(tasks, list) and len(tasks) > 0:
                    for idx, task in enumerate(tasks[:20], 1):
                        emit_subagent(["start", f"swarm:{sname}-{idx}", f"{sname}-{idx}", sanitize(str(task), 48)])
                elif isinstance(n, int) and n > 1:
                    for idx in range(1, min(n, 20) + 1):
                        emit_subagent(["start", f"swarm:{sname}-{idx}", f"{sname}-{idx}", brief])
                else:
                    emit_subagent(["start", f"swarm:{sname}", sname, brief])
            elif act == "kill" and sname:
                emit_subagent(["stop", f"swarm:{sname}", "idle"])
        elif tname == "run_workflow":
            wdesc = sanitize(str(targs.get("Description") or "Workflow"), 36)
            emit_subagent(["start", str(tc.get("id") or "workflow"), wdesc, "Running workflow…"])
            emit_status("working", f"Workflow: {wdesc}")
        elif tname:
            emit_status("working", summarize_tool(tname, targs))
        blob = json.dumps(tc) + " " + str(payload.get("error") or "")
        set_user_vars(extract_enrichments(blob))
        finish({})
    elif ev == "Stop":
        reason = str(payload.get("terminationReason") or "")
        err = str(payload.get("error") or "")
        fully_idle = payload.get("fullyIdle")
        if reason == "ERROR" or err:
            emit_status("error", err or "Agent stopped with error")
        elif reason == "USER_CANCELED":
            emit_subagent(["finish-all", "idle"])
            emit_status("idle", "")
        elif fully_idle is False:
            emit_status("working", "Waiting on subagents…")
        else:
            emit_subagent(["finish-all", "done", "Done"])
            emit_status("done", "Ready for review")
        finish({"decision": "stop"})
    elif arg_state:
        emit_status(arg_state, arg_msg)
    finish({})

def resolve_claude_subagent_name(aid: str, atype: str) -> str:
    direct = sanitize(str(payload.get("description") or ""), 48)
    if direct:
        return direct
    candidates = []
    for key in ("agent_transcript_path", "transcript_path"):
        tp = str(payload.get(key) or "").strip()
        if tp.endswith(".jsonl"):
            stem = tp[:-6]
            if aid and stem.endswith(f"/agent-{aid}"):
                candidates.append(stem + ".meta.json")
            elif aid:
                candidates.append(f"{stem}/subagents/agent-{aid}.meta.json")
    for meta_path in candidates:
        try:
            with open(meta_path, "r") as f:
                meta = json.load(f)
                if isinstance(meta, dict):
                    desc = sanitize(str(meta.get("description") or ""), 48)
                    if desc:
                        return desc
        except Exception:
            pass
    return atype or aid or "subagent"


# Claude Code hook payload handling
event = str(payload.get("hook_event_name") or "")
agent_id = str(payload.get("agent_id") or "").strip()
agent_type = sanitize(str(payload.get("agent_type") or ""), 36)
agent_label = resolve_claude_subagent_name(agent_id, agent_type) if agent_id else ""

if event == "SubagentStart":
    sid = agent_id or "subagent"
    sname = agent_label or agent_type or "subagent"
    emit_subagent(["start", sid, sname, "Starting…"])
    finish()

if event == "SubagentStop":
    sid = agent_id or "subagent"
    summary = sanitize(str(payload.get("last_assistant_message") or ""), 48) or "Done"
    emit_subagent(["stop", sid, "done", summary])
    finish()

if event == "PostToolUse":
    tool_name = str(payload.get("tool_name") or "")
    resp = payload.get("tool_response")
    blob = ""
    if isinstance(resp, str):
        blob = resp
    elif isinstance(resp, dict):
        blob = str(resp.get("stdout") or "") + "\n" + str(resp.get("stderr") or "") + "\n" + str(resp.get("content") or "")
    elif isinstance(resp, list):
        blob = json.dumps(resp)
    if tool_name in ("Bash", "mcp__afterglow__run", "mcp__afterglow__wait", "mcp__afterglow__read") and blob:
        set_user_vars(extract_enrichments(blob))
    if agent_id and tool_name:
        cmd = ["update", agent_id, "working"]
        if agent_label:
            cmd += ["--name", agent_label]
        cmd.append(summarize_tool(tool_name, payload.get("tool_input")))
        emit_subagent(cmd)
    finish()

if event == "PreToolUse":
    tool_name = str(payload.get("tool_name") or "")
    tool_input = payload.get("tool_input")
    if agent_id and tool_name:
        cmd = ["update", agent_id, "working"]
        if agent_label:
            cmd += ["--name", agent_label]
        cmd.append(summarize_tool(tool_name, tool_input))
        emit_subagent(cmd)
    elif tool_name:
        emit_status("working", summarize_tool(tool_name, tool_input))
    finish()

if event == "PermissionRequest":
    tool_name = str(payload.get("tool_name") or "")
    tool_input = payload.get("tool_input")
    detail = summarize_tool(tool_name, tool_input) if tool_name else (arg_msg or "Needs approval")
    prompt_text = f"Allow {detail}" if tool_name else detail
    if agent_id:
        cmd = ["update", agent_id, "blocked"]
        if agent_label:
            cmd += ["--name", agent_label]
        cmd.append(prompt_text)
        emit_subagent(cmd)
    else:
        emit_status("blocked", prompt_text)
    finish()

if event == "Notification":
    ntype = str(payload.get("notification_type") or "")
    nmsg = str(payload.get("message") or payload.get("title") or arg_msg or "Needs input")
    if ntype == "idle_prompt":
        emit_status("idle", "")
    else:
        emit_status(arg_state or "blocked", nmsg)
    finish()

if event == "UserPromptSubmit":
    emit_subagent(["clear-finished"])
    emit_status(arg_state or "working", arg_msg or "Thinking…")
    finish()

if event == "Stop":
    if agent_id:
        emit_subagent(["stop", agent_id, "done", "Done"])
    else:
        emit_status(arg_state or "done", arg_msg or "Ready for review")
    finish()

# Direct CLI invocation (explicit state argument)
if arg_state:
    emit_status(arg_state, arg_msg)
finish()
' "$MODE" "$ARG_STATE" "$ARG_MSG"
fi

# Minimal POSIX fallback when python3 is unavailable
if [ "$MODE" = "--agy" ]; then
    printf '{}\n'
    exit 0
fi
STATE="${ARG_STATE:-idle}"
MESSAGE="$ARG_MSG"
if [ -w /dev/tty ]; then
    SAFE_MSG=$(printf '%s' "$MESSAGE" | tr '\000-\037\177' ' ')
    printf '\033]7501;state=%s;text=%s\007' "$STATE" "$SAFE_MSG" > /dev/tty 2>/dev/null || true
    if [ -n "${AFTERGLOW_AGENT_NAME:-}" ]; then
        B64=$(printf '%s' "$AFTERGLOW_AGENT_NAME" | base64 | tr -d '\n')
        printf '\033]1337;SetUserVar=agent_name=%s\007' "$B64" > /dev/tty 2>/dev/null || true
    fi
fi
if [ -n "${AFTERGLOW_PANE_ID:-}" ] && command -v aglow >/dev/null 2>&1; then
    if [ -n "$MESSAGE" ]; then
        aglow run agent-fleet report "$STATE" "$MESSAGE" >/dev/null 2>&1 || true
    else
        aglow run agent-fleet report "$STATE" >/dev/null 2>&1 || true
    fi
fi
