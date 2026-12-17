import json
import threading
import time
import unittest
import urllib.request

from companion_bridge.config import DEFAULT_CONFIG, deep_merge
from companion_bridge.protocol import MAX_CARDS, Card
from companion_bridge.providers import Provider
from companion_bridge.bridge import Bridge
from companion_bridge.server import ControlServer
from companion_bridge.store import CardStore


class FakeClock:
    def __init__(self, value=1000.0):
        self.value = value

    def __call__(self):
        return self.value


class StoreTests(unittest.TestCase):
    def test_put_order_ttl_and_clear_latest(self):
        clock = FakeClock(1000.0)
        store = CardStore(default_ttl=30, clock=clock)
        store.put({"source": "opencode", "title": "Build", "body": "en cours"})
        clock.value = 1005.0
        store.put({"source": "claude", "title": "Review", "lines": ["ok"], "level": "ok"})
        cards = store.cards()
        self.assertEqual([c.id for c in cards], ["claude", "opencode"])
        self.assertEqual(cards[0].level, "ok")
        self.assertEqual(cards[0].lines, ("ok",))

        clock.value = 1031.0  # opencode expired (ttl 30 from 1000)
        self.assertEqual([c.id for c in store.cards()], ["claude"])

        self.assertEqual(store.clear_latest(), "claude")
        self.assertEqual(store.cards(), [])
        self.assertIsNone(store.clear_latest())

    def test_put_validates_and_clamps(self):
        clock = FakeClock(5000.0)
        store = CardStore(default_ttl=60, clock=clock)
        card = store.put({"source": "opencode", "title": "", "level": "bogus", "ttl": 1, "accent": "bad"})
        self.assertEqual(card.id, "opencode")
        self.assertEqual(card.level, "info")
        self.assertIsNone(card.accent)
        # ttl clamped to 5 s minimum
        clock.value = 5005.0
        self.assertEqual(store.cards(), [])
        with self.assertRaises(ValueError):
            store.put(["not", "a", "dict"])  # type: ignore[arg-type]

    def test_remove_by_id(self):
        store = CardStore(clock=FakeClock(10.0))
        store.put({"id": "custom", "title": "x"})
        self.assertTrue(store.remove("custom"))
        self.assertFalse(store.remove("custom"))


class ServerTests(unittest.TestCase):
    def setUp(self):
        self.clock = FakeClock(2000.0)
        self.store = CardStore(clock=self.clock)
        self.changes = []
        self.server = ControlServer(self.store, host="127.0.0.1", port=0, on_change=lambda: self.changes.append(1))
        self.port = self.server.start()
        self.base = f"http://127.0.0.1:{self.port}"

    def tearDown(self):
        self.server.stop()

    def request(self, path, payload=None):
        data = None if payload is None else json.dumps(payload).encode()
        req = urllib.request.Request(self.base + path, data=data, headers={"Content-Type": "application/json"})
        with urllib.request.urlopen(req, timeout=3) as resp:
            return resp.status, json.loads(resp.read().decode())

    def test_http_notify_health_clear(self):
        status, body = self.request("/notify", {"source": "opencode", "title": "Plan", "body": "termine"})
        self.assertEqual(status, 200)
        self.assertTrue(body["ok"])
        self.assertEqual(body["id"], "opencode")

        status, health = self.request("/health")
        self.assertEqual(health["cards"], 1)
        self.assertTrue(health["ok"])

        status, cleared = self.request("/clear", {"latest": True})
        self.assertEqual(cleared["removed"], "opencode")
        self.assertEqual(self.store.count(), 0)
        self.assertGreaterEqual(len(self.changes), 2)

    def test_http_clear_by_id_and_errors(self):
        self.store.put({"id": "one", "title": "1"})
        self.store.put({"id": "two", "title": "2"})
        _, body = self.request("/clear", {"id": "one"})
        self.assertEqual(body["removed"], "one")
        self.assertEqual([c.id for c in self.store.cards()], ["two"])


