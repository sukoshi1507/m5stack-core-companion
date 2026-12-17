"""USB serial link to the Core Companion device (newline-delimited JSON)."""
from __future__ import annotations

import json
import logging
import queue
import threading


class SerialLink:
    """Background reader with automatic reconnect; main loop writes messages."""

    def __init__(
        self,
        port: str,
        baudrate: int,
        on_message,
        on_connect=None,
        logger: logging.Logger | None = None,
        reconnect_seconds: float = 1.0,
    ):
        self.port = port
        self.baudrate = int(baudrate)
        self.on_message = on_message
        self.on_connect = on_connect
        self.logger = logger or logging.getLogger(__name__)
        self.reconnect_seconds = float(reconnect_seconds)
        self._stop = threading.Event()
        self._write_lock = threading.Lock()
        self._ser = None
        self._thread: threading.Thread | None = None
        self._last_error: str | None = None

    def start(self) -> None:
        if self._thread is not None and self._thread.is_alive():
            return
        self._stop.clear()
        self._thread = threading.Thread(target=self._run, name="companion-serial", daemon=True)
        self._thread.start()

    def _run(self) -> None:
        try:
            import serial  # pyserial
        except ImportError:
            self.logger.error("pyserial is not installed (pip install pyserial)")
            return

        while not self._stop.is_set():
            try:
                ser = serial.Serial(self.port, self.baudrate, timeout=0.2)
            except Exception as exc:  # serial.SerialException, OSError
                message = str(exc)
                if message != self._last_error:
                    self.logger.warning("serial %s unavailable: %s", self.port, message)
                    self._last_error = message
                self._stop.wait(self.reconnect_seconds)
                continue

            self._last_error = None
            with self._write_lock:
                self._ser = ser
            self.logger.info("serial connected: %s @ %d", self.port, self.baudrate)
            if self.on_connect is not None:
                try:
                    self.on_connect()
                except Exception:  # pragma: no cover - callback boundary
                    self.logger.exception("on_connect callback failed")

            try:
                while not self._stop.is_set():
                    try:
                        raw = ser.readline()
                    except Exception as exc:
                        if not self._stop.is_set():
                            self.logger.warning("serial read error: %s", exc)
                        break
                    if not raw:
                        continue
                    line = raw.decode("utf-8", "replace").strip()
                    if not line:
                        continue
                    try:
                        message = json.loads(line)
                    except json.JSONDecodeError:
                        self.logger.debug("ignoring non-JSON serial line: %r", line[:120])
                        continue
                    if isinstance(message, dict):
                        try:
                            self.on_message(message)
                        except Exception:  # pragma: no cover - callback boundary
                            self.logger.exception("on_message callback failed")
            finally:
                with self._write_lock:
                    if self._ser is ser:
                        self._ser = None
                try:
                    ser.close()
                except Exception:
                    pass
                if not self._stop.is_set():
                    self.logger.warning("serial disconnected: %s", self.port)
                    self._stop.wait(self.reconnect_seconds)

    def send(self, message: dict) -> bool:
        data = (json.dumps(message, ensure_ascii=True, separators=(",", ":")) + "\n").encode("ascii")
        with self._write_lock:
            ser = self._ser
            if ser is None:
                return False
            try:
                ser.write(data)
                ser.flush()
                return True
            except Exception as exc:
                self.logger.warning("serial write error: %s", exc)
                return False

    def stop(self) -> None:
        self._stop.set()
        with self._write_lock:
            ser, self._ser = self._ser, None
        if ser is not None:
            try:
                ser.close()
            except Exception:
                pass
        thread, self._thread = self._thread, None
        if thread is not None and thread is not threading.current_thread():
            thread.join(timeout=2.0)


class PrintLink:
    """Simulation link: prints outgoing frames instead of opening a serial port."""

    def __init__(self, on_connect=None, out=print):
        self.on_connect = on_connect
        self.out = out
        self.sent: list[dict] = []

    def start(self) -> None:
        if self.on_connect is not None:
            self.on_connect()

    def send(self, message: dict) -> bool:
        self.sent.append(message)
        self.out(json.dumps(message, ensure_ascii=True, separators=(",", ":")))
        return True

    def stop(self) -> None:
        pass


# Re-exported for callers that build queues.
__all__ = ["SerialLink", "PrintLink", "queue"]
