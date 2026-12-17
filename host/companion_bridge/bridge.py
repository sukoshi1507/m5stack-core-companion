"""Bridge orchestration: providers + agent cards -> state snapshots -> device."""
from __future__ import annotations

import logging
import queue
import threading
import time
from dataclasses import dataclass, field

from .config import DEFAULT_CONFIG
from .protocol import MAX_CARDS, Card, build_state
from .providers import Provider, build_providers, default_http_get
from .server import ControlServer, DeviceServer
from .store import CardStore


@dataclass
class ProviderSlot:
    provider: Provider
    cards: list[Card] = field(default_factory=list)
    next_due_mono: float = 0.0


class Bridge:
    """Connects local providers and the HTTP card store to the USB device."""

    def __init__(
        self,
        config: dict | None = None,
        *,
        link=None,
        providers: list[Provider] | None = None,
        http_get=default_http_get,
        clock=time.time,
        mono=time.monotonic,
        logger: logging.Logger | None = None,
    ):
        self.config = config if config is not None else DEFAULT_CONFIG
        self.logger = logger or logging.getLogger("companion_bridge")
        self._clock = clock
        self._mono = mono
        self.clock = clock
        self.link = link

        agent_cfg = self.config.get("agent", {})
        self.agent_max_cards = int(agent_cfg.get("max_cards", 2))
        self.store = CardStore(
            default_ttl=float(agent_cfg.get("card_ttl_seconds", 900.0)),
            clock=clock,
        )

        if providers is None:
            providers = build_providers(self.config, http_get=http_get)
        self.slots = [ProviderSlot(provider=p) for p in providers]

        serial_cfg = self.config.get("serial", {})
        self.state_interval = float(serial_cfg.get("state_interval_seconds", 20.0))
        self.ping_interval = float(serial_cfg.get("ping_interval_seconds", 5.0))

        self.seq = 0
        self.cards: list[Card] = []
        self.last_state_mono = float("-inf")
        self._state_lock = threading.Lock()
        self._latest_state: dict | None = None

        self._events: queue.Queue[dict] = queue.Queue()
        self._dirty = threading.Event()
        self._dirty.set()
        self._stop = threading.Event()
        self.server: ControlServer | None = None
        self.device_server: DeviceServer | None = None
        self._next_ping_id = 1

    # --- wiring -----------------------------------------------------------
    def set_link(self, link) -> None:
        self.link = link

    def enqueue_message(self, message: dict) -> None:
        self._events.put(message)

    def enqueue_connected(self) -> None:
        self._events.put({"type": "_host_connected"})

    def mark_dirty(self) -> None:
        self._dirty.set()

    def request_stop(self) -> None:
        self._stop.set()

    # --- cards ------------------------------------------------------------
    def current_cards(self) -> list[Card]:
        cards: list[Card] = list(self.store.cards()[: self.agent_max_cards])
        for slot in self.slots:
            cards.extend(slot.cards)
        return cards[:MAX_CARDS]

    def refresh_due(self, mono_now: float, force: bool = False) -> bool:
        """Refresh providers whose timer elapsed (or all when forced)."""
        now_wall = self._clock()
        changed = False
        for slot in self.slots:
            if not force and mono_now < slot.next_due_mono:
                continue
            provider = slot.provider
            retry = min(60.0, max(5.0, float(provider.refresh_seconds)))
            try:
                cards = list(provider.fetch(now_wall))[:MAX_CARDS]
            except Exception as exc:
                self.logger.warning("provider %s failed: %s", provider.id, exc)
                if not slot.cards:
                    error_card = provider.error_card(exc)
                    if error_card is not None:
                        slot.cards = [error_card]
                        changed = True
                slot.next_due_mono = mono_now + retry
                continue
            slot.next_due_mono = mono_now + max(5.0, float(provider.refresh_seconds))
            if cards != slot.cards:
                slot.cards = cards
                changed = True
        if changed:
            self.mark_dirty()
        return changed

    # --- state / device protocol -----------------------------------------
    def send_state(self) -> bool:
        self.cards = self.current_cards()
        self.seq += 1
        message = build_state(self.cards, self.seq, updated=self._clock())
        with self._state_lock:
            self._latest_state = message
        self.logger.debug("state seq=%d cards=%d", self.seq, len(message.get("cards", [])))
        ok = False
        if self.link is not None:
            ok = bool(self.link.send(message))
        self.last_state_mono = self._mono()
        self._dirty.clear()
        return ok

    def latest_state(self) -> dict | None:
        """Latest state snapshot for Wi-Fi clients (None before first push)."""
        with self._state_lock:
            return self._latest_state

    def handle_device_message(self, message: dict) -> None:
        mtype = message.get("type")
        if mtype == "hello":
            self.logger.info(
                "device hello: fw=%s device=%s",
                message.get("fw", "?"),
                message.get("device", "?"),
            )
            self.send_state()
        elif mtype == "pong":
            self.logger.debug("device pong id=%s", message.get("id"))
        elif mtype == "event":
            name = message.get("name")
            ident = message.get("id")
            self.logger.info("device event: name=%s id=%s", name, ident)
            if name == "action" and ident == "refresh":
                self.refresh_due(self._mono(), force=True)
                self.send_state()
            elif name == "action" and ident == "dismiss":
                removed = self.store.clear_latest()
                if removed:
                    self.logger.info("dismissed card: %s", removed)
                self.send_state()
        elif mtype == "_host_connected":
            self.logger.info("host link ready, pushing state")
            self.mark_dirty()
        else:
            self.logger.debug("ignoring device message type=%r", mtype)

    # --- servers / loop ---------------------------------------------------
    def start_http(self) -> ControlServer | None:
        http_cfg = self.config.get("http", {})
        if not http_cfg.get("enabled", True):
            return None
        server = ControlServer(
            self.store,
            host=str(http_cfg.get("host", "127.0.0.1")),
            port=int(http_cfg.get("port", 8765)),
            on_change=self.mark_dirty,
            logger=self.logger,
        )
        server.start()
        self.server = server
        return server

    def start_device_http(self) -> DeviceServer | None:
        cfg = self.config.get("device_http", {})
        if not cfg.get("enabled", True):
            return None
        server = DeviceServer(
            state_provider=self.latest_state,
            on_event=self.enqueue_message,
            host=str(cfg.get("host", "0.0.0.0")),
            port=int(cfg.get("port", 8766)),
            token=str(cfg.get("token", "") or ""),
            logger=self.logger,
        )
        server.start()
        self.device_server = server
        return server

    def stop(self) -> None:
        self.request_stop()

    def run(self) -> None:
        self._stop.clear()
        try:
            self.start_http()
        except OSError as exc:
            self.logger.warning("HTTP control API unavailable: %s", exc)
        try:
            self.start_device_http()
        except OSError as exc:
            self.logger.warning("Device HTTP API unavailable: %s", exc)

        if self.link is None:
            from .serial_link import PrintLink

            self.link = PrintLink(on_connect=self.enqueue_connected, out=print)
        self.link.start()

        self.refresh_due(self._mono(), force=True)
        last_ping = float("-inf")
        try:
            while not self._stop.is_set():
                while True:
                    try:
                        message = self._events.get_nowait()
                    except queue.Empty:
                        break
                    self.handle_device_message(message)

                mono_now = self._mono()
                self.refresh_due(mono_now)

                if self._dirty.is_set() or (mono_now - self.last_state_mono) >= self.state_interval:
                    self.send_state()

                if (mono_now - last_ping) >= self.ping_interval:
                    self.link.send({"type": "ping", "id": self._next_ping_id})
                    self._next_ping_id = (self._next_ping_id % 1_000_000) + 1
                    last_ping = mono_now

                self._stop.wait(0.05)
        finally:
            try:
                self.link.stop()
            except Exception:
                pass
            if self.server is not None:
                self.server.stop()
                self.server = None
            if self.device_server is not None:
                self.device_server.stop()
                self.device_server = None
            self.logger.info("bridge stopped")