class FakeProvider(Provider):
    id = "fake"
    refresh_seconds = 10.0

    def __init__(self, cards=None, exc=None):
        self.cards = cards or []
        self.exc = exc
        self.calls = 0

    def fetch(self, now):
        self.calls += 1
        if self.exc:
            raise self.exc
        return list(self.cards)

    def error_card(self, exc):
        return Card(id="fake-error", kind="status", title="Erreur", lines=("indisponible",), level="warn")


class FakeLink:
    def __init__(self):
        self.sent = []
        self.started = False
        self.stopped = False

    def start(self):
        self.started = True

    def stop(self):
        self.stopped = True

    def send(self, message):
        self.sent.append(message)
        return True


class BridgeTests(unittest.TestCase):
    def make_bridge(self, providers, now=1_700_000_000.0):
        config = deep_merge(
            DEFAULT_CONFIG,
            {"http": {"enabled": False}, "agent": {"max_cards": 2, "card_ttl_seconds": 60}},
        )
        link = FakeLink()
        bridge = Bridge(config, link=link, providers=providers, clock=lambda: now, mono=lambda: 100.0)
        return bridge, link

    def test_state_orders_agent_then_providers_and_handles_hello(self):
        provider = FakeProvider([Card(id="status", kind="status", title="ORDINATEUR")])
        bridge, link = self.make_bridge([provider])
        bridge.store.put({"source": "opencode", "title": "Build", "body": "ok"})
        self.assertTrue(bridge.refresh_due(100.0, force=True))
        self.assertTrue(bridge.send_state())
        state = link.sent[-1]
        self.assertEqual(state["type"], "state")
        self.assertEqual([c["id"] for c in state["cards"]], ["opencode", "status"])

        bridge.handle_device_message({"type": "hello", "fw": "0.1.0", "device": "m5stack-core-basic"})
        self.assertEqual(link.sent[-1]["type"], "state")
        self.assertEqual(state["seq"] + 1, link.sent[-1]["seq"])

    def test_refresh_action_refetches_and_dismiss_clears_latest(self):
        provider = FakeProvider([Card(id="status", kind="status", title="S")])
        bridge, link = self.make_bridge([provider])
        bridge.refresh_due(100.0, force=True)
        self.assertEqual(provider.calls, 1)
        bridge.handle_device_message({"type": "event", "name": "action", "id": "refresh"})
        self.assertEqual(provider.calls, 2)
        self.assertEqual(link.sent[-1]["type"], "state")

        bridge.store.put({"source": "opencode", "title": "Un"})
        bridge.store.put({"source": "claude", "title": "Deux"})
        bridge.handle_device_message({"type": "event", "name": "action", "id": "dismiss"})
        self.assertEqual([c.id for c in bridge.store.cards()], ["opencode"])
        # state after dismiss no longer contains claude
        ids = [c["id"] for c in link.sent[-1]["cards"]]
        self.assertNotIn("claude", ids)

    def test_provider_failure_uses_error_card_then_keeps_old_cards(self):
        failing = FakeProvider(exc=RuntimeError("down"))
        bridge, _ = self.make_bridge([failing])
        self.assertTrue(bridge.refresh_due(100.0, force=True))
        self.assertEqual(bridge.slots[0].cards[0].id, "fake-error")

        ok = FakeProvider([Card(id="fake", kind="status", title="ok")])
        bridge2, _ = self.make_bridge([ok])
        bridge2.slots[0].cards = [Card(id="old", kind="status", title="old")]
        ok.exc = RuntimeError("down")
        self.assertFalse(bridge2.refresh_due(100.0, force=True))
        self.assertEqual(bridge2.slots[0].cards[0].id, "old")

    def test_cards_are_capped(self):
        many = [Card(id=f"c{i}", kind="news", title=str(i)) for i in range(12)]
        bridge, _ = self.make_bridge([FakeProvider(many)])
        bridge.store.put({"source": "opencode", "title": "a"})
        bridge.store.put({"source": "claude", "title": "b"})
        bridge.refresh_due(100.0, force=True)
        cards = bridge.current_cards()
        self.assertEqual(len(cards), MAX_CARDS)
        self.assertEqual([c.id for c in cards[:2]], ["claude", "opencode"])


if __name__ == "__main__":
    unittest.main()
