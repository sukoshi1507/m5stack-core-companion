#!/usr/bin/env python3
"""Claude Code hook -> Core Companion bridge.

Reads a Claude Code hook JSON object on stdin and POSTs a short card to the
running companion-bridge HTTP API. Always exits 0 so it can never block or
fail a Claude Code hook.

Example ~/.claude/settings.json:
{
  "hooks": {
    "Notification": [{"matcher": "", "hooks": [{"type": "command", "command": "python3 /ABS/PATH/notify_hook.py"}]}],
    "Stop": [{"hooks": [{"type": "command", "command": "python3 /ABS/PATH/notify_hook.py --event Stop"}]}]
  }
}
"""
from __future__ import annotations

import argparse
import json
import sys
import urllib.request


def _extract(data: dict, event_override: str | None) -> dict:
    event = event_override or str(data.get("hook_event_name") or data.get("event") or "Claude")
    message = data.get("message") or data.get("prompt") or data.get("text") or ""
    title = data.get("title")
    if not title:
        if event == "Stop":
            title = "Claude - termine"
        elif event == "Notification":
            title = "Claude - notification"
        else:
            title = f"Claude - {event}"

    if not message:
        tool = data.get("tool_name")
        message = f"Outil: {tool}" if tool else f"Evenement: {event}"

    level = "info"
    low = event.lower()
    if "stop" in low or "done" in low or "complete" in low:
        level = "ok"
    elif "error" in low or "fail" in low:
        level = "error"

    return {
        "source": "claude",
        "title": str(title)[:60],
        "subtitle": "Claude Code",
        "body": str(message),
        "level": level,
        "footer": f"Claude - {event}",
        "ttl": 900,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--endpoint", default="http://127.0.0.1:8765")
    parser.add_argument("--event", default=None, help="override hook event name")
    args = parser.parse_args()

    raw = sys.stdin.read().strip()
    try:
        data = json.loads(raw) if raw else {}
    except json.JSONDecodeError:
        data = {"message": raw}
    if not isinstance(data, dict):
        data = {"message": str(data)}

    payload = _extract(data, args.event)
    url = args.endpoint.rstrip("/") + "/notify"
    request = urllib.request.Request(
        url,
        data=json.dumps(payload, ensure_ascii=False).encode("utf-8"),
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    try:
        with urllib.request.urlopen(request, timeout=2) as response:  # noqa: S310 (local API)
            response.read()
    except Exception as exc:
        print(f"core-companion: bridge unreachable: {exc}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
