"""Build the embedded archive from AppID 730 tournament match-list captures.

Generate the Python bindings for cstrike15_gcmessages.proto and its import
engine_gcmessages.proto, plus legacy_tournament_archive.proto, using protoc.
Put the generated files on PYTHONPATH with the protobuf Python runtime, then run:

    python pack_tournaments.py CAPTURE_DIR legacy_tournaments.pb

Each watch_list_<event>.bin is a little-endian message type and frame size,
followed by the Steam GC protobuf frame (type, header size, header, body).
The checked-in archive was captured from public AppID 730 responses in November
2026. It has 19 events and 1,326 matches (event 1, 3–16, and 18–21).
Legacy demo references are part of the match summaries used by the Watch UI.
The archive contains no demos, per-round history, or player predictions.
"""

import argparse
from datetime import datetime, timezone
from pathlib import Path
import struct

from cstrike15_gcmessages_pb2 import CMsgGCCStrike15_v2_MatchList
from legacy_tournament_archive_pb2 import LegacyTournamentArchive

MATCH_LIST = 0x80000000 | 9139
TOURNAMENT_GAMES_REQUEST = 9146
LAST_EVENT = 21  # BLAST.tv Paris 2023, the last CS:GO Major
CUTOFF = int(datetime(2023, 9, 28, tzinfo=timezone.utc).timestamp())


def read_capture(path):
    data = path.read_bytes()
    message_type, frame_size, frame_type, header_size = struct.unpack_from('<4I', data)
    body_start = 16 + header_size
    if (message_type != MATCH_LIST or frame_type != MATCH_LIST
            or frame_size != len(data) - 8 or body_start > len(data)):
        raise ValueError(f'{path}: invalid match-list frame')
    return CMsgGCCStrike15_v2_MatchList.FromString(data[body_start:])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('capture_dir', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()

    archive = LegacyTournamentArchive()
    for event_id in range(1, LAST_EVENT + 1):
        path = args.capture_dir / f'watch_list_{event_id}.bin'
        if not path.is_file():
            continue
        reply = read_capture(path)
        if reply.msgrequestid != TOURNAMENT_GAMES_REQUEST or reply.accountid != event_id:
            raise ValueError(f'{path}: mismatched event or request type')
        event = reply.tournamentinfo.tournament_event
        if event.event_id not in (0, event_id):
            raise ValueError(f'{path}: mismatched tournament metadata')
        if max(event.event_time_start, event.event_time_end) >= CUTOFF:
            continue
        original_count = len(reply.matches)
        for i in range(original_count - 1, -1, -1):
            if not 0 < reply.matches[i].matchtime < CUTOFF:
                del reply.matches[i]
        if not reply.matches:
            continue
        reply.ClearField('msgrequestid')
        reply.ClearField('servertime')
        reply.ClearField('streams')
        archive.events.add().CopyFrom(reply)
        print(f'{event_id}: {len(reply.matches)} matches ({original_count - len(reply.matches)} removed)')

    if not archive.events:
        parser.error('no legacy match lists were found')
    args.output.write_bytes(archive.SerializeToString(deterministic=True))


if __name__ == '__main__':
    main()
