"""Local HTTP control API: lets OpenCode, Claude hooks or scripts push cards."""
from __future__ import annotations

import hmac
import json
import logging
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlsplit

from .store import CardStore

MAX_BODY_BYTES = 32768
MAX_EVENT_BYTES = 2048


class _Handler(BaseHTTPRequestHandler):
    server_version = "CoreCompanion/0.1"

    def log_message(self, fmt, *args):  # noqa: A003
        logger = getattr(self.server, "logger", None)
        if logger:
            logger.debug("http: " + fmt, *args)

    @property
    def _owner(self) -> "ControlServer":
        return self.server.owner  # type: ignore[attr-defined]

    def _send_json(self, code: int, payload: dict) -> None:
        body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def _read_payload(self) -> dict | None:
        try:
            length = int(self.headers.get("Content-Length") or "0")
        except ValueError:
            self._send_json(400, {"ok": False, "error": "invalid Content-Length"})
            return None
        if length < 0 or length > MAX_BODY_BYTES:
            self._send_json(413, {"ok": False, "error": "payload too large"})
            return None
        raw = self.rfile.read(length) if length else b"{}"
        try:
            payload = json.loads(raw.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError) as exc:
            self._send_json(400, {"ok": False, "error": f"invalid JSON: {exc}"})
            return None
        if not isinstance(payload, dict):
            self._send_json(400, {"ok": False, "error": "JSON object expected"})
            return None
        return payload

    def do_GET(self):  # noqa: N802
        path = urlsplit(self.path).path
        if path == "/health":
            owner = self._owner
            self._send_json(
                200,
                {
                    "ok": True,
                    "service": "m5stack-core-companion",
                    "cards": owner.store.count(),
                },
            )
            return
        self._send_json(404, {"ok": False, "error": "not found"})

    def do_POST(self):  # noqa: N802
        path = urlsplit(self.path).path
        owner = self._owner
        payload = self._read_payload()
        if payload is None:
            return

        if path == "/notify":
            try:
                card = owner.store.put(payload)
            except ValueError as exc:
                self._send_json(400, {"ok": False, "error": str(exc)})
                return
            owner.notify_changed()
            self._send_json(200, {"ok": True, "id": card.id})
            return

        if path == "/clear":
            card_id = payload.get("id")
            if card_id is None or payload.get("latest") is True:
                removed = owner.store.clear_latest()
            else:
                removed = str(card_id) if owner.store.remove(str(card_id)) else None
            owner.notify_changed()
            self._send_json(200, {"ok": True, "removed": removed})
            return

        self._send_json(404, {"ok": False, "error": "not found"})


class ControlServer:
    """Threaded HTTP server bound to localhost by default."""

    def __init__(
        self,
        store: CardStore,
        host: str = "127.0.0.1",
        port: int = 8765,
        on_change=None,
        logger: logging.Logger | None = None,
    ):
        self.store = store
        self.host = host
        self.port = int(port)
        self.on_change = on_change
        self.logger = logger
        self._httpd: ThreadingHTTPServer | None = None
        self._thread: threading.Thread | None = None

    def notify_changed(self) -> None:
        if self.on_change is not None:
            try:
                self.on_change()
            except Exception:  # pragma: no cover - defensive callback boundary
                if self.logger:
                    self.logger.exception("on_change callback failed")

    def start(self) -> int:
        httpd = ThreadingHTTPServer((self.host, self.port), _Handler)
        httpd.daemon_threads = True
        httpd.owner = self  # type: ignore[attr-defined]
        httpd.logger = self.logger  # type: ignore[attr-defined]
        self._httpd = httpd
        self.port = int(httpd.server_address[1])
        self._thread = threading.Thread(target=httpd.serve_forever, name="companion-http", daemon=True)
        self._thread.start()
        if self.logger:
            self.logger.info("HTTP control API on http://%s:%d", self.host, self.port)
        return self.port

    def stop(self) -> None:
        httpd, self._httpd = self._httpd, None
        if httpd is not None:
            httpd.shutdown()
            httpd.server_close()
        thread, self._thread = self._thread, None
        if thread is not None:
            thread.join(timeout=2.0)


