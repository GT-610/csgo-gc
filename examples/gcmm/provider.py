#!/usr/bin/env python3
"""Independent GCMM queue for a community with preconfigured SRCDS slots."""
from __future__ import annotations

import argparse
import hashlib
import logging
from pathlib import Path
import secrets
import socket
import socketserver
import ssl
import threading
import time

import coordinator as gcmm
import provider_protocol as wire

LOG = logging.getLogger("gcmm.provider")


def server_identity(base: Path, config: dict) -> tuple[ssl.SSLContext, dict[bytes, int]]:
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    wire.load_identity(context, base, config)
    context.verify_mode = ssl.CERT_REQUIRED
    context.verify_flags |= ssl.VERIFY_X509_PARTIAL_CHAIN
    # The operator verifies the mapping out of band. No self-asserted Steam
    # identity, shared player password, or signing service is needed on the wire.
    accounts = config["accounts"]
    if not isinstance(accounts, dict) or not accounts:
        raise ValueError("provide an account -> public player certificate map")
    members = {}
    for key, path in accounts.items():
        account = gcmm.account_id(gcmm.identifier(key, "account"))
        pem = (base / path).read_text(encoding="ascii").strip()
        if pem.count("-----BEGIN CERTIFICATE-----") != 1 or str(account) != key:
            raise ValueError("use one player certificate per decimal account id")
        digest = hashlib.sha256(ssl.PEM_cert_to_DER_cert(pem)).digest()
        if digest in members:
            raise ValueError("a player certificate can only represent one account")
        context.load_verify_locations(cadata=pem)
        members[digest] = account
    return context, members


def receive(stream: ssl.SSLSocket, deadline: float, ticket: str | None = None) -> tuple[str, str, dict]:
    # Lock-step requests: a peer may not pipeline another answer. A timeout is
    # terminal; never attempt to resynchronize a partially received frame.
    data = bytearray()
    while len(data) < wire.FRAME_LIMIT:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError("provider frame timed out")
        stream.settimeout(remaining)
        part = stream.recv(wire.FRAME_LIMIT - len(data))
        if not part:
            raise ConnectionError("player disconnected")
        data.extend(part)
        if b"\n" in part:
            break
    return wire.decode(bytes(data), ticket)


class Peer:
    """One authenticated search, moved atomically from waiting to one slot."""

    def __init__(self, stream: ssl.SSLSocket, account: int, ticket: str, search: dict):
        wire.fields(search, "account game_type version players games")
        if gcmm.account_id(search["account"]) != account:
            raise wire.ProtocolError("certificate does not match search account")
        wire.competitive(search["game_type"])
        self.version = wire.integer(search["version"], "version")
        self.players = wire.integer(search["players"], "players", 1, 64)
        self.games = wire.games(search["games"])
        self.stream, self.account, self.ticket = stream, account, ticket
        self.label = f"player {account}"
        self.taken = threading.Event()
        self.finished = threading.Event()
        self.io = threading.Lock()
        self.offer_id = None
        self.commit_attempted = False

    def compatible(self, slot: gcmm.NativeMatch) -> bool:
        return (self.players == slot.players and self.version == slot.server_version
                and game_of(slot) in self.games)

    def _exchange(self, kind: str, expect: str, **body) -> dict:
        deadline = time.monotonic() + wire.RPC_TIMEOUT
        if self.offer_id is not None:
            body["offer"] = self.offer_id
        self.stream.settimeout(wire.RPC_TIMEOUT)
        self.stream.sendall(wire.encode(kind, self.ticket, **body))
        reply, _, data = receive(self.stream, deadline, self.ticket)
        if reply != expect or (self.offer_id is not None and data.pop("offer", None) != self.offer_id):
            raise wire.ProtocolError("wrong reply type or offer owner")
        if expect != "state":
            wire.fields(data, "")
        return data

    def wait(self, stopping: threading.Event) -> None:
        while not self.taken.wait(1.0):
            # Complete a heartbeat before the slot worker takes over the stream.
            with self.io:
                if self.taken.is_set():
                    break
                if stopping.is_set():
                    return
                self._exchange("poll", "queued")
        self.finished.wait()

    def offer(self, slot: gcmm.NativeMatch, offer_id: str) -> None:
        with self.io:
            self.offer_id = offer_id
            self._exchange("offer", "claimed", game=game_of(slot).data(), players=slot.players,
                           game_type=slot.game_type, version=slot.server_version, ttl_ms=wire.OFFER_MS)

    def confirm_claim(self) -> None:
        self._exchange("check", "claimed")

    def prepare(self, tx: gcmm.Transaction, game: gcmm.NativeMatch, server_id: int) -> None:
        self._exchange("prepare", "reserved", reservationid=hex(tx.cookie), match_id=hex(tx.match),
                       serverid=str(server_id), accounts=tx.accounts)

    def check(self, tx: gcmm.Transaction, phase: str) -> None:
        state = self._exchange("check", "state")
        wire.fields(state, "phase reservationid match_id accounts")
        accounts = state["accounts"]
        if (state["phase"] != phase or not isinstance(accounts, list)
                or [gcmm.account_id(item) for item in accounts] != tx.accounts
                or gcmm.identifier(state["reservationid"], "cookie", hexadecimal=True) != tx.cookie
                or gcmm.identifier(state["match_id"], "match", hexadecimal=True) != tx.match):
            raise gcmm.StaleOwner("player no longer holds this match")

    def commit(self, tx: gcmm.Transaction) -> None:
        self.commit_attempted = True
        self._exchange("commit", "committed", reservationid=hex(tx.cookie), match_id=hex(tx.match))

    def cancel(self, tx: gcmm.Transaction) -> None:
        self._exchange("abort", "aborted")

    def done(self) -> None:
        # A lost final notice cannot roll back a validated, successful commit.
        try:
            self.stream.settimeout(wire.RPC_TIMEOUT)
            self.stream.sendall(wire.encode("done", self.ticket, offer=self.offer_id))
        except OSError:
            LOG.warning("Lost final notification for %s", self.label)


