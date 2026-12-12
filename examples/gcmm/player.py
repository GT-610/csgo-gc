#!/usr/bin/env python3
"""Local GCMM companion. Race independent queues, then present one native offer."""
from __future__ import annotations

import argparse
import asyncio
from dataclasses import dataclass
import logging
from pathlib import Path
import random
import secrets
import ssl
import time

import coordinator as gcmm
import provider_protocol as wire

LOG = logging.getLogger("gcmm.player")
SELECTION_WINDOW = 0.15
POLL_INTERVAL = 0.25
FAILURES = (gcmm.GCMMError, OSError, asyncio.TimeoutError)


@dataclass(frozen=True)
class Source:
    name: str
    address: tuple[str, int]
    tls: ssl.SSLContext
    priority: int
    players: int
    games: tuple[wire.Game, ...]


def load_player(path: Path) -> tuple[gcmm.Endpoint, list[Source]]:
    config = wire.configuration(path)
    wire.fields(config, "rcon_port providers", "password_env")
    client = wire.local_endpoint(config, "client")
    if not isinstance(config["providers"], list):
        raise ValueError("providers must be an array")
    sources = []
    for entry in config["providers"]:
        if not isinstance(entry, dict) or type(entry.get("enabled", True)) is not bool:
            raise ValueError("invalid provider or enabled flag")
        if not entry.get("enabled", True):
            continue
        wire.fields(entry, "name address certificate private_key games", "enabled priority players ca")
        name = entry["name"]
        if not isinstance(name, str) or not name.isprintable() or not 1 <= len(name) <= 64:
            raise ValueError("invalid provider name")
        address = gcmm.split_address(entry["address"])
        if any(s.name == name or s.address == address for s in sources):
            raise ValueError("duplicate provider name or address")
        ca = path.parent / entry["ca"] if "ca" in entry else None
        tls = ssl.create_default_context(cafile=ca)
        wire.load_identity(tls, path.parent, entry)
        sources.append(Source(name, address, tls, wire.integer(entry.get("priority", 0), "priority", 0),
                              wire.integer(entry.get("players", 10), "players", 1, 64), wire.games(entry["games"])))
    if not 1 <= len(sources) <= 16:
        raise ValueError("enable 1..16 distinct providers")
    return client, sources


@dataclass(frozen=True)
class Search:
    account: int
    search_id: int
    nonce: int
    game_type: int
    version: int

    @classmethod
    def read(cls, status: dict) -> Search | None:
        if status.get("phase") != "searching":
            return None
        if status.get("leased") is not False or status.get("reservation") is not None:
            raise gcmm.GCMMError("need a free search on a GCMM build with lease support")
        account = gcmm.account_id(status.get("account_id"))
        if gcmm.identifier(status.get("steam_id"), "steam_id") & 0xFFFFFFFF != account:
            raise gcmm.GCMMError("local account mismatch")
        request = status.get("request")
        if not isinstance(request, dict) or request.get("account_ids") != [account]:
            raise gcmm.GCMMError("only native solo searches are supported")
        return cls(account, gcmm.identifier(status.get("search_id"), "search_id"),
                   gcmm.identifier(status.get("nonce"), "nonce"), wire.competitive(request.get("game_type")),
                   wire.integer(request.get("client_version"), "client_version"))

    def verify(self, status: dict, phase: str) -> None:
        if (status.get("enabled") is not True or status.get("leased") is not True
                or status.get("account_id") != self.account or status.get("phase") != phase
                or status.get("search_id") != str(self.search_id) or status.get("nonce") != str(self.nonce)):
            raise gcmm.StaleOwner("local search stopped or owner changed")


