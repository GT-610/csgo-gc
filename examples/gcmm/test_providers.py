"""Multi-provider state machine tests, plus opt-in loopback TLS/ClientGC tests."""
from __future__ import annotations

import asyncio
from dataclasses import replace
import json
import os
from pathlib import Path
import secrets
import shutil
import socket
import ssl
import subprocess
import tempfile
import threading
import time
import unittest
from unittest.mock import patch

import coordinator as gcmm
import player
import provider
import provider_protocol as wire
from test_coordinator import Client, Server, arguments

GAME = wire.Game("203.0.113.10:27015", "de_dust2")
OFFER = dict(game=GAME.data(), players=1, game_type=4104, version=13881, ttl_ms=4000, offer="a" * 32)
PREPARE = dict(reservationid="0x100", match_id="0x200", serverid="1001", accounts=[1])
IDS = dict(reservationid="0x100", match_id="0x200")


class LocalClient(Client):
    """Simulate only the local lease extensions to the existing test client."""

    def __init__(self, server, account=1):
        super().__init__(account, server)
        self.nonce, self.lease = 31, None
        self.commands = []

    def command(self, command):
        self.commands.append(command)
        name = command.split()[0]
        args = arguments(command)
        if name == "gcmm_status":
            return dict(super().command(command), leased=self.lease is not None, nonce=str(self.nonce))
        if args["nonce"] != str(self.nonce) or args["search_id"] != str(self.search):
            raise gcmm.StaleOwner("old search")
        if name == "gcmm_claim":
            if self.phase != "searching" or self.lease:
                raise gcmm.StaleOwner("lost race")
            self.lease, self.phase = args["lease"], "claimed"
        elif self.lease != args["lease"]:
            raise gcmm.StaleOwner("foreign lease")
        elif name == "gcmm_drop":
            assert self.phase == "claimed"
            self.lease, self.phase = None, "searching"
            self.nonce += 1
        else:
            super().command(command)
            if name == "gcmm_cancel":
                self.lease = None
        return self.command("gcmm_status")


class Script:
    def __init__(self, steps=()):
        self.steps = iter(steps)
        self.sent = []
        self.closed = False

    async def receive(self, timeout):
        step = next(self.steps, None)
        if step is None:
            raise ConnectionError("stream lost")
        return step() if callable(step) else step

    async def send(self, kind, **body):
        self.sent.append((kind, body))

    def close(self):
        self.closed = True


class ProtocolTests(unittest.TestCase):
    def test_strict_json_and_framing(self):
        packet = wire.encode("poll", "a" * 32)
        self.assertEqual(wire.decode(packet), ("poll", "a" * 32, {}))
        for bad in (packet[:-1], b"x" * wire.FRAME_LIMIT + b"\n", packet + packet, packet + b"\n",
                    b"\xff\n", b"[1]\n", packet.replace(b"poll", b'poll","type":"other'),
                    packet.replace(b'"poll"', b'NaN'), packet.replace(b'"poll"', b'1.0'),
                    packet.replace(b"provider/1", b"provider/2")):
            with self.subTest(packet=bad[:40]), self.assertRaises(wire.ProtocolError):
                wire.decode(bad)
        with self.assertRaises(wire.ProtocolError):
            wire.decode(packet, "b" * 32)
        with self.assertRaises(wire.ProtocolError):
            wire.encode("search", "a" * 32, data="x" * wire.FRAME_LIMIT)

    def test_game_validation(self):
        for value in (dict(address="127.0.0.1:0", map="test"), dict(address="224.0.0.1:1", map="test"),
                      dict(GAME.data(), map="de_dust2 extra=1"), dict(GAME.data(), address="example.com:27015"),
                      dict(GAME.data(), extra=True)):
            with self.assertRaises(wire.ProtocolError):
                wire.Game.parse(value)
        with self.assertRaises(wire.ProtocolError):
            wire.games([GAME.data()] * 2)

    def test_invalid_or_unbound_search_cannot_queue(self):
        status = LocalClient(Server()).command("gcmm_status")
        for override in (dict(nonce="0"), dict(leased=True), dict(steam_id="2"),
                         dict(request=dict(status["request"], account_ids=[1, 2])),
                         dict(request=dict(status["request"], game_type=True))):
            with self.assertRaises(gcmm.GCMMError):
                player.Search.read(dict(status, **override))
        request = dict(account=1, game_type=4104, version=13881, players=1, games=[GAME.data()])
        with self.assertRaises(wire.ProtocolError):
            provider.Peer(None, 2, "a" * 32, request)
        with self.assertRaises(wire.ProtocolError):
            provider.Peer(None, 1, "a" * 32, dict(request, priority=100))

    def test_roster_and_uint64_validation(self):
        for change in (dict(accounts=[2]), dict(accounts=[True]), dict(accounts=[1, 2]),
                       dict(accounts=[1, 1]), dict(stage=2), dict(match_id="0"),
                       dict(serverid=1001), dict(serverid="9" * 5000), dict(reservationid="0x10000000000000000")):
            with self.assertRaises(gcmm.GCMMError):
                player.Reservation.parse(dict(PREPARE, **change), 1, 1)
        with self.assertRaises(wire.ProtocolError):
            player.Reservation.parse(dict(PREPARE, accounts=[1, 1]), 1, 2)


class PlayerTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.server = Server()
        self.server.cookie, self.server.match, self.server.active = 0x100, 0x200, True
        self.client = LocalClient(self.server)
        self.search = player.Search.read(self.client.command("gcmm_status"))
        self.source = player.Source("example", ("localhost", 1), None, 10, 1, (GAME,))
        self.player = player.Player(self.client, [self.source])

    def offer(self, *steps):
        return player.Offer.parse(self.source, self.search, Script(steps), OFFER)

    def accept(self):
        self.server.roster[1] = 2  # Simulated server only.
        return "commit", IDS

    def test_accept_only_configured_offers(self):
        for change in (dict(game=dict(GAME.data(), address="127.0.0.1:27015")), dict(game_type=1),
                       dict(game=dict(GAME.data(), map="de_other")), dict(version=13882), dict(players=10),
                       dict(offer=""), dict(ttl_ms=0), dict(ttl_ms=4001), dict(priority=999)):
            with self.subTest(change=change), self.assertRaises(wire.ProtocolError):
                player.Offer.parse(self.source, self.search, Script(), dict(OFFER, **change))

    def test_local_priority_expiry_and_ties(self):
        one = replace(self.offer(), expires=20)
        two = replace(one, source=replace(one.source, name="second", priority=20), expires=10)
        self.assertIs(player.choose([one, two], 9), two)
        self.assertIs(player.choose([one, two], 10), one)
        self.assertIs(player.choose([one, replace(one)], 10), one)
        self.assertIsNone(player.choose([one, two], 20))

    async def test_late_offer_cannot_win_during_local_status_check(self):
        second = replace(self.source, name="late", priority=20)
        broker = player.Player(self.client, [self.source, second])
        first = replace(self.offer(), received=time.monotonic() - 0.2)
        late = replace(self.offer(), source=second)
        checking = asyncio.Event()
        delivered = asyncio.Event()

        async def respond(source, search, delay=0):
            if source is second:
                await checking.wait()
                delivered.set()
                return late
            return first

        async def status():
            checking.set()
            await delivered.wait()
            return self.client.command("gcmm_status")

        with patch.object(player, "wait_for_offer", respond), patch.object(broker, "status", status):
            self.assertIs(await asyncio.wait_for(broker.select(self.search), 2), first)
        self.assertTrue(late.channel.closed)
        self.assertFalse(first.channel.closed)

    async def test_transient_local_status_failure_retries_without_losing_search(self):
        status = self.client.command("gcmm_status")
        replies = [gcmm.ReplyError("no", "client gc"), gcmm.RconTransportError("timeout"), status]
        with patch.object(self.player, "status", side_effect=replies), \
                patch.object(self.player, "select", return_value=self.offer()) as select, \
                patch.object(self.player, "play", return_value=True), \
                patch.object(player, "POLL_INTERVAL", 0), self.assertLogs("gcmm.player", "WARNING"):
            await self.player.run(once=True)
        select.assert_awaited_once_with(self.search)

    async def test_permanent_status_errors_are_fatal(self):
        for error in (gcmm.ReplyError("authentication_failed", "client"), gcmm.ReplyError("disabled", ""),
                      gcmm.ReplyError("no", "other"), gcmm.GCMMError("invalid GCMM JSON response")):
            with self.subTest(error=error), patch.object(self.player, "status", side_effect=error):
                with self.assertRaises(gcmm.GCMMError) as caught:
                    await self.player.read_search()
                self.assertIs(caught.exception, error)

    async def test_select_closes_offers_after_transient_status_failure(self):
        first = self.offer()
        second = replace(self.offer(), source=replace(self.source, name="second"))
        broker = player.Player(self.client, [first.source, second.source])

        async def respond(source, search, delay=0):
            return first if source is first.source else second

        with patch.object(player, "wait_for_offer", respond), \
                patch.object(broker, "status", side_effect=gcmm.ReplyError("timeout", "")):
            self.assertIsNone(await broker.select(self.search))
        self.assertTrue(first.channel.closed)
        self.assertTrue(second.channel.closed)

    async def test_expired_offer_does_not_restart_other_queues(self):
        second = replace(self.source, name="other")
        broker = player.Player(self.client, [self.source, second])
        expired = replace(self.offer(), expires=0)
        valid = replace(self.offer(), source=second)
        retry = asyncio.Event()
        calls = []

        async def respond(source, search, delay=0):
            calls.append(source.name)
            if source is second:
                await retry.wait()
                return valid
            if not delay:
                return expired
            retry.set()
            await asyncio.Future()

        with patch.object(player, "wait_for_offer", respond), patch.object(player, "SELECTION_WINDOW", 0):
            self.assertIs(await asyncio.wait_for(broker.select(self.search), 2), valid)
        self.assertEqual(calls.count(second.name), 1)
        self.assertTrue(expired.channel.closed)
        self.assertFalse(valid.channel.closed)

    async def test_drop_before_prepare_keeps_searching_without_native_output(self):
        for steps in ([], [("abort", {})]):
            offer = self.offer(*steps)
            if steps:
                self.assertFalse(await self.player.play(self.search, offer))
            else:
                with self.assertRaises(ConnectionError):
                    await self.player.play(self.search, offer)
            self.assertTrue(offer.channel.closed)
            self.assertEqual(self.client.phase, "searching")
            self.assertNotEqual(self.client.nonce, self.search.nonce)
            self.search = player.Search.read(self.client.command("gcmm_status"))
        self.assertFalse(self.client.prepares or self.client.cancels)

    async def test_no_untyped_or_early_commit(self):
        for step in (("commit", IDS), ("prepare", dict(PREPARE, command="unexpected")),
                     ("check", {"stage": 2}), ("unknown", {})):
            with self.assertRaises(wire.ProtocolError):
                await self.player.play(self.search, self.offer(step))
            self.search = player.Search.read(self.client.command("gcmm_status"))
        self.assertFalse(self.client.commits or self.client.prepares)

    async def test_lease_stays_local_and_handoff_survives_final_ack_loss(self):
        offer = self.offer(("check", {}), ("prepare", PREPARE), ("check", {}), self.accept, ("check", {}))
        with self.assertRaises(ConnectionError):
            await self.player.play(self.search, offer)
        self.assertEqual(self.client.phase, "committed")
        self.assertEqual(len(self.client.commits), 1)
        self.assertFalse(self.client.cancels)
        for _, body in offer.channel.sent:
            self.assertFalse(set(body) & {"lease", "nonce", "search_id", "password", "steam_id"})

    async def test_explicit_rollback_after_partial_commit(self):
        offer = self.offer(("prepare", PREPARE), self.accept, ("abort", {}))
        self.assertFalse(await self.player.play(self.search, offer))
        self.assertEqual(self.client.cancels, [1])
        self.assertEqual(offer.channel.sent[-1][0], "aborted")

    async def test_prepare_reply_lost_after_native_mutation(self):
        self.client.lose_prepare_reply = True
        with self.assertRaises(gcmm.GCMMError):
            await self.player.play(self.search, self.offer(("prepare", PREPARE)))
        self.assertEqual(len(self.client.prepares), 1)
        self.assertEqual(self.client.cancels, [1])

    async def test_wrong_match_cannot_commit(self):
        offer = self.offer(("prepare", PREPARE), ("commit", dict(IDS, match_id="0x201")))
        with self.assertRaises(gcmm.StaleOwner):
            await self.player.play(self.search, offer)
        self.assertEqual(self.client.cancels, [1])
        self.assertFalse(self.client.commits)

    async def test_stale_disconnect_does_not_clean_new_owner(self):
        def restart():
            self.client.nonce += 1
            self.client.lease = "other"
            return "abort", {}
        with self.assertLogs("gcmm.player", "WARNING"):
            await self.player.play(self.search, self.offer(("prepare", PREPARE), restart))
        self.assertEqual(self.client.phase, "reserved")
        self.assertFalse(self.client.cancels)

    async def test_cross_offer_reply_rejected_on_same_connection(self):
        reader = asyncio.StreamReader()
        channel = player.Channel(reader, None)
        channel.offer = "a" * 32
        reader.feed_data(wire.encode("commit", channel.ticket, offer="b" * 32, **IDS))
        with self.assertRaises(wire.ProtocolError):
            await channel.receive(1)


