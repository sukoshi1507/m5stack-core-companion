"""Command line entry point: run, notify, clear, doctor."""
from __future__ import annotations

import argparse
import importlib.util
import json
import logging
import os
import signal
import sys
import threading
import urllib.error
import urllib.request

from .bridge import Bridge
from .config import load_config, resolve_config_path
from .serial_link import PrintLink, SerialLink

LOG = logging.getLogger("companion_bridge")


def _endpoint(config: dict, override: str | None = None) -> str:
    if override:
        return override.rstrip("/")
    http_cfg = config.get("http", {})
    host = str(http_cfg.get("host", "127.0.0.1"))
    if host in ("0.0.0.0", "::"):
        host = "127.0.0.1"
    return f"http://{host}:{int(http_cfg.get('port', 8765))}"


def _post_json(url: str, payload: dict, timeout: float = 5.0) -> tuple[int, dict]:
    body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    request = urllib.request.Request(
        url,
        data=body,
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    try:
        with urllib.request.urlopen(request, timeout=timeout) as response:  # noqa: S310 (local API)
            raw = response.read().decode("utf-8", "replace")
            return response.status, json.loads(raw) if raw else {}
    except urllib.error.HTTPError as exc:
        raw = exc.read().decode("utf-8", "replace")
        try:
            data = json.loads(raw) if raw else {}
        except json.JSONDecodeError:
            data = {"ok": False, "error": raw}
        return exc.code, data


def _get_json(url: str, timeout: float = 2.0) -> tuple[int, dict] | None:
    try:
        with urllib.request.urlopen(url, timeout=timeout) as response:  # noqa: S310 (local API)
            raw = response.read().decode("utf-8", "replace")
            return response.status, json.loads(raw) if raw else {}
    except Exception:
        return None


def cmd_run(args, config: dict) -> int:
    if getattr(args, "port", None):
        config["port"] = args.port
    if getattr(args, "no_http", False):
        config.setdefault("http", {})["enabled"] = False
    if getattr(args, "http_port", None) is not None:
        config.setdefault("http", {})["port"] = int(args.http_port)

    bridge = Bridge(config, logger=LOG)
    if getattr(args, "simulate", False):
        link = PrintLink(on_connect=bridge.enqueue_connected, out=lambda line: print(line, flush=True))
        LOG.info("simulation mode: no serial port will be opened")
    else:
        link = SerialLink(
            port=str(config["port"]),
            baudrate=int(config.get("baudrate", 115200)),
            on_message=bridge.enqueue_message,
            on_connect=bridge.enqueue_connected,
            logger=LOG,
            reconnect_seconds=float(config.get("serial", {}).get("reconnect_seconds", 1.0)),
        )
    bridge.set_link(link)

    previous_handlers = {}
    if threading.current_thread() is threading.main_thread():
        for sig in (signal.SIGINT, signal.SIGTERM):
            previous_handlers[sig] = signal.getsignal(sig)
            signal.signal(sig, lambda *_args: bridge.request_stop())

    try:
        bridge.run()
    except KeyboardInterrupt:
        pass
    finally:
        if threading.current_thread() is threading.main_thread():
            for sig, handler in previous_handlers.items():
                signal.signal(sig, handler)
    return 0


def cmd_notify(args, config: dict) -> int:
    payload = {
        "source": args.source,
        "title": args.title,
        "body": args.body or "",
        "level": args.level,
    }
    if args.subtitle:
        payload["subtitle"] = args.subtitle
    if args.ttl is not None:
        payload["ttl"] = args.ttl
    if args.id:
        payload["id"] = args.id
    url = _endpoint(config, args.endpoint) + "/notify"
    try:
        status, data = _post_json(url, payload)
    except (urllib.error.URLError, OSError) as exc:
        print(f"bridge unreachable at {url}: {exc}", file=sys.stderr)
        return 1
    print(json.dumps(data, ensure_ascii=False))
    return 0 if 200 <= status < 300 else 1


def cmd_clear(args, config: dict) -> int:
    payload = {"id": args.id} if args.id else {"latest": True}
    url = _endpoint(config, args.endpoint) + "/clear"
    try:
        status, data = _post_json(url, payload)
    except (urllib.error.URLError, OSError) as exc:
        print(f"bridge unreachable at {url}: {exc}", file=sys.stderr)
        return 1
    print(json.dumps(data, ensure_ascii=False))
    return 0 if 200 <= status < 300 else 1


def cmd_doctor(args, config: dict) -> int:
    config_path = resolve_config_path(args.config)
    endpoint = _endpoint(config)
    port = str(config.get("port", "/dev/ttyACM0"))
    has_pyserial = importlib.util.find_spec("serial") is not None
    health = _get_json(endpoint + "/health")
    providers = [
        name
        for name in ("status", "weather", "news")
        if config.get(name, {}).get("enabled", True)
    ]

    print(f"config        : {config_path if config_path else '(defaults)'}")
    print(f"serial port   : {port} ({'present' if os.path.exists(port) else 'absent'})")
    print(f"pyserial      : {'installed' if has_pyserial else 'MISSING (pip install pyserial)'}")
    print(f"providers     : {', '.join(providers) if providers else '(none)'}")
    if health and health[0] == 200:
        print(f"http API      : {endpoint} ({json.dumps(health[1], ensure_ascii=False)})")
    else:
        print(f"http API      : {endpoint} (not running)")
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="companion-bridge",
        description="Host bridge for the M5Stack Core USB companion (display, buttons, LEDs).",
    )
    parser.add_argument("--config", help="path to config.json (default: ~/.config/m5stack-core-companion/config.json)")
    parser.add_argument("--log-level", default="INFO", help="DEBUG, INFO, WARNING, ERROR (default: INFO)")
    sub = parser.add_subparsers(dest="command")

    run_p = sub.add_parser("run", help="run the bridge (default)")
    run_p.add_argument("--port", help="serial port override (e.g. /dev/ttyACM0)")
    run_p.add_argument("--simulate", action="store_true", help="do not open serial; print NDJSON frames instead")
    run_p.add_argument("--no-http", action="store_true", help="disable the local HTTP control API")
    run_p.add_argument("--http-port", type=int, help="override HTTP API port")
    run_p.set_defaults(func=cmd_run)

    notify_p = sub.add_parser("notify", help="push an agent/notification card to a running bridge")
    notify_p.add_argument("--source", default="agent", help="opencode, claude, or any label")
    notify_p.add_argument("--title", required=True)
    notify_p.add_argument("--body", default="")
    notify_p.add_argument("--subtitle", default="")
    notify_p.add_argument("--level", choices=("info", "ok", "warn", "error"), default="info")
    notify_p.add_argument("--ttl", type=float, default=None, help="card TTL in seconds")
    notify_p.add_argument("--id", help="card id (default: source)")
    notify_p.add_argument("--endpoint", help="HTTP API base URL override")
    notify_p.set_defaults(func=cmd_notify)

    clear_p = sub.add_parser("clear", help="clear the newest card, or a specific card id")
    clear_p.add_argument("--id", help="card id to remove")
    clear_p.add_argument("--endpoint", help="HTTP API base URL override")
    clear_p.set_defaults(func=cmd_clear)

    doctor_p = sub.add_parser("doctor", help="check config, serial port presence and HTTP API")
    doctor_p.set_defaults(func=cmd_doctor)
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    logging.basicConfig(
        level=getattr(logging, str(args.log_level).upper(), logging.INFO),
        format="%(asctime)s %(levelname)s %(name)s: %(message)s",
        datefmt="%H:%M:%S",
        stream=sys.stderr,
    )
    try:
        config = load_config(args.config)
    except (OSError, ValueError, json.JSONDecodeError) as exc:
        print(f"configuration error: {exc}", file=sys.stderr)
        return 2

    if args.command is None:
        args.command = "run"
        args.func = cmd_run
        args.port = None
        args.simulate = False
        args.no_http = False
        args.http_port = None
    return int(args.func(args, config))


if __name__ == "__main__":
    raise SystemExit(main())