class Channel:
    def __init__(self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter):
        self.reader, self.writer = reader, writer
        self.ticket = secrets.token_hex(16)  # Different for every source and every connection.
        self.offer = None

    async def send(self, kind: str, **body) -> None:
        if self.offer is not None:
            body["offer"] = self.offer
        self.writer.write(wire.encode(kind, self.ticket, **body))
        await asyncio.wait_for(self.writer.drain(), wire.RPC_TIMEOUT)

    async def receive(self, timeout: float) -> tuple[str, dict]:
        try:
            packet = await asyncio.wait_for(self.reader.readline(), timeout)
        except ValueError as error:
            raise wire.ProtocolError("oversized provider message") from error
        kind, _, body = wire.decode(packet, self.ticket)
        if self.offer is not None and body.pop("offer", None) != self.offer:
            raise wire.ProtocolError("different offer on selected connection")
        return kind, body

    def close(self) -> None:
        # Closing is withdrawal. Never wait for an unselected provider's TLS
        # shutdown before claiming a time-limited offer elsewhere.
        self.writer.close()


@dataclass(frozen=True)
class Offer:
    source: Source
    channel: Channel
    game: wire.Game
    game_type: int
    received: float
    expires: float

    @classmethod
    def parse(cls, source: Source, search: Search, channel: Channel, body: dict) -> Offer:
        wire.fields(body, "offer game game_type players version ttl_ms")
        game = wire.Game.parse(body["game"])
        if (game not in source.games or wire.integer(body["players"], "players", 1, 64) != source.players
                or wire.integer(body["version"], "version") != search.version):
            raise wire.ProtocolError("offer outside the local game policy")
        kind = wire.competitive(body["game_type"])
        ttl = wire.integer(body["ttl_ms"], "ttl_ms", 1, wire.OFFER_MS)
        channel.offer = wire.token(body["offer"])
        received = time.monotonic()
        return cls(source, channel, game, kind, received, received + ttl / 1000)


async def wait_for_offer(source: Source, search: Search, delay: float = 0) -> Offer:
    """A bad/offline source only backs off its own queue."""
    while True:
        if delay:
            await asyncio.sleep(delay + random.uniform(0, 0.25))
        channel = None
        try:
            connection = asyncio.open_connection(*source.address, ssl=source.tls,
                                                 ssl_handshake_timeout=wire.RPC_TIMEOUT, limit=wire.FRAME_LIMIT)
            channel = Channel(*await asyncio.wait_for(connection, wire.RPC_TIMEOUT))
            await channel.send("search", account=search.account, game_type=search.game_type,
                               version=search.version, players=source.players,
                               games=[game.data() for game in source.games])
            while True:
                kind, body = await channel.receive(wire.RPC_TIMEOUT * 2)
                if kind == "offer":
                    offer = Offer.parse(source, search, channel, body)
                    channel = None  # Ownership moves to the selector.
                    return offer
                if kind != "poll":
                    raise wire.ProtocolError("expected queue poll or offer")
                wire.fields(body, "")
                await channel.send("queued")
        except FAILURES as error:
            delay = min(15, max(1, delay * 2))
            LOG.warning("%s unavailable (%s); retrying in %.1fs", source.name, error, delay)
        finally:
            if channel is not None:
                channel.close()


def choose(offers: list[Offer], now: float) -> Offer | None:
    # Only local priorities count; input (configuration) order breaks ties.
    return max((offer for offer in offers if now < offer.expires),
               key=lambda offer: offer.source.priority, default=None)