def game_of(slot: gcmm.NativeMatch) -> wire.Game:
    ip, port = slot.game_address
    return wire.Game(f"{ip}:{port}", slot.map_name)


class _Handler(socketserver.BaseRequestHandler):
    def handle(self):
        try:
            self.request.settimeout(wire.RPC_TIMEOUT)
            with self.server.context.wrap_socket(self.request, server_side=True) as stream:
                digest = hashlib.sha256(stream.getpeercert(binary_form=True)).digest()
                if digest not in self.server.members:
                    raise wire.ProtocolError("unregistered client certificate")
                kind, ticket, search = receive(stream, time.monotonic() + wire.RPC_TIMEOUT)
                if kind != "search":
                    raise wire.ProtocolError("expected search")
                self.server.admit(Peer(stream, self.server.members[digest], ticket, search))
        except (gcmm.GCMMError, OSError) as error:
            LOG.debug("Search connection closed: %s", error)
        finally:
            self.server.capacity.release()


class Provider(socketserver.ThreadingTCPServer):
    """No directory or inter-provider connections. One worker per game slot."""
    request_queue_size = 64
    timeout = 0.2

    def __init__(self, address: tuple[str, int], context: ssl.SSLContext,
                 members: dict[bytes, int], slots: list[gcmm.NativeMatch]):
        if not slots or len({s.server.label for s in slots}) != len(slots):
            raise ValueError("configure distinct server RCON slots")
        if len({s.game_address for s in slots}) != len(slots):
            raise ValueError("duplicate game server address")
        if any(s.players > len(members) for s in slots):
            raise ValueError("fewer registered members than players required")
        self.context, self.members, self.slots = context, members, slots
        self.sessions: dict[int, Peer] = {}
        self.lock = threading.Lock()
        self.stopping = threading.Event()
        self.capacity = threading.BoundedSemaphore(len(members) + 16)
        self.completed = 0
        super().__init__(address, _Handler)

    def verify_request(self, request, client_address):
        return self.capacity.acquire(blocking=False)

    def admit(self, peer: Peer) -> None:
        with self.lock:
            if peer.account in self.sessions or not any(peer.compatible(slot) for slot in self.slots):
                raise wire.ProtocolError("duplicate account or incompatible queue")
            self.sessions[peer.account] = peer
        try:
            peer.wait(self.stopping)
        finally:
            with self.lock:
                del self.sessions[peer.account]

    def candidates(self, slot: gcmm.NativeMatch, take: bool) -> list[Peer]:
        with self.lock:
            chosen = [p for p in self.sessions.values() if not p.taken.is_set() and p.compatible(slot)]
            if len(chosen) < slot.players:
                return []
            chosen = chosen[:slot.players]
            if take:
                for peer in chosen:
                    peer.taken.set()
            return chosen

    def run_slot(self, slot: gcmm.NativeMatch) -> None:
        while not self.stopping.wait(slot.poll_interval):
            if not self.candidates(slot, take=False):
                continue
            chosen = []
            try:
                status = slot._status(slot.server)
                if status.get("active") is not False or status.get("stale") is not False:
                    continue
                chosen = self.candidates(slot, take=True)
                if not chosen:
                    continue
                offer = secrets.token_hex(16)
                slot._parallel(chosen, lambda peer: peer.offer(slot, offer))
                # A provisional claim is private and reversible. Do not consume
                # an engine reservation until every player still owns this offer.
                slot._parallel(chosen, Peer.confirm_claim)
                if self.stopping.is_set():
                    return
                slot.run_match(chosen)
                slot._parallel(chosen, Peer.done)
                with self.lock:
                    self.completed += 1
                # An inactive cookie after commit does NOT mean an empty server.
                # Retire this slot until the operator has verified match end.
                LOG.info("Retired %s after handoff", slot.server.label)
                return
            except (gcmm.GCMMError, OSError) as error:
                if any(peer.commit_attempted for peer in chosen):
                    # The client may already be connecting even if its reply
                    # never arrived. A release cannot prove the slot is empty.
                    LOG.warning("Retired %s after uncertain handoff: %s", slot.server.label, error)
                    return
                LOG.info("%s did not start a match: %s", slot.server.label, error)
                self.stopping.wait(0.5)
            finally:
                for peer in chosen:
                    peer.finished.set()

    def run(self) -> None:
        workers = [threading.Thread(target=self.run_slot, args=(slot,)) for slot in self.slots]
        for thread in workers:
            thread.start()
        try:
            while not self.stopping.is_set() and any(t.is_alive() for t in workers):
                self.handle_request()
        finally:
            self.stopping.set()
            # Interrupt blocked peer I/O so run_match performs owner-checked
            # cleanup on a stopped provider, even while waiting for ACCEPT.
            with self.lock:
                for peer in self.sessions.values():
                    if not peer.finished.is_set():
                        try:
                            peer.stream.shutdown(socket.SHUT_RDWR)
                        except OSError:
                            pass
            for thread in workers:
                thread.join()
            self.server_close()


