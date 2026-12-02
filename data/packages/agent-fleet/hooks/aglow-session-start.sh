#!/usr/bin/env sh
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
#
# SessionStart hook for CLI coding agents (Claude Code, Antigravity `agy`, etc.).
# When running inside an Afterglow terminal, injects a concise capability card
# so agents automatically know when to prefer Afterglow MCP / `afterglow ctl` /
# `aglow` over one-shot Bash calls. Injects a scoped isolation card for
# subagents so they never clobber sibling panes or parent pane status.
# Zero output outside Afterglow.
#
# Usage:
#   aglow-session-start.sh          # auto-detects Claude Code vs Antigravity stdin JSON
#   aglow-session-start.sh --claude # plain-text stdout for Claude Code SessionStart
#   aglow-session-start.sh --agy    # JSON injectSteps stdout for Antigravity SessionStart

set -eu

MODE="${1:-auto}"

# Only inject context when running inside Afterglow (zero noise elsewhere).
IN_AFTERGLOW=0
if [ -n "${AFTERGLOW_PANE_ID:-}" ] || [ -n "${AFTERGLOW_SOCKET:-}" ] || [ "${TERM_PROGRAM:-}" = "afterglow" ]; then
    IN_AFTERGLOW=1
else
    case "${TERM:-}" in
        *afterglow*) IN_AFTERGLOW=1 ;;
    esac
fi

if [ "$IN_AFTERGLOW" -eq 0 ]; then
    if [ "$MODE" = "--agy" ]; then
        printf '{}\n'
    fi
    exit 0
fi

if command -v python3 >/dev/null 2>&1; then
    exec python3 -c '
import json
import os
import shutil
import sys

mode = sys.argv[1] if len(sys.argv) > 1 else "auto"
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

is_agy = mode == "--agy" or (mode == "auto" and "hookEventName" in payload)

pane_id = os.environ.get("AFTERGLOW_PANE_ID", "")
session = os.environ.get("AFTERGLOW_SESSION", "")
has_aglow = shutil.which("aglow") is not None


def detect_subagent() -> bool:
    if payload.get("agent_id"):
        return True
    if not is_agy:
        return False
    conv_id = str(payload.get("conversationId") or "").strip()
    if payload.get("parentConversationId"):
        return True
    root_from_env = ""
    meta_raw = os.environ.get("ANTIGRAVITY_SOURCE_METADATA", "")
    if meta_raw:
        try:
            meta = json.loads(meta_raw)
            if isinstance(meta, dict):
                root_from_env = str(meta.get("rootConversationId") or "").strip()
        except Exception:
            pass
    if root_from_env and conv_id and conv_id != root_from_env:
        return True
    if pane_id and conv_id:
        state_path = f"/tmp/aglow-agy-pane-{pane_id}.json"
        if not root_from_env or root_from_env == conv_id:
            try:
                tmp_path = f"{state_path}.{os.getpid()}"
                with open(tmp_path, "w") as f:
                    json.dump({"root_id": conv_id}, f)
                os.replace(tmp_path, state_path)
            except Exception:
                pass
    return False


is_subagent = detect_subagent()

env_parts = []
if pane_id:
    env_parts.append(f"pane={pane_id}")
if session:
    env_parts.append(f"mux_session={session}")
if has_aglow:
    env_parts.append("aglow=available")
joined = ", ".join(env_parts)

if is_subagent:
    header = f"Afterglow subagent integration active ({joined})." if env_parts else "Afterglow subagent integration active."
    msg = (
        f"{header}\n"
        "You are running as a child subagent sharing an Afterglow workspace:\n"
        "- If using `afterglow` MCP tools, open your own dedicated tab (`open_pane(where=\"tab\")`) rather than writing into existing panes, and close only panes you created (never pass `end_session=true`).\n"
        "- Do not call `aglow run agent-fleet notify-done` or `report done` on the parent pane; parent/subagent lifecycle hooks track your status automatically."
    )
else:
    header = f"Afterglow terminal integration active ({joined})." if env_parts else "Afterglow terminal integration active."
    msg = (
        f"{header}\n"
        "Prefer Afterglow (`afterglow` MCP tools or `afterglow ctl` / `aglow`) over one-shot Bash when it materially helps:\n"
        "- Interactive/stateful programs (gdb/lldb, REPLs, psql, ssh, TUIs): use `afterglow` MCP (`open_pane` -> `send` -> `wait` -> `read`) or `afterglow ctl split/send-text/wait/get-text`.\n"
        "- Long-running dev servers, build watchers, or emulators: start in a dedicated MCP/mux pane and `wait` for readiness so logs persist and the user can watch or attach from the Fleet sidebar (`afterglow mux attach NAME`).\n"
        "- Cross-pane debugging without copy-paste: inspect sibling panes with `afterglow ctl ls` and `afterglow ctl get-text --pane N --last-output`.\n"
        "- Visual verification & inline previews: use MCP `screenshot` / `afterglow ctl screenshot`, or pop images/URLs inline with `aglow run agent-fleet render-preview <path-or-url>`.\n"
        "- Fleet status & subagents: report milestones/PRs/ports via `aglow run agent-fleet report <working|blocked|done|error> \"<msg>\"`, `afterglow ctl set-user-var agent_progress=2/5 agent_pr=#N agent_port=PORT`, and `aglow run agent-fleet subagent <start|update|stop>`.\n"
        "Load the `afterglow-terminal` skill when executing multi-step terminal workflows."
    )

if is_agy:
    print(json.dumps({"injectSteps": [{"systemMessage": {"systemMessage": msg}}]}))
else:
    print(msg)
' "$MODE"
fi

# Minimal POSIX fallback if python3 is unavailable
if [ "$MODE" = "--agy" ]; then
    printf '{}\n'
    exit 0
fi
printf 'Afterglow terminal integration active (pane=%s). Use `afterglow` MCP / `afterglow ctl` / `aglow` for interactive TUIs, persistent dev servers, sibling pane logs, and visual previews (see the `afterglow-terminal` skill).\n' "${AFTERGLOW_PANE_ID:-none}"