@dataclass(frozen=True)
class Reservation:
    cookie: int
    match: int
    server: int
    accounts: tuple[int, ...]

    @classmethod
    def parse(cls, data: dict, account: int, players: int) -> Reservation:
        wire.fields(data, "reservationid match_id serverid accounts")
        if not isinstance(data["accounts"], list) or len(data["accounts"]) != players:
            raise wire.ProtocolError("wrong roster size")
        roster = tuple(map(gcmm.account_id, data["accounts"]))
        if len(set(roster)) != players or account not in roster:
            raise wire.ProtocolError("invalid roster")
        return cls(gcmm.identifier(data["reservationid"], "cookie", hexadecimal=True),
                   gcmm.identifier(data["match_id"], "match_id", hexadecimal=True),
                   gcmm.identifier(data["serverid"], "serverid"), roster)

    @property
    def ids(self) -> str:
        return f"reservationid={hex(self.cookie)} match_id={hex(self.match)}"

    def prepare(self, owner: str, offer: Offer, version: int) -> str:
        # Reconstruct a fixed, typed operation. No provider-supplied command
        # string, extra options, stage, or fallback connection is possible.
        ip, port = gcmm.split_address(offer.game.address)
        roster = ",".join(map(str, self.accounts))
        return (f"gcmm_reserve {owner} {self.ids} accounts={roster} ip={ip} port={port} "
                f"map={offer.game.map} game_type={offer.game_type} serverid={self.server} server_version={version}")

    def verify(self, status: dict, offer: Offer) -> None:
        held = status.get("reservation")
        if not isinstance(held, dict):
            raise gcmm.StaleOwner("local reservation missing")
        ids = {key: held.get(key) for key in ("reservationid", "match_id", "serverid", "accounts")}
        if (self != Reservation.parse(ids, status["account_id"], offer.source.players)
                or f"{held.get('ip')}:{held.get('port')}" != offer.game.address
                or held.get("map") != offer.game.map or held.get("game_type") != offer.game_type):
            raise gcmm.StaleOwner("local reservation changed")


