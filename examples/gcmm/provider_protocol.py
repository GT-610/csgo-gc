"""Shared, bounded wire format for the independent-provider reference profile.

Each authenticated TLS connection represents one search at one provider. No
RCON commands, local owner identifiers or native tickets cross this boundary.
"""
from __future__ import annotations

from dataclasses import dataclass
import ipaddress
import json
from pathlib import Path
import re
import ssl

import coordinator as gcmm

PROTOCOL = "gcmm-provider/1"
FRAME_LIMIT = 8192  # bytes, including LF
RPC_TIMEOUT = 4.0
OFFER_MS = 4000


class ProtocolError(gcmm.GCMMError):
    pass


def fields(data: object, required: str, optional: str = "") -> None:
    keys = set(required.split())
    if not isinstance(data, dict) or not keys <= data.keys() <= keys.union(optional.split()):
        raise ProtocolError(f"expected fields: {required}; optional: {optional or 'none'}")


def integer(value: object, name: str, low: int = 1, high: int = 0xFFFFFFFF) -> int:
    if type(value) is not int or not low <= value <= high:
        raise ProtocolError(f"invalid {name}")
    return value


def competitive(value: object) -> int:
    if integer(value, "game_type") & 15 != 8:
        raise ProtocolError("competitive searches only")
    return value


def token(value: object) -> str:
    if not isinstance(value, str) or not re.fullmatch(r"[0-9a-f]{32}", value):
        raise ProtocolError("invalid ticket or offer id")
    return value


def _unique(pairs: list[tuple]) -> dict:
    obj = dict(pairs)
    if len(obj) != len(pairs):
        raise ProtocolError("duplicate JSON field")
    return obj


def _not_integer(_: str):
    raise ProtocolError("expected integer JSON numbers")


def _json(text: str) -> dict:
    try:
        value = json.loads(text, object_pairs_hook=_unique, parse_constant=_not_integer,
                           parse_float=_not_integer)
    except (ValueError, RecursionError) as error:
        raise ProtocolError("invalid JSON object") from error
    if not isinstance(value, dict):
        raise ProtocolError("expected a JSON object")
    return value


def configuration(path: Path) -> dict:
    return _json(path.read_text(encoding="utf-8-sig"))


def encode(kind: str, ticket: str, **body) -> bytes:
    message = {"protocol": PROTOCOL, "type": kind, "ticket": token(ticket), **body}
    data = json.dumps(message, separators=(",", ":"), allow_nan=False).encode() + b"\n"
    if len(data) > FRAME_LIMIT:
        raise ProtocolError("provider frame too large")
    return data


def decode(data: bytes, ticket: str | None = None) -> tuple[str, str, dict]:
    if not data:
        raise ConnectionError("provider stream closed")
    if len(data) > FRAME_LIMIT or not data.endswith(b"\n") or data.count(b"\n") != 1:
        raise ProtocolError("truncated or oversized provider frame")
    try:
        obj = _json(data.decode("utf-8"))
    except UnicodeError as error:
        raise ProtocolError("invalid UTF-8") from error
    kind = obj.pop("type", None)
    if obj.pop("protocol", None) != PROTOCOL or not isinstance(kind, str):
        raise ProtocolError("wrong provider protocol or type")
    received = token(obj.pop("ticket", None))
    if ticket is not None and ticket != received:
        raise ProtocolError("wrong search ticket")
    return kind, received, obj


@dataclass(frozen=True)
class Game:
    address: str
    map: str

    @classmethod
    def parse(cls, data: dict) -> Game:
        fields(data, "address map")
        address, name = data["address"], data["map"]
        try:
            if not isinstance(address, str):
                raise ValueError
            host, port = gcmm.split_address(address)
            ip = ipaddress.IPv4Address(host)
            if not 0 < int(ip) >> 24 < 224 or f"{ip}:{port}" != address:
                raise ValueError
        except ValueError as error:
            raise ProtocolError("expected a canonical unicast IPv4:port game address") from error
        if not isinstance(name, str) or not re.fullmatch(r"[A-Za-z0-9_/-]{1,128}", name):
            raise ProtocolError("invalid map")
        return cls(address, name)

    def data(self) -> dict:
        return {"address": self.address, "map": self.map}


def games(values: object) -> tuple[Game, ...]:
    if not isinstance(values, list) or not 1 <= len(values) <= 32:
        raise ProtocolError("list 1..32 allowed games per provider")
    parsed = tuple(Game.parse(item) for item in values)
    if len(set(parsed)) != len(parsed):
        raise ProtocolError("duplicate allowed game")
    return parsed


def local_endpoint(config: dict, role: str) -> gcmm.SourceRconEndpoint:
    # No third-party address, port or password can come from the provider wire.
    port = integer(config["rcon_port"], "rcon_port", 1, 65535)
    variable = config.get("password_env", f"GCMM_{role.upper()}_PASSWORD")
    if not isinstance(variable, str):
        raise ProtocolError("invalid password_env")
    return gcmm.endpoint_from_env(f"127.0.0.1:{port}", role, variable, 2.0)


def load_identity(context: ssl.SSLContext, base: Path, config: dict) -> None:
    context.minimum_version = ssl.TLSVersion.TLSv1_2
    # Do not fall back to an interactive passphrase prompt in a service.
    context.load_cert_chain(base / config["certificate"], base / config["private_key"], password=b"")