def load_provider(path: Path) -> Provider:
    config = wire.configuration(path)
    wire.fields(config, "listen certificate private_key accounts servers", "players version game_type")
    context, members = server_identity(path.parent, config)
    servers = config["servers"]
    if not isinstance(servers, list) or not 1 <= len(servers) <= 32:
        raise ValueError("provide 1..32 preconfigured game servers")
    slots = []
    for item in servers:
        wire.fields(item, "game rcon_port", "password_env")
        game = wire.Game.parse(item["game"])
        slots.append(gcmm.NativeMatch(wire.local_endpoint(item, "server"),
                                      game_address=gcmm.split_address(game.address), map_name=game.map,
                                      players=config.get("players", 10), game_type=config.get("game_type", 4104),
                                      server_version=config.get("version", 13881)))
    return Provider(gcmm.split_address(config["listen"]), context, members, slots)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("config", type=Path)
    args = parser.parse_args()
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    try:
        provider = load_provider(args.config)
        LOG.info("GCMM provider listening on %s; %d slots", provider.server_address, len(provider.slots))
        provider.run()
        return 0 if provider.completed == len(provider.slots) else 1
    except (ValueError, TypeError, OSError, gcmm.GCMMError) as error:
        LOG.error("Provider unavailable: %s", error)
        return 1
    except KeyboardInterrupt:
        return 130


if __name__ == "__main__":
    raise SystemExit(main())