class _DeviceHandler(BaseHTTPRequestHandler):
    """LAN API polled by the ESP32 firmware (Wi-Fi transport)."""

    server_version = "CoreCompanionDevice/0.1"

    def log_message(self, fmt, *args):  # noqa: A003
        logger = getattr(self.server, "logger", None)
        if logger:
            logger.debug("device-http: " + fmt, *args)

    @property
    def _owner(self) -> "DeviceServer":
        return self.server.owner  # type: ignore[attr-defined]

    def _send(self, code: int, body: bytes = b"", content_type: str = "application/json") -> None:
        self.send_response(code)
        if code != 204:
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        if body and code != 204:
            self.wfile.write(body)

    def _send_json(self, code: int, payload: dict) -> None:
        self._send(code, json.dumps(payload, ensure_ascii=True, separators=(",", ":")).encode("ascii"))

    def _authorized(self) -> bool:
        token = self._owner.token
        if not token:
            return True
        supplied = self.headers.get("X-Companion-Token", "")
        if hmac.compare_digest(supplied.encode("utf-8"), token.encode("utf-8")):
            return True
        self._send_json(401, {"ok": False, "error": "bad token"})
        return False

    def do_GET(self):  # noqa: N802
        parsed = urlsplit(self.path)
        if parsed.path == "/health":
            self._send_json(200, {"ok": True, "service": "m5stack-core-companion-device"})
            return
        if parsed.path != "/state":
            self._send_json(404, {"ok": False, "error": "not found"})
            return
        if not self._authorized():
            return
        state = self._owner.state_provider()
        if not isinstance(state, dict):
            self._send_json(503, {"ok": False, "error": "state not ready"})
            return
        query = parse_qs(parsed.query)
        seq_raw = (query.get("seq") or [None])[0]
        try:
            if seq_raw is not None and int(seq_raw) == int(state.get("seq", -1)):
                self._send(204)
                return
        except (TypeError, ValueError):
            pass
        body = json.dumps(state, ensure_ascii=True, separators=(",", ":")).encode("ascii")
        if len(body) > MAX_BODY_BYTES:
            self._send_json(500, {"ok": False, "error": "state too large"})
            return
        self._send(200, body)

    def do_POST(self):  # noqa: N802
        path = urlsplit(self.path).path
        if path != "/event":
            self._send_json(404, {"ok": False, "error": "not found"})
            return
        if not self._authorized():
            return
        try:
            length = int(self.headers.get("Content-Length") or "0")
        except ValueError:
            self._send_json(400, {"ok": False, "error": "invalid Content-Length"})
            return
        if length <= 0 or length > MAX_EVENT_BYTES:
            self._send_json(413, {"ok": False, "error": "event too large"})
            return
        try:
            payload = json.loads(self.rfile.read(length).decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError) as exc:
            self._send_json(400, {"ok": False, "error": f"invalid JSON: {exc}"})
            return
        if not isinstance(payload, dict) or payload.get("type") != "event":
            self._send_json(400, {"ok": False, "error": "event object expected"})
            return
        self._owner.on_event(payload)
        self._send_json(200, {"ok": True})


class DeviceServer:
    """HTTP endpoint for the Wi-Fi display: read state, post button events."""

    def __init__(
        self,
        state_provider,
        on_event,
        *,
        host: str = "0.0.0.0",
        port: int = 8766,
        token: str = "",
        logger: logging.Logger | None = None,
    ):
        self.state_provider = state_provider
        self.on_event = on_event
        self.host = host
        self.port = int(port)
        self.token = str(token or "")
        self.logger = logger
        self._httpd: ThreadingHTTPServer | None = None
        self._thread: threading.Thread | None = None

    def start(self) -> int:
        httpd = ThreadingHTTPServer((self.host, self.port), _DeviceHandler)
        httpd.daemon_threads = True
        httpd.owner = self  # type: ignore[attr-defined]
        httpd.logger = self.logger  # type: ignore[attr-defined]
        self._httpd = httpd
        self.port = int(httpd.server_address[1])
        self._thread = threading.Thread(target=httpd.serve_forever, name="companion-device-http", daemon=True)
        self._thread.start()
        if self.logger:
            self.logger.info("Device HTTP API on http://%s:%d", self.host, self.port)
        return self.port

    def stop(self) -> None:
        httpd, self._httpd = self._httpd, None
        if httpd is not None:
            httpd.shutdown()
            httpd.server_close()
        thread, self._thread = self._thread, None
        if thread is not None:
            thread.join(timeout=2.0)