class Player:
    def __init__(self, client: gcmm.Endpoint, sources: list[Source]):
        self.client, self.sources = client, sources
        self.retry_after: dict[str, float] = {}

    async def status(self) -> dict:
        return await asyncio.to_thread(gcmm.NativeMatch._status, self.client)

    async def read_search(self) -> Search | None:
        # Treat an outage as no selectable search. select() withdraws all
        # offers before run() waits for the next poll. Never replay a mutation.
        try:
            status = await self.status()
        except (gcmm.RconTransportError, gcmm.ReplyError) as error:
            if isinstance(error, gcmm.ReplyError) and not (
                    error.code == "timeout" or (error.code, error.message) == ("no", "client gc")):
                raise
            LOG.warning("Local ClientGC status unavailable (%s); retrying next poll", error)
            return None
        return Search.read(status)

    async def select(self, search: Search) -> Offer | None:
        jobs = [asyncio.create_task(wait_for_offer(source, search, max(
            0, self.retry_after.get(source.name, 0) - time.monotonic()))) for source in self.sources]
        selected = None
        try:
            while True:
                ready, _ = await asyncio.wait(jobs, timeout=POLL_INTERVAL, return_when=asyncio.FIRST_COMPLETED)
                if ready:
                    # Offers can arrive during a slow local status read. Neither
                    # that read nor event-loop latency extends the priority window.
                    cutoff = min(job.result().received for job in ready) + SELECTION_WINDOW
                    await asyncio.sleep(max(0, cutoff - time.monotonic()))
                if await self.read_search() != search:
                    return None
                if ready:
                    eligible = [i for i, job in enumerate(jobs) if job.done() and job.result().received <= cutoff]
                    selected = choose([jobs[i].result() for i in eligible], time.monotonic())
                    if selected is not None:
                        return selected
                    # Leave late offers and pending searches for the next window.
                    for index in eligible:
                        jobs[index].result().channel.close()
                        jobs[index] = asyncio.create_task(wait_for_offer(self.sources[index], search, 1))
        finally:
            for job in jobs:
                job.cancel()
            for offer in await asyncio.gather(*jobs, return_exceptions=True):
                if isinstance(offer, Offer) and offer is not selected:
                    offer.channel.close()

    async def play(self, search: Search, offer: Offer) -> bool:
        channel = offer.channel
        lease = secrets.randbelow(gcmm.UINT64_MAX) + 1
        owner = f"search_id={search.search_id} nonce={search.nonce} lease={lease}"
        held = None
        phase = "claimed"
        rollback = False
        complete = False

        async def command(text: str) -> dict:
            return await asyncio.to_thread(self.client.command, text)

        try:
            if time.monotonic() >= offer.expires:
                raise gcmm.StaleOwner("offer expired")
            search.verify(await command(f"gcmm_claim {owner}"), phase)
            if time.monotonic() >= offer.expires:
                raise gcmm.StaleOwner("offer expired during claim")
            LOG.info("Selected %s: %s on %s", offer.source.name, offer.game.map, offer.game.address)
            await channel.send("claimed")
            while True:
                kind, body = await channel.receive(15 if phase == "claimed" else 10)
                if kind == "abort":
                    wire.fields(body, "")
                    rollback = True
                    return False
                if kind == "check":
                    wire.fields(body, "")
                    status = await self.status()
                    search.verify(status, phase)
                    if held is None:
                        await channel.send("claimed")
                    else:
                        held.verify(status, offer)
                        await channel.send("state", phase=phase, reservationid=hex(held.cookie),
                                           match_id=hex(held.match), accounts=list(held.accounts))
                elif kind == "prepare" and phase == "claimed":
                    held = Reservation.parse(body, search.account, offer.source.players)
                    status = await command(held.prepare(owner, offer, search.version))
                    phase = "reserved"
                    search.verify(status, phase)
                    held.verify(status, offer)
                    await channel.send(phase)
                elif kind == "commit" and phase == "reserved":
                    wire.fields(body, "reservationid match_id")
                    if (gcmm.identifier(body["reservationid"], "cookie", hexadecimal=True) != held.cookie
                            or gcmm.identifier(body["match_id"], "match", hexadecimal=True) != held.match):
                        raise gcmm.StaleOwner("commit does not match prepared reservation")
                    status = await command(f"gcmm_commit {owner} {held.ids}")
                    phase = "committed"
                    search.verify(status, phase)
                    held.verify(status, offer)
                    await channel.send(phase)
                elif kind == "done" and phase == "committed":
                    wire.fields(body, "")
                    complete = True
                    return True
                else:
                    raise wire.ProtocolError("unexpected message for current offer phase")
        finally:
            try:
                if not complete:
                    # A prepare reply may have been lost. Reconcile rather than
                    # replay. Never undo a committed handoff on ambiguous loss.
                    status = await self.status()
                    current = status.get("phase")
                    if current in ("claimed", "reserved", "committed"):
                        search.verify(status, current)
                        if current == "claimed":
                            await command(f"gcmm_drop {owner}")
                        elif current == "reserved" or rollback:
                            await command(f"gcmm_cancel {owner}")
                    if rollback:
                        await channel.send("aborted")
            except FAILURES as error:
                LOG.warning("Claim cleanup skipped or incomplete: %s", error)
            finally:
                channel.close()

    async def run(self, once: bool = False) -> None:
        while True:
            search = await self.read_search()
            if search is not None:
                offer = await self.select(search)
                if offer is not None:
                    try:
                        if await self.play(search, offer):
                            LOG.info("Provider confirmed native handoff")
                            if once:
                                return
                    except FAILURES as error:
                        LOG.warning("%s: match interrupted: %s", offer.source.name, error)
                    # Desynchronize split cohorts. An unavailable preferred source
                    # must not monopolize the next round of this native search.
                    self.retry_after[offer.source.name] = time.monotonic() + random.uniform(1, 3)
            await asyncio.sleep(POLL_INTERVAL)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("config", type=Path)
    parser.add_argument("--once", action="store_true", help="exit after one confirmed handoff")
    args = parser.parse_args()
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    try:
        player = Player(*load_player(args.config))
        LOG.info("Waiting for a native solo search with %d enabled provider(s)", len(player.sources))
        asyncio.run(player.run(args.once))
        return 0
    except (ValueError, TypeError, OSError, gcmm.GCMMError) as error:
        LOG.error("Player unavailable: %s", error)
        return 1
    except KeyboardInterrupt:
        return 130


if __name__ == "__main__":
    raise SystemExit(main())