OPENSSL = os.environ.get("GCMM_OPENSSL") or shutil.which("openssl")
DRIVER = os.environ.get("GCMM_TEST_DRIVER")


def unused_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


@unittest.skipUnless(OPENSSL, "install OpenSSL CLI or set GCMM_OPENSSL for loopback TLS tests")
class LoopbackTests(unittest.IsolatedAsyncioTestCase):
    """Ephemeral local mTLS listeners. No game install or external connections."""

    @classmethod
    def setUpClass(cls):
        root = tempfile.TemporaryDirectory()
        cls.addClassCleanup(root.cleanup)
        cls.base = Path(root.name)
        for name in ("server", "player1", "player2"):
            usage = "serverAuth" if name == "server" else "clientAuth"
            subprocess.run([OPENSSL, "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1",
                            "-nodes", "-days", "1", "-subj", f"/CN={name}", "-addext", "subjectAltName=IP:127.0.0.1",
                            "-addext", "basicConstraints=critical,CA:FALSE", "-addext", f"extendedKeyUsage={usage}",
                            "-keyout", f"{name}.key", "-out", f"{name}.pem"], cwd=cls.base, check=True,
                           stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, timeout=10)

    def setUp(self):
        self.workers = []
        self.password = secrets.token_hex(16)
        env = patch.dict(os.environ, GCMM_CLIENT_PASSWORD=self.password, GCMM_SERVER_PASSWORD=secrets.token_hex(16))
        env.start()
        self.addCleanup(env.stop)
        self.addAsyncCleanup(self.stop_queues)

    def queue(self, server, players=1, game=GAME):
        cfg = dict(listen=f"127.0.0.1:{unused_port()}", certificate="server.pem", private_key="server.key",
                   accounts={str(i): f"player{i}.pem" for i in range(1, players + 1)}, players=players,
                   servers=[dict(rcon_port=37015, game=game.data())])
        path = self.base / "provider.json"
        path.write_text(json.dumps(cfg), encoding="utf-8")
        service = provider.load_provider(path)
        slot = service.slots[0]
        slot.server, slot.poll_interval = server, 0.025
        worker = threading.Thread(target=service.run, daemon=True)
        self.workers.append((service, worker))
        worker.start()
        return service

    async def stop_queues(self):
        for service, _ in self.workers:
            service.stopping.set()
        for _, worker in self.workers:
            await asyncio.to_thread(worker.join, 8)
            self.assertFalse(worker.is_alive(), "provider did not stop")

    def sources(self, port=37016, account=1, players=1):
        entries = [dict(name=f"queue{index}", address=f"127.0.0.1:{s.server_address[1]}", ca="server.pem",
                        priority=index, certificate=f"player{account}.pem", private_key=f"player{account}.key",
                        games=[provider.game_of(s.slots[0]).data()], players=players)
                   for index, (s, _) in enumerate(self.workers)]
        entries.append(dict(enabled=False, name="disabled without keys"))
        path = self.base / "player.json"
        path.write_text(json.dumps(dict(rcon_port=port, providers=entries)), encoding="utf-8")
        return player.load_player(path)

    async def until(self, predicate, timeout=6):
        deadline = time.monotonic() + timeout
        while not predicate():
            if time.monotonic() > deadline:
                self.fail("timed out waiting for test state")
            await asyncio.sleep(0.02)

    async def race(self, broker, servers):
        # Both providers offer to the very same search before either can win.
        barrier = threading.Barrier(2, timeout=3)
        for server in servers:
            def synchronize(server=server):
                server.before_status = lambda: None
                barrier.wait()
            server.before_status = synchronize
        task = asyncio.create_task(broker.run(once=True))
        try:
            await self.until(lambda: any(s.reserves for s in servers) or task.done())
            if task.done():
                await task
            self.assertFalse(barrier.broken)
            self.assertEqual([len(s.reserves) for s in servers], [0, 1])
            for _ in range(100):
                state = await broker.status()
                if state["phase"] == "reserved":
                    break
                await asyncio.sleep(0.02)
            self.assertEqual(state["phase"], "reserved")
            self.assertTrue(state["leased"])
            self.assertEqual(state["reservation"]["ip"], "203.0.113.11")
            # A server simulator, not an engine or an automatic player click.
            with servers[1].lock:
                servers[1].roster[1] = 2
            await asyncio.wait_for(task, timeout=6)
            self.assertEqual((await broker.status())["phase"], "committed")
            self.assertFalse(servers[0].releases or servers[1].releases)
        finally:
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)

    def two_queues(self):
        servers = [Server(), Server()]
        self.queue(servers[0])
        self.queue(servers[1], game=wire.Game("203.0.113.11:27015", "de_dust2"))
        return servers

    async def test_two_live_providers_only_one_reserves(self):
        servers = self.two_queues()
        client = LocalClient(servers[1])
        _, sources = self.sources()
        self.assertEqual(len(sources), 2)
        await self.race(player.Player(client, sources), servers)
        self.assertEqual((len(client.prepares), len(client.commits)), (1, 1))

    async def test_two_players_wait_for_last_native_accept(self):
        server = Server()
        self.queue(server, players=2)
        clients = [LocalClient(server, i) for i in (1, 2)]
        brokers = [player.Player(c, self.sources(account=c.account, players=2)[1]) for c in clients]
        tasks = [asyncio.create_task(b.run(once=True)) for b in brokers]
        try:
            await self.until(lambda: all(c.phase == "reserved" for c in clients))
            with server.lock:
                server.roster[1] = 2
                server.lie_all_accepted = True
            await asyncio.sleep(0.2)
            self.assertFalse(any(c.commits for c in clients))
            with server.lock:
                server.roster[2] = 2
            await asyncio.wait_for(asyncio.gather(*tasks), timeout=6)
            self.assertTrue(all(len(c.commits) == 1 for c in clients))
        finally:
            for task in tasks:
                task.cancel()
            await asyncio.gather(*tasks, return_exceptions=True)

    async def test_lost_commit_reply_retires_slot(self):
        server = Server()
        service = self.queue(server)
        client = LocalClient(server)
        client.fail_commit = True
        broker = player.Player(client, self.sources()[1])
        search = player.Search.read(await broker.status())
        offer = await asyncio.wait_for(broker.select(search), timeout=5)
        with self.assertLogs("gcmm.provider", "WARNING") as logs:
            task = asyncio.create_task(broker.play(search, offer))
            await self.until(lambda: client.phase == "reserved")
            with server.lock:
                server.roster[1] = 2
            with self.assertRaisesRegex(gcmm.GCMMError, "lost commit reply"):
                await asyncio.wait_for(task, timeout=5)
            await self.until(service.stopping.is_set)
        self.assertTrue(any("uncertain handoff" in line for line in logs.output))
        self.assertEqual(service.completed, 0)
        self.assertEqual(client.phase, "committed")
        self.assertEqual(len(server.releases), 1)

    async def test_provider_stops_during_accept(self):
        server = Server()
        service = self.queue(server)
        client = LocalClient(server)
        broker = player.Player(client, self.sources()[1])
        search = player.Search.read(await broker.status())
        offer = await asyncio.wait_for(broker.select(search), timeout=5)
        task = asyncio.create_task(broker.play(search, offer))
        await self.until(lambda: client.phase == "reserved")
        service.stopping.set()
        try:
            await asyncio.wait_for(task, timeout=5)
        except ConnectionError:
            pass
        await self.until(lambda: server.releases)
        self.assertEqual(client.phase, "idle")
        self.assertFalse(client.commits)

    async def test_native_stop_withdraws_without_a_reservation(self):
        server = Server()
        service = self.queue(server, players=2)
        client = LocalClient(server)
        broker = player.Player(client, self.sources(players=2)[1])
        task = asyncio.create_task(broker.select(player.Search.read(await broker.status())))
        await self.until(lambda: 1 in service.sessions)
        client.phase = "idle"
        self.assertIsNone(await asyncio.wait_for(task, timeout=2))
        await self.until(lambda: not service.sessions)
        self.assertFalse(server.reserves)

    @unittest.skipUnless(DRIVER, "set GCMM_TEST_DRIVER to the built gc_message_tests binary")
    async def test_two_providers_with_real_clientgc_and_source_rcon(self):
        servers = self.two_queues()
        port = unused_port()
        with tempfile.TemporaryDirectory() as work:
            config = Path(work) / "csgo_gc/config.txt"
            config.parent.mkdir()
            config.write_text('"gcmm" { "enabled" "1" }\n"rcon" { "enabled" "1" "bind_address" "127.0.0.1" '
                              f'"port" "{port}" "password" "{self.password}" }}\n', encoding="utf-8")
            with subprocess.Popen([str(Path(DRIVER).resolve()), "--gcmm-loopback"], cwd=work,
                                  stdin=subprocess.PIPE) as process:
                try:
                    broker = player.Player(*self.sources(port))
                    for _ in range(50):
                        try:
                            await broker.status()
                            break
                        except gcmm.GCMMError:
                            await asyncio.sleep(0.05)
                    await self.race(broker, servers)
                finally:
                    process.stdin.close()
                    try:
                        await asyncio.to_thread(process.wait, 5)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        raise
                self.assertEqual(process.returncode, 0, "unexpected native GC message sequence")
